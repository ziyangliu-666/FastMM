#pragma once
// The Binance bookTicker as Binance writes it on a combined stream, decoded without a general
// JSON parser (shaped_json.hpp):
//
//   {"stream":"<sym>@bookTicker","data":{"u":<id>,"s":"<SYM>","b":"<px>","B":"<qty>","a":"<px>",
//    "A":"<qty>"}}                                      Spot (USDⓈ-M adds "e", "T", "E", ...)
//
// Members may come in any order and unknown ones are skipped; what makes the shape is a flat data
// object without whitespace or escapes. decode_book_ticker_shape() returns true with an Ok result
// when the frame has the shape, names a known symbol and every value parses; otherwise false and
// the caller's general parser takes the frame (so malformed frames and unknown symbols are counted
// there, once). The message is the one the general parser writes, field for field.
#include "fastmm/core/messages.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/venues/binance/binance_md_parser.hpp"
#include "fastmm/venues/decimal.hpp"
#include "fastmm/venues/feed.hpp"
#include "fastmm/venues/shaped_json.hpp"
#include "fastmm/venues/symbology.hpp"

#include <cstring>
#include <span>
#include <string_view>

namespace fastmm::venues::binance {

namespace detail {

// The stream name ends at `close` with "@bookTicker"; the rest of decode_book_ticker_shape, out of
// line so that other frames pay only the name check.
[[gnu::noinline]] inline bool decode_book_ticker_data(std::string_view json,
                                                      const char* close,
                                                      const SymbolTable& symbols,
                                                      VenueId venue,
                                                      Timestamp recv_ts,
                                                      Cycles t0,
                                                      std::span<std::byte> out,
                                                      bool with_tx_time,
                                                      MdParserStats& stats,
                                                      DecodeResult& r) noexcept {
  constexpr std::string_view kData = R"(","data":)";
  const char* end = json.data() + json.size();
  if (end - close < static_cast<std::ptrdiff_t>(kData.size()) + 2 ||
      std::memcmp(close, kData.data(), kData.size()) != 0)
    return false;
  std::string_view upd;
  std::string_view sym;
  std::string_view b;
  std::string_view bq;
  std::string_view a;
  std::string_view aq;
  std::string_view tx;
  unsigned seen = 0;
  const char* after = shaped::for_each_member(
      close + kData.size(), end, [&](std::string_view k, std::string_view v, bool quoted) noexcept {
        if (k.size() != 1) return;
        switch (k[0]) {
          case 'u':
            if (!quoted) {
              upd = v;
              seen |= 1U;
            }
            break;
          case 's':
            if (quoted) {
              sym = v;
              seen |= 2U;
            }
            break;
          case 'b':
            if (quoted) {
              b = v;
              seen |= 4U;
            }
            break;
          case 'B':
            if (quoted) {
              bq = v;
              seen |= 8U;
            }
            break;
          case 'a':
            if (quoted) {
              a = v;
              seen |= 16U;
            }
            break;
          case 'A':
            if (quoted) {
              aq = v;
              seen |= 32U;
            }
            break;
          case 'T':
            if (!quoted) {
              tx = v;
              seen |= 64U;
            }
            break;
          default:
            break;
        }
      });
  const unsigned need = with_tx_time ? 127U : 63U;
  if (after == nullptr || after >= end || *after != '}' || (seen & need) != need) return false;
  std::uint64_t update_id = 0;
  if (!shaped::uint(upd, update_id)) return false;
  std::uint64_t tx_ms = 0;
  if (with_tx_time && !shaped::uint(tx, tx_ms)) return false;
  const InstrumentId inst = symbols.find(venue, sym);
  if (!inst.valid()) return false;
  std::int64_t raw[4] = {};
  const std::string_view text[4] = {b, bq, a, aq};
  for (int i = 0; i < 4; ++i) {
    if (shaped::decimal(text[i], json.data(), raw[i])) continue;
    const auto v = Price::from_decimal(text[i]);  // signs, long fractions: the general rules
    if (!v) return false;
    raw[i] = v->raw;
  }
  auto* m = reinterpret_cast<BookTickerMsg*>(out.data());
  init_header(*m, EventType::BookTicker, inst, venue);
  m->bid_px = Price::from_raw(raw[0]);
  m->bid_qty = Qty::from_raw(raw[1]);
  m->ask_px = Price::from_raw(raw[2]);
  m->ask_qty = Qty::from_raw(raw[3]);
  m->hdr.venue_seq = update_id;
  if (with_tx_time) m->hdr.exch_ts = ts_from_ms(static_cast<std::int64_t>(tx_ms));
  m->hdr.recv_ts = recv_ts;
  m->hdr.t0_cycles = t0;
  ++stats.book_tickers;
  r.status = ParseStatus::Ok;
  r.kind = MdKind::BookTicker;
  r.len = sizeof(BookTickerMsg);
  return true;
}

}  // namespace detail

// with_tx_time: the frame must carry "T" (USDⓈ-M), which becomes exch_ts.
[[nodiscard]] inline bool decode_book_ticker_shape(std::string_view json,
                                                   const SymbolTable& symbols,
                                                   VenueId venue,
                                                   Timestamp recv_ts,
                                                   Cycles t0,
                                                   std::span<std::byte> out,
                                                   bool with_tx_time,
                                                   MdParserStats& stats,
                                                   DecodeResult& r) noexcept {
  constexpr std::string_view kHead = R"({"stream":")";
  constexpr std::string_view kSuffix = "@bookTicker\"";
  constexpr std::size_t kMaxName = 40;  // "<symbol>@bookTicker"
  if (json.size() < 64 || std::memcmp(json.data(), kHead.data(), kHead.size()) != 0) return false;
  const char* name = json.data() + kHead.size();
  std::size_t at = 0;
  while (at < kMaxName && name[at] != '@' && name[at] != '"' && name[at] != '\\') ++at;
  if (at == 0 || at == kMaxName || std::memcmp(name + at, kSuffix.data(), kSuffix.size()) != 0)
    return false;
  return detail::decode_book_ticker_data(json,
                                         name + at + kSuffix.size() - 1,
                                         symbols,
                                         venue,
                                         recv_ts,
                                         t0,
                                         out,
                                         with_tx_time,
                                         stats,
                                         r);
}

}  // namespace fastmm::venues::binance
