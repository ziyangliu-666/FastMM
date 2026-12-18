#include "fastmm/backtest/result.hpp"

#include "fastmm/core/enums.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/reject_counters.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fastmm::bt {

namespace {
std::string dec(std::int64_t raw) {
  char buf[kMaxDecimalChars];
  return std::string(buf, Notional::from_raw(raw).to_decimal(buf));
}
const char* side_str(std::int8_t s) noexcept {
  return s == 0 ? "B" : (s == 1 ? "S" : "-");
}
std::string json_escape(std::string_view v) {
  std::string out;
  out.reserve(v.size());
  for (char c : v) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      fmt::format_to(std::back_inserter(out), "\\u{:04x}", static_cast<unsigned>(c));
    } else {
      out += c;
    }
  }
  return out;
}
bool write_file(const std::filesystem::path& p, const std::string& text) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out << text;
  return static_cast<bool>(out);
}
}  // namespace

void FillRows::reserve(std::size_t n) {
  ts.reserve(n);
  instrument.reserve(n);
  side.reserve(n);
  price.reserve(n);
  qty.reserve(n);
  fee.reserve(n);
  cl_ord_id.reserve(n);
  liquidity.reserve(n);
  mid.reserve(n);
  best_bid.reserve(n);
  best_ask.reserve(n);
  queue_ahead.reserve(n);
  for (std::vector<std::int64_t>& col : markout_mid) col.reserve(n);
}
void EquityRows::reserve(std::size_t n) {
  ts.reserve(n);
  realized.reserve(n);
  unrealized.reserve(n);
  fees.reserve(n);
  position.reserve(n);
  mid.reserve(n);
  quoted.reserve(n);
  for (InstrumentEquityRows& r : by_instrument) {
    r.pnl.reserve(n);
    r.position.reserve(n);
    r.mid.reserve(n);
    r.quoted.reserve(n);
  }
}
void OrderRows::reserve(std::size_t n) {
  ts.reserve(n);
  venue_ts.reserve(n);
  trigger_ts.reserve(n);
  cl_ord_id.reserve(n);
  orig_cl_ord_id.reserve(n);
  instrument.reserve(n);
  side.reserve(n);
  price.reserve(n);
  qty.reserve(n);
  kind.reserve(n);
  type.reserve(n);
}

std::int64_t BacktestTreasury::moved(std::string_view asset) const noexcept {
  std::int64_t sum = 0;
  for (const sim::SimTransferRecord& t : transfers) {
    if (t.state == TransferState::Done && t.asset == asset) sum += t.amount.raw;
  }
  return sum;
}

namespace {
// The assets the treasuries moved, each once, in the order first moved.
std::vector<std::string> moved_assets(const BacktestTreasury& t) {
  std::vector<std::string> out;
  for (const sim::SimTransferRecord& r : t.transfers) {
    if (std::find(out.begin(), out.end(), r.asset) == out.end()) out.push_back(r.asset);
  }
  return out;
}

// " (post-only would cross 12, invalid price or size 3)"; empty without rejects.
std::string venue_reject_causes(const sim::SimTransportStats& t) {
  std::string s;
  const auto add = [&](std::string_view cause, std::uint64_t n) {
    if (n != 0) fmt::format_to(std::back_inserter(s), "{}{} {}", s.empty() ? "" : ", ", cause, n);
  };
  add("post-only would cross", t.rejects_post_only);
  add("invalid price or size", t.rejects_invalid);
  add("insufficient balance", t.rejects_balance);
  add("rate limit", t.rejects_rate_limit);
  add("duplicate id", t.rejects_duplicate);
  add("price levels full", t.rejects_level_full);
  add("other", t.rejects_other);
  return s.empty() ? s : " (" + s + ")";
}
}  // namespace

std::string BacktestResult::summary_table() const {
  const Metrics& m = metrics;
  std::string s;
  auto row = [&](std::string_view k, const std::string& v) {
    fmt::format_to(std::back_inserter(s), "  {:<30} {}\n", k, v);
  };
  fmt::format_to(std::back_inserter(s),
                 "backtest {}  seed={}  md_events={}  steps={}  wall={:.2f}s\n",
                 strategy,
                 seed,
                 md_events,
                 engine_steps,
                 wall_seconds);
  if (killed()) {
    const KillReason k = engine.kill_reason;
    row("stopped",
        fmt::format(
            "by the kill switch ({}) at {:.1f}s of {:.1f}s; no quotes after it",
            k == KillReason::MaxLoss ? std::string("[risk] max_loss") : std::string(to_string(k)),
            kill_at_s(),
            m.duration_s));
  }
  row("net pnl", fmt::format("{:.4f}", m.net_pnl));
  row("realized / unrealized / fees",
      fmt::format("{:.4f} / {:.4f} / {:.4f}", m.realized_pnl, m.unrealized_pnl, m.fees));
  row("sharpe (per bar / annualized)",
      std::isfinite(m.sharpe_annualized)
          ? fmt::format("{:.4f} / {:.2f}", m.sharpe_bar, m.sharpe_annualized)
          : fmt::format("{:.4f} / n/a (run under 1 day)", m.sharpe_bar));
  row("max drawdown",
      std::isfinite(m.max_drawdown_pct)
          ? fmt::format(
                "{:.4f} ({:.3f}% of initial capital)", m.max_drawdown, m.max_drawdown_pct * 100.0)
          : fmt::format("{:.4f}", m.max_drawdown));
  row("fills (maker / taker)", fmt::format("{} ({} / {})", m.fills, m.maker_fills, m.taker_fills));
  row("orders / cancels / replaces", fmt::format("{} / {} / {}", m.orders, m.cancels, m.replaces));
  row("rejects", fmt::format("{}{}", m.rejects, venue_reject_causes(transport)));
  if (engine.risk_rejects != 0) {
    row("refused by [risk]",
        fmt::format(
            "{} ({})", engine.risk_rejects, format_reject_counts(engine.risk_rejects_by_reason)));
  }
  row("fills per order", fmt::format("{:.4f}", m.fill_ratio));
  row("spread captured (bps)", fmt::format("{:.3f}", m.spread_captured_bps));
  row("realized spread (bps of notional)",
      fmt::format("{:.3f}", m.fill_quality.realized_spread_bps));
  row("maker fills at / inside / behind / through",
      fmt::format("{:.1f}% / {:.1f}% / {:.1f}% / {:.1f}%",
                  m.fill_quality.at_touch_share * 100.0,
                  m.fill_quality.inside_touch_share * 100.0,
                  m.fill_quality.behind_touch_share * 100.0,
                  m.fill_quality.through_touch_share * 100.0));
  row("orders filled / sent",
      fmt::format("{} / {} ({:.1f}%)",
                  m.fill_quality.quotes_filled,
                  m.fill_quality.quotes_placed,
                  m.fill_quality.fill_rate_per_quote * 100.0));
  row("time to fill p50/p90/p99",
      fmt::format("{:.1f} / {:.1f} / {:.1f} ms",
                  static_cast<double>(m.fill_quality.time_to_fill_p50_ns) / 1e6,
                  static_cast<double>(m.fill_quality.time_to_fill_p90_ns) / 1e6,
                  static_cast<double>(m.fill_quality.time_to_fill_p99_ns) / 1e6));
  row("queue ahead at fill p50/p90",
      m.fill_quality.queue_position_known
          ? fmt::format(
                "{:.5f} / {:.5f}", m.fill_quality.queue_ahead_p50, m.fill_quality.queue_ahead_p90)
          : std::string(m.fills == 0 ? "n/a (no fills)"
                                     : "n/a (the matching fill model has no queue position)"));
  row("volume base / quote", fmt::format("{:.5f} / {:.2f}", m.volume_base, m.volume_quote));
  row("inventory mean / |mean| / max",
      fmt::format(
          "{:.5f} / {:.5f} / {:.5f}", m.inventory_mean, m.inventory_abs_mean, m.inventory_max));
  row("final position", fmt::format("{:.5f}", m.final_position));
  row("quote uptime", fmt::format("{:.1f}%", m.quote_uptime * 100.0));
  row("bars / duration", fmt::format("{} / {:.1f}s", m.bars, m.duration_s));
  row("tick-to-order virtual p50/p99",
      fmt::format("{} / {} ns", m.virtual_tick_to_order_p50_ns, m.virtual_tick_to_order_p99_ns));
  row("tick-to-order wall p50/p99",
      fmt::format("{} / {} ns", m.wall_tick_to_order_p50_ns, m.wall_tick_to_order_p99_ns));
  if (md_reordered != 0 || md_late != 0)
    row("recorded events reordered / late", fmt::format("{} / {}", md_reordered, md_late));
  if (transport.l3_events != 0) {
    row("order-by-order events / unknown order",
        fmt::format("{} / {}", transport.l3_events, transport.l3_unknown));
  }
  if (treasury.pools != 0) {
    std::string moved;
    for (const std::string& a : moved_assets(treasury))
      moved += fmt::format("{}{} {}", moved.empty() ? "" : ", ", dec(treasury.moved(a)), a);
    row("treasury sent / done / failed",
        fmt::format("{} / {} / {}{}",
                    treasury.sent,
                    treasury.done,
                    treasury.failed,
                    moved.empty() ? std::string() : " (moved " + moved + ")"));
  }
  row("outbound messages / sha256", fmt::format("{} / {}", outbound_messages, outbound_sha256));

  const PnlDecomposition& d = m.decomposition;
  fmt::format_to(std::back_inserter(s),
                 "\nwhere the PnL came from (quote currency, {:.2f} traded notional)\n",
                 d.notional);
  auto part = [&](std::string_view k, double v, const std::string& note) {
    fmt::format_to(std::back_inserter(s), "  {:<30} {:>12.4f}  {}\n", k, v, note);
  };
  part("gross spread capture",
       d.spread_capture,
       d.capture_fills == d.fills
           ? fmt::format(
                 "{:+.3f} bps of {:.2f}, mid at the fill", d.spread_capture_bps, d.capture_notional)
           : fmt::format("{:+.3f} bps of {:.2f}, over the {} of {} fills that had a venue mid",
                         d.spread_capture_bps,
                         d.capture_notional,
                         d.capture_fills,
                         d.fills));
  part("mid drift after the fills",
       d.mid_drift,
       "adverse selection + the open inventory, marked at the final mid");
  part("fees paid", -d.fees_paid, "");
  part("rebates received",
       d.rebates_received,
       d.rebates_received > 0.0 ? "<- a rebate, not edge" : "");
  part("= net", d.net, "");
  part("reported net pnl", m.net_pnl, "");
  part("unexplained", d.residual, "fixed-point rounding, or something this split does not model");

  if (!m.markouts.empty()) {
    s += "\nmarkout per fill (mid at fill + horizon vs the fill price; bps of notional)\n";
    // The first column fits the instruments' names (`venue:symbol`) under a horizon.
    std::size_t w = 8;
    if (instruments.size() > 1)
      for (const std::string& name : instruments) w = std::max(w, name.size() + 2);
    fmt::format_to(std::back_inserter(s),
                   "  {:<{}} {:>10} {:>10} {:>10} {:>10} {:>10} {:>8} {:>8} {:>8}\n",
                   "horizon",
                   w,
                   "markout",
                   "mo bps",
                   "capture",
                   "cap bps",
                   "adv.sel",
                   "fills",
                   "past end",
                   "no mid");
    for (const MarkoutHorizon& h : m.markouts) {
      fmt::format_to(std::back_inserter(s),
                     "  {:<{}} {:>10.4f} {:>10.4f} {:>10.4f} {:>10.4f} {:>10.4f} {:>8} {:>8} "
                     "{:>8}\n",
                     h.label(),
                     w,
                     h.total.markout_quote(),
                     h.total.markout_bps(),
                     h.total.capture_quote(),
                     h.total.capture_bps(),
                     h.total.adverse_selection_bps(),
                     h.total.fills,
                     h.excluded_past_end,
                     h.excluded_no_mid);
      if (h.total.fills == 0) continue;  // nothing measured at this horizon
      fmt::format_to(std::back_inserter(s),
                     "  {:<{}} {:>10.4f} {:>10.4f} {:>10.4f} {:>10.4f}\n",
                     "  buy",
                     w,
                     h.buy.markout_quote(),
                     h.buy.markout_bps(),
                     h.buy.capture_quote(),
                     h.buy.capture_bps());
      fmt::format_to(std::back_inserter(s),
                     "  {:<{}} {:>10.4f} {:>10.4f} {:>10.4f} {:>10.4f}\n",
                     "  sell",
                     w,
                     h.sell.markout_quote(),
                     h.sell.markout_bps(),
                     h.sell.capture_quote(),
                     h.sell.capture_bps());
      const auto row_of = [&](std::string_view name, const MarkoutBucket& b) {
        fmt::format_to(std::back_inserter(s),
                       "    {:<{}} {:>10.4f} {:>10.4f} {:>10.4f} {:>10.4f} {:>10.4f} {:>8}\n",
                       name,
                       w - 2,
                       b.markout_quote(),
                       b.markout_bps(),
                       b.capture_quote(),
                       b.capture_bps(),
                       b.adverse_selection_bps(),
                       b.fills);
      };
      // The resting orders and the ones that crossed (a hedge) apart, when there are both.
      if (h.maker.fills > 0 && h.taker.fills > 0) {
        row_of("maker", h.maker);
        row_of("taker", h.taker);
      }
      std::size_t traded = 0;
      for (const MarkoutBucket& b : h.instrument) traded += b.fills > 0 ? 1 : 0;
      if (traded < 2) continue;  // one instrument: the total already says it
      for (std::size_t k = 0; k < h.instrument.size(); ++k) {
        if (h.instrument[k].fills == 0) continue;
        row_of(k < instruments.size() ? std::string_view(instruments[k]) : std::string_view("?"),
               h.instrument[k]);
      }
    }
    s += "  a positive markout means the mid kept moving your way after the fill; a capture that\n"
         "  is positive while the markout is negative is adverse selection, not edge. Excluded\n"
         "  fills are never marked at a substitute price: 'past end' is a horizon beyond the last\n"
         "  event, 'no mid' a venue book with only one side there.\n";
  }
  return s;
}

std::string BacktestResult::summary_json() const {
  const Metrics& m = metrics;
  std::string s = "{\n";
  auto num = [&](std::string_view k, double v) {
    fmt::format_to(std::back_inserter(s),
                   "  \"{}\": {},\n",
                   k,
                   std::isfinite(v) ? fmt::format("{:.10g}", v) : std::string("null"));
  };
  auto u64 = [&](std::string_view k, std::uint64_t v) {
    fmt::format_to(std::back_inserter(s), "  \"{}\": {},\n", k, v);
  };
  auto i64 = [&](std::string_view k, std::int64_t v) {
    fmt::format_to(std::back_inserter(s), "  \"{}\": {},\n", k, v);
  };
  auto str = [&](std::string_view k, std::string_view v) {
    fmt::format_to(std::back_inserter(s), "  \"{}\": \"{}\",\n", k, json_escape(v));
  };
  str("strategy", strategy);
  s += "  \"instruments\": [";
  for (std::size_t i = 0; i < instruments.size(); ++i)
    fmt::format_to(
        std::back_inserter(s), "{}\"{}\"", i == 0 ? "" : ", ", json_escape(instruments[i]));
  s += "],\n";
  s += "  \"params\": {";
  bool first = true;
  for (const auto& [k, v] : params) {
    fmt::format_to(std::back_inserter(s),
                   "{}\"{}\": \"{}\"",
                   first ? "" : ", ",
                   json_escape(k),
                   json_escape(v));
    first = false;
  }
  s += "},\n";
  u64("seed", seed);
  if (killed()) {
    str("kill_reason", to_string(engine.kill_reason));
    num("kill_at_s", kill_at_s());
  } else {
    s += "  \"kill_reason\": null,\n  \"kill_at_s\": null,\n";
  }
  num("net_pnl", m.net_pnl);
  num("realized_pnl", m.realized_pnl);
  num("unrealized_pnl", m.unrealized_pnl);
  num("fees", m.fees);
  num("final_position", m.final_position);
  num("sharpe_bar", m.sharpe_bar);
  num("sharpe_annualized", m.sharpe_annualized);
  num("max_drawdown", m.max_drawdown);
  num("max_drawdown_pct", m.max_drawdown_pct);
  u64("fills", m.fills);
  u64("maker_fills", m.maker_fills);
  u64("taker_fills", m.taker_fills);
  u64("orders", m.orders);
  u64("cancels", m.cancels);
  u64("replaces", m.replaces);
  u64("rejects", m.rejects);
  u64("checkpoints", engine.checkpoints);
  u64("checkpoints_skipped", engine.checkpoints_skipped);
  u64("checkpoint_bytes", engine.checkpoint_bytes);
  u64("home_unavailable", engine.home_unavailable);
  u64("home_spills", engine.home_spills);
  if (engine.lane_planned + engine.lane_requested != 0) {
    fmt::format_to(std::back_inserter(s),
                   "  \"transfers\": {{\"planned\": {}, \"requested\": {}, \"done\": {}, "
                   "\"done_by_flows\": {}, \"failed\": {}, \"unknown\": {}, \"late\": {}, "
                   "\"trips\": {}, \"moved_value\": {:.10g}}},\n",
                   engine.lane_planned,
                   engine.lane_requested,
                   engine.lane_done,
                   engine.lane_done_by_flows,
                   engine.lane_failed,
                   engine.lane_unknown,
                   engine.lane_late,
                   engine.lane_trips,
                   static_cast<double>(engine.lane_moved_raw) / 1e8);
  }
  s += "  \"risk_rejects\": {";
  for (const auto& [reason, n] : nonzero_rejects(engine.risk_rejects_by_reason)) {
    fmt::format_to(
        std::back_inserter(s), "{}\"{}\": {}", s.ends_with('{') ? "" : ", ", to_string(reason), n);
  }
  s += "},\n";
  num("fill_ratio", m.fill_ratio);
  num("spread_captured_bps", m.spread_captured_bps);
  num("volume_base", m.volume_base);
  num("volume_quote", m.volume_quote);
  num("inventory_mean", m.inventory_mean);
  num("inventory_abs_mean", m.inventory_abs_mean);
  num("inventory_max", m.inventory_max);
  num("quote_uptime", m.quote_uptime);
  u64("bars", m.bars);
  num("duration_s", m.duration_s);
  u64("virtual_tick_to_order_p50_ns", m.virtual_tick_to_order_p50_ns);
  u64("virtual_tick_to_order_p99_ns", m.virtual_tick_to_order_p99_ns);
  u64("wall_tick_to_order_p50_ns", m.wall_tick_to_order_p50_ns);
  u64("wall_tick_to_order_p99_ns", m.wall_tick_to_order_p99_ns);
  num("realized_spread_bps", m.fill_quality.realized_spread_bps);
  num("realized_spread_quote", m.fill_quality.realized_spread_quote);
  num("at_touch_share", m.fill_quality.at_touch_share);
  num("inside_touch_share", m.fill_quality.inside_touch_share);
  num("behind_touch_share", m.fill_quality.behind_touch_share);
  num("through_touch_share", m.fill_quality.through_touch_share);
  u64("time_to_fill_p50_ns", m.fill_quality.time_to_fill_p50_ns);
  u64("time_to_fill_p90_ns", m.fill_quality.time_to_fill_p90_ns);
  u64("time_to_fill_p99_ns", m.fill_quality.time_to_fill_p99_ns);
  num("fill_rate_per_quote", m.fill_quality.fill_rate_per_quote);
  u64("quotes_placed", m.fill_quality.quotes_placed);
  u64("quotes_filled", m.fill_quality.quotes_filled);
  if (m.fill_quality.queue_position_known) {
    num("queue_ahead_mean", m.fill_quality.queue_ahead_mean);
    num("queue_ahead_p50", m.fill_quality.queue_ahead_p50);
    num("queue_ahead_p90", m.fill_quality.queue_ahead_p90);
  }
  s += "  \"pnl_decomposition\": {";
  fmt::format_to(std::back_inserter(s),
                 "\"spread_capture\": {:.10g}, \"spread_capture_bps\": {:.10g}, "
                 "\"mid_drift\": {:.10g}, \"fees_paid\": {:.10g}, "
                 "\"rebates_received\": {:.10g}, \"net\": {:.10g}, \"residual\": {:.10g}, "
                 "\"notional\": {:.10g}, \"capture_notional\": {:.10g}, "
                 "\"capture_fills\": {}, \"fills\": {}",
                 m.decomposition.spread_capture,
                 m.decomposition.spread_capture_bps,
                 m.decomposition.mid_drift,
                 m.decomposition.fees_paid,
                 m.decomposition.rebates_received,
                 m.decomposition.net,
                 m.decomposition.residual,
                 m.decomposition.notional,
                 m.decomposition.capture_notional,
                 m.decomposition.capture_fills,
                 m.decomposition.fills);
  s += "},\n";
  s += "  \"markouts\": [";
  for (std::size_t j = 0; j < m.markouts.size(); ++j) {
    const MarkoutHorizon& h = m.markouts[j];
    auto fields = [](const MarkoutBucket& b) {
      return fmt::format(
          "\"markout\": {:.10g}, \"markout_bps\": {:.10g}, \"capture\": {:.10g}, "
          "\"capture_bps\": {:.10g}, \"adverse_selection\": {:.10g}, "
          "\"adverse_selection_bps\": {:.10g}, \"notional\": {:.10g}, \"fills\": {}",
          b.markout_quote(),
          b.markout_bps(),
          b.capture_quote(),
          b.capture_bps(),
          b.adverse_selection_quote(),
          b.adverse_selection_bps(),
          b.notional(),
          b.fills);
    };
    auto bucket = [&](std::string_view name, const MarkoutBucket& b) {
      return fmt::format("\"{}\": {{{}}}", name, fields(b));
    };
    fmt::format_to(std::back_inserter(s),
                   "{}\n    {{\"horizon_ns\": {}, \"label\": \"{}\", \"excluded_fills\": {}, "
                   "\"excluded_past_end\": {}, \"excluded_no_mid\": {}, {}, {}, {}, {}, {}",
                   j == 0 ? "" : ",",
                   h.horizon_ns,
                   h.label(),
                   h.excluded_fills,
                   h.excluded_past_end,
                   h.excluded_no_mid,
                   bucket("total", h.total),
                   bucket("buy", h.buy),
                   bucket("sell", h.sell),
                   bucket("maker", h.maker),
                   bucket("taker", h.taker));
    s += ", \"instrument\": [";
    for (std::size_t k = 0; k < h.instrument.size(); ++k) {
      fmt::format_to(std::back_inserter(s),
                     "{}{{\"instrument\": {}, {}}}",
                     k == 0 ? "" : ", ",
                     k,
                     fields(h.instrument[k]));
    }
    s += "]}";
  }
  s += m.markouts.empty() ? "],\n" : "\n  ],\n";
  if (treasury.pools != 0) {
    fmt::format_to(std::back_inserter(s),
                   "  \"treasury\": {{\"pools\": {}, \"sent\": {}, \"done\": {}, \"failed\": {}, "
                   "\"timed_out\": {}, \"limited\": {}, \"dry_run_plans\": {}, \"moved\": {{",
                   treasury.pools,
                   treasury.sent,
                   treasury.done,
                   treasury.failed,
                   treasury.timed_out,
                   treasury.limited,
                   treasury.dry_run_plans);
    bool first_asset = true;
    for (const std::string& a : moved_assets(treasury)) {
      fmt::format_to(std::back_inserter(s),
                     "{}\"{}\": \"{}\"",
                     first_asset ? "" : ", ",
                     json_escape(a),
                     dec(treasury.moved(a)));
      first_asset = false;
    }
    s += "}},\n";
  }
  u64("md_events", md_events);
  u64("md_reordered", md_reordered);
  u64("md_late", md_late);
  u64("engine_steps", engine_steps);
  u64("outbound_messages", outbound_messages);
  str("outbound_sha256", outbound_sha256);
  i64("start_ts", start_ts);
  i64("end_ts", end_ts);
  fmt::format_to(std::back_inserter(s), "  \"wall_seconds\": {:.6f}\n}}\n", wall_seconds);
  return s;
}

std::string BacktestResult::equity_csv() const {
  // With more than one instrument each also gets its own columns, suffixed by its id.
  const std::size_t n_inst = equity.by_instrument.size() > 1 ? equity.by_instrument.size() : 0;
  std::string s = "ts_ns,equity,realized,unrealized,fees,position,mid,quoted";
  for (std::size_t k = 0; k < n_inst; ++k)
    fmt::format_to(std::back_inserter(s), ",pnl_{0},position_{0},mid_{0},quoted_{0}", k);
  s += '\n';
  for (std::size_t i = 0; i < equity.size(); ++i) {
    fmt::format_to(std::back_inserter(s),
                   "{},{},{},{},{},{},{},{}",
                   equity.ts[i],
                   dec(equity.equity(i)),
                   dec(equity.realized[i]),
                   dec(equity.unrealized[i]),
                   dec(equity.fees[i]),
                   dec(equity.position[i]),
                   dec(equity.mid[i]),
                   static_cast<unsigned>(equity.quoted[i]));
    for (std::size_t k = 0; k < n_inst; ++k) {
      const InstrumentEquityRows& r = equity.by_instrument[k];
      fmt::format_to(std::back_inserter(s),
                     ",{},{},{},{}",
                     dec(r.pnl[i]),
                     dec(r.position[i]),
                     dec(r.mid[i]),
                     static_cast<unsigned>(r.quoted[i]));
    }
    s += '\n';
  }
  return s;
}

std::string BacktestResult::fills_csv() const {
  std::string s =
      "ts_ns,inst,side,price,qty,fee,cl_ord_id,liquidity,mid,best_bid,best_ask,"
      "queue_ahead";
  for (const MarkoutHorizon& h : metrics.markouts)
    fmt::format_to(std::back_inserter(s), ",mid_{}", h.label());
  s += '\n';
  for (std::size_t i = 0; i < fills.size(); ++i) {
    fmt::format_to(std::back_inserter(s),
                   "{},{},{},{},{},{},{},{},{},{},{},{}",
                   fills.ts[i],
                   fills.instrument[i],
                   side_str(fills.side[i]),
                   dec(fills.price[i]),
                   dec(fills.qty[i]),
                   dec(fills.fee[i]),
                   fills.cl_ord_id[i],
                   fills.liquidity[i] == static_cast<std::uint8_t>(Liquidity::Taker) ? "T" : "M",
                   dec(fills.mid[i]),
                   dec(fills.best_bid[i]),
                   dec(fills.best_ask[i]),
                   fills.queue_ahead[i] < 0 ? std::string("") : dec(fills.queue_ahead[i]));
    // Empty when the run ended before the horizon: that fill is excluded, not marked at the
    // last known mid.
    for (std::size_t j = 0; j < metrics.markouts.size() && j < fills.markout_mid.size(); ++j) {
      const std::int64_t mid_h = fills.markout_mid[j][i];
      fmt::format_to(std::back_inserter(s), ",{}", mid_h > 0 ? dec(mid_h) : std::string());
    }
    s += '\n';
  }
  return s;
}

std::string BacktestResult::orders_csv() const {
  static constexpr const char* kKind[] = {"new", "cancel", "replace"};
  std::string s = "ts_ns,venue_ts_ns,trigger_ts_ns,kind,cl_ord_id,inst,side,price,qty,type\n";
  for (std::size_t i = 0; i < orders.size(); ++i) {
    const bool is_new = orders.kind[i] == kOrderKindNew;
    fmt::format_to(
        std::back_inserter(s),
        "{},{},{},{},{},{},{},{},{},{}\n",
        orders.ts[i],
        orders.venue_ts[i],
        orders.trigger_ts[i],
        kKind[orders.kind[i] < 3 ? orders.kind[i] : 0],
        orders.cl_ord_id[i],
        orders.instrument[i],
        side_str(orders.side[i]),
        dec(orders.price[i]),
        dec(orders.qty[i]),
        is_new ? to_string(static_cast<OrderType>(orders.type[i])) : std::string_view("-"));
  }
  return s;
}

std::string BacktestResult::transfers_csv() const {
  std::string s = "ts_ns,from,to,asset,amount,state,client_id\n";
  for (const sim::SimTransferRecord& t : treasury.transfers) {
    fmt::format_to(std::back_inserter(s),
                   "{},{},{},{},{},{},{}\n",
                   t.ts.ns,
                   static_cast<unsigned>(t.from.value),
                   static_cast<unsigned>(t.to.value),
                   t.asset,
                   dec(t.amount.raw),
                   to_string(t.state),
                   t.client_id);
  }
  return s;
}

bool BacktestResult::write_all(const std::string& dir) const {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return false;
  const std::filesystem::path d(dir);
  return write_file(d / "equity.csv", equity_csv()) && write_file(d / "fills.csv", fills_csv()) &&
         write_file(d / "orders.csv", orders_csv()) &&
         write_file(d / "summary.json", summary_json()) &&
         (treasury.transfers.empty() || write_file(d / "transfers.csv", transfers_csv()));
}

namespace {

// The first difference of two columns, or empty.
template <class T>
std::string column_difference(std::string_view name,
                              const std::vector<T>& a,
                              const std::vector<T>& b) {
  const std::size_t n = std::min(a.size(), b.size());
  for (std::size_t i = 0; i < n; ++i) {
    if (!(a[i] == b[i])) return fmt::format("{}[{}]: {} vs {}", name, i, a[i], b[i]);
  }
  if (a.size() != b.size()) return fmt::format("{} rows: {} vs {}", name, a.size(), b.size());
  return {};
}

template <class T>
std::string value_difference(std::string_view name, const T& a, const T& b) {
  if (a == b) return {};
  return fmt::format("{}: {} vs {}", name, a, b);
}

}  // namespace

std::string result_difference(const BacktestResult& a, const BacktestResult& b) {
  std::string d;
  const auto col = [&](std::string_view name, const auto& x, const auto& y) {
    if (d.empty()) d = column_difference(name, x, y);
  };
  const auto val = [&](std::string_view name, const auto& x, const auto& y) {
    if (d.empty()) d = value_difference(name, x, y);
  };
  // A sweep's point keeps no order rows (BacktestConfig::keep_orders): its orders are in the
  // outbound hash and the metrics.
  const bool orders = a.orders.size() > 0 && b.orders.size() > 0;
  const auto ord = [&](std::string_view name, const auto& x, const auto& y) {
    if (orders) col(name, x, y);
  };
  ord("orders.ts", a.orders.ts, b.orders.ts);
  ord("orders.venue_ts", a.orders.venue_ts, b.orders.venue_ts);
  ord("orders.trigger_ts", a.orders.trigger_ts, b.orders.trigger_ts);
  ord("orders.cl_ord_id", a.orders.cl_ord_id, b.orders.cl_ord_id);
  ord("orders.orig_cl_ord_id", a.orders.orig_cl_ord_id, b.orders.orig_cl_ord_id);
  ord("orders.instrument", a.orders.instrument, b.orders.instrument);
  ord("orders.side", a.orders.side, b.orders.side);
  ord("orders.price", a.orders.price, b.orders.price);
  ord("orders.qty", a.orders.qty, b.orders.qty);
  ord("orders.kind", a.orders.kind, b.orders.kind);
  ord("orders.type", a.orders.type, b.orders.type);
  col("fills.ts", a.fills.ts, b.fills.ts);
  col("fills.instrument", a.fills.instrument, b.fills.instrument);
  col("fills.side", a.fills.side, b.fills.side);
  col("fills.price", a.fills.price, b.fills.price);
  col("fills.qty", a.fills.qty, b.fills.qty);
  col("fills.fee", a.fills.fee, b.fills.fee);
  col("fills.cl_ord_id", a.fills.cl_ord_id, b.fills.cl_ord_id);
  col("fills.liquidity", a.fills.liquidity, b.fills.liquidity);
  col("fills.mid", a.fills.mid, b.fills.mid);
  col("fills.best_bid", a.fills.best_bid, b.fills.best_bid);
  col("fills.best_ask", a.fills.best_ask, b.fills.best_ask);
  col("fills.queue_ahead", a.fills.queue_ahead, b.fills.queue_ahead);
  col("fills.markout_horizon_ns", a.fills.markout_horizon_ns, b.fills.markout_horizon_ns);
  val("fills.markout_mid horizons", a.fills.markout_mid.size(), b.fills.markout_mid.size());
  for (std::size_t h = 0; d.empty() && h < a.fills.markout_mid.size(); ++h)
    col("fills.markout_mid", a.fills.markout_mid[h], b.fills.markout_mid[h]);
  col("equity.ts", a.equity.ts, b.equity.ts);
  col("equity.realized", a.equity.realized, b.equity.realized);
  col("equity.unrealized", a.equity.unrealized, b.equity.unrealized);
  col("equity.fees", a.equity.fees, b.equity.fees);
  col("equity.position", a.equity.position, b.equity.position);
  col("equity.mid", a.equity.mid, b.equity.mid);
  col("equity.quoted", a.equity.quoted, b.equity.quoted);
  val("equity instruments", a.equity.by_instrument.size(), b.equity.by_instrument.size());
  for (std::size_t i = 0; d.empty() && i < a.equity.by_instrument.size(); ++i) {
    const InstrumentEquityRows& x = a.equity.by_instrument[i];
    const InstrumentEquityRows& y = b.equity.by_instrument[i];
    col("equity.pnl_<id>", x.pnl, y.pnl);
    col("equity.position_<id>", x.position, y.position);
    col("equity.mid_<id>", x.mid, y.mid);
    col("equity.quoted_<id>", x.quoted, y.quoted);
  }
  val("engine.events", a.engine.events, b.engine.events);
  val("engine.book_updates", a.engine.book_updates, b.engine.book_updates);
  val("engine.orders_sent", a.engine.orders_sent, b.engine.orders_sent);
  val("engine.cancels_sent", a.engine.cancels_sent, b.engine.cancels_sent);
  val("engine.replaces_sent", a.engine.replaces_sent, b.engine.replaces_sent);
  val("engine.fills", a.engine.fills, b.engine.fills);
  val("engine.risk_rejects", a.engine.risk_rejects, b.engine.risk_rejects);
  val("engine.venue_rejects", a.engine.venue_rejects, b.engine.venue_rejects);
  val("engine.timers_fired", a.engine.timers_fired, b.engine.timers_fired);
  val("engine.realized_pnl_raw", a.engine.realized_pnl_raw, b.engine.realized_pnl_raw);
  val("engine.unrealized_pnl_raw", a.engine.unrealized_pnl_raw, b.engine.unrealized_pnl_raw);
  val("engine.fees_raw", a.engine.fees_raw, b.engine.fees_raw);
  val("engine.funding_raw", a.engine.funding_raw, b.engine.funding_raw);
  val("engine.kill_ts_ns", a.engine.kill_ts_ns, b.engine.kill_ts_ns);
  val("transport.orders_sent", a.transport.orders_sent, b.transport.orders_sent);
  val("transport.cancels_sent", a.transport.cancels_sent, b.transport.cancels_sent);
  val("transport.replaces_sent", a.transport.replaces_sent, b.transport.replaces_sent);
  val("transport.acks", a.transport.acks, b.transport.acks);
  val("transport.rejects", a.transport.rejects, b.transport.rejects);
  val("transport.fills", a.transport.fills, b.transport.fills);
  val("transport.cross_fills", a.transport.cross_fills, b.transport.cross_fills);
  val("transport.cancel_acks", a.transport.cancel_acks, b.transport.cancel_acks);
  val("transport.cancel_rejects", a.transport.cancel_rejects, b.transport.cancel_rejects);
  val("transport.expired", a.transport.expired, b.transport.expired);
  val("transport.md_forwarded", a.transport.md_forwarded, b.transport.md_forwarded);
  val("transport.md_delivered", a.transport.md_delivered, b.transport.md_delivered);
  val("transport.own_levels", a.transport.own_levels, b.transport.own_levels);
  val("transport.own_tickers", a.transport.own_tickers, b.transport.own_tickers);
  val("transport.l3_events", a.transport.l3_events, b.transport.l3_events);
  val("metrics.orders", a.metrics.orders, b.metrics.orders);
  val("metrics.cancels", a.metrics.cancels, b.metrics.cancels);
  val("metrics.replaces", a.metrics.replaces, b.metrics.replaces);
  val("metrics.virtual_tick_to_order_p50_ns",
      a.metrics.virtual_tick_to_order_p50_ns,
      b.metrics.virtual_tick_to_order_p50_ns);
  val("metrics.virtual_tick_to_order_p99_ns",
      a.metrics.virtual_tick_to_order_p99_ns,
      b.metrics.virtual_tick_to_order_p99_ns);
  val("metrics.quotes_filled",
      a.metrics.fill_quality.quotes_filled,
      b.metrics.fill_quality.quotes_filled);
  val("metrics.time_to_fill_p50_ns",
      a.metrics.fill_quality.time_to_fill_p50_ns,
      b.metrics.fill_quality.time_to_fill_p50_ns);
  val("metrics.time_to_fill_p99_ns",
      a.metrics.fill_quality.time_to_fill_p99_ns,
      b.metrics.fill_quality.time_to_fill_p99_ns);
  val("md_events", a.md_events, b.md_events);
  val("engine_steps", a.engine_steps, b.engine_steps);
  val("start_ts", a.start_ts, b.start_ts);
  val("end_ts", a.end_ts, b.end_ts);
  val("outbound_messages", a.outbound_messages, b.outbound_messages);
  val("outbound_sha256", a.outbound_sha256, b.outbound_sha256);
  return d;
}

}  // namespace fastmm::bt
