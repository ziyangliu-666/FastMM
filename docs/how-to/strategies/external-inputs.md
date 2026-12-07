# Feed a strategy from another process

A fair value from a model, a hedge ratio from a risk process, a switch from an operator's tool: anything another process computes can reach the strategy as a typed record, per instrument, through an `[[inputs]]` stream. The engine keeps each instrument's latest record, calls `on_input` when one arrives, writes every record to the journal so a replay sees the same ones, and pulls, holds or warns when a record is older than `max_age_ms`. An `[[outputs]]` stream goes the other way: the strategy sends records that another process reads.

## Declare the stream

```toml
[[inputs]]
name = "theo"
schema = "fair:px, half:px, conf:u32"
key = "instrument"      # one record per instrument; "none": one record for the session
max_age_ms = 2000       # older than this: the instrument is stale (0: never)
on_stale = "pull"       # pull its quotes; "hold" leaves them resting; "notify" only calls on_input

[[outputs]]
name = "fair"
schema = "fair:px, half:px, conf:u32"
```

The schema lists the record's fields in order, laid out as a C struct with those members. The types are `px`, `qty`, `ratio` and `notional` (int64 fixed point at 1e-8), `i64`, `u64`, `f64`, `dur` (nanoseconds), `i32`, `u32` and `bool`. A record holds 440 bytes at most. The schema above is this struct:

```cpp
struct Theo {
  fastmm::Price fair;
  fastmm::Price half;
  std::uint32_t conf;
};
```

The session makes one shared-memory ring per stream when it starts, `/dev/shm/fastmm-<engine name>.in.<stream>` and `.out.<stream>`, and removes them when it stops. A dry run's engine name ends in `-dryrun`, and so do its rings. `source = "shm:/dev/shm/x"` reads a ring another process made instead: its producer makes it with `InputWriter.create(path, schema)`, or it is another session's output ring.

## Read it in the strategy

```cpp
void on_start(auto& ctx) noexcept {
  theo_ = ctx.input_id("theo");
  fair_ = ctx.output_id("fair");
}

void on_input(auto& ctx, const fastmm::InputRecord& r) noexcept {
  if (r.stream != theo_) return;
  if (r.stale) return;                    // on_stale = "notify": the record is max_age_ms old
  const Theo* t = r.as<Theo>();           // nullptr when the size is not the struct's
  quote_around(ctx, r.key, t->fair, t->half);
  ctx.emit(fair_, r.key, *t);             // to the [[outputs]] stream
}

void on_book(auto& ctx, fastmm::InstrumentId id, const auto& book) noexcept {
  const Theo* t = ctx.template input<Theo>(theo_, id);   // the latest, nullptr before the first
  if (t == nullptr) return ctx.pull_quotes(id);
  ...
}
```

`r.key` is the instrument, invalid for a stream with `key = "none"`. `r.sent` is the producer's timestamp, `r.at` the engine's when the record arrived, and `ctx.input_time(stream, id)` the latter for the latest record. A record for an instrument the session does not have is counted in `EngineStats::inputs_unknown` and not delivered.

## Write records from another process

From Python, with the session running:

```python
import fastmm

w = fastmm.InputWriter(fastmm.input_ring_path("mm", "theo"), "fair:px, half:px, conf:u32")
w.write("binance:BTCUSDT", fair=64012.5, half=1.25, conf=3)

r = fastmm.OutputReader(fastmm.output_ring_path("mm", "fair"), "fair:px, half:px, conf:u32")
while (rec := r.read()) is not None:
    key, seq, sent_ns, fields = rec
```

From C++, `fastmm::InputWriter` and `fastmm::OutputReader` in `core/input_ring.hpp` write and read the same struct the strategy reads. A key is `venue:symbol`, or the symbol alone when one venue lists it; `""` for a stream without keys. One writer per ring: a second one is refused. Open the writer once the session has made the ring; when the session restarts and makes the ring again, the writer moves to the new one within a second.

The session's `fm-input` thread reads the rings. When the engine is behind, it keeps only the newest record of each instrument until there is room (`conflate = false` drops instead). The counts are in the log when the session stops.

## Staleness

The engine looks at each stream's deadlines on its own timer, so an instrument goes stale without an event of its own, and a replay goes stale at the same moments. An instrument that never had a record is not stale. With `pull` or `hold`, the input holds a [permit](../../reference/strategy-api.md#permits) on the instrument until its next record; `fastmm-top` shows the block as `input_stale`. A stream with `key = "none"` holds a permit on the whole session. The look runs every `max_age_ms / 16`, at least every millisecond, so an instrument goes stale up to that late.

## Set a factor loading

`sink = "loading:SOXL"` sets each instrument's loading on the factor `SOXL` from the record's first field, a `ratio`, as `ctx.set_loading` would ([Factor exposure](../../reference/strategy-api.md#factor-exposure)). The strategy still gets `on_input`.

## Replay

Records arrive in the journal as `Input` events, emitted records as `Output` events (`tools/journal_dump.py` prints both). A replay delivers the inputs at the same points and ignores the outputs, so a strategy that reads inputs replays exactly.
