// core/input.hpp and core/input_ring.hpp: a schema lays its fields out as a C struct of them; a
// writer's records reach a reader of the ring with their key, sequence and time; one writer per
// ring; a writer follows a ring its session made again.
#include "fastmm/core/input.hpp"

#include "test_support.hpp"

#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/input_ring.hpp"
#include "fastmm/core/shm_ring.hpp"
#include "fastmm/core/thread_utils.hpp"
#include "fastmm/core/time.hpp"

#include <unistd.h>

#include <cstring>
#include <string>

using namespace fastmm;

namespace {

struct Theo {
  Price fair;
  Price half;
  std::uint32_t conf;
  bool live;
};

std::string ring_path(const char* name) {
  return "/dev/shm/fastmm-test-" + std::to_string(::getpid()) + "-" + name;
}

// A reader of the producer side's ring, as the session's fm-input sees it.
const InputWire* next(ShmRing& r, InputWire& out) {
  const std::byte* p = r.try_peek();
  if (p == nullptr) return nullptr;
  std::memcpy(&out, p, reinterpret_cast<const InputWire*>(p)->len);
  r.release();
  return &out;
}

}  // namespace

TEST_CASE("core.input: a schema lays out its fields as a C struct of them") {
  auto s = parse_input_schema(" fair:px , half:px, conf:u32, live:bool ");
  REQUIRE(s.has_value());
  CHECK(s->fields.size() == 4);
  CHECK(s->fields[0].offset == offsetof(Theo, fair));
  CHECK(s->fields[1].offset == offsetof(Theo, half));
  CHECK(s->fields[2].offset == offsetof(Theo, conf));
  CHECK(s->fields[3].offset == offsetof(Theo, live));
  CHECK(s->size == sizeof(Theo));
  CHECK(s->to_text() == "fair:px, half:px, conf:u32, live:bool");
  CHECK(s->find("conf")->type == InputFieldType::kU32);
  CHECK(s->find("nope") == nullptr);

  auto padded = parse_input_schema("a:bool, b:i64, c:i32");
  REQUIRE(padded.has_value());
  CHECK(padded->fields[1].offset == 8);
  CHECK(padded->fields[2].offset == 16);
  CHECK(padded->size == 24);
  CHECK(parse_input_schema("x:u32")->size == 4);
  CHECK(parse_input_schema("k:ratio, d:dur, n:notional, q:qty, f:f64, u:u64")->size == 48);
}

TEST_CASE("core.input: a schema that does not read says why") {
  CHECK(parse_input_schema("").error() == "schema: no field");
  CHECK(parse_input_schema("fair").error() == "schema: 'fair' is not name:type");
  CHECK(parse_input_schema("fair:price").error().find("has type 'price'") != std::string::npos);
  CHECK(parse_input_schema("a:px, a:qty").error() == "schema: two fields are named 'a'");
  CHECK(parse_input_schema("a-b:px").error().find("letters, digits or '_'") != std::string::npos);
  std::string many;
  for (int i = 0; i < 65; ++i) many += "f" + std::to_string(i) + ":bool,";
  CHECK(parse_input_schema(many).error() == "schema: 64 fields at most");
  std::string wide;
  for (int i = 0; i < 56; ++i) wide += "w" + std::to_string(i) + ":i64,";
  CHECK(parse_input_schema(wide).error().find("440 at most") != std::string::npos);
}

TEST_CASE("core.input: the session's ring paths") {
  CHECK(input_ring_path("mm", "theo") == "/dev/shm/fastmm-mm.in.theo");
  CHECK(output_ring_path("mm", "fair") == "/dev/shm/fastmm-mm.out.fair");
}

TEST_CASE("core.input: a writer's records reach the ring with key, sequence and time") {
  const std::string path = ring_path("w");
  auto made = ShmRing::create(path, 1 << 12);
  REQUIRE(made.has_value());
  ShmRing ring = std::move(*made);
  CHECK_FALSE(InputWriter::open(path + ".none").has_value());
  auto w = InputWriter::open(path);
  REQUIRE(w.has_value());
  // One writer per ring.
  auto second = InputWriter::open(path);
  REQUIRE_FALSE(second.has_value());
  CHECK(second.error().find("another writer") != std::string::npos);

  const Theo t{Price::from_decimal("101.25").value(), Price::from_decimal("0.04").value(), 3, true};
  CHECK(w->write("binance:BTCUSDT", t, 123));
  CHECK(w->write("okx:ETHUSDT", t));
  CHECK_FALSE(w->write(std::string(kInputKeyLen + 1, 'x'), t));
  InputWire rec{};
  REQUIRE(next(ring, rec) != nullptr);
  CHECK(rec.type == InputWire::kType);
  CHECK(rec.key_view() == "binance:BTCUSDT");
  CHECK(rec.seq == 1);
  CHECK(rec.sent_ns == 123);
  CHECK(rec.size == sizeof(Theo));
  CHECK(rec.len == 128);
  Theo back{};
  std::memcpy(&back, rec.data, sizeof back);
  CHECK(back.fair == t.fair);
  CHECK(back.conf == 3);
  REQUIRE(next(ring, rec) != nullptr);
  CHECK(rec.seq == 2);
  CHECK(rec.sent_ns > 0);
  CHECK(next(ring, rec) == nullptr);

  // A full ring drops and counts.
  int written = 0;
  while (w->write("k", t)) ++written;
  CHECK(written == 32);  // 4096 bytes of 128-byte records, the two read made room again
  CHECK(w->dropped() == 1);
  ::unlink(path.c_str());
}

TEST_CASE("core.input: a writer and a reader follow a ring made again") {
  const std::string path = ring_path("again");
  auto first = ShmRing::create(path, 1 << 12);
  REQUIRE(first.has_value());
  auto w = InputWriter::open(path);
  REQUIRE(w.has_value());
  auto r = OutputReader::open(path);
  REQUIRE(r.has_value());
  CHECK(w->write("a", std::uint64_t{1}));
  const InputWire* rec = r->read();
  REQUIRE(rec != nullptr);
  CHECK(rec->key_view() == "a");
  CHECK(r->read() == nullptr);

  // The session restarts: a new file at the path.
  ::unlink(path.c_str());
  auto again = ShmRing::create(path, 1 << 12);
  REQUIRE(again.has_value());
  sleep_for(milliseconds(1100));
  CHECK(w->write("b", std::uint64_t{2}));
  CHECK(w->reopened() == 1);
  rec = r->read();
  REQUIRE(rec != nullptr);
  CHECK(rec->key_view() == "b");
  CHECK(rec->seq == 2);
  CHECK(r->gaps() == 0);
  CHECK(w->write("c", std::uint64_t{3}));
  CHECK(w->write("d", std::uint64_t{4}));
  REQUIRE(r->read() != nullptr);
  ::unlink(path.c_str());
}
