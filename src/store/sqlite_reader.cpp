// Query side of the SQLite backend: the rows fastmm-pnl prints and the summary a restarting
// session shows. Read-only, off any hot path.
#include "sqlite_schema.hpp"

#include "fastmm/core/order.hpp"
#include "fastmm/store/sqlite_store.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace fastmm::store {

namespace {

using sqlite::decimal;
using sqlite::error_of;
using sqlite::utc_stamp;

// Raw fixed-point columns are rendered as exact decimals; a column whose name ends in _raw loses
// the suffix. Everything else is copied as text.
constexpr std::string_view kRawSuffix = "_raw";

constexpr std::int64_t kNsPerDayReader = 86'400'000'000'000LL;

std::string fmt_session(std::uint64_t id) {
  return "session " + std::to_string(id);
}

std::int64_t floor_div_ns(std::int64_t a, std::int64_t b) {
  const std::int64_t q = a / b;
  return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

// "YYYY-MM-DD" -> ns at 00:00 UTC (days_from_civil); 0 for anything else.
std::int64_t day_start_ns(const std::string& day) {
  int y = 0;
  unsigned m = 0;
  unsigned d = 0;
  if (std::sscanf(day.c_str(), "%d-%u-%u", &y, &m, &d) != 3 || m < 1 || m > 12 || d < 1 || d > 31)
    return 0;
  std::int64_t yy = y;
  yy -= m <= 2 ? 1 : 0;
  const std::int64_t era = (yy >= 0 ? yy : yy - 399) / 400;
  const std::int64_t yoe = yy - era * 400;
  const std::int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (era * 146097 + doe - 719468) * kNsPerDayReader;
}

bool is_raw(std::string_view name) {
  return name.size() > kRawSuffix.size() &&
         name.substr(name.size() - kRawSuffix.size()) == kRawSuffix;
}

// Columns holding a nanosecond wall clock, rendered as "YYYY-MM-DD HH:MM:SS".
bool is_ns(std::string_view name) {
  return name == "ts_ns" || name == "started_ns" || name == "stopped_ns" || name == "created_ns" ||
         name == "updated_ns" || name == "last_ns" || name == "first_ns" || name == "received_ns" ||
         name == "venue_time_ns";
}

std::string cell(sqlite3_stmt* st, int i, std::string_view name) {
  if (sqlite3_column_type(st, i) == SQLITE_NULL) return {};
  if (is_raw(name)) return decimal(sqlite3_column_int64(st, i));
  if (is_ns(name)) return utc_stamp(sqlite3_column_int64(st, i));
  const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
  return p == nullptr ? std::string() : std::string(p);
}

class SqliteReader final : public Reader {
 public:
  ~SqliteReader() override {
    if (db_ != nullptr) static_cast<void>(sqlite3_close_v2(db_));
  }

  [[nodiscard]] Result<void, std::string> open(const BackendOptions& opts) override {
    path_ = sqlite_path(opts);
    if (sqlite3_open_v2(path_.c_str(), &db_, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
      const std::string e =
          db_ == nullptr ? "cannot open " + path_ : error_of(db_, "open " + path_);
      if (db_ != nullptr) {
        static_cast<void>(sqlite3_close_v2(db_));
        db_ = nullptr;
      }
      return fail(e);
    }
    sqlite3_busy_timeout(db_, 5000);
    auto v = sqlite::schema_version(db_);
    if (!v) return fail(v.error());
    if (*v == 0) return fail(path_ + " is not a FastMM store (no schema_version table)");
    auto oldest = sqlite::min_reader_version(db_);
    if (!oldest) return fail(oldest.error());
    if (*oldest > kSqliteSchemaVersion) {
      return fail(path_ + " was written by a newer FastMM (schema version " + std::to_string(*v) +
                  "); this build reads up to version " + std::to_string(kSqliteSchemaVersion) +
                  ": use the fastmm-pnl of the build that writes the store");
    }
    // What a newer version added is not asked for here (Migration::min_reader).
    version_ = std::min(*v, kSqliteSchemaVersion);
    return {};
  }

  [[nodiscard]] Result<Rows, std::string> params(const ParamQuery& q) override {
    auto sid = pick_session(q);
    if (!sid) return fail(sid.error());
    auto state = param_state(*sid, q.at_ns, false);
    if (!state) return fail(state.error());
    Rows out;
    out.columns = {"name", "instrument", "value", "set", "origin", "source", "session_id"};
    for (const auto& [key, v] : *state) {
      if (!q.instrument.empty() && !v.instrument.empty() && v.instrument != q.instrument) continue;
      // With an instrument, its own value hides the shared one.
      if (!q.instrument.empty() && v.instrument.empty() &&
          state->count({key.first, q.instrument}) != 0)
        continue;
      out.rows.push_back({key.first,
                          v.instrument.empty() ? "*" : v.instrument,
                          v.value,
                          utc_stamp(v.ts_ns),
                          v.origin,
                          v.source,
                          std::to_string(*sid)});
    }
    return out;
  }

  [[nodiscard]] Result<AbData, std::string> ab_data(const QueryFilter& f,
                                                    const std::string& test) override {
    if (version_ < 12)
      return fail(path_ + " predates [ab] tests (schema 12): its sessions recorded no arms");
    AbData out;
    sqlite3_stmt* st = nullptr;
    const auto prepare = [&](const std::string& sql) -> Result<void, std::string> {
      if (st != nullptr) sqlite3_finalize(st);
      st = nullptr;
      if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
        return fail(error_of(db_, sql));
      return {};
    };
    const auto text = [&](int i) {
      const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
      return p == nullptr ? std::string() : std::string(p);
    };
    const auto bind_text = [&](int i, const std::string& s) {
      sqlite3_bind_text(st, i, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT);
    };
    struct Finalize {
      sqlite3_stmt** st;
      ~Finalize() {
        if (*st != nullptr) sqlite3_finalize(*st);
      }
    } const finalize{&st};

    // The test: the one named, else the newest session's.
    out.test = test;
    if (out.test.empty()) {
      std::string sql =
          "SELECT a.test FROM ab_arms a JOIN sessions s ON s.session_id = a.session_id WHERE 1 = 1";
      if (!f.engine.empty()) sql += " AND s.engine = ?1";
      if (f.session_id != 0)
        sql += f.engine.empty() ? " AND s.session_id = ?1" : " AND s.session_id = ?2";
      sql += " ORDER BY s.started_ns DESC LIMIT 1";
      if (auto r = prepare(sql); !r) return fail(r.error());
      int n = 0;
      if (!f.engine.empty()) bind_text(++n, f.engine);
      if (f.session_id != 0) sqlite3_bind_int64(st, ++n, static_cast<std::int64_t>(f.session_id));
      if (sqlite3_step(st) == SQLITE_ROW) out.test = text(0);
      if (out.test.empty()) return fail("no session in " + path_ + " ran an [ab] test");
    }
    // Its sessions, oldest first, and their arms.
    struct Session {
      std::uint64_t id = 0;
      std::int64_t start = 0;
      std::int64_t stop = 0;
      std::map<std::string, int> arm;  // name -> AbData::arms index
    };
    std::vector<Session> sessions;
    {
      std::string sql =
          "SELECT s.session_id, s.started_ns, COALESCE(s.stopped_ns, (SELECT MAX(ts_ns) FROM fills"
          " x WHERE x.session_id = s.session_id), s.started_ns), a.arm, a.name, a.params"
          " FROM sessions s JOIN ab_arms a ON a.session_id = s.session_id WHERE a.test = ?1";
      if (!f.engine.empty()) sql += " AND s.engine = ?2";
      if (f.session_id != 0)
        sql += f.engine.empty() ? " AND s.session_id = ?2" : " AND s.session_id = ?3";
      sql += " ORDER BY s.started_ns, a.arm";
      if (auto r = prepare(sql); !r) return fail(r.error());
      int n = 0;
      bind_text(++n, out.test);
      if (!f.engine.empty()) bind_text(++n, f.engine);
      if (f.session_id != 0) sqlite3_bind_int64(st, ++n, static_cast<std::int64_t>(f.session_id));
      int rc = 0;
      while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const auto id = static_cast<std::uint64_t>(sqlite3_column_int64(st, 0));
        if (sessions.empty() || sessions.back().id != id)
          sessions.push_back({id, sqlite3_column_int64(st, 1), sqlite3_column_int64(st, 2), {}});
        const std::string name = text(4);
        auto at = std::find(out.arms.begin(), out.arms.end(), name);
        if (at == out.arms.end()) {
          out.arms.push_back(name);
          out.params.push_back(text(5));
          at = out.arms.end() - 1;
        } else if (out.params[static_cast<std::size_t>(at - out.arms.begin())] != text(5)) {
          out.warnings.push_back(
              fmt_session(id) + " runs arm " + name + " with " +
              (text(5).empty() ? std::string("the configured parameters") : text(5)) +
              "; the readout pools it with the earlier sessions'");
        }
        if (sqlite3_column_int64(st, 3) != (at - out.arms.begin())) {
          out.warnings.push_back(fmt_session(id) + " numbers its arms in another order");
        }
        sessions.back().arm[name] = static_cast<int>(at - out.arms.begin());
      }
      if (rc != SQLITE_DONE) return fail(error_of(db_, "ab_arms"));
    }
    out.sessions = sessions.size();
    if (sessions.empty()) return fail("no session ran the [ab] test '" + out.test + "'");

    const std::int64_t from_ns =
        f.from.empty() ? std::numeric_limits<std::int64_t>::min() : day_start_ns(f.from);
    const std::int64_t to_ns = f.to.empty() ? std::numeric_limits<std::int64_t>::max()
                                            : day_start_ns(f.to) + kNsPerDayReader;
    std::set<std::int32_t> horizons;
    for (const Session& s : sessions) {
      // Instruments: symbol and contract.
      std::map<std::int64_t, std::pair<std::string, std::pair<double, bool>>> inst;
      if (auto r = prepare("SELECT instrument_id, symbol, multiplier_raw, inverse FROM instruments"
                           " WHERE session_id = ?1");
          !r)
        return fail(r.error());
      sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(s.id));
      while (sqlite3_step(st) == SQLITE_ROW) {
        const std::int64_t m = sqlite3_column_int64(st, 2);
        inst[sqlite3_column_int64(st, 0)] = {
            text(1), {m > 0 ? static_cast<double>(m) * 1e-8 : 1.0, sqlite3_column_int(st, 3) != 0}};
      }
      // Each instrument's arm over time, from the arm assignments.
      std::map<std::int64_t, std::pair<int, std::int64_t>> current;  // instrument -> arm, since
      const auto close = [&](std::int64_t id, std::int64_t until) {
        const auto it = current.find(id);
        if (it == current.end() || it->second.first < 0) return;
        if (!f.instrument.empty() && inst[id].first != f.instrument) return;
        std::int64_t a = std::max(it->second.second, from_ns);
        const std::int64_t b = std::min(until, to_ns);
        while (a < b) {
          const std::int64_t day = floor_div_ns(a, kNsPerDayReader);
          const std::int64_t end = std::min(b, (day + 1) * kNsPerDayReader);
          out.exposure.push_back(
              {day, it->second.first, inst[id].first, static_cast<double>(end - a) / 3.6e12});
          a = end;
        }
      };
      if (auto r =
              prepare("SELECT ts_ns, instrument_id, arm FROM param_updates WHERE session_id = ?1"
                      " AND origin = 'ab' AND arm IS NOT NULL ORDER BY seq");
          !r)
        return fail(r.error());
      sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(s.id));
      while (sqlite3_step(st) == SQLITE_ROW) {
        const std::int64_t ts = sqlite3_column_int64(st, 0);
        const std::string name = text(2);
        const auto a = s.arm.find(name);
        const int arm = a == s.arm.end() ? -1 : a->second;
        std::vector<std::int64_t> ids;
        if (sqlite3_column_type(st, 1) == SQLITE_NULL) {
          for (const auto& [id, info] : inst) ids.push_back(id);
        } else {
          ids.push_back(sqlite3_column_int64(st, 1));
        }
        for (const std::int64_t id : ids) {
          close(id, ts);
          current[id] = {arm, ts};
        }
      }
      for (const auto& [id, state] : current) close(id, s.stop);

      // The fills, and their markouts.
      std::map<std::uint64_t, std::vector<std::pair<std::int32_t, double>>> mids;
      if (version_ >= 14) {
        if (auto r =
                prepare("SELECT fill_seq, horizon_ms, mid_raw FROM markouts WHERE session_id = ?1"
                        " AND horizon_ms > 0");
            !r)
          return fail(r.error());
        sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(s.id));
        while (sqlite3_step(st) == SQLITE_ROW) {
          const auto h = static_cast<std::int32_t>(sqlite3_column_int64(st, 1));
          horizons.insert(h);
          mids[static_cast<std::uint64_t>(sqlite3_column_int64(st, 0))].emplace_back(
              h, static_cast<double>(sqlite3_column_int64(st, 2)) * 1e-8);
        }
      }
      std::string sql =
          "SELECT seq, ts_ns, arm, instrument_id, side, liquidity, price_raw,"
          " CASE WHEN synthetic = 0 THEN qty_raw ELSE qty_raw - COALESCE(named_qty_raw, 0) END,"
          " fee_raw FROM fills WHERE session_id = ?1 AND arm IS NOT NULL AND arm != ''"
          " AND ts_ns >= ?2 AND ts_ns < ?3";
      if (!f.instrument.empty()) sql += " AND symbol = ?4";
      sql += " ORDER BY seq";
      if (auto r = prepare(sql); !r) return fail(r.error());
      sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(s.id));
      sqlite3_bind_int64(st, 2, from_ns);
      sqlite3_bind_int64(st, 3, to_ns);
      if (!f.instrument.empty()) bind_text(4, f.instrument);
      int rc = 0;
      while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        AbFill x;
        x.session_id = s.id;
        x.seq = static_cast<std::uint64_t>(sqlite3_column_int64(st, 0));
        x.ts_ns = sqlite3_column_int64(st, 1);
        const auto a = s.arm.find(text(2));
        x.arm = a == s.arm.end() ? -1 : a->second;
        const auto& info = inst[sqlite3_column_int64(st, 3)];
        x.symbol = info.first;
        x.multiplier = info.second.first;
        x.inverse = info.second.second;
        x.side = text(4) == "Buy" ? 1 : -1;
        x.maker = text(5) == "Maker";
        x.price = static_cast<double>(sqlite3_column_int64(st, 6)) * 1e-8;
        x.qty = static_cast<double>(sqlite3_column_int64(st, 7)) * 1e-8;
        x.fee = static_cast<double>(sqlite3_column_int64(st, 8)) * 1e-8;
        if (x.qty <= 0.0) continue;
        if (x.inverse) ++out.inverse_fills;
        out.fills.push_back(std::move(x));
      }
      if (rc != SQLITE_DONE) return fail(error_of(db_, "fills"));
      // The markouts by recorded horizon, in AbData::horizons_ms order once all are known.
      for (AbFill& x : out.fills) {
        if (x.session_id != s.id) continue;
        const auto m = mids.find(x.seq);
        if (m == mids.end()) continue;
        x.mid.reserve(m->second.size() * 2);
        for (const auto& hm : m->second) {
          x.mid.push_back(static_cast<double>(hm.first));
          x.mid.push_back(hm.second);
        }
      }
    }
    // (horizon, mid) pairs -> one mid per AbData::horizons_ms entry.
    out.horizons_ms.assign(horizons.begin(), horizons.end());
    for (AbFill& x : out.fills) {
      std::vector<double> by(out.horizons_ms.size(), 0.0);
      for (std::size_t k = 0; k + 1 < x.mid.size(); k += 2) {
        const auto h = static_cast<std::int32_t>(x.mid[k]);
        const auto it = std::find(out.horizons_ms.begin(), out.horizons_ms.end(), h);
        if (it != out.horizons_ms.end())
          by[static_cast<std::size_t>(it - out.horizons_ms.begin())] = x.mid[k + 1];
      }
      x.mid = std::move(by);
    }
    return out;
  }

  [[nodiscard]] Result<Rows, std::string> param_changes(const QueryFilter& f) override {
    if (auto r = need_params(); !r) return fail(r.error());
    std::string sql =
        "SELECT ts_ns, session_id, seq, origin, source, COALESCE(symbol, '*') AS instrument, name,"
        " value, changed FROM param_history";
    Where w;
    w.session(f);
    w.engine_join(f, "param_history");
    w.day_range(f);
    w.symbol_or_all(f);
    return query(sql + w.text() + " ORDER BY session_id, seq, name" + limit(f), w);
  }

  [[nodiscard]] Result<Rows, std::string> limit_changes(const QueryFilter& f) override {
    if (version_ < 11)
      return fail(path_ + " predates the limit history (schema 11): its sessions recorded none");
    std::string sql =
        "SELECT ts_ns, session_id, seq, key, before, after, forced FROM limit_changes";
    Where w;
    w.session(f);
    w.engine_join(f, "limit_changes");
    w.day_range(f);
    return query(sql + w.text() + " ORDER BY session_id, seq, key" + limit(f), w);
  }

  [[nodiscard]] Result<Rows, std::string> param_diff(std::uint64_t a, std::uint64_t b) override {
    if (a == 0) {
      sqlite3_stmt* st = nullptr;
      const char* sql =
          "SELECT p.session_id FROM sessions p JOIN sessions s ON s.session_id = ?"
          " WHERE p.engine = s.engine AND p.started_ns < s.started_ns"
          " ORDER BY p.started_ns DESC LIMIT 1";
      if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK)
        return fail(error_of(db_, sql));
      sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(b));
      if (sqlite3_step(st) == SQLITE_ROW)
        a = static_cast<std::uint64_t>(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
      if (a == 0)
        return fail("session " + std::to_string(b) + " has no earlier session to compare");
    }
    auto before = param_state(a, 0, false);
    if (!before) return fail(before.error());
    auto after = param_state(b, 0, true);
    if (!after) return fail(after.error());
    Rows out;
    out.columns = {
        "name", "instrument", "ended_" + std::to_string(a), "started_" + std::to_string(b)};
    std::set<std::pair<std::string, std::string>> keys;
    for (const auto& [k, v] : *before) keys.insert(k);
    for (const auto& [k, v] : *after) keys.insert(k);
    for (const auto& k : keys) {
      const auto x = before->find(k);
      const auto y = after->find(k);
      const std::string va = x == before->end() ? "-" : x->second.value;
      const std::string vb = y == after->end() ? "-" : y->second.value;
      if (va == vb) continue;
      out.rows.push_back({k.first, k.second.empty() ? "*" : k.second, va, vb});
    }
    return out;
  }

  [[nodiscard]] Result<Rows, std::string> rejects(const QueryFilter& f) override {
    if (version_ < 9)
      return fail(path_ + " predates the reject records (schema 9): its sessions recorded none");
    std::string sql =
        "SELECT ts_ns, account, symbol, side, kind, reduces, reason, source, count, price_raw,"
        " qty_raw, tokens, token_wait_us, paused,"
        " orders_10s_used || '/' || orders_10s_admits AS orders_10s,"
        " orders_1m_used || '/' || orders_1m_admits AS orders_1m,"
        " orders_1d_used || '/' || orders_1d_admits AS orders_1d,"
        " venue_code, text, session_id FROM rejects";
    Where w;
    w.session(f);
    w.symbol(f);
    w.day_range(f);
    w.engine_join(f, "rejects");
    return query(sql + w.text() + " ORDER BY ts_ns, seq" + limit(f), w);
  }

  [[nodiscard]] Result<Rows, std::string> reject_summary(const QueryFilter& f) override {
    if (version_ < 9)
      return fail(path_ + " predates the reject records (schema 9): its sessions recorded none");
    std::string sql =
        "SELECT account, symbol, side, reduces, reason, source, SUM(count) AS rejects,"
        " MIN(ts_ns) AS first_ns, MAX(ts_ns) AS last_ns FROM rejects";
    Where w;
    w.session(f);
    w.symbol(f);
    w.day_range(f);
    w.engine_join(f, "rejects");
    return query(sql + w.text() +
                     " GROUP BY account, symbol, side, reduces, reason, source"
                     " ORDER BY rejects DESC" +
                     limit(f),
                 w);
  }

  [[nodiscard]] Result<std::string, std::string> session_config(const ParamQuery& q) override {
    auto sid = pick_session(q);
    if (!sid) return fail(sid.error());
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(
            db_, "SELECT config_toml FROM sessions WHERE session_id = ?", -1, &st, nullptr) !=
        SQLITE_OK)
      return fail(error_of(db_, "session config"));
    sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(*sid));
    std::string out;
    if (sqlite3_step(st) == SQLITE_ROW) {
      const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
      if (p != nullptr) out = p;
    }
    sqlite3_finalize(st);
    return out;
  }

  // A column schema 4 added, or zero in an older store.
  [[nodiscard]] std::string v4(std::string_view column, std::string_view as = {}) const {
    const std::string name(as.empty() ? column : as);
    return version_ >= 4 ? std::string(column) + " AS " + name : "0 AS " + name;
  }

  [[nodiscard]] Result<Rows, std::string> sessions(const QueryFilter& f) override {
    std::string sql =
        "SELECT session_id, engine, strategy, started_ns, stopped_ns, dry_run, fills,"
        " realized_raw, " +
        v4("funding_raw") +
        ", unrealized_raw, fees_raw, clean_shutdown, exit_code, kill_reason,"
        " records_dropped FROM sessions";
    Where w;
    w.engine(f);
    w.session(f);
    w.days(f, "started_ns");
    return query(sql + w.text() + " ORDER BY started_ns DESC" + limit(f), w);
  }

  [[nodiscard]] Result<Rows, std::string> fills(const QueryFilter& f) override {
    // Schema 10: the account it executed on, and how much of it is not an execution of its own
    // (an estimate executions named since, or the part of an execution that named one).
    std::string sql = std::string("SELECT ts_ns, ") + (version_ >= 10 ? "account, " : "") +
                      "symbol, side, liquidity, price_raw, qty_raw, " +
                      (version_ >= 10 ? "named_qty_raw, " : "") +
                      "fee_raw, fee_asset, cl_ord_id, exec_id, synthetic, position_qty_raw, " +
                      (version_ >= 12 ? "COALESCE(arm, '') AS arm, " : "") +
                      "session_id FROM fills";
    Where w;
    w.session(f);
    w.symbol(f);
    w.day_range(f);
    w.engine_join(f, "fills");
    return query(sql + w.text() + " ORDER BY ts_ns" + limit(f), w);
  }

  [[nodiscard]] Result<Rows, std::string> fill_context(const QueryFilter& f) override {
    if (version_ < 16)
      return fail(path_ + " predates the fill decision records (schema 16): its fills have none");
    std::string sql =
        "SELECT ts_ns, account, symbol, side, liquidity, price_raw, qty_raw, cl_ord_id,"
        " order_state AS state, placed_ns, placed_px_raw, amends, sent_ns, venue_ack_ns,"
        " ROUND((ts_ns - sent_ns) / 1e6, 3) AS rested_ms, in_flight,"
        " ROUND((ts_ns - in_flight_ns) / 1e6, 3) AS in_flight_ms, in_flight_px_raw,"
        " order_ctx0, order_ctx1, order_ctx2, order_ctx3,"
        " fill_ctx0, fill_ctx1, fill_ctx2, fill_ctx3, session_id FROM fills";
    Where w;
    w.session(f);
    w.symbol(f);
    w.day_range(f);
    w.engine_join(f, "fills");
    if (!f.order.empty()) {
      w.raw("cl_ord_id = ?");
      w.value(f.order);
    }
    auto rows = query(sql + w.text() + " ORDER BY ts_ns, session_id, seq" + limit(f), w);
    if (!rows) return rows;
    name_context(*rows);
    return rows;
  }

  // fill_context(): names the context columns after the sessions' quote_context_names where every
  // session shown gives a slot the same name, and leaves out the slots no row has a value for.
  void name_context(Rows& r) {
    const std::size_t n = r.columns.size();
    const std::size_t sid_col = n - 1;
    std::set<std::string> sessions;
    for (const auto& row : r.rows) sessions.insert(row[sid_col]);
    std::array<std::string, kQuoteContextSize> names;
    std::array<bool, kQuoteContextSize> agreed{};
    agreed.fill(!sessions.empty());
    for (std::size_t k = 0; k < kQuoteContextSize; ++k) {
      std::set<std::string> seen;
      for (const std::string& s : sessions) {
        std::string name;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_,
                               "SELECT name FROM quote_context_names WHERE session_id = ? AND"
                               " slot = ?",
                               -1,
                               &st,
                               nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(st, 1, std::strtoll(s.c_str(), nullptr, 10));
          sqlite3_bind_int64(st, 2, static_cast<std::int64_t>(k));
          if (sqlite3_step(st) == SQLITE_ROW) {
            const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            if (p != nullptr) name = p;
          }
        }
        sqlite3_finalize(st);
        seen.insert(name);
      }
      if (seen.size() == 1 && !seen.begin()->empty()) {
        names[k] = *seen.begin();
      } else {
        agreed[k] = false;
      }
    }
    std::vector<bool> keep(n, true);
    for (std::size_t i = 0; i < n; ++i) {
      std::string& c = r.columns[i];
      for (const std::string_view prefix :
           {std::string_view("order_ctx"), std::string_view("fill_ctx")}) {
        if (c.size() != prefix.size() + 1 || c.compare(0, prefix.size(), prefix) != 0) continue;
        const std::size_t k = static_cast<std::size_t>(c.back() - '0');
        if (k >= kQuoteContextSize) continue;
        bool any = false;
        for (const auto& row : r.rows) any = any || !row[i].empty();
        keep[i] = any;
        const std::string_view side = prefix == "fill_ctx" ? "fill_" : "sent_";
        c = std::string(side) + (agreed[k] ? names[k] : "ctx" + std::to_string(k));
      }
    }
    Rows out;
    for (std::size_t i = 0; i < n; ++i) {
      if (keep[i]) out.columns.push_back(std::move(r.columns[i]));
    }
    for (auto& row : r.rows) {
      std::vector<std::string> kept;
      kept.reserve(out.columns.size());
      for (std::size_t i = 0; i < n && i < row.size(); ++i) {
        if (keep[i]) kept.push_back(std::move(row[i]));
      }
      out.rows.push_back(std::move(kept));
    }
    r = std::move(out);
  }

  // An execution is grouped as duplicates() groups it: engine, venue name, symbol, side and the
  // venue's id; a synthetic fill (no id) is its own. The engine and symbol filters apply before
  // the grouping (they are part of the key), the session and day filters after it.
  [[nodiscard]] Result<Rows, std::string> ledger(const QueryFilter& f, bool raw) override {
    const std::string account =
        version_ >= 3 ? "COALESCE(v.name, '#' || f.venue_id)" : "'#' || f.venue_id";
    const std::string venue_ns = version_ >= 3 ? "NULLIF(f.exch_ns, 0)" : "NULL";
    const std::string venue_join = version_ >= 3 ? " LEFT JOIN session_venues v ON v.session_id = "
                                                   "f.session_id AND v.venue_id = f.venue_id"
                                                 : "";
    std::string sql =
        "WITH r AS (SELECT f.*, s.engine AS engine, s.started_ns AS session_started_ns, " +
        account + " AS account, " + venue_ns +
        " AS venue_time_ns FROM fills f JOIN sessions s ON s.session_id = f.session_id" +
        venue_join;
    Where inner;
    inner.engine(f);
    inner.symbol(f, "f.symbol");
    sql += inner.text();
    sql +=
        "), c AS (SELECT r.*, ROW_NUMBER() OVER w AS copy, COUNT(*) OVER k AS copies FROM r"
        " WINDOW k AS (PARTITION BY engine, account, symbol, side,"
        " CASE WHEN exec_id = '' THEN session_id || ':' || seq ELSE exec_id END),"
        " w AS (k ORDER BY ts_ns, session_id, seq))"
        " SELECT ts_ns AS received_ns, venue_time_ns, account, symbol, side, liquidity, price_raw,"
        " qty_raw, booked_qty_raw, fee_raw, fee_asset, cl_ord_id, exec_id,"
        " TRIM(CASE WHEN synthetic <> 0 THEN 'synthetic ' ELSE '' END ||"
        " CASE WHEN late <> 0 THEN 'late ' ELSE '' END ||"
        " CASE WHEN venue_time_ns IS NOT NULL AND venue_time_ns < session_started_ns"
        " THEN 'before_start ' ELSE '' END ||"
        " CASE WHEN copies > 1 THEN 'repeated' ELSE '' END) AS flags, ";
    sql += raw ? "copy, copies" : "copies";
    sql += ", session_id FROM c";
    Where outer;
    if (!raw) outer.raw("copy = 1");
    outer.session(f);
    outer.day_range(f);
    // Both Where objects bind in order: the inner clause's values come first in the statement.
    Where all = inner;
    all.append(outer);
    return query(sql + outer.text() + " ORDER BY ts_ns, session_id, seq" + limit(f), all);
  }

  [[nodiscard]] Result<Rows, std::string> order_timeline(const QueryFilter& f) override {
    if (f.order.empty()) return fail(std::string("which order? --order <client order id>"));
    // Each part binds the order id, then the session (0: any).
    const std::string match = " WHERE cl_ord_id = ? AND (? = 0 OR session_id = ?)";
    std::string sql =
        "SELECT created_ns AS ts_ns, 'sent' AS event, symbol, side, price_raw, qty_raw,"
        " NULL AS cum_qty_raw, type || ' ' || tif AS detail, session_id, 0 AS k FROM orders" +
        match;
    std::size_t parts = 1;
    if (version_ >= 9) {
      sql +=
          " UNION ALL SELECT ts_ns, 'refused', symbol, side, price_raw, qty_raw, NULL,"
          " reason || ' by ' || source || CASE WHEN text <> '' THEN ': ' || text ELSE '' END ||"
          " CASE WHEN count > 1 THEN ' (x' || count || ')' ELSE '' END, session_id, 1"
          " FROM rejects" +
          match;
      ++parts;
    }
    sql +=
        " UNION ALL SELECT ts_ns, CASE WHEN synthetic <> 0 THEN 'fill (synthetic)'"
        " WHEN late <> 0 THEN 'fill (late)' ELSE 'fill' END, symbol, side, price_raw, qty_raw,"
        " cum_qty_raw, liquidity || ' exec ' || exec_id, session_id, 2 FROM fills" +
        match +
        " UNION ALL SELECT updated_ns, 'state', symbol, side, price_raw, qty_raw, cum_qty_raw,"
        " state || CASE WHEN reject_reason NOT IN ('', 'None') THEN ' ' || reject_reason"
        " ELSE '' END || ' after ' || updates || ' update(s)', session_id, 3 FROM orders" +
        match;
    parts += 2;
    sql =
        "SELECT ts_ns, event, symbol, side, price_raw, qty_raw, cum_qty_raw, detail, session_id"
        " FROM (" +
        sql + ") ORDER BY k = 3, ts_ns, k";  // the last known state closes it
    Where w;
    for (std::size_t i = 0; i < parts; ++i) {
      w.value(f.order);
      w.value(static_cast<std::int64_t>(f.session_id));
      w.value(static_cast<std::int64_t>(f.session_id));
    }
    return query(sql + limit(f), w);
  }

  [[nodiscard]] Result<std::vector<AuditFill>, std::string> booked_fills(
      const BookedFillQuery& q) override {
    if (version_ < 3)
      return fail(path_ + " predates the venues' names and times (schema 3): no fill audit");
    std::string sql =
        "SELECT v.name, f.symbol, f.exec_id, f.venue_order_id, f.cl_ord_id, f.side, f.price_raw,"
        " f.qty_raw, f.fee_amount_raw, f.fee_asset, f.exch_ns, f.session_id FROM fills f"
        " JOIN session_venues v ON v.session_id = f.session_id AND v.venue_id = f.venue_id"
        " WHERE f.exec_id <> ''";
    std::vector<std::string> texts;
    std::vector<std::int64_t> ints;
    std::vector<bool> order;
    const auto text = [&](const char* clause, const std::string& v) {
      sql += clause;
      texts.push_back(v);
      order.push_back(true);
    };
    const auto num = [&](const char* clause, std::int64_t v) {
      sql += clause;
      ints.push_back(v);
      order.push_back(false);
    };
    if (!q.engine.empty())
      text(" AND f.session_id IN (SELECT session_id FROM sessions WHERE engine = ?)", q.engine);
    if (!q.venue.empty()) text(" AND v.name = ?", q.venue);
    if (!q.instrument.empty()) text(" AND f.symbol = ?", q.instrument);
    if (q.from_ms != 0) num(" AND f.exch_ns >= ?", q.from_ms * 1'000'000);
    if (q.to_ms != 0) num(" AND f.exch_ns <= ?", q.to_ms * 1'000'000 + 999'999);
    sql += " ORDER BY f.exch_ns, f.session_id, f.seq";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
      return fail(error_of(db_, "booked fills"));
    std::size_t ti = 0;
    std::size_t ii = 0;
    for (std::size_t n = 0; n < order.size(); ++n) {
      const int at = static_cast<int>(n) + 1;
      if (order[n]) {
        const std::string& v = texts[ti++];
        sqlite3_bind_text(st, at, v.c_str(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
      } else {
        sqlite3_bind_int64(st, at, ints[ii++]);
      }
    }
    const auto str = [st](int i) {
      const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
      return p == nullptr ? std::string() : std::string(p);
    };
    std::vector<AuditFill> out;
    int rc = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      AuditFill a;
      a.venue = str(0);
      a.symbol = str(1);
      a.exec_id = str(2);
      a.order_id = str(3);
      a.cl_ord_id = str(4);
      a.side = str(5) == "Sell" ? Side::Sell : Side::Buy;
      a.price_raw = sqlite3_column_int64(st, 6);
      a.qty_raw = sqlite3_column_int64(st, 7);
      a.fee_raw = sqlite3_column_int64(st, 8);
      a.has_fee = true;
      a.fee_asset = str(9);
      a.time_ms = sqlite3_column_int64(st, 10) / 1'000'000;
      a.session_id = static_cast<std::uint64_t>(sqlite3_column_int64(st, 11));
      out.push_back(std::move(a));
    }
    const bool ok = rc == SQLITE_DONE;
    const std::string err = ok ? std::string() : error_of(db_, "booked fills");
    sqlite3_finalize(st);
    if (!ok) return fail(err);
    return out;
  }

  [[nodiscard]] Result<Rows, std::string> orders(const QueryFilter& f) override {
    std::string sql = std::string(
                          "SELECT updated_ns, symbol, cl_ord_id, side, type, price_raw, qty_raw,"
                          " cum_qty_raw, state, reject_reason, terminal, updates, ") +
                      (version_ >= 12 ? "COALESCE(arm, '') AS arm, " : "") +
                      "session_id FROM orders";
    Where w;
    w.session(f);
    w.symbol(f);
    w.day_range(f);
    w.engine_join(f, "orders");
    return query(sql + w.text() + " ORDER BY updated_ns" + limit(f), w);
  }

  // The engine's own day roll-up (pnl_daily), from its position records. Realized includes
  // funding: `funding` says how much of it.
  [[nodiscard]] Result<Rows, std::string> books_pnl(const QueryFilter& f) override {
    const bool named = version_ >= 10;
    std::string sql = std::string("SELECT day, ") + (named ? "account, " : "") +
                      "symbol, settlement_ccy, SUM(realized_raw) AS realized_raw, " +
                      v4("SUM(funding_raw)", "funding_raw") +
                      ", SUM(fees_raw) AS fees_raw, SUM(realized_raw) - SUM(fees_raw) AS net_raw,"
                      " SUM(gross_traded_raw) AS gross_traded_raw, SUM(fills) AS fills"
                      " FROM pnl_daily";
    Where w;
    w.session(f);
    w.symbol(f);
    w.day_text(f);
    w.engine_join(f, "pnl_daily");
    const std::string by = named ? "day, account, symbol" : "day, symbol";
    return query(sql + w.text() + " GROUP BY " + by + ", settlement_ccy ORDER BY " + by + limit(f),
                 w);
  }

  // The PnL of the executions the store holds (Reader::pnl), average cost, by the account that
  // holds the position (the instrument's venue) and symbol, carried across sessions.
  [[nodiscard]] Result<Rows, std::string> pnl(const QueryFilter& f) override {
    if (version_ < 10) return books_pnl(f);
    struct Bucket {
      long double realized = 0;  // raw, funding included
      std::int64_t funding = 0;
      std::int64_t fees = 0;
      std::int64_t gross = 0;
      std::int64_t fills = 0;
      std::int64_t estimates = 0;
      std::int64_t books = 0;  // the engine's net, pnl_daily
      bool books_known = false;
      std::string ccy;
    };
    struct Book {
      std::int64_t qty = 0;
      long double avg = 0;  // raw price
      bool seeded = false;
    };
    // (day, account, symbol)
    std::map<std::tuple<std::string, std::string, std::string>, Bucket> days;
    // (engine, account, symbol)
    std::map<std::tuple<std::string, std::string, std::string>, Book> books;
    std::set<std::string> seen;  // executions booked, by engine, account, symbol, side and id
    // The engine's realized and fees of the previous fill of a session and instrument.
    std::map<std::pair<std::int64_t, std::int64_t>, std::int64_t> last_net;
    const auto wanted = [&](const std::string& day, std::int64_t session) {
      return (f.from.empty() || day >= f.from) && (f.to.empty() || day <= f.to) &&
             (f.session_id == 0 || static_cast<std::uint64_t>(session) == f.session_id);
    };

    std::string sql =
        "SELECT f.session_id, f.day, s.engine, COALESCE(NULLIF(i.account, ''), f.account),"
        " f.account, f.symbol, f.side, f.price_raw, f.qty_raw, f.booked_qty_raw,"
        " f.named_qty_raw, f.fee_raw, f.synthetic, f.exec_id, f.position_qty_raw,"
        " f.position_avg_px_raw, f.position_realized_raw - f.position_fees_raw,"
        " COALESCE(i.settlement_ccy, ''), COALESCE(i.inverse, 0),"
        " COALESCE(NULLIF(i.multiplier_raw, 0), 100000000), f.instrument_id"
        " FROM fills f JOIN sessions s ON s.session_id = f.session_id"
        " LEFT JOIN instruments i ON i.session_id = f.session_id"
        " AND i.instrument_id = f.instrument_id";
    Where w;
    w.engine(f);
    w.symbol(f, "f.symbol");
    sql += w.text() + " ORDER BY f.ts_ns, f.session_id, f.seq";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
      return fail(error_of(db_, "pnl"));
    w.bind(st);
    const auto text = [&st](int i) {
      const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
      return p == nullptr ? std::string() : std::string(p);
    };
    constexpr long double kScale = 1e8L;
    int rc = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      const std::int64_t session = sqlite3_column_int64(st, 0);
      const std::string day = text(1);
      const std::string engine = text(2);
      const std::string holder = text(3);
      const std::string account = text(4);
      const std::string symbol = text(5);
      const std::string side = text(6);
      const std::int64_t px = sqlite3_column_int64(st, 7);
      const std::int64_t qty = sqlite3_column_int64(st, 8);
      const std::int64_t booked = sqlite3_column_int64(st, 9);
      const std::int64_t named_qty = sqlite3_column_int64(st, 10);
      const std::int64_t fee = sqlite3_column_int64(st, 11);
      const bool synthetic = sqlite3_column_int64(st, 12) != 0;
      const std::string exec = text(13);
      const std::int64_t pos_qty = sqlite3_column_int64(st, 14);
      const std::int64_t pos_avg = sqlite3_column_int64(st, 15);
      const std::int64_t engine_net = sqlite3_column_int64(st, 16);
      const std::string ccy = text(17);
      const bool inverse = sqlite3_column_int64(st, 18) != 0;
      const long double mult = static_cast<long double>(sqlite3_column_int64(st, 19)) / kScale;
      const std::int64_t inst = sqlite3_column_int64(st, 20);
      const std::int64_t prev_net = last_net[{session, inst}];
      last_net[{session, inst}] = engine_net;

      // What this row adds: an execution once, whole; an estimate for what no execution named.
      std::int64_t moved = 0;
      if (synthetic) {
        moved = qty - named_qty;
      } else {
        std::string key = engine;
        for (const std::string* part : {&account, &symbol, &side, &exec}) {
          key += '\x1f';
          key += *part;
        }
        if (!exec.empty() && !seen.insert(std::move(key)).second)
          continue;  // another session stored it too
        moved = booked + named_qty;
      }
      Book& b = books[{engine, holder, symbol}];
      Bucket& out = days[{day, holder, symbol}];
      out.ccy = ccy;
      const bool counted = wanted(day, session);
      if (!b.seeded) {
        // The first row of the book: it starts where the engine's position stood, and this fill
        // made what the engine says it made.
        b.seeded = true;
        b.qty = pos_qty;
        b.avg = static_cast<long double>(pos_avg);
        if (counted) {
          out.realized += static_cast<long double>(engine_net - prev_net + fee);
          out.fees += fee;
        }
      } else if (moved > 0) {
        const std::int64_t d = side == "Sell" ? -moved : moved;
        long double realized = 0;
        if (b.qty == 0 || (b.qty > 0) == (d > 0)) {
          const long double held = static_cast<long double>(b.qty < 0 ? -b.qty : b.qty);
          const long double add = static_cast<long double>(moved);
          b.avg = (b.avg * held + static_cast<long double>(px) * add) / (held + add);
          b.qty += d;
        } else {
          const std::int64_t open = b.qty < 0 ? -b.qty : b.qty;
          const long double closed = static_cast<long double>(moved < open ? moved : open);
          const long double sign = b.qty > 0 ? 1.0L : -1.0L;
          if (inverse) {
            // Contracts of `mult` quote each, settled in the base asset.
            realized =
                b.avg > 0 && px > 0 ? sign * closed * mult * (kScale / b.avg - kScale / px) : 0.0L;
          } else {
            realized = sign * closed * (static_cast<long double>(px) - b.avg) / kScale * mult;
          }
          const std::int64_t was = b.qty;
          b.qty += d;
          if (b.qty == 0) {
            b.avg = 0;
          } else if ((b.qty > 0) != (was > 0)) {
            b.avg = static_cast<long double>(px);
          }
        }
        if (counted) {
          out.realized += realized;
          if (!synthetic) out.fees += fee;
        }
      }
      if (counted) {
        if (moved > 0) out.gross += moved;
        if (synthetic) {
          if (moved > 0) ++out.estimates;
        } else {
          ++out.fills;
        }
      }
    }
    const bool ok = rc == SQLITE_DONE;
    const std::string err = ok ? std::string() : error_of(db_, "pnl");
    sqlite3_finalize(st);
    if (!ok) return fail(err);

    // Funding, once per payment, on the account holding the position.
    {
      std::string q =
          "SELECT g.session_id, g.day, s.engine, COALESCE(NULLIF(i.account, ''), g.account),"
          " g.symbol, g.funding_id, g.amount_raw, COALESCE(i.settlement_ccy, '')"
          " FROM funding g JOIN sessions s ON s.session_id = g.session_id"
          " LEFT JOIN instruments i ON i.session_id = g.session_id"
          " AND i.instrument_id = g.instrument_id";
      Where fw;
      fw.engine(f);
      fw.symbol(f, "g.symbol");
      q += fw.text() + " ORDER BY g.ts_ns, g.session_id, g.seq";
      if (sqlite3_prepare_v2(db_, q.c_str(), -1, &st, nullptr) != SQLITE_OK)
        return fail(error_of(db_, "pnl funding"));
      fw.bind(st);
      std::set<std::string> paid;
      while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const std::string day = text(1);
        const std::string holder = text(3);
        const std::string symbol = text(4);
        const std::string id = text(5);
        std::string key = text(2);
        for (const std::string* part : {&holder, &symbol, &id}) {
          key += '\x1f';
          key += *part;
        }
        if (!id.empty() && !paid.insert(std::move(key)).second) continue;
        if (!wanted(day, sqlite3_column_int64(st, 0))) continue;
        Bucket& out = days[{day, holder, symbol}];
        out.ccy = text(7);
        out.funding += sqlite3_column_int64(st, 6);
        out.realized += static_cast<long double>(sqlite3_column_int64(st, 6));
      }
      const bool fok = rc == SQLITE_DONE;
      const std::string ferr = fok ? std::string() : error_of(db_, "pnl funding");
      sqlite3_finalize(st);
      if (!fok) return fail(ferr);
    }

    // The engine's net for the same day, account and symbol.
    {
      std::string q =
          "SELECT day, account, symbol, settlement_ccy, SUM(realized_raw) - SUM(fees_raw)"
          " FROM pnl_daily";
      Where bw;
      bw.session(f);
      bw.symbol(f);
      bw.day_text(f);
      bw.engine_join(f, "pnl_daily");
      q += bw.text() + " GROUP BY day, account, symbol, settlement_ccy";
      if (sqlite3_prepare_v2(db_, q.c_str(), -1, &st, nullptr) != SQLITE_OK)
        return fail(error_of(db_, "pnl books"));
      bw.bind(st);
      while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        Bucket& out = days[{text(0), text(1), text(2)}];
        if (out.ccy.empty()) out.ccy = text(3);
        out.books += sqlite3_column_int64(st, 4);
        out.books_known = true;
      }
      const bool bok = rc == SQLITE_DONE;
      const std::string berr = bok ? std::string() : error_of(db_, "pnl books");
      sqlite3_finalize(st);
      if (!bok) return fail(berr);
    }

    Rows rows;
    rows.columns = {"day",
                    "account",
                    "symbol",
                    "settlement_ccy",
                    "realized",
                    "funding",
                    "fees",
                    "net",
                    "gross_traded",
                    "fills",
                    "estimates",
                    "books_net"};
    for (const auto& [key, b] : days) {
      const auto& [day, holder, symbol] = key;
      if (!wanted(day, static_cast<std::int64_t>(f.session_id))) continue;
      if (b.fills == 0 && b.estimates == 0 && b.funding == 0 && !b.books_known) continue;
      const auto realized = static_cast<std::int64_t>(std::llround(b.realized));
      rows.rows.push_back({day,
                           holder,
                           symbol,
                           b.ccy,
                           decimal(realized),
                           decimal(b.funding),
                           decimal(b.fees),
                           decimal(realized - b.fees),
                           decimal(b.gross),
                           std::to_string(b.fills),
                           std::to_string(b.estimates),
                           b.books_known ? decimal(b.books) : std::string()});
      if (f.limit != 0 && rows.rows.size() >= f.limit) break;
    }
    return rows;
  }

  [[nodiscard]] Result<Rows, std::string> funding(const QueryFilter& f) override {
    if (version_ < 4) return Rows{};
    std::string sql =
        "SELECT ts_ns, symbol, amount_raw, asset, funding_id, position_qty_raw,"
        " position_funding_raw, replayed, session_id FROM funding";
    Where w;
    w.session(f);
    w.symbol(f);
    w.day_range(f);
    w.engine_join(f, "funding");
    return query(sql + w.text() + " ORDER BY ts_ns" + limit(f), w);
  }

  // An execution is the venue's id of it on one symbol and side (the two halves of a self-trade
  // share an id; two venues, and two symbols of one, can use the same number). A venue is its name
  // in the session that wrote the row (its id is its place in that session's configuration), so the
  // same execution stored by two sessions groups together whatever their venue order. Within a
  // session the unique indexes keep it once; every copy is another session's.
  //
  //
  // Two steps. The ids that occur more than once on a symbol and side come from the id indexes of
  // schema 7 alone, in index order (no row is read and nothing is sorted). Their rows - none, in
  // a sound store - are then looked up by id and grouped by engine and venue name. A store not yet
  // migrated to schema 7 has no such index: every row is grouped, as before.
  [[nodiscard]] Result<Rows, std::string> duplicates(const QueryFilter& f) override {
    const auto part = [&](std::string_view kind,
                          std::string_view table,
                          std::string_view id,
                          std::string_view side,
                          std::string_view qty) {
      const bool fill = kind == "fill";
      std::string q = "SELECT '";
      q += kind;
      q += "' AS kind, s.engine AS engine, ";
      q += version_ >= 3 ? "COALESCE(v.name, '#' || r.venue_id)" : "'#' || r.venue_id";
      q += " AS venue, r.symbol AS symbol, r.";
      q += id;
      q += " AS id, r.session_id AS session_id, s.started_ns AS started_ns, r.ts_ns AS ts_ns, ";
      q += side;
      q += " AS side, r.";
      q += qty;
      q += " AS qty_raw FROM ";
      if (version_ >= 7) {
        // The repeated ids first (CROSS JOIN keeps that order), then their rows by id.
        q += "(SELECT ";
        q += id;
        q += " AS id, symbol";
        if (fill) q += ", side";
        q += " FROM ";
        q += table;
        q += " WHERE ";
        q += id;
        q += " <> '' GROUP BY ";
        q += id;
        q += ", symbol";
        if (fill) q += ", side";
        q += " HAVING COUNT(*) > 1) c CROSS JOIN ";
        q += table;
        q += " r ON r.";
        q += id;
        q += " = c.id AND r.symbol = c.symbol";
        if (fill) q += " AND r.side = c.side";
        q += " AND r.";
        q += id;
        q += " <> ''";
      } else {
        q += table;
        q += " r";
      }
      q += " JOIN sessions s ON s.session_id = r.session_id";
      if (version_ >= 3)
        q += " LEFT JOIN session_venues v ON v.session_id = r.session_id AND"
             " v.venue_id = r.venue_id";
      if (version_ < 7) {
        q += " WHERE r.";
        q += id;
        q += " <> ''";
      }
      return q;
    };
    std::string rows = part("fill", "fills", "exec_id", "r.side", "qty_raw");
    if (version_ >= 4)
      rows += " UNION ALL " + part("funding", "funding", "funding_id", "''", "amount_raw");
    Where w;
    w.engine(f);
    w.symbol(f);
    return query(
        "SELECT kind, engine, venue, symbol, id, COUNT(*) AS copies, MIN(side) AS side,"
        " MIN(qty_raw) AS qty_raw, MIN(ts_ns) AS ts_ns, GROUP_CONCAT(session_id, ' ') AS sessions"
        " FROM (SELECT * FROM (" +
            rows + ") ORDER BY started_ns)" + w.text() +
            " GROUP BY kind, engine, venue, symbol, side, id HAVING COUNT(*) > 1"
            " ORDER BY MIN(ts_ns)" +
            limit(f),
        w);
  }

  [[nodiscard]] Result<Rows, std::string> positions(const QueryFilter& f) override {
    std::string sql =
        "SELECT p.ts_ns, p.symbol, p.qty_raw, p.avg_px_raw, p.realized_raw, " +
        v4("p.funding_raw", "funding_raw") +
        ", p.unrealized_raw, p.fees_raw, p.fills, p.session_id FROM positions p JOIN"
        " (SELECT session_id, instrument_id, MAX(seq) AS seq FROM positions GROUP BY session_id,"
        " instrument_id) l ON p.session_id = l.session_id AND p.seq = l.seq";
    Where w;
    w.session(f, "p.session_id");
    w.symbol(f, "p.symbol");
    w.engine_join(f, "p");
    return query(sql + w.text() + " ORDER BY p.session_id DESC, p.symbol" + limit(f), w);
  }

  [[nodiscard]] Result<Recovery, std::string> recovery(const QueryFilter& f) override {
    Recovery rec;
    std::string sql =
        "SELECT session_id, started_ns, stopped_ns, strategy, kill_reason, kill_latched,"
        " clean_shutdown, exit_code, realized_raw, unrealized_raw, fees_raw, fills,"
        " records_dropped, journal_complete, " +
        v4("funding_raw") + ", engine, started_ns FROM sessions";
    Where w;
    w.engine(f);
    w.session(f);
    sql += w.text();
    sql += " ORDER BY started_ns DESC LIMIT 1";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
      return fail(error_of(db_, "sessions"));
    w.bind(st);
    if (sqlite3_step(st) != SQLITE_ROW) {
      sqlite3_finalize(st);
      return rec;
    }
    rec.found = true;
    rec.session_id = static_cast<std::uint64_t>(sqlite3_column_int64(st, 0));
    rec.started_utc = utc_stamp(sqlite3_column_int64(st, 1));
    rec.stopped_utc = sqlite3_column_type(st, 2) == SQLITE_NULL
                          ? std::string()
                          : utc_stamp(sqlite3_column_int64(st, 2));
    rec.strategy = text(st, 3);
    rec.kill_reason = text(st, 4);
    rec.kill_latched = sqlite3_column_int(st, 5) != 0;
    rec.max_loss_tripped = rec.kill_latched && rec.kill_reason == "MaxLoss";
    rec.clean_shutdown = sqlite3_column_int(st, 6) != 0;
    rec.exit_code = sqlite3_column_int(st, 7);
    const std::int64_t realized = sqlite3_column_int64(st, 8);
    const std::int64_t unrealized = sqlite3_column_int64(st, 9);
    const std::int64_t fees = sqlite3_column_int64(st, 10);
    rec.realized = decimal(realized);
    rec.unrealized = decimal(unrealized);
    rec.fees = decimal(fees);
    rec.net = decimal(realized + unrealized - fees);
    rec.fills = static_cast<std::uint64_t>(sqlite3_column_int64(st, 11));
    rec.records_dropped = static_cast<std::uint64_t>(sqlite3_column_int64(st, 12));
    rec.journal_complete =
        sqlite3_column_type(st, 13) == SQLITE_NULL || sqlite3_column_int(st, 13) != 0;
    rec.funding = decimal(sqlite3_column_int64(st, 14));
    const std::string engine = text(st, 15);
    const std::int64_t started_ns = sqlite3_column_int64(st, 16);
    sqlite3_finalize(st);
    if (rec.stopped_utc.empty()) {
      // Killed before it recorded a shutdown: its kill events say whether max_loss tripped.
      std::vector<std::string> trips;
      collect(trips,
              "SELECT reason FROM kill_events WHERE session_id = ? AND scope = 'global' AND"
              " reason = 'MaxLoss' LIMIT 1",
              rec.session_id,
              [](sqlite3_stmt* s) { return text(s, 0); });
      rec.max_loss_tripped = !trips.empty();
    }

    QueryFilter one;
    one.session_id = rec.session_id;
    if (auto r = positions(one); r) {
      for (const auto& row : r->rows) {
        if (row.size() < 9) continue;
        rec.positions.push_back(row[1] + " " + row[2] + " @ " + row[3] + " realized=" + row[4] +
                                " (funding " + row[5] + ") unrealized=" + row[6] +
                                " fees=" + row[7] + " fills=" + row[8]);
      }
    }
    collect(rec.open_orders,
            "SELECT cl_ord_id, symbol, side, qty_raw, cum_qty_raw, price_raw, state FROM orders"
            " WHERE session_id = ? AND terminal = 0 ORDER BY cl_ord_id",
            rec.session_id,
            [](sqlite3_stmt* s) {
              return text(s, 0) + " " + text(s, 1) + " " + text(s, 2) + " " +
                     decimal(sqlite3_column_int64(s, 3)) + " (filled " +
                     decimal(sqlite3_column_int64(s, 4)) + ") @ " +
                     decimal(sqlite3_column_int64(s, 5)) + " " + text(s, 6);
            });
    collect(rec.journals,
            "SELECT path FROM session_journals WHERE session_id = ? ORDER BY part",
            rec.session_id,
            [](sqlite3_stmt* s) { return text(s, 0); });

    const std::vector<ChainSession> chain = sessions_up_to(engine, started_ns);
    rec.position_state = last_positions(chain);
    for (const ChainSession& c : chain) {
      if (rec.session_epochs.size() == Recovery::kMaxSessionEpochs) break;
      if (c.epoch != 0 &&
          std::find(rec.session_epochs.begin(), rec.session_epochs.end(), c.epoch) ==
              rec.session_epochs.end())
        rec.session_epochs.push_back(c.epoch);
    }
    for (std::size_t k = 0; k < chain.size() && k < Recovery::kMaxSessionEpochs; ++k) {
      if (rec.past_orders.size() >= Recovery::kMaxPastOrders) break;
      const std::vector<std::string> names = venue_names(chain[k].id);
      collect(rec.past_orders,
              "SELECT venue_id, symbol, venue_order_id, cl_ord_id FROM orders WHERE session_id = ?"
              " AND terminal = 0 AND venue_order_id <> '' ORDER BY updated_ns DESC",
              chain[k].id,
              [&](sqlite3_stmt* s) {
                const std::int64_t v = sqlite3_column_int64(s, 0);
                return Recovery::PastOrder{v >= 0 && static_cast<std::size_t>(v) < names.size()
                                               ? names[static_cast<std::size_t>(v)]
                                               : std::string(),
                                           text(s, 1),
                                           text(s, 2),
                                           text(s, 3)};
              });
    }
    if (rec.past_orders.size() > Recovery::kMaxPastOrders)
      rec.past_orders.resize(Recovery::kMaxPastOrders);
    resume_points(rec, chain, engine, started_ns);
    QueryFilter mine;
    mine.engine = engine;
    if (auto dup = duplicates(mine); dup) {
      rec.duplicate_count = dup->rows.size();
      const std::string newest = std::to_string(rec.session_id);
      for (const std::vector<std::string>& row : dup->rows) {
        if (row[0] == "fill" && names_session(row[9], newest)) {
          auto it =
              std::find_if(rec.double_booked.begin(), rec.double_booked.end(), [&](const auto& d) {
                return d.venue == row[2] && d.symbol == row[3];
              });
          if (it == rec.double_booked.end())
            it = rec.double_booked.insert(rec.double_booked.end(),
                                          Recovery::DoubleBooked{row[2], row[3], 0});
          ++it->executions;
        }
        if (rec.duplicates.size() == Recovery::kMaxDuplicates) continue;
        Recovery::Duplicate d;
        d.funding = row[0] == "funding";
        d.venue = row[2];
        d.symbol = row[3];
        d.id = row[4];
        d.copies = static_cast<std::uint32_t>(std::strtoul(row[5].c_str(), nullptr, 10));
        d.side = row[6];
        d.qty = row[7];
        d.sessions = row[9];
        rec.duplicates.push_back(std::move(d));
      }
    }
    return rec;
  }

 private:
  // `sessions` (space separated ids, duplicates()) names `id`.
  static bool names_session(std::string_view sessions, std::string_view id) {
    while (!sessions.empty()) {
      const std::size_t sp = sessions.find(' ');
      if (sessions.substr(0, sp) == id) return true;
      if (sp == std::string_view::npos) break;
      sessions.remove_prefix(sp + 1);
    }
    return false;
  }

  // How far a session's engine clock may be off the one before it (a host clock step).
  static constexpr std::int64_t kClockSlackNs = 60'000'000'000;

  // A stored fill: its time (venue ms, or engine ns for the fallback) and trade id.
  struct Stamped {
    std::int64_t t = 0;
    std::string id;
  };

  // The rows of `sql`, bound to the session, `from` and (when not negative) `venue`, newest first.
  // The statement asks for one row more than Recovery::kMaxKnownExecIds, so fit() sees an overflow.
  std::vector<Stamped> newest(const std::string& sql,
                              std::uint64_t session,
                              std::int64_t from,
                              int venue) {
    std::vector<Stamped> out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(session));
    sqlite3_bind_int64(st, 2, from);
    if (venue >= 0) sqlite3_bind_int(st, 3, venue);
    while (sqlite3_step(st) == SQLITE_ROW)
      out.push_back(Stamped{sqlite3_column_int64(st, 0), text(st, 1)});
    sqlite3_finalize(st);
    return out;
  }

  // Keeps at most Recovery::kMaxKnownExecIds of `rows` (newest first, all at or after `since`) in
  // `ids` and returns the start they cover: `since`, or later when some did not fit. The rows that
  // share the time of the first one left out go with it, so every stored fill at or after the
  // returned start is in `ids`.
  static std::int64_t fit(std::vector<Stamped>& rows,
                          std::int64_t since,
                          std::vector<std::string>& ids) {
    if (rows.size() > Recovery::kMaxKnownExecIds) {
      const std::int64_t cut = rows[Recovery::kMaxKnownExecIds].t;
      since = cut + 1;
      while (!rows.empty() && rows.back().t <= cut) rows.pop_back();
    }
    for (Stamped& r : rows) ids.push_back(std::move(r.id));
    return since;
  }

  // One session of the engine whose state a restart carries over, newest first.
  struct ChainSession {
    std::uint64_t id = 0;
    std::int64_t started_ns = 0;
    bool clean = false;  // recorded a clean shutdown
    std::uint16_t epoch = 0;
  };

  // Every session of `engine` that started no later than `started_ns`, newest first. A session
  // that crashed before it traded, or before it stored a fill of some venue, holds nothing about
  // that venue; the state a restart needs is then in an older one.
  std::vector<ChainSession> sessions_up_to(const std::string& engine, std::int64_t started_ns) {
    std::vector<ChainSession> out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT session_id, started_ns, clean_shutdown, session_epoch FROM sessions WHERE"
            " engine = ?1 AND started_ns <= ?2 ORDER BY started_ns DESC, session_id DESC",
            -1,
            &st,
            nullptr) != SQLITE_OK)
      return out;
    sqlite3_bind_text(st, 1, engine.data(), static_cast<int>(engine.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, started_ns);
    while (sqlite3_step(st) == SQLITE_ROW) {
      out.push_back(ChainSession{static_cast<std::uint64_t>(sqlite3_column_int64(st, 0)),
                                 sqlite3_column_int64(st, 1),
                                 sqlite3_column_int(st, 2) != 0,
                                 static_cast<std::uint16_t>(sqlite3_column_int(st, 3))});
    }
    sqlite3_finalize(st);
    return out;
  }

  // A venue as a restart matches it: by its name, or by its id in a session that predates names.
  static std::string venue_key(const std::string& name, std::int64_t id) {
    return name.empty() ? "#" + std::to_string(id) : name;
  }

  // The names of `session`'s venues by id (empty before schema 3).
  std::vector<std::string> venue_names(std::uint64_t session) {
    std::vector<std::string> names;
    if (version_ >= 3) {
      collect(names,
              "SELECT name FROM session_venues WHERE session_id = ? ORDER BY venue_id",
              session,
              [](sqlite3_stmt* s) { return text(s, 0); });
    }
    return names;
  }

  // Recovery::position_state: per venue and symbol, the last position the store holds, from the
  // newest session that recorded one. Within a session the last record is a position row or a
  // fill row (each fill carries the position after it): the store commits whatever the ring holds
  // when it drains, so a crash can keep a fill whose position row was still on its way, and a
  // position that missed it would be restored while the replay skips the fill as already booked.
  std::vector<Recovery::PositionState> last_positions(const std::vector<ChainSession>& chain) {
    std::vector<Recovery::PositionState> out;
    std::set<std::pair<std::string, std::string>> seen;
    for (const ChainSession& c : chain) {
      const std::vector<std::string> names = venue_names(c.id);
      std::vector<Recovery::PositionState> rows;
      collect(rows,
              "SELECT i.venue_id, i.symbol, x.qty, x.px FROM (SELECT instrument_id, seq, qty_raw AS"
              " qty, avg_px_raw AS px FROM positions WHERE session_id = ?1 UNION ALL SELECT"
              " instrument_id, seq, position_qty_raw, position_avg_px_raw FROM fills WHERE"
              " session_id = ?1) x JOIN (SELECT instrument_id, MAX(seq) AS seq FROM (SELECT"
              " instrument_id, seq FROM positions WHERE session_id = ?1 UNION ALL SELECT"
              " instrument_id, seq FROM fills WHERE session_id = ?1) GROUP BY instrument_id) l ON"
              " x.instrument_id = l.instrument_id AND x.seq = l.seq JOIN instruments i ON"
              " i.session_id = ?1 AND i.instrument_id = x.instrument_id ORDER BY x.instrument_id",
              c.id,
              [&](sqlite3_stmt* s) {
                const std::int64_t v = sqlite3_column_int64(s, 0);
                Recovery::PositionState p;
                p.venue_id = static_cast<std::uint8_t>(v);
                p.venue = v >= 0 && static_cast<std::size_t>(v) < names.size()
                              ? names[static_cast<std::size_t>(v)]
                              : std::string();
                p.symbol = text(s, 1);
                p.qty_raw = sqlite3_column_int64(s, 2);
                p.avg_px_raw = sqlite3_column_int64(s, 3);
                return p;
              });
      for (Recovery::PositionState& p : rows) {
        if (seen.insert({venue_key(p.venue, p.venue_id), p.symbol}).second)
          out.push_back(std::move(p));
      }
    }
    return out;
  }

  // Whether `session` placed an order on its venue `venue`: one that went out, not one the
  // engine's own checks refused.
  bool placed_order(std::uint64_t session, std::int64_t venue) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "SELECT 1 FROM orders WHERE session_id = ?1 AND venue_id = ?2 AND NOT"
                           " (state = 'Rejected' AND venue_order_id = '') LIMIT 1",
                           -1,
                           &st,
                           nullptr) != SQLITE_OK)
      return false;
    sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(session));
    sqlite3_bind_int64(st, 2, venue);
    const bool any = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return any;
  }

  // The trade ids and funding ids (kFundingIdPrefix + id) every session of `engine` up to
  // `started_ns` stored for the venue named `venue`, at or after `since_ms` in the venue's clock:
  // newest first, each id once, one more than Recovery::kMaxKnownExecIds at most (see fit()). The
  // venue is matched by its name, session by session: its id is its place in a session's
  // configuration.
  std::vector<Stamped> stored_ids(const std::string& engine,
                                  std::int64_t started_ns,
                                  const std::string& venue,
                                  std::int64_t since_ms) {
    const auto rows_of = [](std::string_view table, std::string_view id) {
      std::string q = "SELECT r.exch_ns AS ns, ";
      q += id;
      q += " AS id FROM sessions s JOIN session_venues v ON v.session_id = s.session_id AND"
           " v.name = ?3 JOIN ";
      q += table;
      q += " r ON r.session_id = s.session_id AND r.venue_id = v.venue_id AND r.exch_ns >= ?4 *"
           " 1000000 WHERE s.engine = ?1 AND s.started_ns <= ?2";
      return q;
    };
    std::string sql = "SELECT MAX(ns) / 1000000 AS ms, id FROM (";
    sql += rows_of("fills", "r.exec_id") + " AND r.exec_id <> ''";
    if (version_ >= 4) {
      sql += " UNION ALL ";
      sql += rows_of("funding", "'" + std::string(kFundingIdPrefix) + "' || r.funding_id") +
             " AND r.funding_id <> ''";
    }
    sql += ") GROUP BY id ORDER BY ms DESC LIMIT " + std::to_string(Recovery::kMaxKnownExecIds + 1);
    std::vector<Stamped> out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_text(st, 1, engine.data(), static_cast<int>(engine.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, started_ns);
    sqlite3_bind_text(st, 3, venue.data(), static_cast<int>(venue.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, since_ms);
    while (sqlite3_step(st) == SQLITE_ROW)
      out.push_back(Stamped{sqlite3_column_int64(st, 0), text(st, 1)});
    sqlite3_finalize(st);
    return out;
  }

  // `rows` of several sessions as one list for fit(): newest first, each id once.
  static void merge(std::vector<Stamped>& rows) {
    std::stable_sort(
        rows.begin(), rows.end(), [](const Stamped& a, const Stamped& b) { return a.t > b.t; });
    std::set<std::string> seen;
    std::erase_if(rows, [&](const Stamped& r) { return !seen.insert(r.id).second; });
    if (rows.size() > Recovery::kMaxKnownExecIds + 1) rows.resize(Recovery::kMaxKnownExecIds + 1);
  }

  // Whether `session` got past its execution replay on its venue `venue`: it recorded a
  // reconciliation that began with the venue's executions complete (schema 6, replayed_seq). A
  // session recorded before that is judged by what such a session does afterwards: it placed an
  // order there (none goes out before the venue has reconciled) or shut down cleanly.
  bool got_past_replay(const ChainSession& session, std::int64_t venue) {
    if (version_ >= 6) {
      sqlite3_stmt* st = nullptr;
      if (sqlite3_prepare_v2(db_,
                             "SELECT replayed_seq FROM session_venues WHERE session_id = ?1 AND"
                             " venue_id = ?2",
                             -1,
                             &st,
                             nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(session.id));
        sqlite3_bind_int64(st, 2, venue);
        const bool row = sqlite3_step(st) == SQLITE_ROW;
        const bool recorded = row && sqlite3_column_type(st, 0) != SQLITE_NULL;
        const std::int64_t seq = recorded ? sqlite3_column_int64(st, 0) : 0;
        sqlite3_finalize(st);
        if (recorded) return seq > 0;
      }
    }
    return session.clean || placed_order(session.id, venue);
  }

  // Recovery::venue_resume, last_trade_ids and the engine-clock fallbacks over `chain`, the
  // sessions of `engine` up to `started_ns`.
  //
  // The ids a replay skips are the ones any of those sessions stored, not the newest one's alone:
  // a session that died seconds after it started holds only what its own replay booked, while
  // the next replay's window still reaches the executions of the sessions before it.
  //
  // Where a replay starts is where the store's record of the venue is known to be whole: up to
  // the newest session that got past its own replay (the anchor). The fills of the sessions after
  // it are known, so they are not booked again, but they do not move the start: such a session
  // died while its replay was still reading, and a fill that reached it live meanwhile is newer
  // than the ones the replay had not got to.
  void resume_points(Recovery& rec,
                     const std::vector<ChainSession>& chain,
                     const std::string& engine,
                     std::int64_t started_ns) {
    const std::string limit = " LIMIT " + std::to_string(Recovery::kMaxKnownExecIds + 1);
    constexpr std::size_t kNone = static_cast<std::size_t>(-1);
    // A venue with no stored fill in any of these sessions: whatever it executed since the newest
    // session that shut down cleanly (its replay at connect saw everything before) is unbooked;
    // with no clean one, since the oldest session.
    std::int64_t from_ns = 0;
    for (const ChainSession& c : chain) {
      from_ns = c.started_ns;
      if (c.clean) break;
    }
    if (from_ns > Recovery::kFallbackOverlapNs)
      rec.unbooked_since_ms = (from_ns - Recovery::kFallbackOverlapNs) / 1'000'000;

    // A session's last stored fill or funding payment of one venue, venue time.
    struct Last {
      std::size_t session = 0;  // index in `chain`
      std::int64_t venue = 0;   // the venue's id in that session
      std::int64_t ms = 0;
    };
    // A session's highest numeric trade id of one symbol of a venue.
    struct Mark {
      std::size_t session = 0;
      std::int64_t venue = 0;
      std::string symbol;
      std::int64_t id = 0;
    };
    // Per venue (venue_key), newest session first; `order` keeps the venues as first met.
    std::map<std::string, std::vector<Last>> lasts;
    std::vector<std::string> order;
    std::map<std::pair<std::string, std::string>, std::vector<Mark>> marks;
    std::vector<std::pair<std::string, std::string>> mark_order;
    std::vector<std::vector<std::string>> names(chain.size());
    std::size_t fallback_session = chain.size();
    for (std::size_t k = 0; k < chain.size(); ++k) {
      const std::uint64_t session = chain[k].id;
      names[k] = venue_names(session);
      const auto name_of = [&](std::int64_t v) {
        return v >= 0 && static_cast<std::size_t>(v) < names[k].size()
                   ? names[k][static_cast<std::size_t>(v)]
                   : std::string();
      };
      if (version_ >= 3) {
        // Schema 4: funding payments are venue events too, and their ids are known like trade
        // ids.
        std::vector<Last> found;
        collect(found,
                version_ >= 4
                    ? "SELECT venue_id, MAX(ns) / 1000000 FROM (SELECT venue_id, exch_ns AS ns"
                      " FROM fills WHERE session_id = ?1 AND exch_ns > 0 UNION ALL SELECT"
                      " venue_id, exch_ns FROM funding WHERE session_id = ?1 AND exch_ns > 0)"
                      " GROUP BY venue_id ORDER BY venue_id"
                    : "SELECT venue_id, MAX(exch_ns) / 1000000 FROM fills WHERE session_id = ?"
                      " AND exch_ns > 0 GROUP BY venue_id ORDER BY venue_id",
                session,
                [k](sqlite3_stmt* s) {
                  return Last{k, sqlite3_column_int64(s, 0), sqlite3_column_int64(s, 1)};
                });
        for (const Last& l : found) {
          const std::string key = venue_key(name_of(l.venue), l.venue);
          std::vector<Last>& of = lasts[key];
          if (of.empty()) order.push_back(key);
          of.push_back(l);
        }
      }
      std::vector<Mark> found;
      collect(found,
              "SELECT venue_id, symbol, MAX(CAST(exec_id AS INTEGER)) FROM fills WHERE"
              " session_id = ? AND exec_id <> '' AND exec_id NOT GLOB '*[^0-9]*'"
              " GROUP BY venue_id, symbol ORDER BY venue_id, symbol",
              session,
              [k](sqlite3_stmt* s) {
                return Mark{k, sqlite3_column_int64(s, 0), text(s, 1), sqlite3_column_int64(s, 2)};
              });
      for (Mark& m : found) {
        std::pair<std::string, std::string> key{venue_key(name_of(m.venue), m.venue), m.symbol};
        std::vector<Mark>& of = marks[key];
        if (of.empty()) mark_order.push_back(key);
        of.push_back(std::move(m));
      }

      if (rec.last_fill_ns != 0) continue;
      std::vector<std::int64_t> last;
      collect(last,
              "SELECT COALESCE(MAX(ts_ns), 0) FROM fills WHERE session_id = ?",
              session,
              [](sqlite3_stmt* s) { return sqlite3_column_int64(s, 0); });
      rec.last_fill_ns = last.empty() ? 0 : last.front();
      if (rec.last_fill_ns > 0) fallback_session = k;
    }

    // The anchor of a venue: the newest session (its index in `chain`) that got past its replay
    // there, among the kMaxSessionEpochs newest. kNone: none of them did; `every` then says that
    // those are all the sessions there are.
    struct Anchor {
      std::size_t session = kNone;
      bool every = false;
    };
    std::map<std::string, Anchor> anchors;
    const auto anchor_of = [&](const std::string& key) -> const Anchor& {
      if (const auto it = anchors.find(key); it != anchors.end()) return it->second;
      Anchor a;
      const std::size_t n = std::min(chain.size(), Recovery::kMaxSessionEpochs);
      a.every = n == chain.size();
      for (std::size_t k = 0; k < n; ++k) {
        std::int64_t venue = -1;
        if (key.front() == '#') {
          if (names[k].empty()) venue = std::strtoll(key.c_str() + 1, nullptr, 10);
        } else if (const auto it = std::find(names[k].begin(), names[k].end(), key);
                   it != names[k].end()) {
          venue = it - names[k].begin();
        }
        if (venue >= 0 && got_past_replay(chain[k], venue)) {
          a.session = k;
          break;
        }
      }
      return anchors.emplace(key, a).first->second;
    };

    for (const std::string& key : order) {
      const std::vector<Last>& of = lasts[key];
      const Anchor& anchor = anchor_of(key);
      Recovery::VenueResume v;
      v.venue_id = static_cast<std::uint8_t>(of.front().venue);
      if (key.front() != '#') v.venue = key;
      // Whole up to the anchor: the latest fill it or a session before it stored. The sessions
      // after it hold what they hold: the earliest of their last fills, if that is earlier.
      std::int64_t whole = 0;
      std::int64_t loose = 0;
      for (const Last& l : of) {
        if (anchor.session != kNone && l.session >= anchor.session) {
          whole = std::max(whole, l.ms);
        } else {
          loose = loose == 0 ? l.ms : std::min(loose, l.ms);
        }
      }
      v.last_fill_ms = whole == 0 ? loose : loose == 0 ? whole : std::min(whole, loose);
      std::int64_t want = v.last_fill_ms - Recovery::kResumeOverlapMs;
      // No session ever got past its replay: the record is whole only up to where they began.
      if (anchor.session == kNone && anchor.every && rec.unbooked_since_ms > 0)
        want = std::min(want, rec.unbooked_since_ms);
      std::vector<Stamped> rows;
      if (!v.venue.empty()) {
        rows = stored_ids(engine, started_ns, v.venue, want);
      } else {
        // Sessions that recorded no venue names: the venue is its id in each of them.
        std::string sql =
            "SELECT ns / 1000000, id FROM (SELECT exch_ns AS ns, exec_id AS id FROM fills WHERE"
            " session_id = ?1 AND venue_id = ?3 AND exch_ns >= ?2 * 1000000 AND exec_id <> ''";
        if (version_ >= 4) {
          sql += " UNION ALL SELECT exch_ns, '" + std::string(kFundingIdPrefix) +
                 "' || funding_id FROM funding WHERE session_id = ?1 AND venue_id = ?3"
                 " AND exch_ns >= ?2 * 1000000 AND funding_id <> ''";
        }
        sql += ") ORDER BY ns DESC" + limit;
        for (const Last& l : of) {
          std::vector<Stamped> part =
              newest(sql, chain[l.session].id, want, static_cast<int>(l.venue));
          rows.insert(rows.end(),
                      std::make_move_iterator(part.begin()),
                      std::make_move_iterator(part.end()));
        }
        merge(rows);
      }
      v.since_ms = fit(rows, want, v.known_exec_ids);
      v.shrunk = v.since_ms != want;
      rec.venue_resume.push_back(std::move(v));
    }

    // Trade ids increase per symbol where they are numbers at all (Binance): the replay goes on
    // after the highest one stored up to the anchor, and the ones the sessions after it stored
    // above that are listed, to be skipped. Without an anchor there is no such id: the symbol
    // replays by time, as the venue does.
    for (const auto& key : mark_order) {
      const std::vector<Mark>& of = marks[key];
      const Anchor& anchor = anchor_of(key.first);
      if (anchor.session == kNone) continue;
      Recovery::TradeIdMark m;
      bool any = false;
      for (const Mark& x : of) {
        if (x.session < anchor.session) continue;
        if (!any) {
          m.venue_id = static_cast<std::uint8_t>(x.venue);
          any = true;
        }
        m.last_id = std::max(m.last_id, x.id);
      }
      if (!any) continue;
      if (key.first.front() != '#') m.venue = key.first;
      m.symbol = key.second;
      for (const Mark& x : of) {
        if (x.session >= anchor.session || x.id <= m.last_id) continue;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_,
                               "SELECT CAST(exec_id AS INTEGER) FROM fills WHERE session_id = ?1"
                               " AND venue_id = ?2 AND symbol = ?3 AND exec_id <> '' AND exec_id"
                               " NOT GLOB '*[^0-9]*' AND CAST(exec_id AS INTEGER) > ?4",
                               -1,
                               &st,
                               nullptr) != SQLITE_OK)
          continue;
        sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(chain[x.session].id));
        sqlite3_bind_int64(st, 2, x.venue);
        sqlite3_bind_text(
            st, 3, x.symbol.data(), static_cast<int>(x.symbol.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, m.last_id);
        while (sqlite3_step(st) == SQLITE_ROW) m.known_after.push_back(sqlite3_column_int64(st, 0));
        sqlite3_finalize(st);
      }
      std::sort(m.known_after.begin(), m.known_after.end());
      m.known_after.erase(std::unique(m.known_after.begin(), m.known_after.end()),
                          m.known_after.end());
      rec.last_trade_ids.push_back(std::move(m));
    }

    if (fallback_session < chain.size()) {
      // The engine clock's ids, from every session that can hold a fill that late: one that had
      // ended (the next one had started) before the ids begin holds none.
      const std::int64_t from = rec.last_fill_ns - Recovery::kFallbackIdsNs;
      std::vector<Stamped> rows;
      for (std::size_t k = fallback_session; k < chain.size(); ++k) {
        if (k > fallback_session && chain[k - 1].started_ns < from - kClockSlackNs) break;
        std::vector<Stamped> part = newest(
            "SELECT ts_ns, exec_id FROM fills WHERE session_id = ?1 AND ts_ns >= ?2"
            " AND exec_id <> '' ORDER BY ts_ns DESC" +
                limit,
            chain[k].id,
            from,
            -1);
        rows.insert(
            rows.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
      }
      merge(rows);
      // The ids reach further back than the start; only a cut inside the start's window moves
      // it.
      const std::int64_t want = rec.last_fill_ns - Recovery::kFallbackOverlapNs;
      rec.fallback_since_ms = std::max(want, fit(rows, want, rec.fallback_exec_ids)) / 1'000'000;
    }
  }

  // Builds a WHERE clause and remembers the values to bind, in order.
  class Where {
   public:
    void engine(const QueryFilter& f) {
      if (f.engine.empty()) return;
      add("engine = ?");
      texts_.push_back(f.engine);
      order_.push_back(true);
    }
    // A table without an `engine` column joins sessions to filter on it.
    void engine_join(const QueryFilter& f, std::string_view alias) {
      if (f.engine.empty()) return;
      add(std::string(alias) + ".session_id IN (SELECT session_id FROM sessions WHERE engine = ?)");
      texts_.push_back(f.engine);
      order_.push_back(true);
    }
    void session(const QueryFilter& f, std::string_view column = "session_id") {
      if (f.session_id == 0) return;
      add(std::string(column) + " = ?");
      ints_.push_back(static_cast<std::int64_t>(f.session_id));
      order_.push_back(false);
    }
    void symbol(const QueryFilter& f, std::string_view column = "symbol") {
      if (f.instrument.empty()) return;
      add(std::string(column) + " = ?");
      texts_.push_back(f.instrument);
      order_.push_back(true);
    }
    // The rows of the symbol and the ones for every instrument (a NULL symbol).
    void symbol_or_all(const QueryFilter& f) {
      if (f.instrument.empty()) return;
      add("(symbol IS NULL OR symbol = ?)");
      texts_.push_back(f.instrument);
      order_.push_back(true);
    }
    // A `day` text column compares directly.
    void day_text(const QueryFilter& f) {
      if (!f.from.empty()) {
        add("day >= ?");
        texts_.push_back(f.from);
        order_.push_back(true);
      }
      if (!f.to.empty()) {
        add("day <= ?");
        texts_.push_back(f.to);
        order_.push_back(true);
      }
    }
    void day_range(const QueryFilter& f) { day_text(f); }
    // A nanosecond column needs the day turned into bounds.
    void days(const QueryFilter& f, std::string_view column) {
      std::int64_t first = 0;
      std::int64_t last = 0;
      if (!f.from.empty() && sqlite::day_bounds(f.from, first, last)) {
        add(std::string(column) + " >= ?");
        ints_.push_back(first);
        order_.push_back(false);
      }
      if (!f.to.empty() && sqlite::day_bounds(f.to, first, last)) {
        add(std::string(column) + " <= ?");
        ints_.push_back(last);
        order_.push_back(false);
      }
    }
    [[nodiscard]] const std::string& text() const noexcept { return where_; }
    void bind(sqlite3_stmt* st) const {
      int n = 0;
      std::size_t ti = 0;
      std::size_t ii = 0;
      for (const bool is_text : order_) {
        ++n;
        if (is_text) {
          const std::string& v = texts_[ti++];
          sqlite3_bind_text(st, n, v.c_str(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
        } else {
          sqlite3_bind_int64(st, n, ints_[ii++]);
        }
      }
    }

    // A clause without a value.
    void raw(const std::string& clause) { add(clause); }
    // A value for a placeholder written into the statement by hand.
    void value(const std::string& v) {
      texts_.push_back(v);
      order_.push_back(true);
    }
    void value(std::int64_t v) {
      ints_.push_back(v);
      order_.push_back(false);
    }
    // Another Where's values after these (its clause text is the caller's to place).
    void append(const Where& o) {
      texts_.insert(texts_.end(), o.texts_.begin(), o.texts_.end());
      ints_.insert(ints_.end(), o.ints_.begin(), o.ints_.end());
      order_.insert(order_.end(), o.order_.begin(), o.order_.end());
    }

   private:
    void add(const std::string& clause) {
      where_ += where_.empty() ? " WHERE " : " AND ";
      where_ += clause;
    }
    std::string where_;
    std::vector<std::string> texts_;
    std::vector<std::int64_t> ints_;
    std::vector<bool> order_;  // true: the next value comes from texts_
  };

  static std::string text(sqlite3_stmt* st, int i) {
    const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
    return p == nullptr ? std::string() : std::string(p);
  }

  static std::string limit(const QueryFilter& f) {
    return f.limit == 0 ? std::string() : " LIMIT " + std::to_string(f.limit);
  }

  // A parameter's value in one scope (instrument empty: every instrument) and where it came from.
  struct ParamState {
    std::string instrument;
    std::string value;
    std::int64_t ts_ns = 0;
    std::string origin;
    std::string source;
  };
  using ParamMapState = std::map<std::pair<std::string, std::string>, ParamState>;

  [[nodiscard]] Result<void, std::string> need_params() const {
    if (version_ < 8)
      return fail(path_ + " predates the parameter history (schema 8): its sessions recorded none");
    return {};
  }

  // The session `q` names, else the newest of q.engine that started by q.at_ns.
  [[nodiscard]] Result<std::uint64_t, std::string> pick_session(const ParamQuery& q) {
    if (q.session_id != 0) return q.session_id;
    std::string sql = "SELECT session_id FROM sessions WHERE 1 = 1";
    if (!q.engine.empty()) sql += " AND engine = ?1";
    if (q.at_ns != 0) sql += q.engine.empty() ? " AND started_ns <= ?1" : " AND started_ns <= ?2";
    sql += " ORDER BY started_ns DESC LIMIT 1";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
      return fail(error_of(db_, sql));
    int n = 0;
    if (!q.engine.empty())
      sqlite3_bind_text(
          st, ++n, q.engine.c_str(), static_cast<int>(q.engine.size()), SQLITE_TRANSIENT);
    if (q.at_ns != 0) sqlite3_bind_int64(st, ++n, q.at_ns);
    std::uint64_t id = 0;
    if (sqlite3_step(st) == SQLITE_ROW)
      id = static_cast<std::uint64_t>(sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);
    if (id == 0)
      return fail(std::string("no session recorded") +
                  (q.engine.empty() ? "" : " for engine '" + q.engine + "'") +
                  (q.at_ns != 0 ? " that started by then" : ""));
    return id;
  }

  // Every parameter's value per scope in `session` at `at_ns` (0: after its last update), or only
  // the starting set. A reset for every instrument replaces what single instruments had.
  [[nodiscard]] Result<ParamMapState, std::string> param_state(std::uint64_t session,
                                                               std::int64_t at_ns,
                                                               bool initial_only) {
    if (auto r = need_params(); !r) return fail(r.error());
    std::string sql = std::string("SELECT name, symbol, value, ts_ns, origin, source, ") +
                      (version_ >= 13 ? "reset" : "NULL") +
                      " FROM param_history"
                      " WHERE session_id = ?1";
    if (initial_only) sql += " AND seq = 0";
    if (at_ns != 0) sql += " AND ts_ns <= ?2";
    sql += " ORDER BY seq";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
      return fail(error_of(db_, sql));
    sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(session));
    if (at_ns != 0) sqlite3_bind_int64(st, 2, at_ns);
    ParamMapState out;
    const auto text = [&](int i) {
      const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
      return p == nullptr ? std::string() : std::string(p);
    };
    int rc = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      ParamState v;
      const std::string name = text(0);
      v.instrument = text(1);
      v.value = text(2);
      v.ts_ns = sqlite3_column_int64(st, 3);
      v.origin = text(4);
      v.source = text(5);
      // NULL: recorded before schema 13, when every update for every instrument was a reset.
      const bool reset =
          sqlite3_column_type(st, 6) == SQLITE_NULL || sqlite3_column_int(st, 6) != 0;
      if (v.instrument.empty() && reset)
        std::erase_if(out, [&](const auto& e) { return e.first.first == name; });
      if (!v.instrument.empty() && reset) {
        out.erase({name, v.instrument});
        continue;
      }
      out[{name, v.instrument}] = std::move(v);
    }
    const bool ok = rc == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return fail(error_of(db_, "parameter history"));
    return out;
  }

  Result<Rows, std::string> query(const std::string& sql, const Where& w) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
      return fail(error_of(db_, sql));
    w.bind(st);
    Rows out;
    const int ncol = sqlite3_column_count(st);
    out.columns.reserve(static_cast<std::size_t>(ncol));
    for (int i = 0; i < ncol; ++i) {
      std::string name = sqlite3_column_name(st, i);
      if (is_raw(name)) name.resize(name.size() - kRawSuffix.size());
      if (name.size() > 3 && name.substr(name.size() - 3) == "_ns") name.resize(name.size() - 3);
      out.columns.push_back(std::move(name));
    }
    int rc = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      std::vector<std::string> row;
      row.reserve(static_cast<std::size_t>(ncol));
      for (int i = 0; i < ncol; ++i) row.push_back(cell(st, i, sqlite3_column_name(st, i)));
      out.rows.push_back(std::move(row));
    }
    const bool ok = rc == SQLITE_DONE;
    const std::string err = ok ? std::string() : error_of(db_, "query");
    sqlite3_finalize(st);
    if (!ok) return fail(err);
    return out;
  }

  template <class T, class F>
  void collect(std::vector<T>& out, const char* sql, std::uint64_t session, F&& fmt) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, static_cast<std::int64_t>(session));
    while (sqlite3_step(st) == SQLITE_ROW) out.push_back(fmt(st));
    sqlite3_finalize(st);
  }
  sqlite3* db_ = nullptr;
  std::string path_;
  int version_ = 0;
};

}  // namespace

std::unique_ptr<Reader> make_sqlite_reader() {
  return std::make_unique<SqliteReader>();
}

}  // namespace fastmm::store
