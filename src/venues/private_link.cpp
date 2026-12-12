#include "fastmm/venues/private_link.hpp"

#include "fastmm/core/log.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/venues/order_events.hpp"

namespace fastmm::venues {

LinkChange PrivateLink::on_state(net::ConnState s,
                                 std::string_view venue_name,
                                 VenueId venue,
                                 EventSink& order_sink,
                                 bool reconciles) {
  const bool up = s == net::ConnState::Live || s == net::ConnState::Stale;
  if (up == up_) return LinkChange::None;
  up_ = up;
  if (!up) {
    emit_connection_state(order_sink, venue, 1, ConnState::Disconnected, 0, link_);
    FASTMM_LOG_WARN("{}: {} channel lost", venue_name, what_);
    return LinkChange::Lost;
  }
  const bool first = !was_up_;
  was_up_ = true;
  const bool follows = reconciles && (!first || role_ == LinkRole::Sweeps);
  emit_connection_state(order_sink,
                        venue,
                        1,
                        ConnState::Live,
                        0,
                        link_,
                        follows ? ConnectionStateMsg::kReconcileFollows : std::uint8_t{0});
  FASTMM_LOG_INFO("{}: {} channel -> Live", venue_name, what_);
  return first ? LinkChange::FirstUp : LinkChange::BackUp;
}

}  // namespace fastmm::venues
