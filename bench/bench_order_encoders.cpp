// Venue order encoders: one new post-only limit order encoded into the connector's request buffer,
// as the network thread does for every OutNewOrder. The ids and prices are those of
// tests/venues/*_order_encoder_test.cpp.
//
//   BM_Encode_BinanceOrderPlace          HMAC key: apiKey + HMAC-SHA256 signature per request
//   BM_Encode_BinanceOrderPlace_Ed25519  Ed25519 key before session.logon: Ed25519 per request
//   BM_Encode_BinanceOrderPlace_Session  Ed25519 key after session.logon: no apiKey, no signature
//   BM_Encode_BinanceUsdmOrderPlace[_Session]  the same for USDⓈ-M futures
//   BM_Sign_HmacSha256                   the signature alone over the order.place payload
// Bybit's trade stream is authenticated once per connection, so its frame carries no signature;
// Deribit carries the access token.
#include "fastmm//venues/binance/binance_auth.hpp"
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/venues/binance/binance_order_encoder.hpp"
#include "fastmm/venues/binance_usdm/binance_usdm_order_encoder.hpp"
#include "fastmm/venues/bybit/bybit_auth.hpp"
#include "fastmm/venues/bybit/bybit_order_encoder.hpp"
#include "fastmm/venues/deribit/deribit_order_encoder.hpp"
#include "fastmm/venues/order_commands.hpp"

#include <benchmark/benchmark.h>

#include <array>
#include <cstdint>
#include <string>

using namespace fastmm;
using namespace fastmm::venues;

namespace {

// The HMAC key pair documented by Binance ("SIGNED Endpoint Examples"): realistic key lengths.
constexpr const char* kApiKey = "vmPUZE6mv9SD5VNHk4HlWFsOr6aKE2zvsw0MuIgwCIPy6utIco14y7Ju91duEh8A";
constexpr const char* kSecret = "NhqPtmdSJYdKjVHjA7PZj4Mge3R5YNiP1e3UZjInClVN65XAbvqqM6A7H5fATj0j";

Price px(const char* s) {
  return Price::from_decimal(s).value();
}
Qty qt(const char* s) {
  return Qty::from_decimal(s).value();
}

Instrument instrument(const char* symbol, std::uint8_t venue, const char* tick, const char* lot) {
  Instrument i{};
  i.symbol = symbol;
  i.venue = VenueId{venue};
  i.base = "BTC";
  i.quote = "USDT";
  i.flags = Instrument::kEnabled;
  i.tick = px(tick);
  i.lot = qt(lot);
  return i;
}

struct Universe {
  InstrumentTable instruments;
  SymbolTable symbols;
  FixedArray<deribit::TickSchedule> ticks{max_instruments()};
  Universe() {
    static_cast<void>(instruments.add(instrument("BTCUSDT", 0, "0.01", "0.00001")));  // 0 Binance
    static_cast<void>(instruments.add(instrument("BTCUSDT", 1, "0.1", "0.000001")));  // 1 Bybit
    Instrument call = instrument("BTC-15SEP26-77000-C", 2, "0.0001", "0.1");          // 2 Deribit
    call.asset_class = AssetClass::Option;
    call.quote = "BTC";
    static_cast<void>(instruments.add(call));
    static_cast<void>(symbols.build(instruments));
    ticks[2].base = px("0.0001");
    static_cast<void>(ticks[2].steps.push_back(deribit::TickStep{px("0.005"), px("0.0005")}));
  }
};

OutNewOrderMsg new_order(std::uint32_t instrument,
                         std::uint8_t venue,
                         const char* price,
                         const char* qty) {
  OutNewOrderMsg n{};
  init_header(n, EventType::OutNewOrder, InstrumentId{instrument}, VenueId{venue});
  n.cl_ord_id = decode_cl_ord_id("fm000100000001").value();
  n.side = Side::Buy;
  n.type = OrderType::PostOnly;
  n.tif = TimeInForce::Gtc;
  n.price = px(price);
  n.qty = qt(qty);
  return n;
}

template <class Encode>
void run_encode(benchmark::State& state, const OutNewOrderMsg& msg, Encode&& encode) {
  const OrderCommand cmd = *OrderCommand::from(msg.hdr);
  std::array<char, 4096> buf{};
  std::size_t bytes = 0;
  for (auto _ : state) {
    bytes = encode(cmd, std::span<char>(buf));
    benchmark::DoNotOptimize(bytes);
    if (bytes == 0) state.SkipWithError("encode failed");
  }
  state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(bytes));
}

void BM_Encode_BinanceOrderPlace(benchmark::State& state) {
  Universe u;
  binance::Credentials c;
  c.api_key = kApiKey;
  c.secret.value = kSecret;
  const binance::Signer signer(c);
  binance::BinanceOrderEncoder enc(signer, u.symbols, 3000);
  run_encode(state,
             new_order(0, 0, "70000.5", "0.001"),
             [&](const OrderCommand& cmd, std::span<char> out) {
               return enc.encode_ws(cmd, nullptr, 1789295199000, out);
             });
}
BENCHMARK(BM_Encode_BinanceOrderPlace);

// Test-only key (tests/fixtures/binance/ed25519-test-private.pem).
constexpr const char* kEd25519Pem =
    "-----BEGIN PRIVATE KEY-----\n"
    "MC4CAQAwBQYDK2VwBCIEIMiNHZWMX5DqXpUqYby34Xu7FODcF13zDfu9PXiBvdtZ\n"
    "-----END PRIVATE KEY-----\n";

binance::Signer ed25519_signer() {
  binance::Credentials c;
  c.api_key = kApiKey;
  c.type = binance::KeyType::Ed25519;
  c.private_key_pem.value = kEd25519Pem;
  return binance::Signer(c);
}

void BM_Encode_BinanceOrderPlace_Ed25519(benchmark::State& state) {
  Universe u;
  const binance::Signer signer = ed25519_signer();
  binance::BinanceOrderEncoder enc(signer, u.symbols, 3000);
  run_encode(state,
             new_order(0, 0, "70000.5", "0.001"),
             [&](const OrderCommand& cmd, std::span<char> out) {
               return enc.encode_ws(cmd, nullptr, 1789295199000, out);
             });
}
BENCHMARK(BM_Encode_BinanceOrderPlace_Ed25519);

void BM_Encode_BinanceOrderPlace_Session(benchmark::State& state) {
  Universe u;
  const binance::Signer signer = ed25519_signer();
  binance::BinanceOrderEncoder enc(signer, u.symbols, 3000);
  enc.set_session_authenticated(true);
  run_encode(state,
             new_order(0, 0, "70000.5", "0.001"),
             [&](const OrderCommand& cmd, std::span<char> out) {
               return enc.encode_ws(cmd, nullptr, 1789295199000, out);
             });
}
BENCHMARK(BM_Encode_BinanceOrderPlace_Session);

void BM_Encode_BinanceUsdmOrderPlace(benchmark::State& state) {
  Universe u;
  binance::Credentials c;
  c.api_key = kApiKey;
  c.secret.value = kSecret;
  const binance::Signer signer(c);
  binance_usdm::BinanceUsdmOrderEncoder enc(signer, u.symbols, 3000);
  run_encode(state,
             new_order(0, 0, "70000.5", "0.001"),
             [&](const OrderCommand& cmd, std::span<char> out) {
               return enc.encode_ws(cmd, nullptr, 1789295199000, out);
             });
}
BENCHMARK(BM_Encode_BinanceUsdmOrderPlace);

void BM_Encode_BinanceUsdmOrderPlace_Session(benchmark::State& state) {
  Universe u;
  const binance::Signer signer = ed25519_signer();
  binance_usdm::BinanceUsdmOrderEncoder enc(signer, u.symbols, 3000);
  enc.set_session_authenticated(true);
  run_encode(state,
             new_order(0, 0, "70000.5", "0.001"),
             [&](const OrderCommand& cmd, std::span<char> out) {
               return enc.encode_ws(cmd, nullptr, 1789295199000, out);
             });
}
BENCHMARK(BM_Encode_BinanceUsdmOrderPlace_Session);

// The signature alone over the sorted order.place payload (~230 bytes).
void BM_Sign_HmacSha256(benchmark::State& state) {
  const net::HmacSha256Key key(kSecret);
  const std::string payload =
      std::string("apiKey=") + kApiKey +
      "&newClientOrderId=fm000100000001&newOrderRespType=ACK&price=70000.5&quantity=0.001&"
      "recvWindow=3000&side=BUY&symbol=BTCUSDT&timestamp=1789295199000&type=LIMIT_MAKER";
  for (auto _ : state) {
    auto sig = key.sign_hex(payload);
    benchmark::DoNotOptimize(sig);
  }
}
BENCHMARK(BM_Sign_HmacSha256);

void BM_Encode_BybitOrderCreate(benchmark::State& state) {
  Universe u;
  bybit::Credentials c;
  c.api_key = kApiKey;
  c.secret.value = kSecret;
  const bybit::Signer signer(c);
  const bybit::BybitOrderEncoder enc(signer, u.symbols, 5000);
  run_encode(state,
             new_order(1, 1, "60000.1", "0.001"),
             [&](const OrderCommand& cmd, std::span<char> out) {
               return enc.encode_ws(cmd, nullptr, 1789299700000, out);
             });
}
BENCHMARK(BM_Encode_BybitOrderCreate);

void BM_Encode_DeribitBuy(benchmark::State& state) {
  Universe u;
  const deribit::DeribitOrderEncoder enc(u.symbols, u.instruments, u.ticks, true);
  // A Deribit access token is ~80 characters.
  const std::string token(80, 'a');
  run_encode(
      state, new_order(2, 2, "0.00523", "0.5"), [&](const OrderCommand& cmd, std::span<char> out) {
        return enc.encode(cmd, nullptr, token, out);
      });
}
BENCHMARK(BM_Encode_DeribitBuy);

}  // namespace
