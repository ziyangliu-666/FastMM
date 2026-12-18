// run_backtest / sweep / BacktestResult / inspect_journal bindings (8.5).
//
// Data input: None (the config's source), "synthetic", a .fmj / .csv path, or a dict of numpy
// columns wrapped by ArraySource without copying. Dtypes must match exactly and arrays must be
// 1-D, C-contiguous, aligned and native byte order; nothing is cast or copied silently.
// Result columns are exposed as read-only numpy views whose base capsule owns a
// shared_ptr<BacktestResult>, so they outlive the Python result object.
#include "bind_common.hpp"
#include "result_state.hpp"

#include "fastmm/backtest/array_source.hpp"
#include "fastmm/backtest/backtest_runner.hpp"
#include "fastmm/backtest/data_registry.hpp"
#include "fastmm/backtest/data_source.hpp"
#include "fastmm/backtest/journal_source.hpp"
#include "fastmm/backtest/replay.hpp"
#include "fastmm/backtest/result.hpp"
#include "fastmm/backtest/shadow.hpp"
#include "fastmm/backtest/sweep.hpp"
#include "fastmm/backtest/synthetic_source.hpp"
#include "fastmm/core/reject_counters.hpp"

#include <pybind11/stl.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace fastmm::py_bind {

namespace {

using bt::BacktestConfig;
using bt::BacktestResult;
using ResultPtr = std::shared_ptr<BacktestResult>;

constexpr double kScale = 1e8;

// ---- result views --------------------------------------------------------------------------

py::dict fills_dict(const ResultPtr& r) {
  const bt::FillRows& f = r->fills;
  py::dict d;
  d["ts"] = readonly_column(r, f.ts);
  d["instrument"] = readonly_column(r, f.instrument);
  d["side"] = readonly_column(r, f.side);
  d["price"] = readonly_column(r, f.price);
  d["qty"] = readonly_column(r, f.qty);
  d["fee"] = readonly_column(r, f.fee);
  d["cl_ord_id"] = readonly_column(r, f.cl_ord_id);
  d["liquidity"] = readonly_column(r, f.liquidity);
  d["mid"] = readonly_column(r, f.mid);
  d["best_bid"] = readonly_column(r, f.best_bid);
  d["best_ask"] = readonly_column(r, f.best_ask);
  d["queue_ahead"] = readonly_column(r, f.queue_ahead);
  for (std::size_t j = 0; j < f.markout_horizon_ns.size() && j < f.markout_mid.size(); ++j)
    d[py::str("markout_mid_" + std::to_string(f.markout_horizon_ns[j]) + "ns")] =
        readonly_column(r, f.markout_mid[j]);
  return d;
}

py::dict markout_bucket(const bt::MarkoutBucket& b) {
  py::dict d;
  d["markout"] = b.markout_quote();
  d["markout_bps"] = b.markout_bps();
  d["capture"] = b.capture_quote();
  d["capture_bps"] = b.capture_bps();
  d["adverse_selection"] = b.adverse_selection_quote();
  d["adverse_selection_bps"] = b.adverse_selection_bps();
  d["notional"] = b.notional();
  d["fills"] = b.fills;
  return d;
}

py::list markouts_list(const bt::Metrics& m) {
  py::list out;
  for (const bt::MarkoutHorizon& h : m.markouts) {
    py::dict d;
    d["horizon_ns"] = h.horizon_ns;
    d["label"] = h.label();
    d["excluded_fills"] = h.excluded_fills;
    d["excluded_past_end"] = h.excluded_past_end;
    d["excluded_no_mid"] = h.excluded_no_mid;
    d["total"] = markout_bucket(h.total);
    d["buy"] = markout_bucket(h.buy);
    d["sell"] = markout_bucket(h.sell);
    d["maker"] = markout_bucket(h.maker);
    d["taker"] = markout_bucket(h.taker);
    py::list per;
    for (const bt::MarkoutBucket& b : h.instrument) per.append(markout_bucket(b));
    d["instrument"] = per;
    out.append(d);
  }
  return out;
}

py::dict equity_dict(const ResultPtr& r) {
  const bt::EquityRows& e = r->equity;
  py::dict d;
  d["ts"] = readonly_column(r, e.ts);
  d["realized"] = readonly_column(r, e.realized);
  d["unrealized"] = readonly_column(r, e.unrealized);
  d["fees"] = readonly_column(r, e.fees);
  d["position"] = readonly_column(r, e.position);
  d["mid"] = readonly_column(r, e.mid);
  d["quoted"] = readonly_column(r, e.quoted);
  return d;
}

py::list equity_by_instrument(const ResultPtr& r) {
  py::list out;
  for (const bt::InstrumentEquityRows& e : r->equity.by_instrument) {
    py::dict d;
    d["pnl"] = readonly_column(r, e.pnl);
    d["position"] = readonly_column(r, e.position);
    d["mid"] = readonly_column(r, e.mid);
    d["quoted"] = readonly_column(r, e.quoted);
    out.append(d);
  }
  return out;
}

py::dict orders_dict(const ResultPtr& r) {
  const bt::OrderRows& o = r->orders;
  py::dict d;
  d["ts"] = readonly_column(r, o.ts);
  d["venue_ts"] = readonly_column(r, o.venue_ts);
  d["trigger_ts"] = readonly_column(r, o.trigger_ts);
  d["cl_ord_id"] = readonly_column(r, o.cl_ord_id);
  d["instrument"] = readonly_column(r, o.instrument);
  d["side"] = readonly_column(r, o.side);
  d["price"] = readonly_column(r, o.price);
  d["qty"] = readonly_column(r, o.qty);
  d["kind"] = readonly_column(r, o.kind);
  d["type"] = readonly_column(r, o.type);
  return d;
}

py::dict metrics_dict(const bt::Metrics& x) {
  py::dict d;
  d["net_pnl"] = x.net_pnl;
  d["realized_pnl"] = x.realized_pnl;
  d["unrealized_pnl"] = x.unrealized_pnl;
  d["fees"] = x.fees;
  d["final_position"] = x.final_position;
  d["sharpe_bar"] = x.sharpe_bar;
  d["sharpe_annualized"] = x.sharpe_annualized;
  d["max_drawdown"] = x.max_drawdown;
  d["max_drawdown_pct"] = x.max_drawdown_pct;
  d["fills"] = x.fills;
  d["maker_fills"] = x.maker_fills;
  d["taker_fills"] = x.taker_fills;
  d["orders"] = x.orders;
  d["cancels"] = x.cancels;
  d["replaces"] = x.replaces;
  d["rejects"] = x.rejects;
  d["fill_ratio"] = x.fill_ratio;
  d["spread_captured_bps"] = x.spread_captured_bps;
  d["volume_base"] = x.volume_base;
  d["volume_quote"] = x.volume_quote;
  d["inventory_mean"] = x.inventory_mean;
  d["inventory_abs_mean"] = x.inventory_abs_mean;
  d["inventory_max"] = x.inventory_max;
  d["quote_uptime"] = x.quote_uptime;
  d["bars"] = x.bars;
  d["duration_s"] = x.duration_s;
  d["virtual_tick_to_order_p50_ns"] = x.virtual_tick_to_order_p50_ns;
  d["virtual_tick_to_order_p99_ns"] = x.virtual_tick_to_order_p99_ns;
  d["wall_tick_to_order_p50_ns"] = x.wall_tick_to_order_p50_ns;
  d["wall_tick_to_order_p99_ns"] = x.wall_tick_to_order_p99_ns;
  d["spread_capture"] = x.decomposition.spread_capture;
  d["spread_capture_bps"] = x.decomposition.spread_capture_bps;
  d["mid_drift"] = x.decomposition.mid_drift;
  d["fees_paid"] = x.decomposition.fees_paid;
  d["rebates_received"] = x.decomposition.rebates_received;
  d["decomposition_net"] = x.decomposition.net;
  d["decomposition_residual"] = x.decomposition.residual;
  d["traded_notional"] = x.decomposition.notional;
  d["capture_notional"] = x.decomposition.capture_notional;
  d["capture_fills"] = x.decomposition.capture_fills;
  d["realized_spread_bps"] = x.fill_quality.realized_spread_bps;
  d["realized_spread_quote"] = x.fill_quality.realized_spread_quote;
  d["at_touch_share"] = x.fill_quality.at_touch_share;
  d["inside_touch_share"] = x.fill_quality.inside_touch_share;
  d["behind_touch_share"] = x.fill_quality.behind_touch_share;
  d["through_touch_share"] = x.fill_quality.through_touch_share;
  d["time_to_fill_p50_ns"] = x.fill_quality.time_to_fill_p50_ns;
  d["time_to_fill_p90_ns"] = x.fill_quality.time_to_fill_p90_ns;
  d["time_to_fill_p99_ns"] = x.fill_quality.time_to_fill_p99_ns;
  d["fill_rate_per_quote"] = x.fill_quality.fill_rate_per_quote;
  d["quotes_placed"] = x.fill_quality.quotes_placed;
  d["quotes_filled"] = x.fill_quality.quotes_filled;
  d["queue_position_known"] = x.fill_quality.queue_position_known;
  d["queue_ahead_mean"] = x.fill_quality.queue_ahead_mean;
  d["queue_ahead_p50"] = x.fill_quality.queue_ahead_p50;
  d["queue_ahead_p90"] = x.fill_quality.queue_ahead_p90;
  return d;
}

double raw_to_float(std::int64_t raw) noexcept {
  return static_cast<double>(raw) / kScale;
}

py::dict engine_dict(const RunnerStats& s) {
  py::dict d;
  d["events"] = s.events;
  d["book_updates"] = s.book_updates;
  d["orders_sent"] = s.orders_sent;
  d["cancels_sent"] = s.cancels_sent;
  d["replaces_sent"] = s.replaces_sent;
  d["fills"] = s.fills;
  d["risk_rejects"] = s.risk_rejects;
  py::dict by_reason;
  for (const auto& [reason, n] : nonzero_rejects(s.risk_rejects_by_reason))
    by_reason[py::str(std::string(to_string(reason)))] = n;
  d["risk_rejects_by_reason"] = by_reason;
  d["journal_overflows"] = s.journal_overflows;
  d["transport_full"] = s.transport_full;
  d["timers_fired"] = s.timers_fired;
  d["checkpoints"] = s.checkpoints;
  d["checkpoints_skipped"] = s.checkpoints_skipped;
  d["checkpoint_bytes"] = s.checkpoint_bytes;
  d["home_unavailable"] = s.home_unavailable;
  d["home_spills"] = s.home_spills;
  d["realized_pnl"] = raw_to_float(s.realized_pnl_raw);
  d["unrealized_pnl"] = raw_to_float(s.unrealized_pnl_raw);
  d["fees"] = raw_to_float(s.fees_raw);
  d["tick_to_trade_p50_ns"] = s.tick_to_trade_p50_ns;
  d["tick_to_trade_p99_ns"] = s.tick_to_trade_p99_ns;
  return d;
}

py::dict transport_dict(const sim::SimTransportStats& s) {
  py::dict d;
  d["orders_sent"] = s.orders_sent;
  d["cancels_sent"] = s.cancels_sent;
  d["replaces_sent"] = s.replaces_sent;
  d["dropped"] = s.dropped;
  d["scheduler_full"] = s.scheduler_full;
  d["wire_full"] = s.wire_full;
  d["acks"] = s.acks;
  d["rejects"] = s.rejects;
  d["rejects_post_only"] = s.rejects_post_only;
  d["rejects_level_full"] = s.rejects_level_full;
  d["rejects_invalid"] = s.rejects_invalid;
  d["rejects_duplicate"] = s.rejects_duplicate;
  d["rejects_balance"] = s.rejects_balance;
  d["rejects_rate_limit"] = s.rejects_rate_limit;
  d["rejects_other"] = s.rejects_other;
  d["fills"] = s.fills;
  d["cross_fills"] = s.cross_fills;
  d["l3_events"] = s.l3_events;
  d["l3_unknown"] = s.l3_unknown;
  d["cancel_acks"] = s.cancel_acks;
  d["cancel_rejects"] = s.cancel_rejects;
  d["expired"] = s.expired;
  d["md_forwarded"] = s.md_forwarded;
  d["md_delivered"] = s.md_delivered;
  d["own_levels"] = s.own_levels;
  d["own_tickers"] = s.own_tickers;
  d["order_events_delivered"] = s.order_events_delivered;
  d["fees_charged"] = raw_to_float(s.fees_charged.raw);
  return d;
}

py::dict string_map(const ParamMap& m) {
  py::dict d;
  for (const auto& [k, v] : m) d[py::str(k)] = py::str(v);
  return d;
}

// ---- data input ----------------------------------------------------------------------------

struct DataSpec {
  enum class Kind : std::uint8_t { Config, Path, Arrays };
  Kind kind = Kind::Config;
  std::string path;              // Kind::Path: "synthetic", *.fmj or *.csv
  std::vector<py::object> keep;  // Kind::Arrays: owners of the column buffers
  bt::ArrayColumns cols;
  // A walk-forward fold (fastmm._core._TimeSlice): the data from slice_start to slice_end, the
  // synthetic market as a stream.
  bool sliced = false;
  Timestamp slice_start{};
  Timestamp slice_end{};
};

// The data of one walk-forward fold: `data` from start_ns to end_ns (bt::fold_source).
struct TimeSlice {
  py::object data;
  std::int64_t start_ns = 0;
  std::int64_t end_ns = 0;
};

std::string dtype_name(const py::array& a) {
  return py::str(a.dtype()).cast<std::string>();
}

bool is_dtype(const py::array& a, const py::dtype& want) {
  return a.dtype().equal(want);
}

// Validates everything but the dtype: ndim, layout, alignment, byte order.
py::array checked_array(const py::dict& d, const char* key) {
  py::object v = d[key];
  if (!py::isinstance<py::array>(v)) {
    throw py::type_error("data['" + std::string(key) + "'] must be a numpy.ndarray, got " +
                         py::str(py::type::handle_of(v).attr("__name__")).cast<std::string>());
  }
  auto a = py::reinterpret_borrow<py::array>(v);
  if (a.ndim() != 1) {
    throw py::value_error("data['" + std::string(key) + "'] must be 1-D, got ndim " +
                          std::to_string(a.ndim()));
  }
  const int flags = a.flags();
  if ((flags & py::array::c_style) == 0) {
    throw py::value_error("data['" + std::string(key) +
                          "'] must be C-contiguous (no strided views); pass "
                          "numpy.ascontiguousarray(...) to copy explicitly");
  }
  if ((flags & py::detail::npy_api::NPY_ARRAY_ALIGNED_) == 0) {
    throw py::value_error("data['" + std::string(key) + "'] is not aligned; copy it explicitly");
  }
  return a;
}

template <class T>
std::span<const T> as_span(const py::array& a) {
  return {static_cast<const T*>(a.data()), static_cast<std::size_t>(a.size())};
}

template <class T>
std::span<const T> exact_column(const py::dict& d, const char* key, DataSpec& spec) {
  py::array a = checked_array(d, key);
  if (!is_dtype(a, py::dtype::of<T>())) {
    throw py::type_error("data['" + std::string(key) + "'] must have dtype " +
                         py::str(py::dtype::of<T>()).cast<std::string>() + ", got " +
                         dtype_name(a) + " (no implicit casts; use .astype() explicitly)");
  }
  spec.keep.push_back(a);
  return as_span<T>(a);
}

// price / qty: int64 raw 1e-8 or float64.
void fixed_column(const py::dict& d,
                  const char* key,
                  DataSpec& spec,
                  std::span<const std::int64_t>& raw,
                  std::span<const double>& f64) {
  py::array a = checked_array(d, key);
  if (is_dtype(a, py::dtype::of<std::int64_t>())) {
    raw = as_span<std::int64_t>(a);
  } else if (is_dtype(a, py::dtype::of<double>())) {
    f64 = as_span<double>(a);
  } else {
    throw py::type_error("data['" + std::string(key) +
                         "'] must have dtype int64 (raw 1e-8 fixed point) or float64, got " +
                         dtype_name(a) + " (no implicit casts; use .astype() explicitly)");
  }
  spec.keep.push_back(a);
}

DataSpec parse_data(const py::object& data) {
  DataSpec spec;
  if (data.is_none()) return spec;
  if (py::isinstance<TimeSlice>(data)) {
    const auto& slice = data.cast<const TimeSlice&>();
    if (py::isinstance<TimeSlice>(slice.data)) throw py::value_error("data: a slice of a slice");
    spec = parse_data(slice.data);
    spec.sliced = true;
    spec.slice_start = Timestamp{slice.start_ns};
    spec.slice_end = Timestamp{slice.end_ns};
    return spec;
  }
  if (py::isinstance<py::dict>(data)) {
    auto d = py::reinterpret_borrow<py::dict>(data);
    static constexpr const char* kKeys[] = {"ts", "type", "inst", "side", "price", "qty", "seq"};
    for (const auto& item : d) {
      const std::string k = py::str(item.first).cast<std::string>();
      bool known = false;
      for (const char* want : kKeys) known = known || k == want;
      if (!known) {
        throw py::value_error("data: unknown column '" + k +
                              "' (expected ts, type, inst, side, price, qty and optional seq)");
      }
    }
    for (const char* req : {"ts", "type", "inst", "side", "price", "qty"}) {
      if (!d.contains(req))
        throw py::value_error("data: missing required column '" + std::string(req) + "'");
    }
    spec.kind = DataSpec::Kind::Arrays;
    spec.cols.ts = exact_column<std::int64_t>(d, "ts", spec);
    spec.cols.type = exact_column<std::uint8_t>(d, "type", spec);
    spec.cols.inst = exact_column<std::uint32_t>(d, "inst", spec);
    spec.cols.side = exact_column<std::int8_t>(d, "side", spec);
    fixed_column(d, "price", spec, spec.cols.price_i64, spec.cols.price_f64);
    fixed_column(d, "qty", spec, spec.cols.qty_i64, spec.cols.qty_f64);
    if (d.contains("seq")) spec.cols.seq = exact_column<std::uint64_t>(d, "seq", spec);
    if (const std::string err = spec.cols.validate(); !err.empty())
      throw py::value_error("data: " + err);
    return spec;
  }
  if (py::isinstance<py::str>(data) || py::hasattr(data, "__fspath__")) {
    spec.kind = DataSpec::Kind::Path;
    spec.path = fspath(data);
    return spec;
  }
  if (py::isinstance<py::list>(data) || py::isinstance<py::tuple>(data)) {
    // Several sources (one per venue), merged by event time: open_data() of "a; b".
    spec.kind = DataSpec::Kind::Path;
    for (const auto& item : data) {
      if (!py::isinstance<py::str>(item) && !py::hasattr(item, "__fspath__"))
        throw py::type_error("data: a list must hold source specs or paths");
      const std::string one = fspath(item);
      if (one.find(';') != std::string::npos)
        throw py::value_error("data: '" + one + "' contains ';'");
      spec.path += (spec.path.empty() ? "" : "; ") + one;
    }
    if (spec.path.empty()) throw py::value_error("data: empty list");
    return spec;
  }
  throw py::type_error(
      "data must be None, a '<source>:<args>' spec, a .fmj/.csv path or a dict of numpy arrays");
}

std::unique_ptr<bt::MdSource> open_whole(const DataSpec& spec, const BacktestConfig& cfg) {
  switch (spec.kind) {
    case DataSpec::Kind::Config:
      return bt::open_source(cfg);
    case DataSpec::Kind::Path:
      return bt::open_data(spec.path, &cfg.instruments);
    case DataSpec::Kind::Arrays:
      return std::make_unique<bt::ArraySource>(spec.cols);
  }
  return nullptr;
}

// Runs without the GIL: touches only C++ state and the (kept-alive) column buffers. A sliced
// spec opens the fold's cursor; `cfg` must outlive it (the synthetic stream reads it).
std::unique_ptr<bt::MdSource> open_spec(const DataSpec& spec, const BacktestConfig& cfg) {
  std::unique_ptr<bt::MdSource> whole = open_whole(spec, cfg);
  if (!spec.sliced) return whole;
  return bt::fold_source(cfg, std::move(whole), spec.slice_start, spec.slice_end);
}

// Events in time order, merged into a run's market data by _run_strategy: BalanceMsg (the
// simulator reports no balances; tests of on_balance and ctx.balance feed them this way) and
// PerpStateMsg (a venue's mark and funding, for on_perp_state and ctx.mark / ctx.funding).
template <class M>
class ListSource final : public bt::MdSource {
 public:
  explicit ListSource(std::vector<M> msgs) : msgs_(std::move(msgs)) {}
  const EventHeader* next() override { return at_ < msgs_.size() ? &msgs_[at_++].hdr : nullptr; }
  void reset() override { at_ = 0; }
  [[nodiscard]] Timestamp start_ts() const override {
    return msgs_.empty() ? Timestamp{} : msgs_.front().hdr.exch_ts;
  }

 private:
  std::vector<M> msgs_;
  std::size_t at_ = 0;
};

// (ts_ns, inst, mark, index, funding_rate, funding_interval_s, next_funding_ns) tuples; a field
// that is None is not carried.
std::vector<PerpStateMsg> parse_perp_states(const py::object& rows) {
  std::vector<PerpStateMsg> out;
  if (rows.is_none()) return out;
  for (const py::handle row : rows) {
    const auto t = row.cast<std::tuple<std::int64_t,
                                       std::uint32_t,
                                       std::optional<double>,
                                       std::optional<double>,
                                       std::optional<double>,
                                       double,
                                       std::int64_t>>();
    PerpStateMsg m{};
    init_header(m, EventType::PerpState, InstrumentId{std::get<1>(t)}, VenueId{});
    m.hdr.exch_ts = m.hdr.recv_ts = Timestamp{std::get<0>(t)};
    if (const auto& mark = std::get<2>(t)) {
      m.mark_price = Price::from_double(*mark);
      m.fields |= PerpStateMsg::kMark;
    }
    if (const auto& index = std::get<3>(t)) {
      m.index_price = Price::from_double(*index);
      m.fields |= PerpStateMsg::kIndex;
    }
    if (const auto& rate = std::get<4>(t)) {
      m.funding_rate = *rate;
      m.funding_interval = Duration{static_cast<std::int64_t>(std::get<5>(t) * 1e9)};
      m.next_funding = Timestamp{std::get<6>(t)};
      m.fields |= PerpStateMsg::kFunding;
    }
    if (!out.empty() && m.hdr.exch_ts < out.back().hdr.exch_ts)
      throw py::value_error("perp_states: rows must be in time order");
    out.push_back(m);
  }
  return out;
}

// (ts_ns, venue, asset, free, locked, total, equity, maintenance, flags) tuples, amounts as floats.
std::vector<BalanceMsg> parse_balances(const py::object& rows) {
  std::vector<BalanceMsg> out;
  if (rows.is_none()) return out;
  for (const py::handle row : rows) {
    const auto t = row.cast<std::tuple<std::int64_t,
                                       std::uint8_t,
                                       std::string,
                                       double,
                                       double,
                                       double,
                                       double,
                                       double,
                                       std::uint8_t>>();
    BalanceMsg m{};
    init_header(m, EventType::Balance, InstrumentId{}, VenueId{std::get<1>(t)});
    m.hdr.exch_ts = m.hdr.recv_ts = Timestamp{std::get<0>(t)};
    m.asset = FixedString<8>(std::get<2>(t));
    m.free = Notional::from_double(std::get<3>(t));
    m.locked = Notional::from_double(std::get<4>(t));
    m.total = Notional::from_double(std::get<5>(t));
    m.equity = Notional::from_double(std::get<6>(t));
    m.maintenance = Notional::from_double(std::get<7>(t));
    m.flags = std::get<8>(t);
    if (!out.empty() && m.hdr.exch_ts < out.back().hdr.exch_ts)
      throw py::value_error("balances: rows must be in time order");
    out.push_back(m);
  }
  return out;
}

std::string resolve_strategy(const BacktestConfig& cfg, const std::optional<std::string>& s) {
  std::string name = s ? *s : cfg.strategy;
  if (name.empty()) {
    throw py::value_error(
        "no strategy: set config.strategy or pass strategy=... (see fastmm.strategies())");
  }
  return name;
}

// A sweep's points as strings: a grid {name: [values]} expanded, or a list of points
// [{name: value}]. The keys in grid order (of a list, as they first appear) and the caller's
// original values per (key, string form), so the returned dicts keep the types the caller used
// (floats stay floats).
struct PyGrid {
  std::vector<std::string> keys;
  bt::SweepPoints points;
  std::map<std::string, std::map<std::string, py::object>> originals;
};

constexpr const char* kGridForms =
    "grid must be a dict {name: [values]} (every combination) or a list of points "
    "[{name: value}]";

PyGrid parse_grid(const py::object& grid) {
  PyGrid out;
  const auto value = [&](const std::string& key, py::handle v) {
    std::string s = param_value_string(v);
    out.originals[key].emplace(s, py::reinterpret_borrow<py::object>(v));
    if (std::find(out.keys.begin(), out.keys.end(), key) == out.keys.end()) out.keys.push_back(key);
    return s;
  };
  if (py::isinstance<py::dict>(grid)) {
    bt::ParamGrid g;
    for (const auto& [k, values] : grid.cast<py::dict>()) {
      const std::string key = py::str(k).cast<std::string>();
      if (py::isinstance<py::str>(values) || !py::isinstance<py::iterable>(values)) {
        throw py::type_error("grid['" + key + "'] must be a list of values");
      }
      std::vector<std::string> strs;
      for (const auto& v : values) strs.push_back(value(key, v));
      if (strs.empty()) throw py::value_error("grid['" + key + "'] is empty");
      g.emplace_back(key, std::move(strs));
    }
    out.points = bt::expand_grid(g);
    return out;
  }
  if (py::isinstance<py::str>(grid) || !py::isinstance<py::iterable>(grid))
    throw py::type_error(kGridForms);
  for (const auto& item : grid) {
    if (!py::isinstance<py::dict>(item)) throw py::type_error(kGridForms);
    ParamMap point;
    for (const auto& [k, v] : item.cast<py::dict>()) {
      const std::string key = py::str(k).cast<std::string>();
      point[key] = value(key, v);
    }
    out.points.push_back(std::move(point));
  }
  if (out.points.empty()) throw py::value_error("grid: the list of points is empty");
  return out;
}

py::dict grid_params(const PyGrid& g, const ParamMap& p) {
  py::dict params;
  for (const std::string& k : g.keys) {
    const auto it = p.find(k);
    if (it == p.end()) continue;
    params[py::str(k)] = g.originals.at(k).at(it->second);
  }
  return params;
}

// Keeps a point's metrics, counts and markouts, not its fills, equity bars and orders
// (summary_only).
const bt::ResultHook kSummaryOnly = [](std::size_t, BacktestResult& r) {
  r.fills = {};
  r.equity = {};
  r.orders = {};
};

// Scores a walk-forward by a Python callable of a BacktestResult: `results` holds each fold's
// result objects, in the order of rep's points.
void score_by_callable(bt::WalkForwardReport& rep,
                       const py::function& fn,
                       const py::list& results) {
  std::map<const BacktestResult*, double> scores;
  for (std::size_t f = 0; f < rep.folds.size(); ++f) {
    const auto fold = results[f].cast<py::list>();
    for (std::size_t i = 0; i < rep.folds[f].points.size(); ++i)
      scores[&rep.folds[f].points[i].result] = fn(fold[i]).cast<double>();
  }
  bt::score_walk_forward(rep, [&](const BacktestResult& r) { return scores.at(&r); });
}

std::string metric_name(const py::object& metric) {
  if (py::isinstance<py::str>(metric)) return metric.cast<std::string>();
  if (!PyCallable_Check(metric.ptr()))
    throw py::type_error("metric must be the name of a metric or a callable of a BacktestResult");
  return py::str(py::getattr(metric, "__name__", py::str("metric"))).cast<std::string>();
}

py::list sweep_points(const PyGrid& g, std::vector<bt::SweepPoint>& points) {
  py::list out;
  for (bt::SweepPoint& p : points) {
    out.append(py::make_tuple(grid_params(g, p.params),
                              std::make_shared<BacktestResult>(std::move(p.result))));
  }
  return out;
}

// The dict fastmm.walk_forward returns. `points`, when given, holds each fold's
// [(params, BacktestResult)] list already (results the caller owns); otherwise the results move
// out of `rep`.
py::dict report_dict(const PyGrid& g, bt::WalkForwardReport& rep, const py::list* points) {
  py::list out_folds;
  for (std::size_t i = 0; i < rep.folds.size(); ++i) {
    bt::WalkForwardFold& f = rep.folds[i];
    py::dict d;
    d["start_ts"] = f.start_ts;
    d["end_ts"] = f.end_ts;
    d["best"] = f.points.empty() ? py::object(py::none())
                                 : py::object(grid_params(g, f.points[f.best].params));
    d["chosen"] = i == 0 || f.points.empty()
                      ? py::object(py::none())
                      : py::object(grid_params(g, f.points[f.chosen].params));
    d["in_sample"] = f.in_sample;
    d["out_of_sample"] = f.out_of_sample;
    d["hindsight"] = f.scores.empty() ? f.hindsight : f.scores[f.best];
    d["scores"] = f.scores;
    d["points"] =
        points != nullptr ? py::object((*points)[i]) : py::object(sweep_points(g, f.points));
    out_folds.append(d);
  }
  py::dict out;
  out["metric"] = rep.metric;
  out["folds"] = out_folds;
  out["mean_in_sample"] = rep.mean_in_sample;
  out["mean_out_of_sample"] = rep.mean_out_of_sample;
  out["mean_hindsight"] = rep.mean_hindsight;
  out["choice_changes"] = rep.choice_changes;
  out["table"] = rep.table();
  return out;
}

// Calls body(factory) with the GIL released; the factory opens `spec` once per sweep worker
// (empty for the synthetic market).
template <class Body>
void with_source_factory(const DataSpec& spec, const BacktestConfig& cfg, Body&& body) {
  py::gil_scoped_release release;
  // Open once up front: unreadable files raise here, before any worker starts (a throwing
  // factory would otherwise take down a worker thread).
  const bool has_source = open_spec(spec, cfg) != nullptr;
  std::mutex mu;
  std::exception_ptr factory_error;
  bt::SourceFactory factory;
  if (has_source) {
    factory = [&]() -> std::unique_ptr<bt::MdSource> {
      try {
        return open_spec(spec, cfg);
      } catch (...) {
        const std::lock_guard<std::mutex> lock(mu);
        if (!factory_error) factory_error = std::current_exception();
        return nullptr;
      }
    };
  }
  body(factory);
  if (factory_error) std::rethrow_exception(factory_error);
}

}  // namespace

void with_sources(const py::object& data,
                  const BacktestConfig& cfg,
                  const std::function<void(const bt::SourceFactory&)>& body) {
  const DataSpec spec = parse_data(data);
  with_source_factory(spec, cfg, [&](const bt::SourceFactory& factory) {
    if (factory) {
      body(factory);
      return;
    }
    body([&]() -> std::unique_ptr<bt::MdSource> {
      return std::make_unique<bt::SyntheticSource>(bt::synthetic_source_config(cfg));
    });
  });
}

std::unique_ptr<sim::MdSource> open_md_source(const py::object& data,
                                              const InstrumentTable* instruments,
                                              std::vector<py::object>& keep) {
  if (data.is_none()) {
    throw py::value_error(
        "data must be a '<source>:<args>' spec, a .fmj/.csv path or a dict of numpy arrays");
  }
  DataSpec spec = parse_data(data);
  if (spec.sliced) throw py::value_error("data: a walk-forward fold is not accepted here");
  keep = std::move(spec.keep);  // the column spans point into these buffers
  if (spec.kind == DataSpec::Kind::Arrays) return std::make_unique<bt::ArraySource>(spec.cols);
  return bt::open_data(spec.path, instruments);
}

void bind_backtest(py::module_& m) {
  py::class_<BacktestResult, std::shared_ptr<BacktestResult>>(
      m,
      "BacktestResult",
      "Outcome of one backtest. fills / equity / orders are dicts of read-only numpy views "
      "over the C++ vectors (prices, quantities, fees and PnL are raw int64 with a 1e-8 "
      "scale); to_pandas() converts them.")
      .def_readonly("strategy", &BacktestResult::strategy)
      .def_readonly("seed", &BacktestResult::seed)
      .def_readonly("instruments",
                    &BacktestResult::instruments,
                    "Each instrument as 'venue:symbol', indexed by instrument id.")
      .def_property_readonly(
          "params",
          [](const BacktestResult& r) { return string_map(r.params); },
          "Strategy parameters of the run as {name: str}.")
      .def_readonly("outbound_sha256",
                    &BacktestResult::outbound_sha256,
                    "SHA-256 of every message the engine sent (determinism fingerprint).")
      .def_readonly("outbound_messages", &BacktestResult::outbound_messages)
      .def_readonly(
          "md_events", &BacktestResult::md_events, "Market-data messages delivered to the engine.")
      .def_readonly("md_reordered",
                    &BacktestResult::md_reordered,
                    "Recorded events the simulated venue took ahead of one recorded before them.")
      .def_readonly("md_late",
                    &BacktestResult::md_late,
                    "Recorded events that came after a later-stamped one (beyond "
                    "reorder_window_ms).")
      .def_readonly("engine_steps", &BacktestResult::engine_steps)
      .def_readonly("start_ts", &BacktestResult::start_ts, "First event time, ns.")
      .def_readonly("end_ts", &BacktestResult::end_ts, "Last event time, ns.")
      .def_readonly("wall_seconds", &BacktestResult::wall_seconds)
      .def_property_readonly(
          "slow_methods",
          [](const BacktestResult& r) {
            py::dict d;
            for (const bt::SlowMethodTiming& t : r.slow_methods) {
              py::dict e;
              e["calls"] = t.calls;
              e["p50_ms"] = static_cast<double>(t.wall_p50_ns) / 1e6;
              e["p99_ms"] = static_cast<double>(t.wall_p99_ns) / 1e6;
              e["max_ms"] = static_cast<double>(t.wall_max_ns) / 1e6;
              d[py::str(t.name)] = e;
            }
            return d;
          },
          "Wall time of each slow method of a Python strategy: {name: {'calls', 'p50_ms', "
          "'p99_ms', 'max_ms'}}; empty for other strategies.")
      .def(
          "_set_slow_methods",
          [](BacktestResult& r,
             const std::vector<std::tuple<std::string,
                                          std::uint64_t,
                                          std::uint64_t,
                                          std::uint64_t,
                                          std::uint64_t>>& rows) {
            r.slow_methods.clear();
            for (const auto& [name, calls, p50, p99, max] : rows)
              r.slow_methods.push_back(bt::SlowMethodTiming{name, calls, p50, p99, max});
          },
          "Internal: set slow_methods from (name, calls, p50_ns, p99_ns, max_ns) rows.")
      .def_property_readonly("fills", &fills_dict, "Fill columns (zero-copy numpy views).")
      .def_property_readonly("equity", &equity_dict, "Equity bar columns (zero-copy numpy views).")
      .def_property_readonly("equity_by_instrument",
                             &equity_by_instrument,
                             "Per instrument id, its equity bar columns: pnl (realized + "
                             "unrealized - fees, its settlement currency), position, mid, quoted.")
      .def_property_readonly("orders", &orders_dict, "Order columns (zero-copy numpy views).")
      .def(
          "stats",
          [](const BacktestResult& r) {
            py::dict d = metrics_dict(r.metrics);
            d["risk_rejects"] = r.engine.risk_rejects;
            d["kill_reason"] =
                r.killed() ? py::object(py::str(std::string(to_string(r.engine.kill_reason))))
                           : py::object(py::none());
            d["kill_at_s"] =
                r.killed() ? py::object(py::float_(r.kill_at_s())) : py::object(py::none());
            return d;
          },
          "Every summary metric: PnL / volume / inventory in quote or base units (float), "
          "counts and latency percentiles (int, ns); rejects by the venue and risk_rejects by the "
          "[risk] checks (their reasons are in engine_stats()['risk_rejects_by_reason']); "
          "kill_reason and kill_at_s (seconds after "
          "the start) when the kill switch stopped the run, else None.")
      .def(
          "markouts",
          [](const BacktestResult& r) { return markouts_list(r.metrics); },
          "Post-fill markouts, one entry per horizon: {'horizon_ns', 'label', "
          "'excluded_fills', 'total', 'buy', 'sell', 'maker', 'taker', 'instrument'}. Each "
          "bucket has markout / capture / adverse_selection in quote currency and in bps of "
          "notional, over the fills that had a mid at the horizon.")
      .def(
          "engine_stats",
          [](const BacktestResult& r) { return engine_dict(r.engine); },
          "The engine's own counters (PnL converted to float).")
      .def(
          "transport_stats",
          [](const BacktestResult& r) { return transport_dict(r.transport); },
          "Simulated venue / transport counters.")
      .def("summary_table", &BacktestResult::summary_table, "Human-readable metrics table.")
      .def("summary_json", &BacktestResult::summary_json, "Metrics as a JSON document.")
      .def(
          "write_all",
          [](const BacktestResult& r, const py::object& dir) {
            const std::string d = fspath(dir);
            bool ok = false;
            {
              py::gil_scoped_release release;
              ok = r.write_all(d);
            }
            if (!ok) throw py::value_error("write_all: cannot write results to '" + d + "'");
          },
          py::arg("dir"),
          "Write equity.csv, fills.csv, orders.csv and summary.json into dir (created).")
      .def(
          "to_pandas",
          [](const py::object& self) {
            return py::module_::import("fastmm.results").attr("to_pandas")(self);
          },
          "fills / equity / orders as pandas DataFrames with float prices and datetime64 "
          "timestamps (see fastmm.results.to_pandas).")
      .def(py::pickle([](const BacktestResult& r) { return py::bytes(result_state::to_bytes(r)); },
                      [](const py::bytes& b) {
                        return std::make_shared<BacktestResult>(
                            result_state::from_bytes(static_cast<std::string_view>(b)));
                      }))
      .def("__repr__", [](const BacktestResult& r) {
        return "<BacktestResult strategy='" + r.strategy +
               "' fills=" + std::to_string(r.fills.size()) +
               " orders=" + std::to_string(r.orders.size()) +
               " net_pnl=" + std::to_string(r.metrics.net_pnl) +
               " sha256=" + r.outbound_sha256.substr(0, 12) + ">";
      });

  m.def(
      "run_backtest",
      [](const BacktestConfig& config,
         const py::object& data,
         const std::optional<std::string>& strategy) {
        DataSpec spec = parse_data(data);
        const BacktestConfig cfg = config;  // Python may mutate `config` while we run
        const std::string name = resolve_strategy(cfg, strategy);
        ResultPtr out;
        {
          py::gil_scoped_release release;
          std::unique_ptr<bt::MdSource> source = open_spec(spec, cfg);
          out = std::make_shared<BacktestResult>(bt::run_backtest(cfg, name, source.get()));
        }
        return out;
      },
      py::arg("config"),
      py::arg("data") = py::none(),
      py::arg("strategy") = py::none(),
      "Run one backtest with the GIL released.\n\n"
      "data: None (config.source), a source spec ('synthetic', 'binance:BTCUSDT,2024-03-27'; "
      "fastmm.data_sources() lists them), a .fmj or .csv path, a list of specs or paths merged "
      "by event time (one per venue), or a dict of numpy arrays "
      "{ts: int64, type: uint8, inst: uint32, side: int8, price: int64 (raw 1e-8) | float64, "
      "qty: int64 | float64, seq: uint64 (optional)} used without copying.\n"
      "strategy: registry name; defaults to config.strategy.");

  m.def(
      "data_sources",
      []() { return bt::format_data_sources(); },
      "The registered market-data sources, their options and what each one carries.");

  m.def(
      "convert_data",
      [](const std::string& data, const std::string& out, const BacktestConfig& config) {
        const BacktestConfig cfg = config;
        py::gil_scoped_release release;
        if (data == "synthetic") {
          // The generator of config's [sim] as a stream: what the l2_queue fill model replays.
          bt::SyntheticSource source(bt::synthetic_source_config(cfg));
          return bt::write_md_journal(source, out, cfg.instruments, cfg.seed);
        }
        return bt::convert_data(data, out, cfg.instruments);
      },
      py::arg("data"),
      py::arg("out"),
      py::arg("config"),
      "Decode a data source into an .fmj journal, the format a backtest replays fastest, and "
      "return the number of events written. The instruments come from `config`; 'synthetic' "
      "records the synthetic market of config's [sim] and [backtest] duration_s.");

  m.def(
      "_run_strategy",
      [](const BacktestConfig& config,
         const py::object& data,
         const py::object& instance,
         const std::string& name,
         const std::vector<std::string>& hooks,
         const py::dict& params,
         const py::object& balances,
         const py::object& perp_states) {
        DataSpec spec = parse_data(data);
        ListSource<BalanceMsg> balance_source(parse_balances(balances));
        ListSource<PerpStateMsg> perp_source(parse_perp_states(perp_states));
        BacktestConfig cfg = config;
        cfg.strategy = name;  // journal header (truncated to its field) and result name
        ParamMap effective;
        for (const auto& [k, v] : params)
          effective[py::str(k).cast<std::string>()] = py::str(v).cast<std::string>();
        cfg.params = std::move(effective);
        std::unique_ptr<bt::MdSource> source;
        {
          py::gil_scoped_release release;
          source = open_spec(spec, cfg);
        }
        if (balances.is_none() && perp_states.is_none())
          return run_python_strategy(cfg, source.get(), instance, name, hooks);
        std::vector<bt::MdSource*> parts{&balance_source, &perp_source};
        if (!source) {
          // A merged source is never null, so the session would not build the synthetic market
          // itself: under the L2 queue model it is a stream to merge with; the matching model's
          // generator is not.
          if (cfg.transport.fill_model == sim::FillModel::Matching) {
            throw py::value_error(
                "fastmm: balances and perp_states merge into recorded data, or into the "
                "synthetic market with fill_model='l2_queue'");
          }
          source = std::make_unique<bt::SyntheticSource>(bt::synthetic_source_config(cfg));
        }
        parts.push_back(source.get());
        bt::MergedSource merged(std::move(parts));
        return run_python_strategy(cfg, &merged, instance, name, hooks);
      },
      py::arg("config"),
      py::arg("data"),
      py::arg("instance"),
      py::arg("name"),
      py::arg("hooks"),
      py::arg("params"),
      py::arg("balances") = py::none(),
      py::arg("perp_states") = py::none(),
      "Internal: backtest of a fastmm.Strategy instance with the GIL held; use "
      "fastmm.run_backtest(config, data, strategy=MyStrategy). `balances`: BalanceMsg rows "
      "(ts_ns, venue, asset, free, locked, total, equity, maintenance, flags) merged into the "
      "data by time. `perp_states`: PerpStateMsg rows (ts_ns, inst, mark, index, funding_rate, "
      "funding_interval_s, next_funding_ns), a None field not carried.");

  m.def(
      "_run_hot_strategy",
      [](const BacktestConfig& config,
         const py::object& data,
         const std::string& name,
         const py::dict& params,
         const py::dict& program,
         const std::string& metadata,
         const py::object& slow) {
        DataSpec spec = parse_data(data);
        BacktestConfig cfg = config;
        cfg.strategy = name;
        ParamMap effective;
        for (const auto& [k, v] : params)
          effective[py::str(k).cast<std::string>()] = py::str(v).cast<std::string>();
        cfg.params = std::move(effective);
        std::unique_ptr<bt::MdSource> source;
        {
          py::gil_scoped_release release;
          source = open_spec(spec, cfg);
        }
        return run_hot_strategy(cfg, source.get(), program, metadata, slow);
      },
      py::arg("config"),
      py::arg("data"),
      py::arg("name"),
      py::arg("params"),
      py::arg("program"),
      py::arg("metadata") = std::string(),
      py::arg("slow") = py::none(),
      "Internal: backtest of a compiled hot strategy with the GIL released; use "
      "fastmm.run_backtest(config, data, strategy=MyStrategy).");

  m.def(
      "_journal_params",
      [](const std::string& path) {
        JournalReader r;
        if (auto o = r.open_prologue(path); !o)
          throw py::value_error("cannot read journal " + path + ": " + r.describe(o.error()));
        const sim::RecordedSession none;
        return bt::shadow_config(r, none, seconds(60)).params;
      },
      py::arg("path"),
      "Internal: the strategy parameters a journal's embedded configuration sets, from its "
      "prologue alone; fastmm.shadow uses it.");

  m.def(
      "_shadow",
      [](const std::string& journal,
         const py::object& variants,
         int threads,
         int window_s,
         int settle_s,
         int max_lag_s,
         const std::string& report,
         const std::string& status) {
        bt::ShadowOptions o;
        o.variants = parse_grid(variants).points;
        o.threads = threads;
        o.window = seconds(window_s);
        o.settle = seconds(settle_s);
        o.max_lag = seconds(max_lag_s);
        o.report_path = report;
        o.status_path = status;
        std::atomic<bool> stop{false};
        o.stop = &stop;
        bt::Shadow shadow(std::move(o));
        bt::ShadowSessionResult result;
        std::exception_ptr error;
        std::atomic<bool> finished{false};
        {
          const py::gil_scoped_release release;
          std::thread worker([&] {
            try {
              result = shadow.session(journal);
            } catch (...) {
              error = std::current_exception();
            }
            finished.store(true);
          });
          while (!finished.load()) {
            sleep_for(milliseconds(100));
            const py::gil_scoped_acquire gil;
            if (PyErr_CheckSignals() != 0) {
              PyErr_Clear();
              stop.store(true);
            }
          }
          worker.join();
        }
        if (error) std::rethrow_exception(error);
        py::dict out;
        out["late"] = result.late;
        out["late_start"] = result.late_start;
        out["md_events"] = result.md_events;
        out["windows"] = shadow.windows();
        out["stopped"] = result.stopped;
        return py::make_tuple(shadow.report_json(), out);
      },
      py::arg("journal"),
      py::arg("variants"),
      py::arg("threads") = 1,
      py::arg("window_s") = 60,
      py::arg("settle_s") = 10,
      py::arg("max_lag_s") = 300,
      py::arg("report") = "",
      py::arg("status") = "",
      "Internal: a registered C++ strategy's live point and variants over a journal as it is "
      "written (backtest/shadow.hpp); fastmm.shadow uses it.");

  m.def(
      "sweep",
      [](const BacktestConfig& config,
         const py::object& grid,
         const py::object& data,
         const std::optional<std::string>& strategy,
         int threads,
         bool summary_only) {
        const PyGrid g = parse_grid(grid);
        DataSpec spec = parse_data(data);
        const BacktestConfig cfg = config;
        const std::string name = resolve_strategy(cfg, strategy);
        std::vector<bt::SweepPoint> points;
        with_source_factory(spec, cfg, [&](const bt::SourceFactory& factory) {
          points = bt::sweep_by_name(cfg,
                                     name,
                                     g.points,
                                     factory,
                                     threads,
                                     false,
                                     summary_only ? kSummaryOnly : bt::ResultHook{});
        });
        return sweep_points(g, points);
      },
      py::arg("config"),
      py::arg("grid"),
      py::arg("data") = py::none(),
      py::arg("strategy") = py::none(),
      py::arg("threads") = 0,
      py::arg("summary_only") = false,
      "Parameter sweep of a registered C++ strategy on a thread pool (GIL released). grid: "
      "{name: [values]}, every combination, or a list of points [{name: value}]; a name is a "
      "strategy parameter or one of the BacktestConfig settings latency_fixed_us, "
      "latency_jitter_us, latency_md_us, latency_md_jitter_us, p_drop, queue_conservatism, "
      "maker_fee_bps and taker_fee_bps. Returns [(params, BacktestResult)] in the points' order, a "
      "grid's first name varying slowest. Every worker opens its own cursor over `data` (same "
      "forms as run_backtest). threads <= 0 uses every hardware thread. Under fill_model "
      "l2_queue or l3_queue the points share their passes over the data, with the results each "
      "gives alone (backtest/multiverse.hpp). summary_only: each result keeps its metrics, "
      "counts and markouts but not its fills, equity bars and orders. fastmm.sweep also takes a "
      "fastmm.Strategy class.");

  m.def(
      "walk_forward",
      [](const BacktestConfig& config,
         const py::object& grid,
         int folds,
         const py::object& data,
         const py::object& metric,
         const std::optional<std::string>& strategy,
         int threads,
         bool summary_only) {
        const PyGrid g = parse_grid(grid);
        DataSpec spec = parse_data(data);
        const BacktestConfig cfg = config;
        const std::string name = resolve_strategy(cfg, strategy);
        const bool named = py::isinstance<py::str>(metric);
        const std::string label = metric_name(metric);
        bt::WalkForwardReport rep;
        with_source_factory(spec, cfg, [&](const bt::SourceFactory& factory) {
          rep = bt::walk_forward_by_name(cfg,
                                         name,
                                         g.points,
                                         factory,
                                         folds,
                                         named ? label : "net_pnl",
                                         threads,
                                         summary_only ? kSummaryOnly : bt::ResultHook{});
        });
        if (named) return report_dict(g, rep, nullptr);
        py::list fold_points;
        py::list results;
        for (bt::WalkForwardFold& f : rep.folds) {
          py::list pts = sweep_points(g, f.points);
          py::list rs;
          for (const py::handle t : pts) rs.append(t.cast<py::tuple>()[1]);
          fold_points.append(pts);
          results.append(rs);
        }
        rep.metric = label;
        score_by_callable(rep, metric.cast<py::function>(), results);
        return report_dict(g, rep, &fold_points);
      },
      py::arg("config"),
      py::arg("grid"),
      py::arg("folds"),
      py::arg("data") = py::none(),
      py::arg("metric") = "net_pnl",
      py::arg("strategy") = py::none(),
      py::arg("threads") = 0,
      py::arg("summary_only") = false,
      "Walk-forward sweep: the points (a grid or a list, as in sweep) run on `folds` consecutive "
      "time slices of `data`, and the best point of fold i-1 by `metric` is scored on fold i. "
      "metric: net_pnl, realized_pnl, sharpe_bar, spread_captured_bps, or a callable of a "
      "BacktestResult returning a number, higher is better. Returns a dict: metric, folds "
      "(start_ts, end_ts, best, chosen, in_sample, out_of_sample, hindsight, scores, points), "
      "mean_in_sample, mean_out_of_sample, mean_hindsight, choice_changes and table (the "
      "printable report). folds=1 runs exactly fastmm.sweep. The synthetic market needs "
      "fill_model='l2_queue' for folds > 1. This entry point runs a registered C++ strategy; "
      "fastmm.walk_forward also takes a fastmm.Strategy class.");

  py::class_<TimeSlice>(m,
                        "_TimeSlice",
                        "Internal: the data of one walk-forward fold, [start_ns, end_ns) of "
                        "`data`, for the run functions of a Python strategy.")
      .def(py::init([](py::object data, std::int64_t start_ns, std::int64_t end_ns) {
             return TimeSlice{std::move(data), start_ns, end_ns};
           }),
           py::arg("data"),
           py::arg("start_ns"),
           py::arg("end_ns"))
      .def_readonly("data", &TimeSlice::data)
      .def_readonly("start_ns", &TimeSlice::start_ns)
      .def_readonly("end_ns", &TimeSlice::end_ns);

  m.def(
      "_expand_grid",
      [](const py::object& grid) {
        const PyGrid g = parse_grid(grid);
        py::list out;
        for (const ParamMap& p : g.points) out.append(grid_params(g, p));
        return out;
      },
      py::arg("grid"),
      "Internal: the points of a sweep grid or list in fastmm.sweep's order, with the caller's "
      "values.");
  m.attr("_SWEEP_SETTINGS") = [] {
    py::tuple t(bt::kSweepSettings.size());
    for (std::size_t i = 0; i < bt::kSweepSettings.size(); ++i)
      t[i] = py::str(std::string(bt::kSweepSettings[i]));
    return t;
  }();
  m.def(
      "_summary_only",
      [](const BacktestResult& r) {
        auto out = std::make_shared<BacktestResult>(r);
        kSummaryOnly(0, *out);
        return out;
      },
      py::arg("result"),
      "Internal: a copy of the result without its fills, equity bars and orders "
      "(fastmm.sweep(summary_only=True)).");

  m.def(
      "_result_difference",
      [](const BacktestResult& a, const BacktestResult& b) { return bt::result_difference(a, b); },
      py::arg("a"),
      py::arg("b"),
      "Internal: the first thing two results differ in (bt::result_difference), '' when none; "
      "fastmm.sweep(verify=...) checks its points with it.");
  m.def("_shared_start",
        &bt::shared_start,
        py::arg("config"),
        "Internal: the config every point of a sweep starts from: state_file read once into the "
        "strategy's initial state and dropped, so no point writes its end state back.");

  m.def(
      "_fold_edges",
      [](const BacktestConfig& config,
         const py::object& data,
         int folds,
         const py::object& metric) {
        if (py::isinstance<py::str>(metric))
          static_cast<void>(bt::score_metric(metric_name(metric)));
        else
          static_cast<void>(metric_name(metric));
        if (folds < 1) throw py::value_error("walk_forward: folds must be >= 1");
        std::vector<std::int64_t> out;
        if (folds == 1) return out;
        DataSpec spec = parse_data(data);
        const BacktestConfig cfg = config;
        std::vector<Timestamp> edges;
        with_source_factory(spec, cfg, [&](const bt::SourceFactory& factory) {
          edges = bt::fold_edges(cfg, factory, folds);
        });
        out.reserve(edges.size());
        for (const Timestamp t : edges) out.push_back(t.ns);
        return out;
      },
      py::arg("config"),
      py::arg("data"),
      py::arg("folds"),
      py::arg("metric"),
      "Internal: the folds + 1 edges of fastmm.walk_forward's folds over `data` (empty for one "
      "fold), after checking folds and metric.");

  m.def(
      "_walk_forward_report",
      [](const py::object& grid, const py::object& metric, const py::list& folds) {
        const PyGrid g = parse_grid(grid);
        bt::WalkForwardReport rep;
        rep.metric = metric_name(metric);
        rep.param_names = g.keys;
        const bt::SweepPoints& points = g.points;
        py::list fold_points;
        py::list fold_results;
        for (const py::handle item : folds) {
          const auto t = item.cast<py::tuple>();
          bt::WalkForwardFold f;
          f.start_ts = t[0].cast<std::int64_t>();
          f.end_ts = t[1].cast<std::int64_t>();
          const auto results = t[2].cast<py::list>();
          if (results.size() != points.size())
            throw py::value_error("_walk_forward_report: one result per grid point");
          py::list pts;
          fold_results.append(results);
          for (std::size_t i = 0; i < points.size(); ++i) {
            // Scoring reads the metrics and the window; the fills, equity and orders stay with the
            // Python results the report hands back.
            const auto r = results[i].cast<ResultPtr>();
            bt::SweepPoint p{points[i], {}};
            p.result.metrics = r->metrics;
            p.result.start_ts = r->start_ts;
            p.result.end_ts = r->end_ts;
            f.points.push_back(std::move(p));
            pts.append(py::make_tuple(grid_params(g, points[i]), results[i]));
          }
          rep.folds.push_back(std::move(f));
          fold_points.append(pts);
        }
        if (py::isinstance<py::str>(metric))
          bt::score_walk_forward(rep);
        else
          score_by_callable(rep, metric.cast<py::function>(), fold_results);
        return report_dict(g, rep, &fold_points);
      },
      py::arg("grid"),
      py::arg("metric"),
      py::arg("folds"),
      "Internal: fastmm.walk_forward's report from results run elsewhere; folds is "
      "[(start_ns, end_ns, [BacktestResult per grid point])], one entry for folds=1 with "
      "start_ns = end_ns = 0.");

  m.def(
      "inspect_journal",
      [](const py::object& path) {
        const std::string p = fspath(path);
        bt::JournalInfo info;
        {
          py::gil_scoped_release release;
          info = bt::inspect_journal(p);
        }
        py::dict d;
        d["strategy"] = info.strategy;
        d["rng_seed"] = info.rng_seed;
        d["config_hash"] = info.config_hash;
        d["start_ts"] = info.start_ts;
        d["messages"] = info.messages;
        d["outbound_messages"] = info.outbound_messages;
        d["market_data_messages"] = info.market_data_messages;
        py::dict meta;  // key=value lines
        std::string_view text = info.strategy_meta;
        while (!text.empty()) {
          const std::size_t nl = text.find('\n');
          const std::string_view line = text.substr(0, nl);
          text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
          const std::size_t eq = line.find('=');
          if (eq != std::string_view::npos)
            meta[py::str(std::string(line.substr(0, eq)))] = std::string(line.substr(eq + 1));
        }
        d["strategy_meta"] = meta;
        return d;
      },
      py::arg("path"),
      "Header and message counts of an .fmj journal.");
}

}  // namespace fastmm::py_bind
