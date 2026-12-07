// The permit table (core/permit.hpp): levels held over the session, a venue and an instrument
// combine into each instrument's byte; a holder holds one level per scope and releasing it lifts
// only its own; the blocker is the tightest level's first holder; reduce-only counts follow every
// scope; release_scoped clears a holder's venues and instruments and leaves the session alone.
#include "fastmm/core/permit.hpp"

#include <doctest/doctest.h>

using namespace fastmm;

namespace {
constexpr VenueId kA{0};
constexpr VenueId kB{1};
constexpr InstrumentId kX{0};
constexpr InstrumentId kY{1};
constexpr InstrumentId kZ{2};

PermitTable table() {
  PermitTable t(8);
  t.place(kX, kA);
  t.place(kY, kA);
  t.place(kZ, kB);
  return t;
}
}  // namespace

TEST_CASE("core.permit: nothing held quotes everywhere") {
  const PermitTable t = table();
  CHECK(t.session() == 0);
  for (const InstrumentId id : {kX, kY, kZ}) {
    CHECK(t.quotes(id));
    CHECK_FALSE(t.reduce_only(id));
    CHECK(t.blocker(id).level == Permit::Quote);
  }
  CHECK(t.reduce_count() == 0);
}

TEST_CASE("core.permit: a scope's level reaches its instruments only") {
  PermitTable t = table();
  CHECK(t.set(PermitHolder::Operator, Permit::Pull, kA));
  CHECK_FALSE(t.quotes(kX));
  CHECK_FALSE(t.quotes(kY));
  CHECK(t.quotes(kZ));
  CHECK(t.session() == 0);
  const PermitTable::Blocker b = t.blocker(kX);
  CHECK(b.level == Permit::Pull);
  CHECK(b.holder == PermitHolder::Operator);
  CHECK(b.scope == PermitScope::Venue);
  // Holding the same again changes nothing.
  CHECK_FALSE(t.set(PermitHolder::Operator, Permit::Pull, kA));
  CHECK(t.set(PermitHolder::Operator, Permit::Quote, kA));
  CHECK(t.quotes(kX));
}

TEST_CASE("core.permit: holders are independent, and the tightest one is the blocker") {
  PermitTable t = table();
  t.set(PermitHolder::Reconcile, Permit::Hold);
  t.set(PermitHolder::Window, Permit::Pull, kY);
  CHECK_FALSE(t.quotes(kX));  // the session's hold
  CHECK(t.blocker(kX).holder == PermitHolder::Reconcile);
  CHECK(t.blocker(kX).level == Permit::Hold);
  // Pull is tighter than Hold, whatever the scope.
  CHECK(t.blocker(kY).holder == PermitHolder::Window);
  CHECK(t.blocker(kY).scope == PermitScope::Instrument);
  // Among holders of one level the first in PermitHolder's order.
  t.set(PermitHolder::Kill, Permit::Pull, kA);
  CHECK(t.blocker(kY).holder == PermitHolder::Kill);
  CHECK(t.blocker(kY).scope == PermitScope::Venue);
  // Releasing one holder leaves the other's.
  t.set(PermitHolder::Reconcile, Permit::Quote);
  t.set(PermitHolder::Kill, Permit::Quote, kA);
  CHECK(t.quotes(kX));
  CHECK_FALSE(t.quotes(kY));
  CHECK(t.quotes(kZ));
}

TEST_CASE("core.permit: a holder holds one level per scope") {
  PermitTable t = table();
  t.set(PermitHolder::Strategy, Permit::Pull, kX);
  t.set(PermitHolder::Strategy, Permit::ReduceOnly, kX);
  CHECK(t.quotes(kX));
  CHECK(t.reduce_only(kX));
  CHECK(t.held(PermitHolder::Strategy, kX) == Permit::ReduceOnly);
  CHECK(t.reduce_count() == 1);
}

TEST_CASE("core.permit: reduce-only is kept apart from the quote levels and counted once") {
  PermitTable t = table();
  t.set(PermitHolder::ReduceOnly, Permit::ReduceOnly);
  t.set(PermitHolder::Retire, Permit::ReduceOnly, kX);
  t.set(PermitHolder::Window, Permit::Pull, kX);
  CHECK(t.reduce_count() == 3);
  CHECK(t.reduce_only(kX));
  CHECK_FALSE(t.quotes(kX));
  CHECK(t.quotes(kY));  // reduce-only does not stop the reducing side's quotes
  CHECK(t.blocker(kY).level == Permit::Quote);
  t.set(PermitHolder::ReduceOnly, Permit::Quote);
  CHECK(t.reduce_count() == 1);
  CHECK(t.reduce_only(kX));
  CHECK_FALSE(t.reduce_only(kY));
}

TEST_CASE("core.permit: release_scoped lifts a holder's venues and instruments, not the session") {
  PermitTable t = table();
  t.set(PermitHolder::Operator, Permit::Pull);
  t.set(PermitHolder::Operator, Permit::Pull, kB);
  t.set(PermitHolder::Operator, Permit::Pull, kX);
  t.set(PermitHolder::Tier, Permit::Pull, kY);
  CHECK(t.venues_held(PermitHolder::Operator) == venue_mask(kB));
  t.release_scoped(PermitHolder::Operator);
  CHECK(t.venues_held(PermitHolder::Operator) == 0);
  CHECK(t.held(PermitHolder::Operator, kX) == Permit::Quote);
  CHECK(t.held(PermitHolder::Operator) == Permit::Pull);
  CHECK(t.held(PermitHolder::Tier, kY) == Permit::Pull);
  t.set(PermitHolder::Operator, Permit::Quote);
  CHECK(t.quotes(kX));
  CHECK(t.quotes(kZ));
  CHECK_FALSE(t.quotes(kY));
}

TEST_CASE("core.permit: an instrument placed later takes the session's and its venue's levels") {
  PermitTable t = table();
  t.set(PermitHolder::Lease, Permit::Pull);
  t.set(PermitHolder::ReduceOnly, Permit::ReduceOnly, kB);
  const InstrumentId late{5};
  t.place(late, kB);
  CHECK_FALSE(t.quotes(late));
  CHECK(t.reduce_only(late));
  CHECK(t.held_own(late, PermitTable::bit(PermitHolder::Lease)) == 0);
  t.set(PermitHolder::Status, Permit::Pull, late);
  CHECK(t.held_own(late, PermitTable::bit(PermitHolder::Status)) != 0);
}

TEST_CASE("core.permit: an instrument without a venue takes the session's levels") {
  PermitTable t(4);
  t.place(kX, VenueId::invalid());
  t.set(PermitHolder::Params, Permit::Pull);
  CHECK_FALSE(t.quotes(kX));
  CHECK(t.effective(kX) == PermitTable::kPullBit);
  t.set(PermitHolder::Params, Permit::Quote);
  CHECK(t.quotes(kX));
  CHECK(t.effective(kX) == 0);
}
