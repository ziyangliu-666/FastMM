#include "fastmm/live/control_socket.hpp"

#include "fastmm/core/fx.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/pool_homes.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/underlying.hpp"

#include <fmt/format.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstring>
#include <filesystem>

namespace fastmm::live {

namespace {

constexpr std::string_view kUsage =
    "commands (one per datagram; the reply starts with ok or error)\n"
    "  pull [--instrument SYM | --venue NAME]   stop quoting: everywhere, or in that scope\n"
    "  resume [--instrument SYM | --venue NAME] quote again; without a scope it also clears\n"
    "                                           every scoped pull and stops a running flatten\n"
    "  param <name>=<value> ... [--instrument SYM | --group G] [--source WHO]\n"
    "                                           new strategy parameters, validated here; the\n"
    "                                           reply's seq is applied once `params` shows it;\n"
    "                                           with a scope, that instrument's own values\n"
    "  param --reset <name> ... [--instrument SYM | --group G]\n"
    "                                           the scope's own values of these go back to the\n"
    "                                           shared ones (every instrument's without a scope)\n"
    "  params [--instrument SYM]                the parameters' values, and the sequence\n"
    "                                           numbers published and applied\n"
    "  limits <key>=<value> ... [--force]       new risk limits (the [risk] keys, and\n"
    "                                           factor.<NAME>.max_net or its older name\n"
    "                                           underlying.<BASE>.max_net); turning one\n"
    "                                           off (0, false) needs --force\n"
    "  ab                                       the [ab] test: its arms, the block, the end\n"
    "                                           and each instrument's arm\n"
    "  ab stop                                  end it: every instrument back on the\n"
    "                                           configured parameters\n"
    "  ab promote <arm>                         end it with every instrument on that arm's\n"
    "                                           parameters\n"
    "  reduce-only on|off [--instrument SYM | --venue NAME]\n"
    "                                           refuse orders that add to a position:\n"
    "                                           everywhere, or in that scope; off without\n"
    "                                           a scope clears every scope\n"
    "  pool home SYM ACCOUNT [--free]           move the instrument's home to that account\n"
    "                                           of its pool ([venues.<primary>.pool]) and pin\n"
    "                                           it there; --free leaves it to the planner\n"
    "  pool sweep on|off|pause VENUE            the pool's sweep ([venues.<primary>.pool]\n"
    "                                           sweep): on, off, or paused for breaker_s\n"
    "  pool sweep SYM                           move the instrument's pieces home now\n"
    "  flatten [--instrument SYM] [--max-slippage-bps N]  work the position off, reduce-only\n"
    "  kill                                     trip the kill switch (quotes pulled, all\n"
    "                                           orders cancelled; the position stays)\n"
    "  unkill                                   clear it and quote again (SIGHUP)\n"
    "  stop                                     shut the session down (SIGTERM)\n"
    "  handoff [keep]                           shut down for the process waiting on the\n"
    "                                           instance lock (fastmm-live --standby); keep:\n"
    "                                           leave the orders resting for it to adopt\n"
    "  succession                               the orders an earlier session left: settled\n"
    "                                           (adopted or cancelled) or still waiting\n"
    "  journal                                  the path of the journal this session writes\n"
    "  log-reopen                               open the log file again (SIGUSR1)\n"
    "  universe add VENUE:SYM [--tier T]        list a symbol while the session runs: the venue\n"
    "                                           reads its rules and the engine takes it at the\n"
    "                                           next id ([engine] max_instruments); T is known,\n"
    "                                           watched or quoted (the default)\n"
    "  universe tier SYM T                      the instrument's tier: known (no market data, no\n"
    "                                           orders), watched (top of book and trades, no new\n"
    "                                           orders) or quoted\n"
    "  universe retire SYM                      reduce-only, the orders that add cancelled; the\n"
    "                                           tier is known once no position or order is left\n"
    "  universe list                            the instrument table, one per line\n"
    "  status                                   one line per topic\n"
    "  help                                     this text\n";

std::vector<std::string_view> tokenize(std::string_view s) {
  std::vector<std::string_view> out;
  std::size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    const std::size_t start = i;
    while (i < s.size() && s[i] != ' ' && s[i] != '\t' && s[i] != '\n' && s[i] != '\r') ++i;
    if (i > start) out.push_back(s.substr(start, i - start));
  }
  return out;
}

std::string error(std::string_view what) {
  return "error " + std::string(what) + "\n";
}
template <class Tag>
std::string decimal(Fixed<Tag> v) {
  char buf[kMaxDecimalChars];
  return {buf, v.to_decimal(buf)};
}
std::string ok(std::string_view what) {
  return "ok " + std::string(what) + "\n";
}

// `--instrument SYM` or `--instrument venue:SYM`. The symbol must name exactly one instrument.
bool find_instrument(const ControlPlane& plane,
                     std::string_view name,
                     InstrumentId& out,
                     std::string& err) {
  if (plane.instruments == nullptr) {
    err = "this session has no instrument table";
    return false;
  }
  std::string_view venue_name;
  std::string_view symbol = name;
  if (const std::size_t colon = name.find(':'); colon != std::string_view::npos) {
    venue_name = name.substr(0, colon);
    symbol = name.substr(colon + 1);
  }
  VenueId venue = VenueId::invalid();
  if (!venue_name.empty()) {
    if (!plane.venue || !plane.venue(venue_name, venue)) {
      err = "no venue named '" + std::string(venue_name) + "'";
      return false;
    }
  }
  const Instrument* found = nullptr;
  std::size_t matches = 0;
  for (const Instrument& inst : *plane.instruments) {
    if (inst.symbol.view() != symbol) continue;
    if (venue.valid() && inst.venue != venue) continue;
    ++matches;
    found = &inst;
  }
  if (matches == 0) {
    err = "no instrument named '" + std::string(name) + "'";
    return false;
  }
  if (matches > 1) {
    err =
        "'" + std::string(name) + "' is on more than one venue; use --instrument <venue>:<symbol>";
    return false;
  }
  out = found->id;
  return true;
}

// The scope flags `pull`, `resume`, `flatten` and `param` share.
struct Scope {
  InstrumentId instrument{};
  VenueId venue = VenueId::invalid();
  std::int64_t slippage_bps = 0;
  ControlPlane::ParamValues values;
  std::string source;
  std::string group;
  std::vector<std::string> reset;
};

// Parses the flags of `args`; `key=value` pairs go into scope.values. The error message, empty on
// success.
std::string parse_args(const ControlPlane& plane,
                       std::span<const std::string_view> args,
                       bool allow_venue,
                       bool allow_slippage,
                       bool allow_values,
                       Scope& scope,
                       bool allow_source = false) {
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view a = args[i];
    const auto value = [&](std::string_view& out) {
      if (i + 1 >= args.size()) return false;
      out = args[++i];
      return true;
    };
    std::string_view v;
    if (a == "--instrument" || a == "-i") {
      if (!value(v)) return std::string(a) + " needs a symbol";
      std::string err;
      if (!find_instrument(plane, v, scope.instrument, err)) return err;
    } else if (a == "--venue") {
      if (!allow_venue) return "--venue is not a flag of this command";
      if (!value(v)) return "--venue needs a name";
      if (!plane.venue || !plane.venue(v, scope.venue))
        return "no venue named '" + std::string(v) + "'";
    } else if (a == "--max-slippage-bps") {
      if (!allow_slippage) return "--max-slippage-bps is not a flag of this command";
      if (!value(v)) return "--max-slippage-bps needs a number";
      const auto r = std::from_chars(v.data(), v.data() + v.size(), scope.slippage_bps);
      if (r.ec != std::errc{} || r.ptr != v.data() + v.size() || scope.slippage_bps <= 0)
        return "--max-slippage-bps needs whole basis points > 0";
    } else if (a == "--group" && allow_source) {
      if (!value(v)) return "--group needs a name of [strategy.groups]";
      scope.group = std::string(v);
    } else if (a == "--reset" && allow_source) {
      if (!value(v)) return "--reset needs a parameter name";
      scope.reset.emplace_back(v);
    } else if (a == "--source") {
      if (!allow_source) return "--source is not a flag of this command";
      if (!value(v)) return "--source needs a name, e.g. manual or scheduled:drain";
      if (v.size() >= ParamUpdateMsg::kSourceLen)
        return "--source is at most " + std::to_string(ParamUpdateMsg::kSourceLen - 1) + " bytes";
      scope.source = std::string(v);
    } else if (allow_values && a.find('=') != std::string_view::npos) {
      const std::size_t eq = a.find('=');
      if (eq == 0 || eq + 1 == a.size()) return "'" + std::string(a) + "' is not name=value";
      scope.values.emplace_back(std::string(a.substr(0, eq)), std::string(a.substr(eq + 1)));
    } else {
      return "unexpected argument '" + std::string(a) + "'";
    }
  }
  return {};
}

std::string scope_text(const ControlPlane& plane, const Scope& s) {
  if (s.instrument.valid() && plane.instruments != nullptr)
    return " (instrument " + std::string(plane.instruments->get(s.instrument).symbol.view()) + ")";
  if (s.venue.valid()) return " (venue " + std::to_string(s.venue.value) + ")";
  return " (every instrument)";
}

std::string submit_control(ControlPlane& plane,
                           ControlCommand cmd,
                           const Scope& scope,
                           std::uint64_t arg,
                           std::string_view what) {
  if (!plane.submit) return error("this session has no control ring");
  ControlMsg m{};
  init_header(m, EventType::Control, scope.instrument, scope.venue);
  m.command = cmd;
  m.arg = arg;
  m.hdr.recv_ts = wall_now();
  if (!plane.submit(m.hdr)) return error("the control ring is full; try again");
  return ok(std::string(what) + scope_text(plane, scope));
}

std::string parse_bool(bool& out, std::string_view value) {
  if (value == "true" || value == "1" || value == "on") {
    out = true;
  } else if (value == "false" || value == "0" || value == "off") {
    out = false;
  } else {
    return "'" + std::string(value) + "' is not true or false";
  }
  return {};
}

// `limits key=value ...`: the session's current limits with the named keys replaced.
std::string parse_limit(RiskLimits& l, std::string_view key, std::string_view value) {
  const auto decimal = [&](auto& field) -> std::string {
    using F = std::remove_reference_t<decltype(field)>;
    const auto v = F::from_decimal(value);
    if (!v) return "'" + std::string(value) + "' is not a decimal";
    field = *v;
    return {};
  };
  const auto integer = [&](auto& field) -> std::string {
    std::int64_t v = 0;
    const auto r = std::from_chars(value.data(), value.data() + value.size(), v);
    if (r.ec != std::errc{} || r.ptr != value.data() + value.size() || v < 0)
      return "'" + std::string(value) + "' is not a whole number >= 0";
    field = static_cast<std::remove_reference_t<decltype(field)>>(v);
    return {};
  };
  if (key == "max_order_qty") return decimal(l.max_order_qty);
  if (key == "max_order_notional") return decimal(l.max_order_notional);
  if (key == "max_position") return decimal(l.max_position);
  if (key == "max_loss") return decimal(l.max_loss);
  if (key == "max_gross_notional") return decimal(l.max_gross_notional);
  if (key == "max_net_notional") return decimal(l.max_net_notional);
  if (key == "max_open_orders") return integer(l.max_open_orders);
  if (key == "price_collar_bps") return integer(l.price_collar_bps);
  if (key == "fat_finger_bps") return integer(l.fat_finger_bps);
  if (key == "orders_per_sec") return integer(l.orders_per_sec);
  if (key == "burst") return integer(l.burst);
  if (key == "max_feed_lag_ms") return integer(l.max_feed_lag_ms);
  if (key == "stale_md_ms") {
    std::int64_t ms = 0;
    const auto r = std::from_chars(value.data(), value.data() + value.size(), ms);
    if (r.ec != std::errc{} || r.ptr != value.data() + value.size() || ms < 0)
      return "'" + std::string(value) + "' is not a whole number of milliseconds >= 0";
    l.stale_md = milliseconds(ms);
    return {};
  }
  if (key == "stp") return parse_bool(l.stp, value);
  return "unknown limit '" + std::string(key) +
         "' (max_order_qty, max_order_notional, max_position, max_open_orders, price_collar_bps, "
         "fat_finger_bps, stale_md_ms, max_loss, max_gross_notional, max_net_notional, "
         "orders_per_sec, burst, stp, max_feed_lag_ms, check_balance)";
}

// The limit is on: a positive number, or true.
constexpr bool limit_on(bool v) noexcept {
  return v;
}
constexpr bool limit_on(std::int64_t v) noexcept {
  return v > 0;
}
template <class Tag>
constexpr bool limit_on(Fixed<Tag> v) noexcept {
  return v.is_positive();
}

}  // namespace

std::string_view control_usage() noexcept {
  return kUsage;
}

std::string control_command(std::string_view request, ControlPlane& plane) {
  const std::vector<std::string_view> tokens = tokenize(request);
  if (tokens.empty()) return error("empty command; `help` lists them");
  const std::string_view verb = tokens[0];
  const std::span<const std::string_view> args(tokens.data() + 1, tokens.size() - 1);

  if (verb == "help") return std::string(kUsage);
  if (verb == "status") {
    if (!plane.status) return error("this session publishes no status");
    return plane.status();
  }
  if (verb == "pull" || verb == "resume" || verb == "flatten") {
    Scope scope;
    const bool flatten = verb == "flatten";
    if (const std::string err = parse_args(plane, args, !flatten, flatten, false, scope);
        !err.empty()) {
      return error(err);
    }
    if (scope.instrument.valid() && scope.venue.valid())
      return error("give --instrument or --venue, not both");
    if (flatten)
      return submit_control(plane,
                            ControlCommand::Flatten,
                            scope,
                            static_cast<std::uint64_t>(scope.slippage_bps),
                            "flatten queued");
    return submit_control(
        plane,
        verb == "pull" ? ControlCommand::PullQuotes : ControlCommand::ResumeQuotes,
        scope,
        0,
        std::string(verb) + " queued");
  }
  if (verb == "pool" && !args.empty() && args[0] == "sweep") {
    Scope scope;
    std::uint64_t arg = kSweepNow;
    std::string what;
    if (args.size() == 3 && (args[1] == "on" || args[1] == "off" || args[1] == "pause")) {
      VenueId venue = VenueId::invalid();
      if (!plane.venue || !plane.venue(args[2], venue))
        return error("no venue named '" + std::string(args[2]) + "'");
      scope.venue = venue;
      arg = args[1] == "on" ? kSweepOn : args[1] == "off" ? kSweepOff : kSweepPause;
      what = "pool sweep " + std::string(args[1]) + " queued";
    } else if (args.size() == 2) {
      std::string err;
      if (!find_instrument(plane, args[1], scope.instrument, err)) return error(err);
      scope.venue = plane.instruments->get(scope.instrument).venue;
      what = "pool sweep " + std::string(args[1]) + " queued";
    } else {
      return error("pool sweep takes on|off|pause VENUE, or SYM");
    }
    return submit_control(plane, ControlCommand::PoolSweep, scope, arg, what);
  }
  if (verb == "pool") {
    const bool unpinned = args.size() == 4 && args[3] == "--free";
    if ((args.size() != 3 && !unpinned) || args[0] != "home")
      return error("pool takes home SYM ACCOUNT [--free], or sweep");
    Scope scope;
    std::string err;
    if (!find_instrument(plane, args[1], scope.instrument, err)) return error(err);
    VenueId account = VenueId::invalid();
    if (!plane.venue || !plane.venue(args[2], account))
      return error("no venue named '" + std::string(args[2]) + "'");
    if (plane.home_refusal) {
      if (const std::string why = plane.home_refusal(scope.instrument, account); !why.empty())
        return error(why);
    }
    const Instrument& inst = plane.instruments->get(scope.instrument);
    scope.venue = inst.venue;
    return submit_control(
        plane,
        ControlCommand::PoolHome,
        scope,
        pool_home_arg(account, HomeSource::Operator) | (unpinned ? kPoolHomeFree : 0),
        "pool home " + std::string(args[2]) + (unpinned ? " (free)" : " (pinned)") + " queued");
  }
  if (verb == "reduce-only") {
    if (args.empty() || (args[0] != "on" && args[0] != "off"))
      return error("reduce-only takes on or off, then --instrument SYM or --venue NAME");
    const bool on = args[0] == "on";
    Scope scope;
    if (const std::string err = parse_args(plane, args.subspan(1), true, false, false, scope);
        !err.empty())
      return error(err);
    if (scope.instrument.valid() && scope.venue.valid())
      return error("give --instrument or --venue, not both");
    return submit_control(plane,
                          ControlCommand::ReduceOnly,
                          scope,
                          on ? 1 : 0,
                          on ? "reduce-only on queued" : "reduce-only off queued");
  }
  if (verb == "param") {
    Scope scope;
    if (const std::string err = parse_args(plane, args, false, false, true, scope, true);
        !err.empty())
      return error(err);
    if (scope.values.empty() && scope.reset.empty())
      return error("param needs at least one name=value or --reset name");
    if (!scope.values.empty() && !scope.reset.empty())
      return error("param takes name=value pairs or --reset names, not both");
    if (scope.instrument.valid() && !scope.group.empty())
      return error("give --instrument or --group, not both");
    if (!plane.params) return error("this session takes no parameter updates");
    const ControlPlane::ParamResult r = plane.params({std::move(scope.values),
                                                      scope.instrument,
                                                      scope.group,
                                                      std::move(scope.reset),
                                                      scope.source});
    if (!r.error.empty()) return error(r.error);
    // Queued, not applied: the engine applies it at its next step and `params` then shows the seq.
    std::string what = "param queued";
    if (r.seq != 0) what += " seq=" + std::to_string(r.seq);
    if (!scope.source.empty()) what += " source=" + scope.source;
    if (!scope.group.empty()) return ok(what + " (group " + scope.group + ")");
    return ok(what + scope_text(plane, scope));
  }
  if (verb == "ab") {
    if (!plane.ab) return error("this session runs no [ab] test");
    ControlPlane::AbRequest req;
    if (args.size() == 1 && args[0] == "stop") {
      req.kind = ControlPlane::AbRequest::Kind::Stop;
    } else if (args.size() == 2 && args[0] == "promote") {
      req.kind = ControlPlane::AbRequest::Kind::Promote;
      req.arm = std::string(args[1]);
    } else if (!args.empty()) {
      return error("ab takes nothing, stop, or promote <arm>");
    }
    return plane.ab(req);
  }
  if (verb == "params") {
    Scope scope;
    if (const std::string err = parse_args(plane, args, false, false, false, scope); !err.empty())
      return error(err);
    if (!plane.describe_params) return error("this session takes no parameter updates");
    return ok(plane.describe_params(scope.instrument));
  }
  if (verb == "limits") {
    // --force: the operator means to turn a limit off.
    std::vector<std::string_view> rest;
    bool force = false;
    for (const std::string_view a : args) {
      if (a == "--force") {
        force = true;
      } else {
        rest.push_back(a);
      }
    }
    Scope scope;
    if (const std::string err = parse_args(plane, rest, false, false, true, scope); !err.empty())
      return error(err);
    if (scope.values.empty()) return error("limits needs at least one key=value");
    RiskLimits next = plane.limits;
    bool check_balance = plane.check_balance;
    bool plain = false;
    // factor.<NAME>.max_net (underlying.<BASE>.max_net, the same): one message per factor, after
    // the [risk] keys.
    std::vector<std::pair<std::size_t, Qty>> und;
    constexpr std::string_view kMaxNet = ".max_net";
    for (const auto& [key, value] : scope.values) {
      const std::string_view k = key;
      const std::string_view prefix = k.starts_with("factor.")       ? "factor."
                                      : k.starts_with("underlying.") ? "underlying."
                                                                     : "";
      if (!prefix.empty()) {
        if (!k.ends_with(kMaxNet) || k.size() <= prefix.size() + kMaxNet.size())
          return error("'" + key + "': expected " + std::string(prefix) + "<NAME>.max_net");
        const std::string_view name =
            k.substr(prefix.size(), k.size() - prefix.size() - kMaxNet.size());
        std::size_t u = 0;
        while (u < plane.underlyings.size() && !same_currency(plane.underlyings[u].first, name))
          ++u;
        if (u == plane.underlyings.size())
          return error("factor " + std::string(name) +
                       " is not in this session (add a [factors] or [risk.underlying] section, "
                       "max_net = 0 tracks it without a limit, and restart)");
        const auto q = Qty::from_decimal(value);
        if (!q || q->raw < 0) return error("'" + value + "' is not a non-negative decimal");
        und.emplace_back(u, *q);
        continue;
      }
      if (key == "check_balance") {
        if (const std::string err = parse_bool(check_balance, value); !err.empty())
          return error(err);
      } else if (const std::string err = parse_limit(next, key, value); !err.empty()) {
        return error(err);
      }
      plain = true;
    }
    // A limit that is on and would be off: refused without --force.
    std::vector<std::string> off;
    for_each_changed_limit(plane.limits, next, [&](std::string_view k, auto before, auto after) {
      if (k != "burst" && limit_on(before) && !limit_on(after)) off.emplace_back(k);
    });
    if (plane.check_balance && !check_balance) off.emplace_back("check_balance");
    for (const auto& [u, max_net] : und) {
      if (plane.underlyings[u].second.is_positive() && max_net.is_zero())
        off.push_back("factor." + plane.underlyings[u].first + ".max_net");
    }
    if (!off.empty() && !force) {
      std::string names;
      for (const std::string& k : off) names += (names.empty() ? "" : ", ") + k;
      return error("this turns off " + names + "; add --force to mean it");
    }
    // A loss or exposure limit turned on where the totals add unrelated currencies would compare
    // a meaningless sum (fastmm-live refuses max_loss at start-up there).
    if (!plane.totals_one_currency && next.reads_totals() && !plane.limits.reads_totals())
      return error(
          "the instruments settle in more than one currency and [accounting] does not convert "
          "them: max_loss, max_gross_notional and max_net_notional would compare unrelated sums");
    if (!plane.submit) return error("this session has no control ring");
    if (plain) {
      ControlLimitsMsg m{};
      init_header(m, EventType::Control);
      m.command = ControlCommand::SetLimits;
      m.arg = kLimitsCheckBalance | (check_balance ? kLimitsCheckBalanceOn : 0) |
              (off.empty() ? 0 : kLimitsForced);
      m.limits = next;
      m.hdr.recv_ts = wall_now();
      if (!plane.submit(m.hdr)) return error("the control ring is full; try again");
      plane.limits = next;
      plane.check_balance = check_balance;
    }
    for (const auto& [u, max_net] : und) {
      ControlUnderlyingMsg m{};
      init_header(m, EventType::Control);
      m.command = ControlCommand::SetUnderlyingLimit;
      m.underlying = static_cast<std::uint8_t>(u);
      m.flags = plane.underlyings[u].second.is_positive() && max_net.is_zero()
                    ? static_cast<std::uint8_t>(kLimitsForced)
                    : std::uint8_t{0};
      m.arg = static_cast<std::uint64_t>(max_net.raw);
      m.name = UnderlyingName(plane.underlyings[u].first);
      m.hdr.recv_ts = wall_now();
      if (!plane.submit(m.hdr)) return error("the control ring is full; try again");
      plane.underlyings[u].second = max_net;
    }
    return ok("limits queued (" + std::to_string(scope.values.size()) + " key(s))");
  }
  if (verb == "universe") {
    if (args.empty() ||
        (args[0] != "add" && args[0] != "tier" && args[0] != "retire" && args[0] != "list"))
      return error(
          "usage: universe add VENUE:SYM [--tier T] | universe tier SYM T | universe retire SYM "
          "| universe list");
    if (plane.instruments == nullptr) return error("this session has no instrument table");
    if (args[0] == "list") {
      std::string out = fmt::format("ok {} instruments\n", plane.instruments->size());
      for (const Instrument& i : *plane.instruments) {
        std::string_view venue_name = "?";
        if (plane.venue_names != nullptr && i.venue.value < plane.venue_names->size())
          venue_name = (*plane.venue_names)[i.venue.value];
        out += fmt::format("{} {}:{} {} tick={} lot={} min_qty={} min_notional={}\n",
                           i.id.value,
                           venue_name,
                           i.symbol.view(),
                           to_string(i.status),
                           decimal(i.tick),
                           decimal(i.lot),
                           decimal(i.min_qty),
                           decimal(i.min_notional));
      }
      return out;
    }
    if (args[0] == "tier") {
      Tier tier{};
      if (args.size() != 3 || !parse_tier(args[2], tier))
        return error("usage: universe tier SYM known|watched|quoted");
      Scope scope;
      std::string err;
      if (!find_instrument(plane, args[1], scope.instrument, err)) return error(err);
      return submit_control(plane,
                            ControlCommand::SetTier,
                            scope,
                            static_cast<std::uint64_t>(tier),
                            fmt::format("tier {}", to_string(tier)));
    }
    if (args[0] == "retire") {
      if (args.size() != 2) return error("usage: universe retire SYM");
      Scope scope;
      std::string err;
      if (!find_instrument(plane, args[1], scope.instrument, err)) return error(err);
      return submit_control(plane, ControlCommand::Retire, scope, 0, "retire");
    }
    // add VENUE:SYM [--tier T]
    if (args.size() != 2 && args.size() != 4)
      return error("usage: universe add VENUE:SYM [--tier known|watched|quoted]");
    Tier tier = Tier::Quoted;
    if (args.size() == 4 && (args[2] != "--tier" || !parse_tier(args[3], tier)))
      return error("usage: universe add VENUE:SYM [--tier known|watched|quoted]");
    const std::size_t colon = args[1].find(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 == args[1].size())
      return error("name the venue: universe add VENUE:SYM");
    const std::string_view venue_name = args[1].substr(0, colon);
    const std::string_view symbol = args[1].substr(colon + 1);
    VenueId venue = VenueId::invalid();
    if (!plane.venue || !plane.venue(venue_name, venue))
      return error("no venue named '" + std::string(venue_name) + "'");
    if (!plane.listing) return error("this session lists no instruments while it runs");
    if (const std::string why = plane.listing(venue); !why.empty()) return error(why);
    if (!plane.submit) return error("this session has no control ring");
    ControlInstrumentMsg m{};
    init_header(m, EventType::Control, InstrumentId{}, venue);
    m.command = ControlCommand::ListInstrument;
    m.arg = static_cast<std::uint64_t>(tier);
    if (!m.symbol.assign(symbol)) return error("the symbol is too long");
    m.hdr.recv_ts = wall_now();
    if (!plane.submit(m.hdr)) return error("the control ring is full; try again");
    return ok(fmt::format("{}:{} asked for as {}; `universe list` shows it once listed",
                          venue_name,
                          symbol,
                          to_string(tier)));
  }
  if (verb == "kill") {
    if (!args.empty()) return error("kill takes no arguments");
    if (!plane.submit) return error("this session has no control ring");
    ControlMsg m{};
    init_header(m, EventType::Control);
    m.command = ControlCommand::TripKill;
    m.hdr.recv_ts = wall_now();
    if (!plane.submit(m.hdr)) return error("the control ring is full; try again");
    return ok("kill queued (quotes pulled, every order cancelled; the position stays)");
  }
  if (verb == "unkill") {
    if (!args.empty()) return error("unkill takes no arguments");
    if (!plane.clear_kill) return error("this session cannot clear its kill switch");
    if (!plane.clear_kill()) return error("the control ring is full; try again");
    return ok("kill switch cleared");
  }
  if (verb == "log-reopen") {
    if (!args.empty()) return error("log-reopen takes no arguments");
    if (!Logger::instance().reopen()) return error("no log file to reopen, or it cannot be opened");
    return ok("log file reopened");
  }
  if (verb == "stop") {
    if (!args.empty()) return error("stop takes no arguments");
    if (!plane.request_stop) return error("this session cannot be stopped over the socket");
    plane.request_stop();
    return ok("stopping (kill switch, cancel-all, shutdown)");
  }
  if (verb == "handoff") {
    const bool keep = args.size() == 1 && args[0] == "keep";
    if (!args.empty() && !keep) return error("handoff takes no argument but keep");
    if (!plane.handoff) return error("this session cannot hand over");
    const ControlPlane::Handoff h = plane.handoff(keep);
    if (!h.error.empty()) return error(h.error);
    if (h.kept != 0)
      return ok(
          "handing over, keeping the orders (nothing new sent, the instance lock goes last, "
          "the orders cancelled if the successor has not settled them in time)");
    if (keep)
      return ok(
          "handing over (no venue can keep the orders: kill switch, cancel-all, shutdown; "
          "the instance lock goes last)");
    return ok("handing over (kill switch, cancel-all, shutdown; the instance lock goes last)");
  }
  if (verb == "succession") {
    if (!args.empty()) return error("succession takes no arguments");
    if (!plane.succession) return error("this session reports no succession");
    return plane.succession();
  }
  if (verb == "journal") {
    if (!args.empty()) return error("journal takes no arguments");
    const std::string path = plane.journal ? plane.journal() : std::string();
    if (path.empty()) return error("this session writes no journal");
    return ok(path);
  }
  return error("unknown command '" + std::string(verb) + "'; `help` lists them");
}

// ---- the listener --------------------------------------------------------------------------

namespace {
// One datagram. A reply longer than the kernel takes (net.core.wmem_default, 208 KiB unless raised)
// is cut at a line end and says so: a client that hears nothing cannot tell that from a hang.
void send_reply(int fd, std::string reply) {
  std::size_t room = reply.size();
  while (::send(fd, reply.data(), reply.size(), MSG_NOSIGNAL) < 0 && errno == EMSGSIZE &&
         room > 1024) {
    room = room / 4 * 3;
    const std::size_t line = reply.rfind('\n', room);
    reply.resize(line == std::string::npos ? room : line + 1);
    reply += "... cut: the reply is longer than one datagram\n";
  }
}
}  // namespace

ControlSocket::~ControlSocket() {
  close();
}

int listen_seqpacket(const std::string& path, std::string* error_out) {
  int fd = -1;
  const auto fail = [&](const std::string& what) {
    if (error_out != nullptr) *error_out = what;
    if (fd >= 0) ::close(fd);
    return -1;
  };
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() + 1 > sizeof addr.sun_path)
    return fail("path is longer than " + std::to_string(sizeof addr.sun_path - 1) + " bytes");
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  std::error_code ec;
  if (const std::filesystem::path p(path); p.has_parent_path())
    std::filesystem::create_directories(p.parent_path(), ec);
  // A socket left behind by a session that crashed is ours to replace; anything else is not.
  if (std::filesystem::exists(path, ec)) {
    if (!std::filesystem::is_socket(path, ec)) return fail(path + " exists and is not a socket");
    std::filesystem::remove(path, ec);
  }
  fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) return fail(std::string("socket: ") + std::strerror(errno));
  // Between bind() and chmod() the socket would be world-writable with a permissive umask.
  const mode_t old_umask = ::umask(0177);
  const int rc = ::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr);
  const int bind_errno = errno;
  ::umask(old_umask);
  if (rc != 0) return fail("bind " + path + ": " + std::strerror(bind_errno));
  if (::chmod(path.c_str(), S_IRUSR | S_IWUSR) != 0)
    return fail("chmod " + path + ": " + std::strerror(errno));
  if (::listen(fd, 8) != 0) return fail("listen: " + std::string(std::strerror(errno)));
  return fd;
}

bool ControlSocket::open(const std::string& path, std::string* error_out) {
  close();
  listen_fd_ = listen_seqpacket(path, error_out);
  if (listen_fd_ < 0) return false;
  path_ = path;
  return true;
}

void ControlSocket::drop(std::size_t i) noexcept {
  ::close(conns_[i].fd);
  conns_.erase(conns_.begin() + static_cast<std::ptrdiff_t>(i));
}

void ControlSocket::add_poll_fds(std::vector<pollfd>& fds) const {
  if (listen_fd_ < 0) return;
  fds.push_back(pollfd{listen_fd_, POLLIN, 0});
  for (const Conn& c : conns_) fds.push_back(pollfd{c.fd, POLLIN, 0});
}

void ControlSocket::poll(ControlPlane& plane) {
  poll(Handler([&plane](std::string_view request) { return control_command(request, plane); }));
}

void ControlSocket::poll(const Handler& handle) {
  if (listen_fd_ < 0) return;
  const std::int64_t now = steady_now().ns;
  for (std::size_t i = 0; i < kMaxConnections; ++i) {
    const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) break;
    if (conns_.size() >= kMaxConnections) {
      ::close(fd);  // a client that holds a slot without sending must not lock everyone out
      continue;
    }
    conns_.push_back(Conn{fd, now + kIdleTimeoutNs});
  }
  for (std::size_t i = conns_.size(); i > 0; --i) {
    Conn& c = conns_[i - 1];
    char buf[kMaxRequestBytes];
    const ssize_t n = ::recv(c.fd, buf, sizeof buf, 0);
    // EAGAIN (== EWOULDBLOCK on Linux): nothing has arrived on this connection yet.
    if (n < 0 && errno == EAGAIN) {
      if (now >= c.deadline_ns) drop(i - 1);
      continue;
    }
    if (n <= 0) {
      drop(i - 1);
      continue;
    }
    ++requests_;
    const std::string reply = handle(std::string_view(buf, static_cast<std::size_t>(n)));
    FASTMM_LOG_INFO("control socket: {} -> {}",
                    std::string_view(buf, static_cast<std::size_t>(n)),
                    std::string_view(reply).substr(0, reply.find('\n')));
    send_reply(c.fd, reply);
    drop(i - 1);  // one command per connection
  }
}

void ControlSocket::close() noexcept {
  for (const Conn& c : conns_) ::close(c.fd);
  conns_.clear();
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  if (!path_.empty()) {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    path_.clear();
  }
}

// ---- the client ----------------------------------------------------------------------------

ControlReply control_request(const std::string& path,
                             std::string_view request,
                             int timeout_ms,
                             std::string& reply) {
  reply.clear();
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() + 1 > sizeof addr.sun_path) {
    reply = "socket path is too long";
    return ControlReply::Unreachable;
  }
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    reply = std::string("socket: ") + std::strerror(errno);
    return ControlReply::Unreachable;
  }
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = static_cast<suseconds_t>(timeout_ms % 1000) * 1000;
  static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv));
  static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv));
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
    reply = std::strerror(errno);
    ::close(fd);
    return ControlReply::Unreachable;
  }
  if (request.empty()) {  // a probe: something is listening
    ::close(fd);
    return ControlReply::Answered;
  }
  if (::send(fd, request.data(), request.size(), MSG_NOSIGNAL) < 0) {
    reply = std::string("send: ") + std::strerror(errno);
    ::close(fd);
    return ControlReply::NoReply;
  }
  // The datagram's length first: a status with a large instrument table passes any fixed buffer.
  char probe = 0;
  ssize_t n = ::recv(fd, &probe, sizeof probe, MSG_PEEK | MSG_TRUNC);
  std::string buf(n > 0 ? static_cast<std::size_t>(n) : 0, '\0');
  if (n > 0) n = ::recv(fd, buf.data(), buf.size(), 0);
  ::close(fd);
  if (n <= 0) {
    reply = "no reply within " + std::to_string(timeout_ms) + " ms";
    return ControlReply::NoReply;
  }
  buf.resize(static_cast<std::size_t>(n));
  reply = std::move(buf);
  return ControlReply::Answered;
}

}  // namespace fastmm::live
