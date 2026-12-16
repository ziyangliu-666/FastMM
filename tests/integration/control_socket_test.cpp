// The control socket's protocol (fastmm/live/control_socket.hpp): what each command turns into on
// the engine's control ring, what it refuses, and one round trip over a real AF_UNIX socket.
#include "fastmm/live/control_socket.hpp"

#include "test_support.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace fastmm;
using namespace fastmm::live;

namespace {

Price px(const char* s) {
  return Price::from_decimal(s).value();
}
Qty qt(const char* s) {
  return Qty::from_decimal(s).value();
}

InstrumentTable make_table() {
  InstrumentTable t;
  Instrument i{};
  i.symbol = "BTCUSDT";
  i.venue = VenueId{0};
  i.flags = Instrument::kEnabled;
  i.tick = px("0.01");
  i.lot = qt("0.001");
  REQUIRE(t.add(i));
  i.symbol = "ETHUSDT";
  i.venue = VenueId{1};
  REQUIRE(t.add(i));
  return t;
}

// A control plane whose engine is a vector.
struct Fake {
  InstrumentTable table = make_table();
  std::vector<std::vector<std::byte>> sent;
  std::vector<ControlPlane::ParamRequest> params;
  std::string param_error;
  bool ring_full = false;
  bool stopped = false;
  bool cleared = false;
  ControlPlane plane;

  Fake() {
    plane.instruments = &table;
    plane.limits.max_position = qt("1");
    plane.limits.orders_per_sec = 5;
    plane.submit = [this](const EventHeader& h) {
      if (ring_full) return false;
      const auto* b = reinterpret_cast<const std::byte*>(&h);
      sent.emplace_back(b, b + h.len);
      return true;
    };
    plane.params = [this](const ControlPlane::ParamRequest& r) {
      if (!param_error.empty()) return ControlPlane::ParamResult{param_error, 0};
      params.push_back(r);
      return ControlPlane::ParamResult{{}, params.size()};
    };
    plane.describe_params = [](InstrumentId i) {
      return std::string(i.valid() ? "published=2 applied=1 pending=1\nvalues=published\nq=2"
                                   : "published=2 applied=1 pending=1\nvalues=published\nq=1");
    };
    plane.status = [] { return std::string("state      RUNNING\n"); };
    plane.request_stop = [this] { stopped = true; };
    plane.clear_kill = [this] {
      cleared = true;
      return true;
    };
    plane.venue = [](std::string_view name, VenueId& out) {
      if (name == "binance") {
        out = VenueId{0};
        return true;
      }
      if (name == "bybit") {
        out = VenueId{1};
        return true;
      }
      return false;
    };
  }
  std::string run(std::string_view request) { return control_command(request, plane); }
  [[nodiscard]] const ControlMsg& last() const {
    REQUIRE_FALSE(sent.empty());
    return *reinterpret_cast<const ControlMsg*>(sent.back().data());
  }
};

}  // namespace

TEST_CASE("integration.control: pull and resume carry their scope to the control ring") {
  Fake f;
  CHECK(f.run("pull").starts_with("ok"));
  CHECK(f.last().command == ControlCommand::PullQuotes);
  CHECK_FALSE(f.last().hdr.instrument.valid());
  CHECK_FALSE(f.last().hdr.venue.valid());

  CHECK(f.run("pull --instrument ETHUSDT").starts_with("ok"));
  CHECK(f.last().hdr.instrument == InstrumentId{1});
  CHECK(f.run("resume --venue binance").starts_with("ok"));
  CHECK(f.last().command == ControlCommand::ResumeQuotes);
  CHECK(f.last().hdr.venue == VenueId{0});
  CHECK(f.run("resume --instrument binance:BTCUSDT").starts_with("ok"));
  CHECK(f.last().hdr.instrument == InstrumentId{0});

  CHECK(f.run("pull --instrument NOPE").starts_with("error"));
  CHECK(f.run("pull --venue nope").starts_with("error"));
  CHECK(f.run("pull --instrument").starts_with("error"));
  CHECK(f.run("pull --instrument BTCUSDT --venue binance").starts_with("error"));
  CHECK(f.run("pull --max-slippage-bps 5").starts_with("error"));
  CHECK(f.sent.size() == 4);  // nothing reached the ring
}

TEST_CASE("integration.control: flatten carries the slippage allowance") {
  Fake f;
  CHECK(f.run("flatten").starts_with("ok"));
  CHECK(f.last().command == ControlCommand::Flatten);
  CHECK(f.last().arg == 0);  // the engine takes [engine] flatten_slippage_bps
  CHECK(f.run("flatten --instrument BTCUSDT --max-slippage-bps 15").starts_with("ok"));
  CHECK(f.last().arg == 15);
  CHECK(f.last().hdr.instrument == InstrumentId{0});
  CHECK(f.run("flatten --max-slippage-bps 0").starts_with("error"));
  CHECK(f.run("flatten --max-slippage-bps x").starts_with("error"));
  CHECK(f.run("flatten --venue binance").starts_with("error"));  // no per-venue flatten
}

TEST_CASE("integration.control: limits sends the whole limit set, edited") {
  Fake f;
  const std::string reply = f.run("limits max_position=2.5 orders_per_sec=10 stp=false --force");
  CHECK(reply.starts_with("ok"));
  REQUIRE(f.sent.back().size() == sizeof(ControlLimitsMsg));
  const auto& m = *reinterpret_cast<const ControlLimitsMsg*>(f.sent.back().data());
  CHECK(m.command == ControlCommand::SetLimits);
  CHECK(m.limits.max_position == qt("2.5"));
  CHECK(m.limits.orders_per_sec == 10);
  CHECK_FALSE(m.limits.stp);
  CHECK(m.arg == (kLimitsCheckBalance | kLimitsCheckBalanceOn | kLimitsForced));
  // The keys it does not name keep what the session runs with, and the copy follows.
  CHECK(f.plane.limits.max_position == qt("2.5"));
  CHECK(f.run("limits price_collar_bps=50").starts_with("ok"));
  const auto& m2 = *reinterpret_cast<const ControlLimitsMsg*>(f.sent.back().data());
  CHECK(m2.limits.max_position == qt("2.5"));
  CHECK(m2.limits.price_collar_bps == 50);

  CHECK(f.run("limits nope=1").starts_with("error"));
  CHECK(f.run("limits max_position=abc").starts_with("error"));
  CHECK(f.run("limits max_position").starts_with("error"));
  CHECK(f.run("limits").starts_with("error"));
  CHECK(f.sent.size() == 2);
}

TEST_CASE("integration.control: limits factor.<NAME>.max_net sends one message per factor") {
  Fake f;
  f.plane.underlyings = {{"BTC", qt("0.5")}, {"ETH", Qty{}}};
  CHECK(f.run("limits underlying.eth.max_net=20").starts_with("ok"));
  REQUIRE(f.sent.size() == 1);  // no [risk] key named: no SetLimits
  REQUIRE(f.sent.back().size() == sizeof(ControlUnderlyingMsg));
  const auto& m = *reinterpret_cast<const ControlUnderlyingMsg*>(f.sent.back().data());
  CHECK(m.command == ControlCommand::SetUnderlyingLimit);
  CHECK(m.underlying == 1);
  CHECK(m.name.view() == "ETH");
  CHECK(static_cast<std::int64_t>(m.arg) == qt("20").raw);
  CHECK(f.plane.underlyings[1].second == qt("20"));

  CHECK(m.flags == 0);

  // With a [risk] key: the SetLimits first, then the underlying. Lifting BTC's limit needs --force.
  // underlying.<BASE> is the older name of the same key.
  CHECK(f.run("limits max_position=3 underlying.BTC.max_net=0")
            .find("turns off factor.BTC.max_net") != std::string::npos);
  CHECK(f.run("limits max_position=3 factor.BTC.max_net=0 --force").starts_with("ok"));
  REQUIRE(f.sent.size() == 3);
  CHECK(reinterpret_cast<const ControlMsg*>(f.sent[1].data())->command ==
        ControlCommand::SetLimits);
  const auto& m2 = *reinterpret_cast<const ControlUnderlyingMsg*>(f.sent[2].data());
  CHECK(m2.underlying == 0);
  CHECK(m2.arg == 0);
  CHECK(m2.flags == kLimitsForced);

  // Nothing is sent when any key is wrong.
  CHECK(f.run("limits factor.SOL.max_net=1").find("not in this session") != std::string::npos);
  CHECK(f.run("limits underlying.BTC.max_net=-1").starts_with("error"));
  CHECK(f.run("limits underlying.BTC.max_gross=1").starts_with("error"));
  CHECK(f.run("limits underlying..max_net=1").starts_with("error"));
  CHECK(f.run("limits factor.BTC.max=1").starts_with("error"));
  CHECK(f.run("limits max_position=1 underlying.SOL.max_net=1").starts_with("error"));
  CHECK(f.sent.size() == 3);
}

TEST_CASE("integration.control: limits refuses to turn a limit off without --force") {
  Fake f;
  f.plane.limits.max_loss = Notional::from_decimal("100").value();
  // Tighter or looser is not off.
  CHECK(f.run("limits max_loss=50 max_position=7").starts_with("ok"));
  CHECK((f.last().arg & kLimitsForced) == 0);
  REQUIRE(f.sent.size() == 1);

  const std::string reply = f.run("limits max_loss=0 orders_per_sec=0 burst=0");
  CHECK(reply.starts_with("error"));
  CHECK(reply.find("max_loss, orders_per_sec") != std::string::npos);
  CHECK(reply.find("burst") == std::string::npos);  // 0 is the rate, not off
  CHECK(f.run("limits check_balance=false").find("turns off check_balance") != std::string::npos);
  CHECK(f.sent.size() == 1);
  CHECK(f.plane.limits.max_loss == Notional::from_decimal("50").value());  // nothing changed

  CHECK(f.run("limits --force max_loss=0").starts_with("ok"));
  const auto& m = *reinterpret_cast<const ControlLimitsMsg*>(f.sent.back().data());
  CHECK(m.limits.max_loss.is_zero());
  CHECK((m.arg & kLimitsForced) != 0);
  // Off already: setting it to 0 again turns nothing off.
  CHECK(f.run("limits max_loss=0").starts_with("ok"));
  CHECK((f.last().arg & kLimitsForced) == 0);
}

TEST_CASE("integration.control: limits changes the exposure caps and check_balance") {
  Fake f;
  CHECK(f.run("limits max_gross_notional=5000 max_net_notional=2000").starts_with("ok"));
  const auto& m = *reinterpret_cast<const ControlLimitsMsg*>(f.sent.back().data());
  CHECK(m.limits.max_gross_notional == Notional::from_decimal("5000").value());
  CHECK(m.limits.max_net_notional == Notional::from_decimal("2000").value());
  CHECK(m.arg == (kLimitsCheckBalance | kLimitsCheckBalanceOn));

  CHECK(f.run("limits check_balance=off --force").starts_with("ok"));
  CHECK(f.last().arg == (kLimitsCheckBalance | kLimitsForced));
  CHECK_FALSE(f.plane.check_balance);
  CHECK(f.run("limits check_balance=true").starts_with("ok"));
  CHECK(f.last().arg == (kLimitsCheckBalance | kLimitsCheckBalanceOn));
  CHECK(f.run("limits check_balance=maybe").starts_with("error"));

  // Instruments in several currencies and no [accounting]: a loss or exposure limit the session
  // started without would sum unrelated numbers.
  Fake g;
  g.plane.totals_one_currency = false;
  CHECK(g.run("limits max_loss=10").find("more than one currency") != std::string::npos);
  CHECK(g.run("limits max_gross_notional=10").starts_with("error"));
  CHECK(g.sent.empty());
  CHECK(g.run("limits max_position=2").starts_with("ok"));
}

TEST_CASE("integration.control: param is validated on the control thread, never on the ring") {
  Fake f;
  // Queued, not applied: the reply carries the publisher's sequence number to wait on.
  CHECK(f.run("param half_spread_bps=8 quote_qty=0.01") ==
        "ok param queued seq=1 (every instrument)\n");
  REQUIRE(f.params.size() == 1);
  CHECK(f.params[0].values.size() == 2);
  CHECK(f.params[0].values[0].first == "half_spread_bps");
  CHECK(f.params[0].values[0].second == "8");
  CHECK_FALSE(f.params[0].instrument.valid());
  CHECK(f.params[0].source.empty());
  CHECK(f.run("param half_spread_bps=8 --instrument ETHUSDT --source scheduled:drain") ==
        "ok param queued seq=2 source=scheduled:drain (instrument ETHUSDT)\n");
  CHECK(f.params[1].instrument == InstrumentId{1});
  CHECK(f.params[1].source == "scheduled:drain");
  CHECK(f.sent.empty());  // a parameter update is not a control message
  CHECK(f.run("param a=1 --source").starts_with("error"));
  CHECK(f.run("param a=1 --source " + std::string(ParamUpdateMsg::kSourceLen, 'x'))
            .starts_with("error"));
  CHECK(f.run("pull --source manual").starts_with("error"));  // param's flag only
  CHECK(f.params.size() == 2);

  f.param_error = "unknown parameter 'nope'";
  const std::string reply = f.run("param nope=1");
  CHECK(reply.starts_with("error"));
  CHECK(reply.find("unknown parameter") != std::string::npos);
  CHECK(f.run("param").starts_with("error"));
}

TEST_CASE("integration.control: param takes a group, and --reset names") {
  Fake f;
  CHECK(f.run("param half_spread_bps=8 --group majors") ==
        "ok param queued seq=1 (group majors)\n");
  REQUIRE(f.params.size() == 1);
  CHECK(f.params[0].group == "majors");
  CHECK(f.params[0].reset.empty());
  CHECK(f.run("param --reset half_spread_bps --reset levels --instrument ETHUSDT") ==
        "ok param queued seq=2 (instrument ETHUSDT)\n");
  REQUIRE(f.params.size() == 2);
  CHECK(f.params[1].values.empty());
  CHECK(f.params[1].reset == std::vector<std::string>{"half_spread_bps", "levels"});
  CHECK(f.params[1].instrument == InstrumentId{1});
  CHECK(f.run("param a=1 --reset b").starts_with("error"));
  CHECK(f.run("param a=1 --group g --instrument ETHUSDT").starts_with("error"));
  CHECK(f.run("param --reset").starts_with("error"));
  CHECK(f.run("pull --group g").starts_with("error"));
  CHECK(f.params.size() == 2);
}

TEST_CASE("integration.control: params reports the sequence numbers and the values") {
  Fake f;
  CHECK(f.run("params") == "ok published=2 applied=1 pending=1\nvalues=published\nq=1\n");
  CHECK(f.run("params --instrument ETHUSDT").ends_with("q=2\n"));
  CHECK(f.run("params a=1").starts_with("error"));
  f.plane.describe_params = nullptr;
  CHECK(f.run("params").starts_with("error"));
}

TEST_CASE("integration.control: ab shows the test, stops it or promotes an arm") {
  Fake f;
  CHECK(f.run("ab") == "error this session runs no [ab] test\n");
  std::vector<ControlPlane::AbRequest> asked;
  f.plane.ab = [&](const ControlPlane::AbRequest& r) {
    asked.push_back(r);
    return std::string("ok done\n");
  };
  CHECK(f.run("ab") == "ok done\n");
  CHECK(f.run("ab stop") == "ok done\n");
  CHECK(f.run("ab promote wide") == "ok done\n");
  REQUIRE(asked.size() == 3);
  CHECK(asked[0].kind == ControlPlane::AbRequest::Kind::Status);
  CHECK(asked[1].kind == ControlPlane::AbRequest::Kind::Stop);
  CHECK(asked[2].kind == ControlPlane::AbRequest::Kind::Promote);
  CHECK(asked[2].arm == "wide");
  CHECK(f.run("ab promote").starts_with("error ab takes"));
  CHECK(f.run("ab stop now").starts_with("error ab takes"));
  CHECK(asked.size() == 3);
  CHECK(f.run("help").find("ab promote <arm>") != std::string::npos);
}

TEST_CASE("integration.control: kill, unkill, stop, status and the refusals") {
  Fake f;
  CHECK(f.run("kill").starts_with("ok"));
  CHECK(f.last().command == ControlCommand::TripKill);
  CHECK(f.run("unkill").starts_with("ok"));
  CHECK(f.cleared);
  CHECK(f.run("stop").starts_with("ok"));
  CHECK(f.stopped);
  CHECK(f.run("status") == "state      RUNNING\n");
  CHECK(f.run("help").find("flatten") != std::string::npos);
  CHECK(f.run("kill --instrument BTCUSDT").starts_with("error"));
  CHECK(f.run("").starts_with("error"));
  CHECK(f.run("dance").starts_with("error"));

  f.ring_full = true;
  const std::string reply = f.run("pull");
  CHECK(reply.starts_with("error"));
  CHECK(reply.find("full") != std::string::npos);
}

TEST_CASE("integration.control: the socket answers one command per connection, mode 0600") {
  Fake f;
  // Short: sockaddr_un holds 107 bytes, and the build directory alone can be longer.
  const std::string path = (std::filesystem::temp_directory_path() /
                            ("fastmm-ctl-" + std::to_string(::getpid()) + ".ctl"))
                               .string();
  std::filesystem::remove(path);
  ControlSocket socket;
  std::string error;
  REQUIRE_MESSAGE(socket.open(path, &error), error);
  struct stat st {};
  REQUIRE(::stat(path.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);

  const auto ask = [&](const std::string& request) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    REQUIRE(fd >= 0);
    REQUIRE(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0);
    REQUIRE(::send(fd, request.data(), request.size(), MSG_NOSIGNAL) ==
            static_cast<ssize_t>(request.size()));
    socket.poll(f.plane);  // the control thread's 50 ms turn
    char buf[4096];
    const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
    ::close(fd);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string();
  };
  CHECK(ask("status") == "state      RUNNING\n");
  CHECK(ask("pull --instrument BTCUSDT").starts_with("ok"));
  CHECK(f.last().hdr.instrument == InstrumentId{0});
  CHECK(ask("nonsense").starts_with("error"));
  CHECK(socket.requests() == 3);

  // A client that connects and says nothing is dropped, not answered.
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  REQUIRE(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0);
  socket.poll(f.plane);
  CHECK(socket.requests() == 3);
  ::close(fd);

  socket.close();
  CHECK_FALSE(std::filesystem::exists(path));
  // A socket left behind by a session that crashed is replaced; a plain file is not touched.
  REQUIRE(socket.open(path, &error));
  socket.close();
  {
    const std::string file = path + ".notasocket";
    std::filesystem::remove(file);
    REQUIRE(std::ofstream(file).put('x'));
    CHECK_FALSE(socket.open(file, &error));
    CHECK(error.find("not a socket") != std::string::npos);
    CHECK(std::filesystem::exists(file));
    std::filesystem::remove(file);
  }
}

TEST_CASE("integration.control: handoff is refused without a handler and passes its refusal on") {
  Fake f;
  CHECK(f.run("handoff").starts_with("error"));  // a plane that cannot hand over
  std::string refusal = "this session holds no instance lock";
  std::uint32_t kept = 0;
  std::vector<bool> asked;
  f.plane.handoff = [&](bool keep) {
    asked.push_back(keep);
    return ControlPlane::Handoff{refusal, kept};
  };
  const std::string reply = f.run("handoff");
  CHECK(reply.starts_with("error"));
  CHECK(reply.find("no instance lock") != std::string::npos);
  refusal.clear();
  CHECK(f.run("handoff").starts_with("ok"));
  CHECK(f.run("handoff now").starts_with("error"));
  // keep: the session says whether any venue keeps its orders.
  CHECK(f.run("handoff keep").find("no venue can keep") != std::string::npos);
  kept = 0b1;
  CHECK(f.run("handoff keep").find("keeping the orders") != std::string::npos);
  CHECK(asked == std::vector<bool>{false, false, true, true});
  CHECK(f.sent.empty());  // nothing reaches the engine's ring: it is the session's shutdown
  CHECK(f.run("help").find("handoff [keep]") != std::string::npos);
}

TEST_CASE("integration.control: succession answers what the session reports") {
  Fake f;
  CHECK(f.run("succession").starts_with("error"));
  std::string answer = "ok waiting\n";
  f.plane.succession = [&] { return answer; };
  CHECK(f.run("succession") == "ok waiting\n");
  answer = "ok settled adopted=3\n";
  CHECK(f.run("succession") == "ok settled adopted=3\n");
  CHECK(f.run("succession now").starts_with("error"));
  CHECK(f.sent.empty());
}

TEST_CASE("integration.control: journal answers the path of the session's journal") {
  Fake f;
  CHECK(f.run("journal").starts_with("error this session writes no journal"));
  f.plane.journal = [] { return std::string("/runs/mm-7.fmj"); };
  CHECK(f.run("journal") == "ok /runs/mm-7.fmj\n");
  CHECK(f.run("journal now").starts_with("error"));
  CHECK(f.run("help").find("journal ") != std::string::npos);
  CHECK(f.sent.empty());
}

TEST_CASE("integration.control: control_request asks, probes and reports an absent session") {
  Fake f;
  const std::string path = (std::filesystem::temp_directory_path() /
                            ("fastmm-ctlreq-" + std::to_string(::getpid()) + ".ctl"))
                               .string();
  std::filesystem::remove(path);
  std::string reply;
  CHECK(control_request(path, "status", 200, reply) == ControlReply::Unreachable);
  CHECK(control_request(path, {}, 200, reply) == ControlReply::Unreachable);

  ControlSocket socket;
  std::string error;
  REQUIRE_MESSAGE(socket.open(path, &error), error);
  std::atomic<bool> done{false};
  std::thread control([&] {
    while (!done.load()) {
      socket.poll(f.plane);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  CHECK(control_request(path, "status", 2000, reply) == ControlReply::Answered);
  CHECK(reply == "state      RUNNING\n");
  CHECK(control_request(path, {}, 2000, reply) == ControlReply::Answered);  // the probe
  CHECK(control_request(path, "stop", 2000, reply) == ControlReply::Answered);
  CHECK(reply.starts_with("ok"));
  done.store(true);
  control.join();
  CHECK(f.stopped);
  socket.close();
  CHECK(control_request(path, {}, 200, reply) == ControlReply::Unreachable);
}

TEST_CASE(
    "integration.control: a long reply arrives whole, one past a datagram is cut and says so") {
  const std::string path = (std::filesystem::temp_directory_path() /
                            ("fastmm-ctllong-" + std::to_string(::getpid()) + ".ctl"))
                               .string();
  ControlSocket socket;
  std::string error;
  REQUIRE_MESSAGE(socket.open(path, &error), error);
  std::atomic<bool> done{false};
  std::thread control([&] {
    while (!done.load()) {
      // "<n>": n lines of 100 bytes and the last one, what a status with that many rows is.
      socket.poll([](std::string_view request) {
        std::string out;
        for (int i = std::stoi(std::string(request)); i > 0; --i)
          out += std::string(99, 'x') + "\n";
        return out + "limits     max_position=1\n";
      });
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  std::string reply;
  CHECK(control_request(path, "1500", 5000, reply) == ControlReply::Answered);
  CHECK(reply.size() == 150'026);
  CHECK(reply.ends_with("limits     max_position=1\n"));
  CHECK(control_request(path, "100000", 5000, reply) == ControlReply::Answered);
  CHECK(reply.size() > 50'000);
  CHECK(reply.ends_with("x\n... cut: the reply is longer than one datagram\n"));
  done.store(true);
  control.join();
}

TEST_CASE("integration.control: reduce-only carries on or off and its scope to the control ring") {
  Fake f;
  CHECK(f.run("reduce-only on") == "ok reduce-only on queued (every instrument)\n");
  CHECK(f.last().command == ControlCommand::ReduceOnly);
  CHECK(f.last().arg == 1);
  CHECK_FALSE(f.last().hdr.instrument.valid());
  CHECK_FALSE(f.last().hdr.venue.valid());

  CHECK(f.run("reduce-only off --instrument ETHUSDT") ==
        "ok reduce-only off queued (instrument ETHUSDT)\n");
  CHECK(f.last().arg == 0);
  CHECK(f.last().hdr.instrument == InstrumentId{1});
  CHECK(f.run("reduce-only on --venue bybit").starts_with("ok"));
  CHECK(f.last().arg == 1);
  CHECK(f.last().hdr.venue == VenueId{1});
  CHECK_FALSE(f.last().hdr.instrument.valid());

  const std::size_t sent = f.sent.size();
  CHECK(f.run("reduce-only").starts_with("error reduce-only takes on or off"));
  CHECK(f.run("reduce-only maybe").starts_with("error"));
  CHECK(f.run("reduce-only on --instrument NOPE").starts_with("error"));
  CHECK(f.run("reduce-only on --instrument BTCUSDT --venue bybit").starts_with("error"));
  CHECK(f.run("reduce-only on --max-slippage-bps 5").starts_with("error"));
  CHECK(f.sent.size() == sent);
  f.ring_full = true;
  CHECK(f.run("reduce-only on").starts_with("error the control ring is full"));
  CHECK(control_usage().find("reduce-only on|off") != std::string_view::npos);
}

TEST_CASE("integration.control: universe add, tier, retire and list") {
  Fake f;
  // Without a listing hook (attached to a gateway) nothing is listed.
  CHECK(f.run("universe add binance:SOLUSDT").starts_with("error"));
  std::string refusal;
  f.plane.listing = [&](VenueId) { return refusal; };
  const std::vector<std::string> names{"binance", "bybit"};
  f.plane.venue_names = &names;

  CHECK(f.run("universe add binance:SOLUSDT --tier watched").starts_with("ok"));
  const auto& m = *reinterpret_cast<const ControlInstrumentMsg*>(f.sent.back().data());
  CHECK(m.hdr.len == sizeof(ControlInstrumentMsg));
  CHECK(m.command == ControlCommand::ListInstrument);
  CHECK(m.hdr.venue == VenueId{0});
  CHECK(m.symbol == "SOLUSDT");
  CHECK(m.arg == static_cast<std::uint64_t>(Tier::Watched));
  CHECK(f.run("universe add bybit:SOLUSDT").starts_with("ok"));
  CHECK(f.last().arg == static_cast<std::uint64_t>(Tier::Quoted));

  CHECK(f.run("universe add SOLUSDT").starts_with("error"));  // no venue
  CHECK(f.run("universe add nope:SOLUSDT").starts_with("error"));
  CHECK(f.run("universe add binance:SOLUSDT --tier hot").starts_with("error"));
  refusal = "the table is full";
  CHECK(f.run("universe add binance:SOLUSDT").find("the table is full") != std::string::npos);
  CHECK(f.sent.size() == 2);

  CHECK(f.run("universe tier ETHUSDT known").starts_with("ok"));
  CHECK(f.last().command == ControlCommand::SetTier);
  CHECK(f.last().hdr.instrument == InstrumentId{1});
  CHECK(f.last().arg == static_cast<std::uint64_t>(Tier::Known));
  CHECK(f.run("universe tier ETHUSDT loud").starts_with("error"));
  CHECK(f.run("universe tier NOPE quoted").starts_with("error"));

  CHECK(f.run("universe retire ETHUSDT").starts_with("ok"));
  CHECK(f.last().command == ControlCommand::Retire);
  CHECK(f.last().hdr.instrument == InstrumentId{1});
  CHECK(f.run("universe retire NOPE").starts_with("error"));
  CHECK(f.run("universe retire").starts_with("error"));

  const std::string list = f.run("universe list");
  CHECK(list.starts_with("ok 2 instruments"));
  CHECK(list.find("0 binance:BTCUSDT trading tick=0.01 lot=0.001") != std::string::npos);
  CHECK(list.find("1 bybit:ETHUSDT") != std::string::npos);
}
