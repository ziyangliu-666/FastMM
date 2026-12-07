// The SQLite storage backend: records in, rows out. See docs/reference/storage.md.
#include "sqlite_schema.hpp"

#include "fastmm/core/log.hpp"
#include "fastmm/core/order_budget.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/store/sqlite_store.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace fastmm::store {

namespace {

using sqlite::decimal;
using sqlite::error_of;
using sqlite::exec;
using sqlite::param_text;
using sqlite::param_type_name;
using sqlite::utc_day;

// RAII for a prepared statement.
class Stmt {
 public:
  Stmt() = default;
  ~Stmt() { reset(); }
  Stmt(const Stmt&) = delete;
  Stmt& operator=(const Stmt&) = delete;

  [[nodiscard]] Result<void, std::string> prepare(sqlite3* db, const char* sql) {
    reset();
    if (sqlite3_prepare_v2(db, sql, -1, &st_, nullptr) != SQLITE_OK)
      return fail(error_of(db, std::string("prepare: ") + sql));
    return {};
  }
  void reset() noexcept {
    if (st_ != nullptr) sqlite3_finalize(st_);
    st_ = nullptr;
  }
  [[nodiscard]] sqlite3_stmt* get() const noexcept { return st_; }
  explicit operator bool() const noexcept { return st_ != nullptr; }

 private:
  sqlite3_stmt* st_ = nullptr;
};

// Binds by position, starting at 1; each call advances.
class Bind {
 public:
  explicit Bind(sqlite3_stmt* st) noexcept : st_(st) { sqlite3_reset(st); }
  void i(std::int64_t v) noexcept { sqlite3_bind_int64(st_, ++n_, v); }
  void u(std::uint64_t v) noexcept { sqlite3_bind_int64(st_, ++n_, static_cast<std::int64_t>(v)); }
  // A default-constructed view has a null pointer, which would bind NULL into a NOT NULL column.
  void t(std::string_view v) noexcept {
    sqlite3_bind_text(st_,
                      ++n_,
                      v.data() == nullptr ? "" : v.data(),
                      static_cast<int>(v.size()),
                      SQLITE_TRANSIENT);
  }
  void b(bool v) noexcept { sqlite3_bind_int64(st_, ++n_, v ? 1 : 0); }
  void d(double v) noexcept { sqlite3_bind_double(st_, ++n_, v); }
  void null() noexcept { sqlite3_bind_null(st_, ++n_); }

 private:
  sqlite3_stmt* st_;
  int n_ = 0;
};

// A [risk] value as the configuration writes it.
std::string limit_text(bool v) {
  return v ? "true" : "false";
}
std::string limit_text(std::int64_t v) {
  return std::to_string(v);
}
template <class Tag>
std::string limit_text(Fixed<Tag> v) {
  return decimal(v.raw);
}

std::string to_str(const FixedString<40>& s) {
  return std::string(s.view());
}

std::string fee_asset_name(FeeAsset a) {
  switch (a) {
    case FeeAsset::Quote:
      return "quote";
    case FeeAsset::Base:
      return "base";
    case FeeAsset::Other:
      return "other";
  }
  return "?";
}

// ---- the backend ------------------------------------------------------------------------------

class SqliteBackend final : public Backend {
 public:
  ~SqliteBackend() override { close(); }

  [[nodiscard]] std::string_view name() const noexcept override { return "sqlite"; }

  [[nodiscard]] Result<void, std::string> open(const BackendOptions& opts) override {
    const std::string path = sqlite_path(opts);
    if (const std::filesystem::path p(path); p.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(p.parent_path(), ec);
    }
    const int flags =
        opts.read_only ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (sqlite3_open_v2(path.c_str(), &db_, flags, nullptr) != SQLITE_OK) {
      const std::string e = db_ == nullptr ? "cannot open " + path : error_of(db_, "open " + path);
      close();
      return fail(e);
    }
    path_ = path;
    sqlite3_busy_timeout(db_, 5000);
    if (!opts.read_only && opts.config != nullptr) {
      retention_days_ = opts.config->get_int("retention_days", 0);
      if (retention_days_ < 0) {
        close();
        return fail(std::string("retention_days must be >= 0 (0 keeps every row)"));
      }
    }
    if (!opts.read_only) {
      // WAL: a reader (fastmm-pnl, a notebook) never blocks the writer, and a crash recovers from
      // the log rather than losing the file. synchronous=NORMAL fsyncs the WAL at a checkpoint,
      // not per commit: a committed batch survives the process dying, and power loss can cost the
      // last checkpoint interval. docs/reference/storage.md explains the trade.
      if (auto r = exec(db_,
                        "PRAGMA journal_mode=WAL;"
                        "PRAGMA synchronous=NORMAL;"
                        "PRAGMA foreign_keys=ON;"
                        "PRAGMA wal_autocheckpoint=256");
          !r) {
        return fail(r.error());
      }
      auto copy = sqlite::backup_before_migrate(db_, path);
      if (!copy) return fail(copy.error());
      if (!copy->empty())
        FASTMM_LOG_WARN("store: {} copied to {} before migrating it", path, *copy);
      if (auto r = sqlite::migrate(db_); !r) return fail(r.error());
      if (auto r = prepare_all(); !r) return fail(r.error());
    } else if (auto r = sqlite::schema_version(db_); !r) {
      return fail(r.error());
    }
    return {};
  }

  [[nodiscard]] Result<void, std::string> session_open(const SessionOpen& s) override {
    session_id_ = s.session_id;
    char hash[32];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(s.config_hash));
    Bind b(ins_session_.get());
    b.u(s.session_id);
    b.t(s.engine_name);
    b.t(s.strategy);
    b.i(s.session_epoch);
    b.i(s.started_ns);
    b.t(utc_day(s.started_ns));
    b.t(s.version);
    b.t(s.build_info);
    b.t(hash);
    b.t(s.config_toml);
    b.t(s.host);
    b.i(s.pid);
    b.b(s.dry_run);
    b.i(s.pnl_carry_raw);
    if (sqlite3_step(ins_session_.get()) != SQLITE_DONE)
      return fail(error_of(db_, "insert session"));
    if (!s.journal_path.empty()) {
      Bind j(ins_journal_.get());
      j.u(s.session_id);
      j.i(0);
      j.t(s.journal_path);
      if (sqlite3_step(ins_journal_.get()) != SQLITE_DONE)
        return fail(error_of(db_, "insert journal"));
    }
    venue_names_ = s.venues;
    arm_names_.clear();
    for (std::size_t k = 0; k < s.ab_arms.size(); ++k) {
      arm_names_.push_back(s.ab_arms[k].name);
      Bind a(ins_ab_arm_.get());
      a.u(s.session_id);
      a.i(static_cast<std::int64_t>(k));
      a.t(s.ab_test);
      a.t(s.ab_arms[k].name);
      a.t(s.ab_arms[k].params);
      if (sqlite3_step(ins_ab_arm_.get()) != SQLITE_DONE)
        return fail(error_of(db_, "insert [ab] arm"));
    }
    for (std::size_t v = 0; v < s.venues.size(); ++v) {
      Bind n(ins_venue_.get());
      n.u(s.session_id);
      n.i(static_cast<std::int64_t>(v));
      n.t(s.venues[v]);
      if (sqlite3_step(ins_venue_.get()) != SQLITE_DONE) return fail(error_of(db_, "insert venue"));
    }
    return session_params(s);
  }

  [[nodiscard]] Result<void, std::string> instruments(std::uint64_t session_id,
                                                      std::span<const Instrument> table) override {
    symbols_.assign(max_instruments(), std::string());
    ccy_.assign(max_instruments(), std::string());
    accounts_.assign(max_instruments(), std::string());
    prev_.assign(max_instruments(), Prev{});
    if (auto r = exec(db_, "BEGIN"); !r) return fail(r.error());
    for (const Instrument& i : table) {
      if (i.id.value < symbols_.size()) {
        symbols_[i.id.value] = std::string(i.symbol.view());
        ccy_[i.id.value] = std::string(i.settlement_ccy());
        accounts_[i.id.value] = venue_name(i.venue.value);
      }
      Bind b(ins_instrument_.get());
      b.u(session_id);
      b.i(i.id.value);
      b.i(i.venue.value);
      b.t(i.symbol.view());
      b.t(i.base.view());
      b.t(i.quote.view());
      b.t(i.settlement_ccy());
      b.t(to_string(i.asset_class));
      b.b(i.inverse());
      b.i(i.tick.raw);
      b.i(i.lot.raw);
      b.i(i.contract_multiplier.raw);
      b.t(venue_name(i.venue.value));
      if (sqlite3_step(ins_instrument_.get()) != SQLITE_DONE) {
        const std::string e = error_of(db_, "insert instrument");
        static_cast<void>(exec(db_, "ROLLBACK"));
        return fail(e);
      }
    }
    if (auto r = exec(db_, "COMMIT"); !r) return fail(r.error());
    return {};
  }

  void begin() override {
    if (db_ == nullptr || in_batch_) return;
    if (auto r = exec(db_, "BEGIN"); !r) {
      note(r.error());
      return;
    }
    in_batch_ = true;
  }

  void commit() override {
    if (!in_batch_) return;
    in_batch_ = false;
    if (auto r = exec(db_, "COMMIT"); !r) {
      note(r.error());
      static_cast<void>(exec(db_, "ROLLBACK"));
    }
  }

  void fill(const FillRecord& r) override {
    if (db_ == nullptr) return;
    const std::uint32_t id = r.hdr.instrument.value;
    Bind b(ins_fill_.get());
    b.u(r.hdr.session_id);
    b.u(r.hdr.seq);
    b.i(r.hdr.engine_ts.ns);
    b.t(utc_day(r.hdr.engine_ts.ns));
    b.i(id);
    b.i(r.hdr.venue.value);
    b.t(symbol(id));
    b.t(encode_cl_ord_id(r.cl_ord_id).view());
    b.t(to_str(r.venue_order_id));
    b.t(to_str(r.exec_id));
    b.t(to_string(r.side));
    b.t(to_string(r.liquidity));
    b.i(r.price.raw);
    b.i(r.qty.raw);
    b.i(r.booked_qty.raw);
    b.i(r.cum_qty.raw);
    b.i(r.leaves_qty.raw);
    b.i(r.fee.raw);
    b.i(r.fee_amount.raw);
    b.t(fee_asset_name(r.fee_asset));
    b.i(r.position_qty.raw);
    b.i(r.position_avg_px.raw);
    b.i(r.position_realized.raw);
    b.i(r.position_fees.raw);
    b.b((r.hdr.flags & RecordHeader::kSynthetic) != 0);
    b.b((r.hdr.flags & RecordHeader::kLate) != 0);
    b.i(r.hdr.exch_ts.ns);
    const std::string account = venue_name(r.hdr.venue.value);
    b.t(account);
    b.i(r.named_qty.raw);
    bind_arm(b, r.arm);
    bind_decision(b, r);
    const int rc = sqlite3_step(ins_fill_.get());
    if (rc == SQLITE_DONE) {
      // Zero rows changed: this very record again (its session and seq), a no-op.
      if (sqlite3_changes(db_) > 0) ++rows_;
    } else if (rc == SQLITE_CONSTRAINT) {
      // Another record of this session stored the execution: the engine booked it again.
      repeat(r, account);
      return;
    } else {
      note(error_of(db_, "insert fill"));
      return;
    }
    if (r.named_qty.is_positive()) name_estimates(r);
  }

  void order(const OrderRecord& r) override {
    if (db_ == nullptr) return;
    const Order& o = r.order;
    // aux[2]: the id a cancel-replace superseded. Its row keeps the price and quantity it had;
    // only its state changes, because the order carries on under another id.
    if (r.hdr.aux[2] != 0) {
      Bind b(upd_replaced_.get());
      b.i(r.hdr.engine_ts.ns);
      b.u(r.hdr.session_id);
      b.t(encode_cl_ord_id(o.cl_ord_id).view());
      step(upd_replaced_.get(), "close a replaced order");
      return;
    }
    // A fill after the order ended: the row keeps everything but the filled quantity and state.
    if ((r.hdr.flags & RecordHeader::kLate) != 0) {
      Bind b(upd_late_.get());
      b.i(o.cum_qty.raw);
      b.t(to_string(o.state));
      b.i(r.hdr.engine_ts.ns);
      b.u(r.hdr.session_id);
      b.t(encode_cl_ord_id(o.cl_ord_id).view());
      step(upd_late_.get(), "update an ended order");
      return;
    }
    Bind b(ins_order_.get());
    b.u(r.hdr.session_id);
    b.t(encode_cl_ord_id(o.cl_ord_id).view());
    b.i(o.instrument.value);
    b.i(o.venue.value);
    b.t(symbol(o.instrument.value));
    b.t(to_str(o.venue_order_id));
    b.t(to_string(o.side));
    b.t(to_string(o.type));
    b.t(to_string(o.tif));
    b.i(o.price.raw);
    b.i(o.qty.raw);
    b.i(o.cum_qty.raw);
    b.t(to_string(o.state));
    b.t(o.state == OrderState::Rejected ? to_string(o.reject_reason) : std::string_view());
    b.b(is_terminal(o.state));
    b.i(o.user_tag);
    b.i(o.flags);
    b.i(o.created.ns);
    b.i(r.hdr.engine_ts.ns);
    b.t(utc_day(r.hdr.engine_ts.ns));
    bind_arm(b, o.arm);
    step(ins_order_.get(), "upsert order");
  }

  void position(const PositionRecord& r) override {
    if (db_ == nullptr) return;
    const std::uint32_t id = r.hdr.instrument.value;
    const Position& p = r.pos;
    Bind b(ins_position_.get());
    b.u(r.hdr.session_id);
    b.u(r.hdr.seq);
    b.i(r.hdr.engine_ts.ns);
    b.t(utc_day(r.hdr.engine_ts.ns));
    b.i(id);
    b.t(symbol(id));
    b.i(p.qty.raw);
    b.i(p.avg_px.raw);
    b.i(p.realized.raw);
    b.i(p.unrealized.raw);
    b.i(p.fees.raw);
    b.i(p.gross_traded.raw);
    b.i(p.fills);
    b.i(r.total_realized.raw);
    b.i(r.total_unrealized.raw);
    b.i(r.total_fees.raw);
    b.i(r.pnl_carry.raw);
    b.i(r.funding.raw);
    b.i(r.total_funding.raw);
    b.t(account(id));
    step(ins_position_.get(), "insert position");
    roll_up(r);
  }

  void funding(const FundingRecord& r) override {
    if (db_ == nullptr) return;
    const std::uint32_t id = r.hdr.instrument.value;
    Bind b(ins_funding_.get());
    b.u(r.hdr.session_id);
    b.u(r.hdr.seq);
    b.i(r.hdr.engine_ts.ns);
    b.t(utc_day(r.hdr.engine_ts.ns));
    b.i(r.hdr.exch_ts.ns);
    b.i(id);
    b.i(r.hdr.venue.value);
    b.t(symbol(id));
    b.t(to_str(r.funding_id));
    b.t(r.asset.view());
    b.i(r.amount.raw);
    b.i(r.position_qty.raw);
    b.i(r.position_realized.raw);
    b.i(r.position_funding.raw);
    b.b((r.hdr.flags & RecordHeader::kReplayed) != 0);
    b.t(venue_name(r.hdr.venue.value));
    step(ins_funding_.get(), "insert funding");
  }

  void replayed(const ReplayedRecord& r) override {
    if (db_ == nullptr) return;
    Bind b(upd_replayed_.get());
    b.u(r.hdr.seq);
    b.u(r.hdr.session_id);
    b.i(r.hdr.venue.value);
    step(upd_replayed_.get(), "mark a venue replayed");
  }

  // One update the engine applied. A control update is kept whole; the strategy's own publisher
  // keeps the values that changed, and an update that changed nothing is only counted.
  void param(const ParamRecord& r) override {
    if (db_ == nullptr) return;
    // An [ab] update is kept whole too: it is the record of the arms' assignment.
    const bool control = r.origin != ParamUpdateMsg::Origin::Strategy;
    const std::size_t n = std::min<std::size_t>(r.count, ParamUpdateMsg::kMaxFields);
    const bool all = !r.hdr.instrument.valid();
    const std::uint32_t inst = all ? kAllInstruments : r.hdr.instrument.value;
    std::size_t changed = 0;
    bool differs[ParamUpdateMsg::kMaxFields] = {};
    for (std::size_t k = 0; k < n; ++k) {
      differs[k] = !same_as_before(inst, r.field[k], r.value[k]);
      if (differs[k]) ++changed;
    }
    if (!control && changed == 0) {
      ++param_refreshes_;
      return;
    }
    Bind b(ins_param_update_.get());
    b.u(r.hdr.session_id);
    b.u(r.hdr.seq);
    b.i(r.hdr.engine_ts.ns);
    b.t(utc_day(r.hdr.engine_ts.ns));
    if (all) {
      b.null();
      b.null();
    } else {
      b.i(inst);
      b.t(symbol(inst));
    }
    b.t(origin_name(r.origin));
    b.t(r.source_view());
    b.u(r.publish_seq);
    b.i(static_cast<std::int64_t>(n));
    b.i(static_cast<std::int64_t>(changed));
    b.b(false);
    if (r.arm == ParamUpdateMsg::kArmNone) {
      b.t("");
    } else {
      bind_arm(b, r.arm);
    }
    const bool reset =
        (r.flags & ParamUpdateMsg::kReset) != 0 || (all && r.arm != ParamUpdateMsg::kArmKeep);
    b.b(reset);
    step(ins_param_update_.get(), "insert parameter update");
    for (std::size_t k = 0; k < n; ++k) {
      if (control || differs[k]) {
        insert_param_value(r.hdr.session_id,
                           r.hdr.seq,
                           r.field[k],
                           param_text(r.value[k], type_of(r.field[k])),
                           r.value[k],
                           true,
                           differs[k]);
      }
      remember(inst, r.field[k], r.value[k], reset);
    }
  }

  void markout(const MarkoutRecord& r) override {
    if (db_ == nullptr) return;
    Bind b(ins_markout_.get());
    b.u(r.hdr.session_id);
    b.u(r.fill_seq);
    b.i(r.horizon_ms);
    b.i(r.hdr.instrument.value);
    b.i(r.fill_ts.ns);
    b.i(r.hdr.engine_ts.ns);
    b.i(r.mid.raw);
    step(ins_markout_.get(), "insert markout");
  }

  void context_names(const ContextNamesRecord& r) override {
    if (db_ == nullptr) return;
    for (std::size_t k = 0; k < kQuoteContextSize; ++k) {
      Bind b(ins_context_name_.get());
      b.u(r.hdr.session_id);
      b.i(static_cast<std::int64_t>(k));
      b.t(r.names[k].view());
      step(ins_context_name_.get(), "insert a quote context name");
    }
  }

  void capacity(const CapacityRecord& r) override {
    if (db_ == nullptr) return;
    Bind b(ins_capacity_.get());
    b.u(r.hdr.session_id);
    b.u(r.hdr.seq);
    b.i(r.hdr.engine_ts.ns);
    b.t(utc_day(r.hdr.engine_ts.ns));
    b.t(venue_name(r.hdr.venue.value));
    b.i(r.hdr.venue.value);
    b.t(to_string(r.mode));
    b.i(r.decided);
    b.i(r.sent);
    b.i(r.priced_out_new);
    b.i(r.priced_out_move);
    b.i(r.observed_new);
    b.i(r.observed_move);
    b.i(r.peak_used);
    b.d(r.price_min);
    b.d(r.price_max);
    b.d(r.price_mean);
    b.d(r.floor);
    b.d(r.day_price);
    step(ins_capacity_.get(), "insert capacity");
  }

  // One row per key the command changed. The values are as [risk] writes them; a command that
  // changed nothing (it named the values the session had) is one row with key '' so the request
  // is still on record.
  void limits(const LimitsRecord& r) override {
    if (db_ == nullptr) return;
    const auto row =
        [&](std::string_view key, const std::string& before, const std::string& after) {
          Bind b(ins_limit_.get());
          b.u(r.hdr.session_id);
          b.u(r.hdr.seq);
          b.i(r.hdr.engine_ts.ns);
          b.t(utc_day(r.hdr.engine_ts.ns));
          b.t(key);
          b.t(before);
          b.t(after);
          b.b(r.forced != 0);
          step(ins_limit_.get(), "insert limit change");
        };
    std::size_t rows = 0;
    if (r.kind == LimitsRecord::kUnderlying) {
      // A factor's limit ([factors], [risk.underlying]); records from before the whole name was
      // kept have only the first 8 characters.
      const std::string_view name = r.factor.empty() ? r.underlying.view() : r.factor.view();
      row("factor." + std::string(name) + ".max_net",
          decimal(r.underlying_before),
          decimal(r.underlying_after));
      return;
    }
    for_each_changed_limit(r.before, r.after, [&](std::string_view key, auto before, auto after) {
      row(key, limit_text(before), limit_text(after));
      ++rows;
    });
    if (r.check_balance_before != r.check_balance_after) {
      row("check_balance",
          limit_text(r.check_balance_before != 0),
          limit_text(r.check_balance_after != 0));
      ++rows;
    }
    if (rows == 0) row("", "", "");
  }

  void reject(const RejectRecord& r) override {
    if (db_ == nullptr) return;
    const std::uint32_t id = r.hdr.instrument.value;
    Bind b(ins_reject_.get());
    b.u(r.hdr.session_id);
    b.u(r.hdr.seq);
    b.i(r.hdr.engine_ts.ns);
    b.t(utc_day(r.hdr.engine_ts.ns));
    b.t(venue_name(r.hdr.venue.value));
    b.i(r.hdr.venue.value);
    b.i(id);
    b.t(symbol(id));
    b.t(to_string(r.side));
    b.t((r.flags & RejectRecord::kReplace) != 0 ? "replace" : "new");
    b.b((r.flags & RejectRecord::kReduces) != 0);
    b.b((r.flags & RejectRecord::kReduceOnly) != 0);
    b.t(to_string(r.reason));
    b.t(to_string(r.source));
    b.i(static_cast<std::int64_t>(r.folded) + 1);
    b.i(r.price.raw);
    b.i(r.qty.raw);
    b.t(r.cl_ord_id.value == 0 ? std::string_view() : encode_cl_ord_id(r.cl_ord_id).view());
    b.i(r.venue_code);
    b.t(r.text.view());
    b.b(r.budget_known != 0);
    b.b(r.paused != 0);
    if (r.local_tokens == OrderBudget::kUnlimited) {
      b.null();
    } else {
      b.i(r.local_tokens);
    }
    b.i(r.local_wait_ns / 1000);
    b.i(r.orders_10s_used);
    b.i(r.orders_10s_admits);
    b.i(r.orders_1m_used);
    b.i(r.orders_1m_admits);
    b.i(r.orders_1d_used);
    b.i(r.orders_1d_admits);
    b.i(r.weight_used);
    b.i(r.weight_admits);
    step(ins_reject_.get(), "insert reject");
  }

  void kill(const KillRecord& r) override {
    if (db_ == nullptr) return;
    const bool per_venue = (r.hdr.flags & RecordHeader::kVenue) != 0;
    Bind b(ins_kill_.get());
    b.u(r.hdr.session_id);
    b.u(r.hdr.seq);
    b.i(r.hdr.engine_ts.ns);
    b.t(utc_day(r.hdr.engine_ts.ns));
    b.t(per_venue ? "venue" : "global");
    b.i(per_venue ? r.hdr.venue.value : -1);
    b.t(to_string(r.reason));
    b.i(static_cast<std::int64_t>(r.flags()));
    b.i(r.realized.raw);
    b.i(r.unrealized.raw);
    b.i(r.fees.raw);
    b.i(r.pnl_carry.raw);
    step(ins_kill_.get(), "insert kill event");
  }

  // [storage] retention_days: one chunk of the prune per call at most, in its own transaction, at
  // least kPruneGapNs after the one before; a pass over the store every kPrunePassNs once it has
  // caught up. See "Retention" in docs/reference/storage.md.
  void idle(std::int64_t now_ns) override {
    if (db_ == nullptr || in_batch_ || retention_days_ <= 0 || now_ns < prune_next_ns_) return;
    if (prune_next_ns_ == 0) {  // the first idle moment: the session's start settles first
      prune_next_ns_ = now_ns + kPruneFirstNs;
      return;
    }
    if (prune_.empty() && !prune_start(now_ns)) {
      prune_next_ns_ = now_ns + kPrunePassNs;
      return;
    }
    if (!prune_chunk(prune_[prune_at_])) {
      prune_end(false);
      prune_next_ns_ = now_ns + kPrunePassNs;
      return;
    }
    if (prune_[prune_at_].done) ++prune_at_;
    if (prune_at_ < prune_.size()) {
      prune_next_ns_ = now_ns + kPruneGapNs;
      return;
    }
    prune_end(true);
    prune_next_ns_ = now_ns + kPrunePassNs;
  }

  [[nodiscard]] Result<void, std::string> session_close(const SessionClose& s) override {
    if (db_ == nullptr) return {};
    commit();
    Bind b(upd_session_.get());
    b.i(s.stopped_ns);
    b.b(true);
    b.i(s.exit_code);
    b.t(to_string(s.kill_reason));
    b.b(s.kill_latched);
    b.b(s.journal_complete);
    b.u(s.journal_bytes);
    b.u(s.stats.events);
    b.u(s.stats.orders_sent);
    b.u(s.stats.cancels_sent);
    b.u(s.stats.replaces_sent);
    b.u(s.stats.fills);
    b.u(s.stats.risk_rejects);
    b.u(s.stats.venue_rejects);
    b.u(s.stats.records_dropped);
    b.i(s.stats.realized_pnl_raw);
    b.i(s.stats.unrealized_pnl_raw);
    b.i(s.stats.fees_raw);
    b.i(s.stats.funding_raw);
    b.u(param_refreshes_);
    b.u(s.session_id);
    if (sqlite3_step(upd_session_.get()) != SQLITE_DONE)
      return fail(error_of(db_, "update session"));
    for (std::size_t i = 0; i < s.journal_paths.size(); ++i) {
      Bind j(ins_journal_.get());
      j.u(s.session_id);
      j.i(static_cast<std::int64_t>(i));
      j.t(s.journal_paths[i]);
      static_cast<void>(sqlite3_step(ins_journal_.get()));
    }
    return {};
  }

  void close() override {
    commit();
    ins_session_.reset();
    upd_session_.reset();
    ins_journal_.reset();
    ins_instrument_.reset();
    ins_fill_.reset();
    ins_order_.reset();
    upd_replaced_.reset();
    upd_late_.reset();
    ins_position_.reset();
    ins_kill_.reset();
    ins_param_field_.reset();
    ins_param_update_.reset();
    ins_param_value_.reset();
    ins_reject_.reset();
    ins_limit_.reset();
    ins_markout_.reset();
    ins_capacity_.reset();
    ins_context_name_.reset();
    ins_ab_arm_.reset();
    ins_funding_.reset();
    ins_pnl_.reset();
    ins_repeat_.reset();
    sel_estimates_.reset();
    upd_named_.reset();
    for (PruneTable& t : prune_tables_) {
      t.select.reset();
      t.erase.reset();
    }
    if (db_ != nullptr) {
      static_cast<void>(sqlite3_close_v2(db_));
      db_ = nullptr;
    }
  }

  [[nodiscard]] std::uint64_t rows() const noexcept override {
    return rows_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t errors() const noexcept override {
    return errors_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::string last_error() const override { return last_error_; }

 private:
  // The cumulative counters of the previous snapshot of an instrument, so a day gets the change
  // rather than the running total. Within a session a PositionTracker starts at zero.
  struct Prev {
    std::int64_t realized = 0;
    std::int64_t fees = 0;
    std::int64_t gross = 0;
    std::int64_t fills = 0;
    std::int64_t funding = 0;
  };

  static constexpr std::uint32_t kAllInstruments = 0xFFFFFFFFU;

  // ---- retention ----------------------------------------------------------------------------
  //
  // A pass lists the sessions that started before the cutoff, then walks each table of each
  // session in key order, kPruneRows rows a chunk, with a cursor: a chunk reads at most that many
  // rows through an index and stops at the first row newer than the cutoff, so it never scans
  // what it keeps. Within a session the key follows time (seq, the fill's seq, an order row's
  // insertion), so the rows after that one are newer too.
  static constexpr std::int64_t kNsPerDay = 86'400'000'000'000LL;
  static constexpr std::int64_t kPruneRows = 1000;                   // rows a chunk reads
  static constexpr std::int64_t kPruneGapNs = 50'000'000;            // between chunks
  static constexpr std::int64_t kPruneFirstNs = 60'000'000'000;      // first pass after start
  static constexpr std::int64_t kPrunePassNs = 3'600'000'000'000LL;  // between passes

  // The tables, as indexes into prune_tables_.
  static constexpr std::size_t kOrders = 0;
  static constexpr std::size_t kPositions = 1;
  static constexpr std::size_t kMarkouts = 2;
  static constexpr std::size_t kRejects = 3;
  static constexpr std::size_t kPruneKinds = 4;

  // Each select binds ?1 the session, ?2 and ?3 the cursor, ?4 the chunk, ?5 the cutoff and ?6
  // its UTC day, and returns the row's rowid, its key (two columns), whether it is newer than the
  // cutoff (the walk ends there), whether it may go, and its instrument. Each delete binds ?1 the
  // rowid, ?2 the session, ?3 the instrument and ?4 the key; a parameter a statement does not use
  // is not bound.
  struct PruneTable {
    Stmt select;
    Stmt erase;
  };
  struct PruneItem {
    std::size_t kind = kOrders;
    std::uint64_t session = 0;
    std::int64_t a = std::numeric_limits<std::int64_t>::min();
    std::int64_t b = std::numeric_limits<std::int64_t>::min();
    bool done = false;
  };

  // The work of a pass. A session is left whole when it is the newest of its engine other than
  // this one (the previous session, which a restart reads); its orders are left when a restart
  // may judge it by whether it placed one (Reader::recovery: a session that did not shut down
  // cleanly and recorded no replayed_seq, from before schema 6). Never an open order, and never a
  // session's last position of an instrument. False: nothing to do.
  bool prune_start(std::int64_t now_ns) {
    const std::int64_t span =
        retention_days_ > now_ns / kNsPerDay ? now_ns : retention_days_ * kNsPerDay;
    prune_cutoff_ns_ = now_ns - span;
    prune_cutoff_day_ = utc_day(prune_cutoff_ns_);
    prune_.clear();
    prune_at_ = 0;
    prune_removed_ = {};
    Stmt st;
    if (auto r = st.prepare(
            db_,
            "SELECT s.session_id, s.clean_shutdown <> 0 OR (EXISTS (SELECT 1 FROM session_venues v"
            " WHERE v.session_id = s.session_id) AND NOT EXISTS (SELECT 1 FROM session_venues v"
            " WHERE v.session_id = s.session_id AND v.replayed_seq IS NULL)) FROM sessions s"
            " WHERE s.started_ns < ?2 AND s.session_id NOT IN (SELECT p.session_id FROM sessions p"
            " WHERE p.session_id <> ?1 AND p.started_ns = (SELECT MAX(t.started_ns) FROM sessions"
            " t WHERE t.engine = p.engine AND t.session_id <> ?1))"
            " ORDER BY s.started_ns, s.session_id");
        !r) {
      prune_warn(r.error());
      return false;
    }
    sqlite3_bind_int64(st.get(), 1, static_cast<std::int64_t>(session_id_));
    sqlite3_bind_int64(st.get(), 2, prune_cutoff_ns_);
    int rc = 0;
    while ((rc = sqlite3_step(st.get())) == SQLITE_ROW) {
      const auto session = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 0));
      if (sqlite3_column_int(st.get(), 1) != 0) prune_.push_back(PruneItem{kOrders, session});
      prune_.push_back(PruneItem{kPositions, session});
      prune_.push_back(PruneItem{kMarkouts, session});
      prune_.push_back(PruneItem{kRejects, session});
    }
    if (rc != SQLITE_DONE) {
      prune_warn(error_of(db_, "retention: sessions"));
      prune_.clear();
    }
    return !prune_.empty();
  }

  // One chunk of `it`, in its own transaction. False on an error (rolled back).
  bool prune_chunk(PruneItem& it) {
    PruneTable& t = prune_tables_[it.kind];
    struct Row {
      std::int64_t rowid = 0;
      std::int64_t a = 0;
      std::int64_t b = 0;
      std::int64_t instrument = 0;
      bool newer = false;
      bool may_go = false;
    };
    std::vector<Row> seen;
    seen.reserve(static_cast<std::size_t>(kPruneRows));
    if (auto r = exec(db_, "BEGIN"); !r) {
      prune_warn(r.error());
      return false;
    }
    sqlite3_stmt* sel = t.select.get();
    sqlite3_reset(sel);
    const int params = sqlite3_bind_parameter_count(sel);
    const auto bind = [&](int k, std::int64_t v) {
      if (k <= params) sqlite3_bind_int64(sel, k, v);
    };
    bind(1, static_cast<std::int64_t>(it.session));
    bind(2, it.a);
    bind(3, it.b);
    bind(4, kPruneRows);
    bind(5, prune_cutoff_ns_);
    if (params >= 6)
      sqlite3_bind_text(sel,
                        6,
                        prune_cutoff_day_.data(),
                        static_cast<int>(prune_cutoff_day_.size()),
                        SQLITE_TRANSIENT);
    int rc = 0;
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
      seen.push_back(Row{sqlite3_column_int64(sel, 0),
                         sqlite3_column_int64(sel, 1),
                         sqlite3_column_int64(sel, 2),
                         sqlite3_column_int64(sel, 5),
                         sqlite3_column_int(sel, 3) != 0,
                         sqlite3_column_int(sel, 4) != 0});
    }
    sqlite3_reset(sel);
    bool ok = rc == SQLITE_DONE;
    if (!ok) prune_warn(error_of(db_, "retention: select"));
    it.done = static_cast<std::int64_t>(seen.size()) < kPruneRows;
    sqlite3_stmt* del = t.erase.get();
    const int del_params = sqlite3_bind_parameter_count(del);
    std::uint64_t removed = 0;
    for (const Row& row : seen) {
      if (!ok) break;
      if (row.newer) {
        it.done = true;
        break;
      }
      it.a = row.a;
      it.b = row.b;
      if (!row.may_go) continue;
      sqlite3_reset(del);
      sqlite3_bind_int64(del, 1, row.rowid);
      if (del_params >= 4) {
        sqlite3_bind_int64(del, 2, static_cast<std::int64_t>(it.session));
        sqlite3_bind_int64(del, 3, row.instrument);
        sqlite3_bind_int64(del, 4, row.a);
      }
      if (sqlite3_step(del) != SQLITE_DONE) {
        prune_warn(error_of(db_, "retention: delete"));
        ok = false;
        break;
      }
      removed += static_cast<std::uint64_t>(sqlite3_changes(db_));
    }
    if (del != nullptr) sqlite3_reset(del);
    if (!ok) {
      static_cast<void>(exec(db_, "ROLLBACK"));
      return false;
    }
    if (auto r = exec(db_, "COMMIT"); !r) {
      prune_warn(r.error());
      static_cast<void>(exec(db_, "ROLLBACK"));
      return false;
    }
    prune_removed_[it.kind] += removed;
    return true;
  }

  void prune_end(bool complete) {
    std::uint64_t total = 0;
    for (const std::uint64_t n : prune_removed_) total += n;
    if (total != 0) {
      FASTMM_LOG_INFO(
          "store: retention removed {} order(s), {} position(s), {} markout(s), {} reject(s) older "
          "than {} day(s){}",
          prune_removed_[kOrders],
          prune_removed_[kPositions],
          prune_removed_[kMarkouts],
          prune_removed_[kRejects],
          retention_days_,
          complete ? "" : " before an error stopped the pass");
    }
    prune_.clear();
    prune_at_ = 0;
  }

  // A failed prune is logged once and retried at the next pass; it is not a store error, since
  // no record was lost.
  void prune_warn(const std::string& e) {
    if (prune_warned_) return;
    prune_warned_ = true;
    FASTMM_LOG_WARN("store: retention: {}", std::string_view(e));
  }

  // The fill's decision record (schema 16): NULL order columns when it named no order the OMS
  // remembered; a NaN context value binds as NULL.
  static void bind_decision(Bind& b, const FillRecord& r) {
    const auto stamp = [&](Timestamp t) {
      if (r.trail != 0 && t.valid()) {
        b.i(t.ns);
      } else {
        b.null();
      }
    };
    if (r.trail != 0) {
      b.t(to_string(r.order_state));
    } else {
      b.null();
    }
    stamp(r.placed_ts);
    if (r.trail != 0) {
      b.i(r.placed_px.raw);
    } else {
      b.null();
    }
    stamp(r.sent_ts);
    stamp(r.venue_ack_ts);
    stamp(r.local_ack_ts);
    if (r.trail != 0) {
      b.i(r.amends);
    } else {
      b.null();
    }
    // A cancel or replace in flight when the fill arrived; on a late fill, the cancel that ended
    // the order before the fill reached the engine.
    std::string_view in_flight;
    if (r.trail != 0 && r.pending_ts.valid()) {
      in_flight = r.order_state == OrderState::PendingReplace ? "replace" : "cancel";
    }
    if (r.trail == 0) {
      b.null();
    } else {
      b.t(in_flight);
    }
    if (!in_flight.empty()) {
      b.i(r.pending_ts.ns);
    } else {
      b.null();
    }
    if (in_flight == "replace") {
      b.i(r.pending_px.raw);
    } else {
      b.null();
    }
    for (const double v : r.order_context.v) {
      if (r.trail != 0 && v == v) {  // NOLINT(misc-redundant-expression): false for NaN
        b.d(v);
      } else {
        b.null();
      }
    }
    for (const double v : r.fill_context.v) {
      if (v == v) {  // NOLINT(misc-redundant-expression): false for NaN
        b.d(v);
      } else {
        b.null();
      }
    }
  }

  // A record's [ab] arm (Order::arm, ParamUpdateMsg::arm): its name, NULL for none.
  void bind_arm(Bind& b, std::uint8_t arm) const {
    if (arm == 0 || arm == ParamUpdateMsg::kArmNone) {
      b.null();
      return;
    }
    const std::size_t k = arm - 1U;
    b.t(k < arm_names_.size() ? arm_names_[k] : "#" + std::to_string(k));
  }
  static std::string_view origin_name(ParamUpdateMsg::Origin o) noexcept { return to_string(o); }

  // The parameter table and the starting values (seq 0, origin 'initial').
  [[nodiscard]] Result<void, std::string> session_params(const SessionOpen& s) {
    param_names_.clear();
    param_types_.clear();
    param_last_.clear();
    param_refreshes_ = 0;
    if (s.param_table.empty() && s.params.empty()) return {};
    if (auto r = exec(db_, "BEGIN"); !r) return fail(r.error());
    for (std::size_t k = 0; k < s.param_table.size(); ++k) {
      param_names_.push_back(s.param_table[k].name);
      param_types_.push_back(s.param_table[k].type);
      Bind b(ins_param_field_.get());
      b.u(s.session_id);
      b.i(static_cast<std::int64_t>(k));
      b.t(s.param_table[k].name);
      b.t(param_type_name(s.param_table[k].type));
      step(ins_param_field_.get(), "insert parameter table");
    }
    Bind u(ins_param_update_.get());
    u.u(s.session_id);
    u.i(0);
    u.i(s.started_ns);
    u.t(utc_day(s.started_ns));
    u.null();
    u.null();
    u.t("initial");
    u.t("");
    u.i(0);
    u.i(static_cast<std::int64_t>(s.params.size()));
    u.i(static_cast<std::int64_t>(s.params.size()));
    u.b(s.params_complete);
    u.null();
    step(ins_param_update_.get(), "insert starting parameters");
    for (const SessionOpen::ParamValue& v : s.params) {
      std::uint16_t field = 0;
      const bool known = field_of(v.name, field);
      insert_param_value(s.session_id,
                         0,
                         known ? field : std::uint16_t{0xFFFF},
                         v.text,
                         v.raw,
                         v.has_raw,
                         true,
                         v.name);
      if (known && v.has_raw) remember(kAllInstruments, field, v.raw, true);
    }
    if (auto r = exec(db_, "COMMIT"); !r) return fail(r.error());
    return {};
  }

  void insert_param_value(std::uint64_t session,
                          std::uint64_t seq,
                          std::uint16_t field,
                          const std::string& text,
                          std::int64_t raw,
                          bool has_raw,
                          bool changed,
                          std::string_view name = {}) {
    Bind b(ins_param_value_.get());
    b.u(session);
    b.u(seq);
    b.t(!name.empty() ? std::string(name) : name_of(field));
    b.t(text);
    if (has_raw) {
      b.i(raw);
    } else {
      b.null();
    }
    b.b(changed);
    step(ins_param_value_.get(), "insert parameter value");
  }

  [[nodiscard]] bool field_of(std::string_view name, std::uint16_t& out) const {
    for (std::size_t k = 0; k < param_names_.size(); ++k) {
      if (param_names_[k] == name) {
        out = static_cast<std::uint16_t>(k);
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] std::string name_of(std::uint16_t field) const {
    return field < param_names_.size() ? param_names_[field] : "#" + std::to_string(field);
  }
  [[nodiscard]] std::uint8_t type_of(std::uint16_t field) const {
    return field < param_types_.size() ? param_types_[field] : std::uint8_t{0};
  }
  // The value `field` had on `inst` before: its own, else the one every instrument had.
  [[nodiscard]] bool same_as_before(std::uint32_t inst,
                                    std::uint16_t field,
                                    std::int64_t raw) const {
    auto it = param_last_.find(key(inst, field));
    if (it == param_last_.end() && inst != kAllInstruments)
      it = param_last_.find(key(kAllInstruments, field));
    return it != param_last_.end() && it->second == raw;
  }
  // The engine's rule (strategies/param_overrides.hpp): an update for every instrument leaves
  // the instruments' own values unless it is a reset; a reset of one instrument drops its own.
  void remember(std::uint32_t inst, std::uint16_t field, std::int64_t raw, bool reset) {
    if (inst == kAllInstruments && reset) {
      std::erase_if(param_last_, [&](const auto& e) {
        return static_cast<std::uint16_t>(e.first & 0xFFFFU) == field;
      });
    }
    if (inst != kAllInstruments && reset) {
      param_last_.erase(key(inst, field));
      return;
    }
    param_last_[key(inst, field)] = raw;
  }
  [[nodiscard]] static std::uint64_t key(std::uint32_t inst, std::uint16_t field) {
    return (static_cast<std::uint64_t>(inst) << 16) | field;
  }

  [[nodiscard]] std::string venue_name(std::uint32_t id) const {
    return id < venue_names_.size() ? venue_names_[id] : "#" + std::to_string(id);
  }

  // An execution this session had stored already, booked again by the engine: the position and
  // the PnL recorded from here on count it twice, and fill_repeats says where.
  void repeat(const FillRecord& r, const std::string& account) {
    const std::uint32_t id = r.hdr.instrument.value;
    Bind b(ins_repeat_.get());
    b.u(r.hdr.session_id);
    b.u(r.hdr.seq);
    b.i(r.hdr.engine_ts.ns);
    b.t(utc_day(r.hdr.engine_ts.ns));
    b.t(account);
    b.i(id);
    b.t(symbol(id));
    b.t(to_string(r.side));
    b.t(to_str(r.exec_id));
    b.i(r.price.raw);
    b.i(r.qty.raw);
    b.i(r.booked_qty.raw);
    b.u(r.hdr.session_id);
    b.i(id);
    b.t(to_string(r.side));
    b.t(to_str(r.exec_id));
    step(ins_repeat_.get(), "insert fill repeat");
    if (!warned_repeat_) {
      warned_repeat_ = true;
      FASTMM_LOG_ERROR(
          "store: execution {} of {} booked a second time; the position and the PnL count it twice "
          "from here on (fill_repeats)",
          r.exec_id.view(),
          symbol(id));
    }
  }

  // An execution that named `r.named_qty` of its order's estimates: the synthetic rows of that
  // order take it, oldest first.
  void name_estimates(const FillRecord& r) {
    std::int64_t left = r.named_qty.raw;
    std::vector<std::pair<std::int64_t, std::int64_t>> open;  // seq, quantity still unnamed
    {
      Bind b(sel_estimates_.get());
      b.u(r.hdr.session_id);
      b.t(encode_cl_ord_id(r.cl_ord_id).view());
      while (sqlite3_step(sel_estimates_.get()) == SQLITE_ROW)
        open.emplace_back(sqlite3_column_int64(sel_estimates_.get(), 0),
                          sqlite3_column_int64(sel_estimates_.get(), 1));
    }
    for (const auto& [seq, unnamed] : open) {
      if (left <= 0) break;
      const std::int64_t take = std::min(left, unnamed);
      left -= take;
      Bind b(upd_named_.get());
      b.i(take);
      b.u(r.hdr.session_id);
      b.i(seq);
      step(upd_named_.get(), "name an estimate");
    }
  }

  [[nodiscard]] std::string_view account(std::uint32_t id) const noexcept {
    return id < accounts_.size() ? std::string_view(accounts_[id]) : std::string_view();
  }

  [[nodiscard]] std::string_view symbol(std::uint32_t id) const noexcept {
    return id < symbols_.size() ? std::string_view(symbols_[id]) : std::string_view();
  }
  [[nodiscard]] std::string_view ccy(std::uint32_t id) const noexcept {
    return id < ccy_.size() ? std::string_view(ccy_[id]) : std::string_view();
  }

  void note(std::string e) {
    if (errors_.fetch_add(1, std::memory_order_relaxed) == 0)
      FASTMM_LOG_ERROR("store: {}", std::string_view(e));
    last_error_ = std::move(e);
  }

  void step(sqlite3_stmt* st, const char* what) {
    const int rc = sqlite3_step(st);
    if (rc == SQLITE_DONE) {
      ++rows_;
      return;
    }
    if (rc == SQLITE_CONSTRAINT) return;  // the same record again: nothing to do
    note(error_of(db_, what));
  }

  // Adds this snapshot's change to the day's roll-up. A change that straddles midnight lands on
  // the day of the snapshot that reports it.
  void roll_up(const PositionRecord& r) {
    const std::uint32_t id = r.hdr.instrument.value;
    if (id >= prev_.size()) return;
    Prev& prev = prev_[id];
    const Position& p = r.pos;
    const std::int64_t d_realized = p.realized.raw - prev.realized;
    const std::int64_t d_fees = p.fees.raw - prev.fees;
    const std::int64_t d_gross = p.gross_traded.raw - prev.gross;
    const std::int64_t d_fills = static_cast<std::int64_t>(p.fills) - prev.fills;
    const std::int64_t d_funding = r.funding.raw - prev.funding;
    prev = Prev{p.realized.raw,
                p.fees.raw,
                p.gross_traded.raw,
                static_cast<std::int64_t>(p.fills),
                r.funding.raw};
    Bind b(ins_pnl_.get());
    b.u(r.hdr.session_id);
    b.t(utc_day(r.hdr.engine_ts.ns));
    b.i(id);
    b.t(symbol(id));
    b.t(ccy(id));
    b.i(d_realized);
    b.i(d_fees);
    b.i(p.unrealized.raw);
    b.i(p.qty.raw);
    b.i(d_gross);
    b.i(d_fills);
    b.i(r.hdr.engine_ts.ns);
    b.i(d_funding);
    b.t(account(id));
    step(ins_pnl_.get(), "upsert pnl_daily");
  }

  [[nodiscard]] Result<void, std::string> prepare_all() {
    struct Prep {
      Stmt* stmt;
      const char* sql;
    };
    const Prep preps[] = {
        {&ins_session_,
         "INSERT OR REPLACE INTO sessions (session_id, engine, strategy, session_epoch, started_ns,"
         " started_day, version, build, config_hash, config_toml, host, pid, dry_run,"
         " pnl_carry_raw) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)"},
        {&upd_session_,
         "UPDATE sessions SET stopped_ns=?, clean_shutdown=?, exit_code=?, kill_reason=?,"
         " kill_latched=?, journal_complete=?, journal_bytes=?, events=?, orders_sent=?,"
         " cancels_sent=?, replaces_sent=?, fills=?, risk_rejects=?, venue_rejects=?,"
         " records_dropped=?, realized_raw=?, unrealized_raw=?, fees_raw=?, funding_raw=?,"
         " param_refreshes=? WHERE session_id=?"},
        {&ins_journal_, "INSERT OR REPLACE INTO session_journals VALUES (?,?,?)"},
        {&ins_instrument_,
         "INSERT OR REPLACE INTO instruments (session_id, instrument_id, venue_id, symbol, base,"
         " quote, settlement_ccy, asset_class, inverse, tick_raw, lot_raw, multiplier_raw,"
         " account) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)"},
        // The same record again (its session and seq) is a no-op; the same execution in another
        // record of the session fails fills_exec, which fill() records as a repeat.
        {&ins_fill_,
         "INSERT INTO fills (session_id, seq, ts_ns, day, instrument_id, venue_id, symbol,"
         " cl_ord_id, venue_order_id, exec_id, side, liquidity, price_raw, qty_raw,"
         " booked_qty_raw, cum_qty_raw, leaves_qty_raw, fee_raw, fee_amount_raw, fee_asset,"
         " position_qty_raw, position_avg_px_raw, position_realized_raw, position_fees_raw,"
         " synthetic, late, exch_ns, account, named_qty_raw, arm, order_state, placed_ns,"
         " placed_px_raw, sent_ns, venue_ack_ns, local_ack_ns, amends, in_flight, in_flight_ns,"
         " in_flight_px_raw, order_ctx0, order_ctx1, order_ctx2, order_ctx3, fill_ctx0,"
         " fill_ctx1, fill_ctx2, fill_ctx3)"
         " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,"
         "?,?,?,?,?,?,?,?,?)"
         " ON CONFLICT(session_id, seq) DO NOTHING"},
        {&ins_repeat_,
         "INSERT OR IGNORE INTO fill_repeats (session_id, seq, ts_ns, day, account,"
         " instrument_id, symbol, side, exec_id, price_raw, qty_raw, booked_qty_raw, first_seq)"
         " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,(SELECT seq FROM fills WHERE session_id = ? AND"
         " instrument_id = ? AND side = ? AND exec_id = ?))"},
        {&sel_estimates_,
         "SELECT seq, qty_raw - named_qty_raw FROM fills WHERE session_id = ? AND cl_ord_id = ?"
         " AND synthetic <> 0 AND named_qty_raw < qty_raw ORDER BY seq"},
        {&upd_named_,
         "UPDATE fills SET named_qty_raw = named_qty_raw + ? WHERE session_id = ? AND seq = ?"},
        {&ins_venue_,
         "INSERT OR REPLACE INTO session_venues (session_id, venue_id, name, replayed_seq)"
         " VALUES (?,?,?,0)"},
        {&upd_replayed_,
         "UPDATE session_venues SET replayed_seq=? WHERE session_id=? AND venue_id=?"},
        {&ins_order_,
         "INSERT INTO orders (session_id, cl_ord_id, instrument_id, venue_id, symbol,"
         " venue_order_id, side, type, tif, price_raw, qty_raw, cum_qty_raw, state, reject_reason,"
         " terminal, user_tag, flags, created_ns, updated_ns, day, arm, updates)"
         " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,1)"
         " ON CONFLICT(session_id, cl_ord_id) DO UPDATE SET"
         " venue_order_id=excluded.venue_order_id, price_raw=excluded.price_raw, arm=excluded.arm,"
         " qty_raw=excluded.qty_raw, cum_qty_raw=excluded.cum_qty_raw, state=excluded.state,"
         " reject_reason=excluded.reject_reason, terminal=excluded.terminal,"
         " updated_ns=excluded.updated_ns, updates=orders.updates+1"},
        {&upd_replaced_,
         "UPDATE orders SET state='Replaced', terminal=1, updated_ns=?,"
         " updates=orders.updates+1 WHERE session_id=? AND cl_ord_id=?"},
        {&upd_late_,
         "UPDATE orders SET cum_qty_raw=?, state=?, terminal=1, updated_ns=?,"
         " updates=orders.updates+1 WHERE session_id=? AND cl_ord_id=?"},
        {&ins_position_,
         "INSERT OR IGNORE INTO positions (session_id, seq, ts_ns, day, instrument_id, symbol,"
         " qty_raw, avg_px_raw, realized_raw, unrealized_raw, fees_raw, gross_traded_raw, fills,"
         " total_realized_raw, total_unrealized_raw, total_fees_raw, pnl_carry_raw, funding_raw,"
         " total_funding_raw, account) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"},
        {&ins_kill_, "INSERT OR IGNORE INTO kill_events VALUES (?,?,?,?,?,?,?,?,?,?,?,?)"},
        {&ins_param_field_, "INSERT OR REPLACE INTO param_schema VALUES (?,?,?,?)"},
        {&ins_param_update_,
         "INSERT OR IGNORE INTO param_updates VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)"},
        {&ins_ab_arm_, "INSERT OR REPLACE INTO ab_arms VALUES (?,?,?,?,?)"},
        {&ins_param_value_, "INSERT OR IGNORE INTO param_values VALUES (?,?,?,?,?,?)"},
        {&ins_reject_,
         "INSERT OR IGNORE INTO rejects VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,"
         "?,?,?,?,?,?,?,?)"},
        {&ins_limit_, "INSERT OR IGNORE INTO limit_changes VALUES (?,?,?,?,?,?,?,?)"},
        {&ins_markout_, "INSERT OR IGNORE INTO markouts VALUES (?,?,?,?,?,?,?)"},
        {&ins_capacity_,
         "INSERT OR IGNORE INTO capacity VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"},
        {&ins_context_name_, "INSERT OR REPLACE INTO quote_context_names VALUES (?,?,?)"},
        {&ins_funding_,
         "INSERT OR IGNORE INTO funding (session_id, seq, ts_ns, day, exch_ns, instrument_id,"
         " venue_id, symbol, funding_id, asset, amount_raw, position_qty_raw,"
         " position_realized_raw, position_funding_raw, replayed, account)"
         " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"},
        {&ins_pnl_,
         "INSERT INTO pnl_daily (session_id, day, instrument_id, symbol, settlement_ccy,"
         " realized_raw, fees_raw, unrealized_raw, qty_raw, gross_traded_raw, fills, last_ns,"
         " funding_raw, account) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)"
         " ON CONFLICT(session_id, day, instrument_id) DO UPDATE SET"
         " realized_raw=pnl_daily.realized_raw+excluded.realized_raw,"
         " fees_raw=pnl_daily.fees_raw+excluded.fees_raw,"
         " gross_traded_raw=pnl_daily.gross_traded_raw+excluded.gross_traded_raw,"
         " fills=pnl_daily.fills+excluded.fills,"
         " funding_raw=pnl_daily.funding_raw+excluded.funding_raw,"
         " unrealized_raw=excluded.unrealized_raw, qty_raw=excluded.qty_raw,"
         " last_ns=excluded.last_ns"},
        // Retention (prune_chunk). An order goes once it ended before the cutoff; its row's `day`
        // is the day it was inserted, so it follows rowid. Through orders_open.
        {&prune_tables_[kOrders].select,
         "SELECT rowid, rowid, 0, day >= ?6, updated_ns < ?5, 0 FROM orders WHERE session_id = ?1"
         " AND terminal = 1 AND rowid > ?2 ORDER BY rowid LIMIT ?4"},
        {&prune_tables_[kOrders].erase, "DELETE FROM orders WHERE rowid = ?1"},
        // A position snapshot goes unless it is the session's last of its instrument.
        {&prune_tables_[kPositions].select,
         "SELECT rowid, seq, 0, ts_ns >= ?5, 1, instrument_id FROM positions WHERE session_id = ?1"
         " AND seq > ?2 ORDER BY seq LIMIT ?4"},
        {&prune_tables_[kPositions].erase,
         "DELETE FROM positions WHERE rowid = ?1 AND EXISTS (SELECT 1 FROM positions q WHERE"
         " q.session_id = ?2 AND q.instrument_id = ?3 AND q.seq > ?4)"},
        {&prune_tables_[kMarkouts].select,
         "SELECT rowid, fill_seq, horizon_ms, fill_ns >= ?5, 1, 0 FROM markouts WHERE"
         " session_id = ?1 AND (fill_seq, horizon_ms) > (?2, ?3) ORDER BY fill_seq, horizon_ms"
         " LIMIT ?4"},
        {&prune_tables_[kMarkouts].erase, "DELETE FROM markouts WHERE rowid = ?1"},
        {&prune_tables_[kRejects].select,
         "SELECT rowid, seq, 0, ts_ns >= ?5, 1, 0 FROM rejects WHERE session_id = ?1 AND seq > ?2"
         " ORDER BY seq LIMIT ?4"},
        {&prune_tables_[kRejects].erase, "DELETE FROM rejects WHERE rowid = ?1"},
    };
    for (const Prep& p : preps) {
      if (auto r = p.stmt->prepare(db_, p.sql); !r) return fail(r.error());
    }
    return {};
  }

  sqlite3* db_ = nullptr;
  std::string path_;
  bool in_batch_ = false;
  // Read by the control thread for the status file while the store thread writes them.
  std::atomic<std::uint64_t> rows_{0};
  std::atomic<std::uint64_t> errors_{0};
  std::string last_error_;
  std::vector<std::string> symbols_;
  std::vector<std::string> ccy_;
  std::vector<Prev> prev_;
  Stmt ins_session_;
  Stmt upd_session_;
  Stmt ins_journal_;
  Stmt ins_instrument_;
  Stmt ins_fill_;
  Stmt ins_venue_;
  Stmt upd_replayed_;
  Stmt ins_order_;
  Stmt upd_replaced_;
  Stmt upd_late_;
  Stmt ins_position_;
  Stmt ins_kill_;
  Stmt ins_param_field_;
  Stmt ins_param_update_;
  Stmt ins_param_value_;
  Stmt ins_reject_;
  Stmt ins_limit_;
  Stmt ins_markout_;
  Stmt ins_capacity_;
  Stmt ins_context_name_;
  Stmt ins_ab_arm_;
  std::vector<std::string> venue_names_;  // the session's [venues.<name>] by VenueId
  std::vector<std::string> arm_names_;    // the session's [ab] arms, in order
  // The session's parameter table, the last raw value of each (instrument, field) (the instrument
  // kAllInstruments for an update to every one), and the strategy's refreshes that changed nothing.
  std::vector<std::string> param_names_;
  std::vector<std::uint8_t> param_types_;
  std::unordered_map<std::uint64_t, std::int64_t> param_last_;
  std::uint64_t param_refreshes_ = 0;
  Stmt ins_funding_;
  Stmt ins_pnl_;
  Stmt ins_repeat_;
  Stmt sel_estimates_;
  Stmt upd_named_;
  std::vector<std::string> accounts_;  // each instrument's venue name, by dense id
  bool warned_repeat_ = false;
  // Retention: [storage] retention_days (0: off), this session, and the pass under way.
  std::int64_t retention_days_ = 0;
  std::uint64_t session_id_ = 0;
  std::array<PruneTable, kPruneKinds> prune_tables_;
  std::vector<PruneItem> prune_;
  std::size_t prune_at_ = 0;
  std::int64_t prune_next_ns_ = 0;
  std::int64_t prune_cutoff_ns_ = 0;
  std::string prune_cutoff_day_;
  std::array<std::uint64_t, kPruneKinds> prune_removed_{};
  bool prune_warned_ = false;
};

}  // namespace

std::string sqlite_path(const BackendOptions& opts) {
  if (opts.config != nullptr) {
    const std::string p = opts.config->get_string("path");
    if (!p.empty()) return p;
  }
  const std::string dir = opts.default_dir.empty() ? std::string(".") : opts.default_dir;
  const std::string name = opts.engine_name.empty() ? std::string("fastmm") : opts.engine_name;
  return dir + "/" + name + ".db";
}

std::unique_ptr<Backend> make_sqlite_backend() {
  return std::make_unique<SqliteBackend>();
}

}  // namespace fastmm::store
