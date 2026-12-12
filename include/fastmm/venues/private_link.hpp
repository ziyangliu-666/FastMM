#pragma once
// PrivateLink: one of a venue's private connections (the user stream, the order connection) as the
// engine sees it, a link of channel 1 (ConnectionStateMsg::link). Every connector has one per
// private connection and feeds it the transport's states; it reports the transitions to the engine
// and tells the connector what each one asks of it.
//
//   PrivateLink user_{"user", 0, LinkRole::Sweeps};
//   PrivateLink orders_{"order", 1, LinkRole::Reconciles};
//
//   void FooVenue::on_order_state(net::ConnState s) {
//     switch (orders_.on_state(s, cfg_.name, id_, *order_sink_, reconcile_.enabled())) {
//       case LinkChange::None: return;
//       case LinkChange::FirstUp: drain_outbound(); return;
//       case LinkChange::BackUp: drain_outbound(); reconcile_.request(); return;
//       case LinkChange::Lost: ...cancel_on_order_channel_loss...
//     }
//   }
//
// While any link that has reported is down the engine sends the venue no new order, and after a
// link is back it waits for the reconciliation announced here (ConnectionStateMsg::
// kReconcileFollows): a fill made meanwhile is known only then. Two connections must therefore
// have two link numbers, or one coming back hides that the other is still down.
#include "fastmm/core/strong_id.hpp"
#include "fastmm/net/connection.hpp"
#include "fastmm/venues/event_sink.hpp"

#include <cstdint>
#include <string_view>

namespace fastmm::venues {

enum class LinkChange : std::uint8_t {
  None,     // nothing to do: a handshake step, or a quiet channel going Stale and coming back
  FirstUp,  // live for the first time
  BackUp,   // live again after a loss: reconcile (the engine has been told one follows)
  Lost,     // was live and is not any more
};

// What the connector does when the link is up for the first time.
enum class LinkRole : std::uint8_t {
  Sweeps,      // ReconcileDriver::sweep(), the start-up reconciliation
  Reconciles,  // nothing: another link sweeps
};

class PrivateLink {
 public:
  // `what` names the connection in the log ("user", "order", ...) and outlives the link.
  constexpr PrivateLink(std::string_view what, std::uint8_t link, LinkRole role) noexcept
      : what_(what), link_(link), role_(role) {}

  // The transport moved to `s`. `reconciles`: the connector reconciles now when asked
  // (ReconcileDriver::enabled()); announcing one that never comes would hold its orders for good.
  LinkChange on_state(net::ConnState s,
                      std::string_view venue_name,
                      VenueId venue,
                      EventSink& order_sink,
                      bool reconciles);

  // Live, or quiet (Stale: normal on a private connection, and never reported).
  [[nodiscard]] constexpr bool up() const noexcept { return up_; }

 private:
  std::string_view what_;
  std::uint8_t link_;
  LinkRole role_;
  bool up_ = false;
  bool was_up_ = false;
};

}  // namespace fastmm::venues
