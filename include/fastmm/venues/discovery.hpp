#pragma once
// Discovery: what a connector with VenueCaps::discovery keeps to list instruments by its
// [[universe]] rules (core/universe.hpp) while the session runs.
//
//   * set_universe() hands it the rules that name the venue; read_due() says when the venue's
//     instrument list is to be read again (at once, then every one of the rules' shortest
//     refresh_s);
//   * for each instrument of a read, offer() emits an InstrumentListMsg (cause kDiscovered, no id)
//     into the order sink when a rule matches it, the symbol table does not hold it and it was not
//     offered before in this session. The engine gives it an id, or refuses it (the table is full,
//     it settles in a currency the session cannot account for); either way it is offered once, so
//     a refusal is not asked again every read.
//
// Reactor thread. Nothing here is on the market-data or order path.
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/universe.hpp"
#include "fastmm/venues/event_sink.hpp"
#include "fastmm/venues/order_events.hpp"
#include "fastmm/venues/symbology.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fastmm::venues {

class Discovery {
 public:
  void configure(std::vector<UniverseRule> rules) {
    rules_ = std::move(rules);
    period_ns_ = 0;
    for (const UniverseRule& r : rules_) {
      const std::int64_t p = r.refresh_s * 1'000'000'000;
      if (period_ns_ == 0 || p < period_ns_) period_ns_ = p;
    }
  }
  [[nodiscard]] bool active() const noexcept { return !rules_.empty(); }
  [[nodiscard]] const std::vector<UniverseRule>& rules() const noexcept { return rules_; }
  [[nodiscard]] std::int64_t period_ns() const noexcept { return period_ns_; }

  // A read is due at `now_ns` (the connector's monotonic clock): none was made yet, or the period
  // has passed since the last one started; and none is in flight.
  [[nodiscard]] bool read_due(std::int64_t now_ns) const noexcept {
    if (!active() || in_flight_) return false;
    return reads_ == 0 || now_ns - last_ns_ >= period_ns_;
  }
  void started(std::int64_t now_ns) noexcept {
    last_ns_ = now_ns;
    in_flight_ = true;
    ++reads_;
  }
  void finished() noexcept { in_flight_ = false; }
  [[nodiscard]] bool in_flight() const noexcept { return in_flight_; }

  // Whether a rule matches `inst` at wall time `wall_ns`; `tier` takes the first such rule's.
  [[nodiscard]] bool match(const Instrument& inst,
                           std::int64_t wall_ns,
                           Tier& tier) const noexcept {
    for (const UniverseRule& r : rules_) {
      if (!r.matches(inst, wall_ns)) continue;
      tier = r.tier;
      return true;
    }
    return false;
  }

  // One instrument of a read of the venue's list (`inst.venue` the venue's id, no id of its own).
  // True when it went to the engine.
  bool offer(EventSink& sink,
             const SymbolTable& symbols,
             const Instrument& inst,
             std::int64_t wall_ns) {
    Tier tier = Tier::Known;
    if (!match(inst, wall_ns, tier)) return false;
    if (symbols.find(inst.venue, inst.symbol.view()).valid()) return false;
    std::string key(inst.symbol.view());
    if (offered_.contains(key)) return false;
    if (!emit_instrument_list(sink,
                              inst.venue,
                              inst,
                              static_cast<std::uint64_t>(tier),
                              InstrumentListMsg::kDiscovered))
      return false;  // the ring is full: the next read offers it again
    offered_.insert(std::move(key));
    ++listed_;
    return true;
  }

  // Reads made, and instruments handed to the engine.
  [[nodiscard]] std::uint64_t reads() const noexcept { return reads_; }
  [[nodiscard]] std::uint64_t listed() const noexcept { return listed_; }

 private:
  std::vector<UniverseRule> rules_;
  std::unordered_set<std::string> offered_;
  std::int64_t period_ns_ = 0;
  std::int64_t last_ns_ = 0;
  std::uint64_t reads_ = 0;
  std::uint64_t listed_ = 0;
  bool in_flight_ = false;
};

}  // namespace fastmm::venues
