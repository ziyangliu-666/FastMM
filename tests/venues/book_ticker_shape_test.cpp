// The shape decoder of the Binance bookTicker (book_ticker_shape.hpp, shaped_json.hpp) against the
// general parsers: on every frame it takes, the message must be the one simdjson's path writes.
#include "fastmm/venues/binance/book_ticker_shape.hpp"

#include "venue_test_util.hpp"

#include "fastmm/venues/binance/binance_md_parser.hpp"
#include "fastmm/venues/binance_usdm/binance_usdm_md_parser.hpp"
#include "fastmm/venues/padded_json.hpp"
#include "fastmm/venues/shaped_json.hpp"

#include <doctest/doctest.h>

#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace fastmm;
using namespace fastmm::venues;
using fastmm::venues::test::Scratch;
using fastmm::venues::test::TestUniverse;

namespace {

const Timestamp kRecv{1'700'000'000'000'000'000LL};
const Cycles kT0{42};

// `text` placed 16 bytes into a padded buffer, as a value sits inside a frame.
bool shaped_decimal(const std::string& text, std::int64_t& raw) {
  const std::string buf = std::string(16, '"') + text + '"' + std::string(16, '\0');
  return shaped::decimal(std::string_view(buf).substr(16, text.size()), buf.data(), raw);
}

std::string digits(std::mt19937_64& g, std::size_t n) {
  std::string s;
  for (std::size_t i = 0; i < n; ++i) s += static_cast<char>('0' + g() % 10);
  return s;
}

std::string ticker(const std::string& sym,
                   std::uint64_t u,
                   const std::string& b,
                   const std::string& bq,
                   const std::string& a,
                   const std::string& aq,
                   bool usdm) {
  std::string lower = sym;
  for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  std::string data;
  if (usdm) {
    data = R"({"e":"bookTicker","u":)" + std::to_string(u) + R"(,"s":")" + sym + R"(","ps":")" +
           sym + R"(","b":")" + b + R"(","B":")" + bq + R"(","a":")" + a + R"(","A":")" + aq +
           R"(","T":1789467546365,"E":1789467546366,"st":1})";
  } else {
    data = R"({"u":)" + std::to_string(u) + R"(,"s":")" + sym + R"(","b":")" + b + R"(","B":")" +
           bq + R"(","a":")" + a + R"(","A":")" + aq + R"("})";
  }
  return R"({"stream":")" + lower + R"(@bookTicker","data":)" + data + "}";
}

// The same frame with a space the shape does not allow: only the general parser takes it.
std::string general_only(std::string frame) {
  const std::size_t at = frame.find("\"data\":");
  frame.insert(at + 7, " ");
  return frame;
}

template <class Parser>
void same_as_general(Parser& p, const TestUniverse& u, const std::string& frame, bool usdm) {
  Scratch fast;
  Scratch general;
  std::memset(fast.buf, 0, sizeof fast.buf);
  std::memset(general.buf, 0, sizeof general.buf);
  INFO(frame);
  const PaddedJson f(frame);
  binance::MdParserStats st;
  DecodeResult direct;
  const bool taken = binance::decode_book_ticker_shape(
      f.view(), u.symbols, VenueId{0}, kRecv, kT0, fast.span(), usdm, st, direct);
  const PaddedJson g(general_only(frame));
  const DecodeResult rg = p.decode(g.view(), kRecv, kT0, general.span());
  if (!taken) {
    // The parser hands the frame to its general path: the same result as the spaced copy.
    std::memset(fast.buf, 0, sizeof fast.buf);
    const DecodeResult rp = p.decode(f.view(), kRecv, kT0, fast.span());
    CHECK(rp.status == rg.status);
    if (rp.ok()) CHECK(std::memcmp(fast.buf, general.buf, sizeof(BookTickerMsg)) == 0);
    return;
  }
  REQUIRE(rg.status == ParseStatus::Ok);
  CHECK(direct.len == rg.len);
  CHECK(direct.kind == rg.kind);
  CHECK(std::memcmp(fast.buf, general.buf, sizeof(BookTickerMsg)) == 0);
  // Through the parser the frame takes the shaped path and gives the same message.
  std::memset(fast.buf, 0, sizeof fast.buf);
  const DecodeResult rp = p.decode(f.view(), kRecv, kT0, fast.span());
  REQUIRE(rp.status == ParseStatus::Ok);
  CHECK(std::memcmp(fast.buf, general.buf, sizeof(BookTickerMsg)) == 0);
}

}  // namespace

TEST_CASE("shaped_json: decimal agrees with Fixed::from_decimal") {
  std::mt19937_64 g(5);
  std::vector<std::string> cases = {"0",
                                    "5.",
                                    "0.00000001",
                                    "76745.18000000",
                                    "92233720368",
                                    "92233720368.54775807",
                                    "92233720369",
                                    "1.123456789",
                                    "1.000000000",
                                    "-1.5",
                                    "+1",
                                    ".5",
                                    "1e5",
                                    "1.2.3",
                                    "12a.5",
                                    "",
                                    "00000000000.00000000",
                                    "123456789012"};
  for (std::size_t n_int = 1; n_int <= 12; ++n_int) {
    for (std::size_t n_frac = 0; n_frac <= 9; ++n_frac) {
      for (int k = 0; k < 20; ++k) {
        std::string s = digits(g, n_int);
        if (n_frac > 0 || k % 3 == 0) s += "." + digits(g, n_frac);
        cases.push_back(s);
      }
    }
  }
  for (const std::string& s : cases) {
    INFO(s);
    std::int64_t raw = 0;
    const bool fast = shaped_decimal(s, raw);
    const auto ref = Price::from_decimal(s);
    if (fast) {
      REQUIRE(ref.has_value());
      CHECK(raw == ref->raw);
    } else {
      // Declined: the caller then applies from_decimal itself, so only valid input matters here.
      const bool simple = !s.empty() && s.find_first_not_of("0123456789.") == std::string::npos &&
                          s[0] != '.' && s.find('.') == s.rfind('.');
      if (simple && ref.has_value()) {
        const std::size_t dot = s.find('.');
        const std::size_t frac = dot == std::string::npos ? 0 : s.size() - dot - 1;
        const std::size_t whole = dot == std::string::npos ? s.size() : dot;
        // The only valid plain decimals it leaves to from_decimal: long fractions (trailing
        // zeros) and integer parts padded with zeros past 11 digits.
        CHECK((frac > 8 || whole > 11));
      }
    }
  }
}

TEST_CASE("shaped_json: for_each_member reads flat objects and refuses the rest") {
  const auto count = [](const std::string& text) -> int {
    const std::string buf = text + std::string(64, '\0');
    int n = 0;
    const char* end = shaped::for_each_member(
        buf.data(), buf.data() + text.size(), [&](std::string_view, std::string_view, bool) {
          ++n;
        });
    return end == nullptr ? -1 : n;
  };
  CHECK(count(R"({})") == 0);
  CHECK(count(R"({"a":1,"b":"x","c":true})") == 3);
  CHECK(count(R"({"a":{"b":1}})") == -1);
  CHECK(count(R"({"a":[1]})") == -1);
  CHECK(count(R"({"a":"x\"y"})") == -1);
  CHECK(count(R"({ "a":1})") == -1);
  CHECK(count(R"({"a": 1})") == -1);
  CHECK(count(R"({"a":1)") == -1);
  CHECK(count(R"({"a":})") == -1);
}

TEST_CASE("binance bookTicker: the shaped path writes the general parser's message") {
  TestUniverse u;
  binance::BinanceMdParser spot(u.symbols, VenueId{0});
  binance_usdm::BinanceUsdmMdParser usdm(u.symbols, VenueId{0});
  std::mt19937_64 g(9);
  const auto dec = [&](std::size_t i, std::size_t f) {
    std::string s = digits(g, i);
    if (i > 1 && s[0] == '0') s[0] = '1';
    return f == 0 ? s : s + "." + digits(g, f);
  };
  for (int k = 0; k < 400; ++k) {
    const std::string sym = k % 2 == 0 ? "BTCUSDT" : "ETHUSDT";
    const std::string b = dec(1 + g() % 11, g() % 9);
    const std::string bq = dec(1 + g() % 8, g() % 9);
    const std::string a = dec(1 + g() % 11, g() % 9);
    const std::string aq = dec(1 + g() % 8, g() % 9);
    const std::uint64_t id = g() >> (g() % 60);
    same_as_general(spot, u, ticker(sym, id, b, bq, a, aq, false), false);
    same_as_general(usdm, u, ticker(sym, id, b, bq, a, aq, true), true);
  }
  // Values the SWAR path leaves to from_decimal, still in the shape.
  same_as_general(spot, u, ticker("BTCUSDT", 1, "-1.5", "1.000000000", "2", "3", false), false);
  same_as_general(
      usdm, u, ticker("BTCUSDT", 1, "76986.40", "0.0228", "76986.50", "183.3812", true), true);
}

TEST_CASE("binance bookTicker: frames outside the shape go to the general parser") {
  TestUniverse u;
  binance::BinanceMdParser spot(u.symbols, VenueId{0});
  binance_usdm::BinanceUsdmMdParser usdm(u.symbols, VenueId{0});
  Scratch s;
  binance::MdParserStats st;
  DecodeResult r;
  const auto declined = [&](const std::string& frame, bool with_t) {
    const PaddedJson f(frame);
    return !binance::decode_book_ticker_shape(
        f.view(), u.symbols, VenueId{0}, kRecv, kT0, s.span(), with_t, st, r);
  };
  const std::string good = ticker("BTCUSDT", 7, "1.5", "2", "1.6", "3", false);
  CHECK_FALSE(declined(good, false));
  CHECK(declined(good, true));                                                  // USDⓈ-M needs T
  CHECK(declined(ticker("XRPUSDT", 7, "1.5", "2", "1.6", "3", false), false));  // unknown symbol
  CHECK(declined(ticker("BTCUSDT", 7, "1.5", "2", "1.6", "x", false), false));
  CHECK(declined(general_only(good), false));
  CHECK(declined(
      R"({"stream":"btcusdt@trade","data":{"u":7,"s":"BTCUSDT","b":"1.5","B":"2","a":"1.6","A":"3"}})",
      false));
  CHECK(declined(
      R"({"stream":"btcusdt@bookTicker","data":{"u":7,"s":"BTCUSDT","b":"1.5","B":"2","a":"1.6"}})",
      false));
  // Through the parsers the declined frames are counted the general way.
  const PaddedJson unknown(ticker("XRPUSDT", 7, "1.5", "2", "1.6", "3", true));
  CHECK(usdm.decode(unknown.view(), kRecv, kT0, s.span()).status == ParseStatus::UnknownSymbol);
  CHECK(usdm.stats().unknown_symbol == 1);
  const PaddedJson bad(ticker("BTCUSDT", 7, "1.5", "2", "1.6", "x", false));
  CHECK(spot.decode(bad.view(), kRecv, kT0, s.span()).status == ParseStatus::Malformed);
  CHECK(spot.stats().malformed == 1);
  CHECK(spot.stats().book_tickers == 0);
}
