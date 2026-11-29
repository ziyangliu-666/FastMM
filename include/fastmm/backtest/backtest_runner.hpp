#pragma once
// BacktestRunner (8.4): wires Engine<S, SimClock, SimTransport, InlineFeed> to a SimDriver
// and collects a BacktestResult. Two entry points share one BacktestSession:
//
//   run_backtest<MyStrategy>(cfg, source)        // template: no registration needed
//   run_backtest(cfg, "basic_mm", source)         // registry: apps, Python, sweeps
//
// `source == nullptr` selects the synthetic market: with the matching fill model the
// MarketGenerator is coupled to the venue (strategy orders rest in the same book as the
// synthetic flow); with the L2 queue model a SyntheticSource stream is replayed exactly like
// historical data. A non-null source is read from its current position (reset() it first to
// reuse one).
#include "fastmm/backtest/backtest_config.hpp"
#include "fastmm/backtest/data_source.hpp"
#include "fastmm/backtest/result.hpp"
#include "fastmm/backtest/synthetic_source.hpp"
#include "fastmm/core/engine_runner.hpp"
#include "fastmm/sim/recorded_session.hpp"
#include "fastmm/sim/sim_backend.hpp"
#include "fastmm/strategies/module.hpp"
#include "fastmm/strategies/registry.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

namespace fastmm::bt {

class BacktestSession {
 public:
  // `schema`: the strategy's parameters, recorded in cfg.journal_out (may be null).
  // `strategy_meta`: `key=value` lines recorded in cfg.journal_out (Python strategies).
  BacktestSession(const BacktestConfig& cfg,
                  MdSource* source,
                  const ParamSchema* schema = nullptr,
                  std::string_view strategy_meta = {});
  ~BacktestSession();
  BacktestSession(const BacktestSession&) = delete;
  BacktestSession& operator=(const BacktestSession&) = delete;

  [[nodiscard]] RunnerDeps& deps() noexcept { return deps_; }
  [[nodiscard]] sim::SimBackend& backend() noexcept { return *backend_; }
  // Parameter updates delivered at simulated times during run() (not owned; may be null).
  void set_param_schedule(sim::ParamSchedule* schedule) noexcept { params_ = schedule; }
  // [ab] and [strategy.overrides]: builds the run's publisher with `publisher`
  // (StrategyEntry::publisher), so the overrides reach the engine before the first event and the
  // arms' updates at their times during run(). A configuration with either needs it
  // (BacktestConfig::publishes_params). Throws std::invalid_argument when the arms or the
  // overrides do not fit the strategy (ab_test.hpp, param_overrides.hpp).
  void enable_ab(StrategyEntry::PublisherFactory publisher);
  // enable_ab() with the publisher `make_publisher` builds on the sink it is given: a strategy
  // whose parameters are not a FASTMM_PARAMS struct (a Python strategy's HotParamTable).
  void enable_ab(const std::function<std::unique_ptr<ParamPublisher>(ParamSink)>& make_publisher);
  // Code run at simulated times during run() (sim::SimDriver::set_slow_hooks).
  void set_slow_hooks(const sim::SlowHooks& hooks) noexcept { slow_ = hooks; }
  // Runs to the end of the data / horizon. `runner` (may be null) supplies engine stats and, with
  // [strategy] state_file, the strategy's state to write at the end.
  BacktestResult run(const sim::EngineHooks& hooks,
                     IEngineRunner* runner,
                     std::string_view strategy_name);

  // run() in steps, for a multiverse (multiverse.hpp), whose runs share the recorded events and
  // the market data forwarded from them: begin(hooks, runner, &next) leaves the source to the
  // caller, which keeps `next` at the venue time of the next recorded event (Timestamp::max() when
  // there is none) and for each event its runs share calls advance_before(the event's key) (false:
  // this run is over), then hands it the event: world_event() (or its halves) for a recorded event
  // after the shared SimWorld took its half, shared_market_data() for market data at its arrival.
  // end() runs what is left and returns what run() would have. begin(.., nullptr) + end() is run().
  void begin(const sim::EngineHooks& hooks, IEngineRunner* runner, const Timestamp* world);
  bool advance_before(sim::SimKey k);
  void world_event(const EventHeader& md) noexcept;
  void world_venue_event(const EventHeader& md) noexcept;
  void world_feed_event(const EventHeader& md) noexcept;
  void shared_market_data(const EventHeader& md) noexcept;
  // The key of this run's own next event or stop (equity bar, markout); never() once it is over.
  [[nodiscard]] sim::SimKey next_key();
  // After shared_market_data(): the earliest event the engine's step added (SimDriver::step_key).
  [[nodiscard]] sim::SimKey step_key();
  // The clock at the last event the run shared (which it may not have had to take).
  void reach(Timestamp t) noexcept;
  // Market data the multiverse did not hand the run, which its engine did not need
  // (SimDriver::credit_market_data).
  void credit_market_data(std::uint64_t n) noexcept;
  // The engine asked to stop: the run takes no further event.
  [[nodiscard]] bool stopped() const noexcept;
  BacktestResult end(std::string_view strategy_name);

  // A run over a journal that is being followed (backtest/follow_source.hpp): a record of the
  // session it did not have at its start, before the run has reached the record's time.
  void take_record(const EventHeader& record);
  // What the run has so far: the fills up to the event it last took and the equity bars it has
  // passed. A caller that keeps what it needs of them can forget_rows() the first `fills` and
  // `bars`: a run over weeks of data then holds about one bar's worth. end()'s result covers what
  // was not forgotten. Fills whose markouts are still to come stay.
  [[nodiscard]] const FillRows& fill_rows() const noexcept;
  [[nodiscard]] const EquityRows& equity_rows() const noexcept;
  // Returns how many fills it forgot.
  std::size_t forget_rows(std::size_t fills, std::size_t bars);
  // The order messages the run has sent.
  [[nodiscard]] std::uint64_t orders_sent() const noexcept;

 private:
  struct Loop;
  bool advance(sim::SimKey limit);
  [[nodiscard]] Timestamp next_stop() const noexcept;
  std::unique_ptr<Loop> loop_;
  struct Impl;
  BacktestConfig cfg_;
  MdSource* source_;
  const ParamSchema* schema_;
  std::unique_ptr<SyntheticSource> synthetic_;
  std::unique_ptr<sim::MarketGenerator> generator_;
  std::unique_ptr<sim::SimBackend> backend_;
  // initial_state = journal: the positions the recorded session started with, and where they and
  // the strategy's state came from.
  std::vector<ReconcileMsg> start_positions_;
  std::string start_note_;
  // Where the bytes the strategy restores come from, for a version mismatch's message.
  std::string state_what_ = "the state to restore";
  // start_at: when trading starts, the venues that reconcile then (bit per venue id) and the
  // checkpoint's bytes the strategy restores then.
  Timestamp trade_at_{};
  std::uint32_t trade_venues_ = 0;
  std::string staged_state_;
  std::uint32_t staged_version_ = 0;  // its state_version
  bool staged_empty_ = false;         // the checkpoint has no strategy bytes
  // balances_from_journal: the session's flows of money and account refreshes after the balances
  // the accounts start from.
  std::vector<AccountFlowMsg> flows_;
  // What the run's own transfers move (sim::pool_transfer): the swept pools' base assets.
  std::vector<sim::TransferScope> scopes_;
  std::vector<std::pair<VenueId, Timestamp>> refreshes_;
  // controls_from_journal: the session's operator commands (each as recorded), in time order.
  std::vector<std::vector<std::uint64_t>> controls_;
  // params_from_journal: the session's updates on this strategy's schema, and the schedule they go
  // to when the caller sets none.
  std::vector<ParamUpdateMsg> journal_params_;
  [[nodiscard]] bool journal_param(ParamUpdateMsg& m) const noexcept;
  [[nodiscard]] bool flow_applies(VenueId v, Timestamp t) const;
  [[nodiscard]] bool refresh_applies(VenueId v, Timestamp t) const;
  // A recorded Control the run takes as input (controls_from_journal): an operator command
  // (sim::replayable_control), not the engine's own record, and no planner move of a pool the run
  // plans itself.
  [[nodiscard]] bool replays_control(const EventHeader& h) const;
  void wake_slow_tier();
  std::vector<int> param_map_;  // recorded field index -> this schema's, -1: none
  // balances_from_journal: each venue's first snapshot, what its account starts from.
  std::vector<std::pair<VenueId, Timestamp>> account_origin_;
  bool following_ = false;  // the journal is still being written
  std::unique_ptr<sim::ParamSchedule> own_params_;
  std::unique_ptr<Impl> impl_;
  RunnerDeps deps_;
  // BacktestConfig::listed_at_start: the engine's table at the start.
  InstrumentTable start_table_;
  sim::ParamSchedule* params_ = nullptr;
  sim::SlowHooks slow_{};
  struct AbRun;
  std::unique_ptr<AbRun> ab_;
};

template <StrategyLike S>
BacktestResult run_backtest(const BacktestConfig& cfg, MdSource* source = nullptr) {
  BacktestSession session(cfg, source, &S::schema());
  if (cfg.publishes_params()) session.enable_ab(detail::publisher_factory<S>());
  std::unique_ptr<IEngineRunner> runner = session.backend().template make_runner<S>(session.deps());
  return session.run(session.backend().hooks, runner.get(), S::name());
}

// Registry path (registers the built-in strategies first). Throws std::invalid_argument for
// an unknown strategy or bad parameters.
BacktestResult run_backtest(const BacktestConfig& cfg,
                            std::string_view strategy,
                            MdSource* source = nullptr);

// Convenience wrapper that owns the config.
template <StrategyLike S>
class BacktestRunner {
 public:
  explicit BacktestRunner(BacktestConfig cfg) : cfg_(std::move(cfg)) {}
  [[nodiscard]] BacktestConfig& config() noexcept { return cfg_; }
  [[nodiscard]] const BacktestConfig& config() const noexcept { return cfg_; }
  BacktestResult run(MdSource* source = nullptr) { return run_backtest<S>(cfg_, source); }

 private:
  BacktestConfig cfg_;
};

// `cfg` for runs that start from one place: the points of a sweep, the folds of a walk-forward,
// the arms of an [ab] branch test. The [strategy] state_file is read once into the strategy's
// initial state and dropped, so every run restores the same bytes and none writes its end state
// back, where the runs would race on the file and each would start from another's end. Throws
// std::invalid_argument when the file cannot be read.
[[nodiscard]] BacktestConfig shared_start(BacktestConfig cfg);

// The SyntheticSource a run with `source == nullptr` replays under the L2 queue fill model.
[[nodiscard]] SyntheticSourceConfig synthetic_source_config(const BacktestConfig& cfg);

// Logs a warning for each instrument the data gave no events, and for the events that named an
// instrument id past the table. by_instrument: events per id, its last entry those past the table
// (sim::SimDriver::by_instrument()).
void warn_unfed_instruments(const InstrumentTable& instruments,
                            std::span<const std::uint64_t> by_instrument);

// Resolves `--data` through the data-source registry (data_registry.hpp): "<name>:<args>",
// or a bare *.fmj / *.csv path. "synthetic" (and "") open to nullptr, which selects the market
// generator. `instruments` lets a source map its symbols onto instrument ids; it may be null.
// Throws std::runtime_error for an unknown source, bad options or unreadable files.
[[nodiscard]] std::unique_ptr<MdSource> open_data(std::string_view spec,
                                                  const InstrumentTable* instruments = nullptr);
// Source for [backtest] source / path. `source` is a whole spec ("binance:BTCUSDT:2024-03-27");
// a bare name plus `path` ("journal" + "x.fmj") is the same thing written as two keys.
[[nodiscard]] std::unique_ptr<MdSource> open_source(const BacktestConfig& cfg);

}  // namespace fastmm::bt
