# Journal format

The `.fmj` journal records every event a session's engine consumed, in consumption order and with the engine clock, plus a copy of every order message it sent. Format version 7; readers also open versions 1 to 6. Code: `include/fastmm/core/journal.hpp`; design: [ADR-0010](../adr/0010-fmj-journal-format.md).

| Value | Encoding |
|---|---|
| integers | little-endian |
| prices, quantities, notionals | raw fixed-point `int64` (1e-8) |
| timestamps | `int64` nanoseconds since the Unix epoch |

## File layout

```text
file   := header (256 B)
          | instrument[instrument_count] (128 B each)
          | config (config_bytes, padded to 64)
          | params (param_table_bytes, padded to 64)
          | meta (meta_bytes, padded to 64)
          | block* | trailer
block  := block header (64 B) | message* (byte_len bytes)
```

- `header_bytes` in the header is the offset of the first block.
- Blocks are at most 1 MiB (`block_bytes`); a message never straddles two blocks.
- A clean shutdown appends a trailer: an empty block with flag bit 0 set.
- A reader drops a tail block whose checksum or length does not match.
- A file is complete when it ends in a trailer with no block discarded (`JournalReader::complete()`).
- `fastmm-replay` refuses an incomplete file unless given `--allow-incomplete`.

## Durability

`[engine] journal_sync` chooses how far a write is pushed. Records are batched into 1 MiB blocks, so none is durable the instant the engine writes it.

| `journal_sync` | Every 100 ms | A record survives | Costs |
|---|---|---|---|
| `async` (default) | nothing: the kernel writes the page cache back | this process dying, as soon as its block is written | nothing measurable |
| `fdatasync` | `fdatasync()` | power loss, once it is more than one tick old | one write-back of the dirty pages per tick |

A clean stop always writes the trailer, truncates the preallocated tail and calls `fdatasync()`, in both modes.

The writer thread writes each block with `pwrite`; the file is never memory-mapped, so its write-back sends no TLB-flush interrupt to the engine's CPU.

Space is reserved in 64 MiB extents with `posix_fallocate`, so a full disk fails at the reservation, before the writes. A write error trips the kill switch: `fastmm-live` cancels everything and exits with code 5. `sessions.journal_complete` in the [store](storage.md) records whether the file was closed cleanly.

## Rotation and retention

`[engine] journal_max_bytes` rolls the file over at that size; 0, the default, writes one file per session. A part ends between blocks. The first part keeps the configured name and the rest get a number before the extension:

```text
runs/mm1-1709510400123456789.fmj      part 0
runs/mm1-1709510400123456789.1.fmj    part 1
```

Each part is a complete journal with the same `session_id`: it repeats the header, instruments, configuration and parameter table. From format 7 the instrument table of a later part also holds the instruments listed before it opened (`InstrumentList`). Sequence numbers and the engine clock continue across parts, and a later part's header holds the clock it continues from (`engine_clock_ns`).

| Reader | Parts |
|---|---|
| backtest `journal:` source | reads a session's parts as one stream, given the first ([data sources](data-sources.md#journal)) |
| `fastmm-replay` | verifies one part at a time |
| [store](storage.md) | lists every part in `session_journals` |

Three `[engine]` keys keep a bounded history of journals in `journal_dir`. `fastmm-live` applies them at start, before the new journal takes its room, and then every minute on a thread of its own (`fm-archive`, at the lowest CPU priority, on the cores of the other threads):

| Key | Does |
|---|---|
| `journal_compress = "zstd"` | compresses each journal nobody is writing into `x.fmj.zst` once it has not been written to for a minute, then deletes `x.fmj`; the archive keeps the journal's time |
| `journal_retention_days` | deletes journals, either form, last written more than that many days ago |
| `journal_max_total_bytes` | while the journals in `journal_dir` total more than that, deletes the oldest |

```toml
[engine]
journal_max_bytes = 1073741824          # 1 GiB parts, so a closed part can be compressed
journal_compress = "zstd"
journal_retention_days = 14
journal_max_total_bytes = 64424509440   # 60 GiB
```

The part being written is never compressed or deleted: its writer holds an exclusive `flock` on it, which another engine sharing the directory respects too, and a file written to within the last minute is left alone as well. So the cap can be exceeded by the parts in use, and the log says so. Without `journal_max_bytes` a session's journal is one file that is compressed only after the session ends, by the next session's archive.

A compressed journal is a standard zstd frame (`zstd -d x.fmj.zst` gives the journal back) with its size in the header. Every reader opens it in place of the journal: given `x.fmj` when only `x.fmj.zst` is there, or given `x.fmj.zst`, the replay, the backtest `journal:` source with its parts and `inspect_journal` decompress it into a file with no name next to the archive (in `$TMPDIR` or `/tmp` where that directory cannot hold one), mapped as a journal file is: the disk holds the journal's full size while it is open, the memory no more than for the journal itself. A compression the session stops in the middle leaves no `.fmj.zst`; its temporary `.fmj.zst.tmp` is removed by the next sweep. `session_journals` in the store keeps the path the journal was written under.

Compression runs at zstd level 3, about 1 GiB of journal in 2 to 4 s of one core and a tenth of the size or less on market data. The archive holds a few MiB whatever the size of the part.

## Header

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 4 | `magic` | `FMJ1` |
| 4 | 4 | `version` | 7 (1 to 6 for old files) |
| 8 | 4 | `header_bytes` | offset of the first block |
| 12 | 4 | `instrument_count` | instruments that follow the header |
| 16 | 8 | `session_id` | session identifier |
| 24 | 8 | `start_ts_ns` | wall-clock start time |
| 32 | 8 | `tsc0` | TSC reading of the calibration anchor |
| 40 | 8 | `tsc_ns0` | wall-clock ns of that anchor |
| 48 | 8 | `tsc_ns_per_cycle_q32` | ns per TSC cycle, 32.32 fixed point |
| 56 | 8 | `config_hash` | FNV-1a hash of the embedded configuration text |
| 64 | 8 | `rng_seed` | the engine's RNG seed |
| 72 | 4 | `message_version` | version of the message layouts |
| 76 | 4 | `block_bytes` | maximum block size (1048576) |
| 80 | 32 | `strategy` | strategy name, NUL-padded |
| 112 | 2 | `session_epoch` | client order id epoch (v2) |
| 114 | 1 | `quoting_enabled` | 0 for a dry run behind a gateway; a dry run of its own quotes on paper (v2) |
| 115 | 1 | `header_flags` | bits below |
| 116 | 4 | `config_bytes` | length of the configuration text; 0 = none (v2) |
| 120 | 8 | `replace_venues` | bit v set when venue v traded with cancel-replace (v2) |
| 128 | 4 | `config_crc32c` | CRC32C of the configuration text (v2) |
| 132 | 4 | `param_count` | entries of the parameter table (v3) |
| 136 | 4 | `param_table_bytes` | length of the parameter table; 0 = none (v3) |
| 140 | 4 | `param_table_crc32c` | CRC32C of the parameter table (v3) |
| 144 | 4 | `meta_bytes` | length of the strategy metadata; 0 = none (v3) |
| 148 | 4 | `meta_crc32c` | CRC32C of the strategy metadata (v3) |
| 152 | 4 | `await_reconcile` | `[engine] await_reconcile` (with bit 0 of `header_flags`) |
| 156 | 4 | `adopt_venues` | bit v set when venue v adopted the orders an earlier session left resting at its first reconciliation (`[engine] succession = "adopt"`, with bit 0 of `header_flags`); zero before |
| 160 | 8 | `engine_clock_ns` | with bit 3 of `header_flags`: the engine clock at the end of the previous part, which this part's first `kEngineTime` delta continues from |
| 168 | 4 | `await_reconcile_hi` | bits of venues 32 to 63 of `await_reconcile`; zero in older files |
| 172 | 4 | `adopt_venues_hi` | bits of venues 32 to 63 of `adopt_venues`; zero in older files |
| 176 | 76 | `reserved` | zero |
| 252 | 4 | `crc32c` | CRC32C of bytes 0 to 251 |

| `header_flags` bit | Set when |
|---:|---|
| 0 | the three session fields above are valid (v2) |
| 1 | the engine replaced quotes per venue; without it, a replay replaces only if every traded venue could |
| 2 | the venue feeds showed the session's own orders: always live; in a backtest with `[backtest] own_orders_in_feed`, our quantity is in `OwnLevels` records (format 5) |
| 3 | `engine_clock_ns` is valid (a part after the first) |

The configuration is `Config::effective_toml()`: the configuration after command-line overrides (`--strategy`, `--param`) as deterministic TOML, without `api_key`, `api_secret` and `api_passphrase`, zero-padded to a multiple of 64 bytes. The instrument records are `fastmm::Instrument` (128 bytes), as the session started with them: the venue's tick, lot and limits where the connector read them, and from format 6 the trading status in the high 4 bits of byte 119, whose low 4 bits are the option type (0 trading, 1 halted, 2 closed; 0 in older files).

The parameter table lists the strategy's parameters in schema order. Each entry is the type (`uint8`: 0 `int`, 1 `double`, 2 `bool`, 3 `decimal`, 4 `bps`, 5 `ms`), the name length (`uint8`) and the name; the table is zero-padded to a multiple of 64 bytes.

The strategy metadata is UTF-8 `key=value` lines, zero-padded to a multiple of 64 bytes. A Python strategy run live writes `class` (`module:qualname`), `hot_source_sha256`, `fastmm`, `numba`, `llvmlite` and `python`; `fastmm.inspect_journal(path)["strategy_meta"]` returns them as a dict.

## Block header

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 4 | `magic` | `FMJB` |
| 4 | 4 | `byte_len` | payload bytes after this header |
| 8 | 8 | `seq_first` | sequence number of the first message |
| 16 | 8 | `seq_last` | sequence number of the last message |
| 24 | 4 | `count` | messages in the block |
| 28 | 4 | `crc32c` | CRC32C of the payload |
| 32 | 4 | `flags` | bit 0: trailer |
| 36 | 28 | `reserved` | zero |

## Messages

Every message starts with the 64-byte `EventHeader`; its total length (`len`) is a multiple of 64.

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 4 | `len` | message bytes including the header |
| 4 | 1 | `type` | `EventType` |
| 5 | 1 | `version` | message layout version |
| 6 | 1 | `venue` | venue id |
| 7 | 1 | `flags` | see below |
| 8 | 4 | `instrument` | instrument id |
| 12 | 4 | `reserved0` | with `kEngineTime`: engine clock delta, signed int32 ns |
| 16 | 8 | `seq` | journal sequence number, consumption order |
| 24 | 8 | `venue_seq` | venue update id or sequence |
| 32 | 8 | `exch_ts` | venue event time |
| 40 | 8 | `recv_ts` | receive time |
| 48 | 8 | `t0_cycles` | TSC at receive |
| 56 | 8 | `t1_delta`, `t2_delta` | cycles to decode and to book apply, `uint32` each |

| Flag bit | Name | Meaning |
|---:|---|---|
| 0 | `kSynthetic` | generated locally (a timer, a reconciliation fill, the simulator) |
| 1 | `kReplayed` | read from a journal |
| 2 | `kSnapshot` | a book message that carries a full snapshot |
| 3 | `kOutbound` | a copy of an order message the engine sent (`OutNewOrder`, `OutCancel`, `OutReplace`) |
| 4 | `kEngineTime` | a consumed event; `reserved0` is the engine clock minus the previous engine-time record |
| 5 | `kDropped` | an outbound copy the transport did not accept |
| 6, 7 | `kTruncatedBids`, `kTruncatedAsks` | a book delta whose side kept only the levels nearest the touch of a longer venue update; a book drops its levels behind the last one carried |

Message layouts are the structs in `include/fastmm/core/messages.hpp`; `EventType` is in `core/enums.hpp`.

| `type` | Message | Layout from offset 64 |
|---:|---|---|
| 1, 2 | `BookDelta`, `BookSnapshot` | price levels |
| 3 | `BookTicker` | best bid and ask |
| 4 | `Trade` | [below](#trades) |
| 5 to 10 | `OrderAck`, `OrderReject`, `OrderCancelAck`, `OrderCancelReject`, `OrderFill`, `OrderExpired` | order events |
| 11 | `PositionUpdate` | a venue's position |
| 12 | `Timer` | byte 68 (`engine`) = 1: the engine's `max_param_age_ms` deadline, not a strategy timer |
| 13, 14, 15 | `Control`, `ConnectionState`, `Reconcile` | control commands, channel states, reconciliation records. From format 7: `ListInstrument` (21, 128 B: the symbol at 80, the tier in `arg`), `InstrumentListed` (22), `SetTier` (23, the tier in `arg`), `Retire` (24), `Claim` (25: outbound, a strategy asks the gateway for an instrument; inbound, the answer, `arg` 1 granted), `Lease` (26: `arg` 1 the sentinel's lease held, 0 lost) and `HandOver` (27: `arg` a bit per venue whose orders stay for the successor); `MdDemand`'s `arg` is 0 none, 1 the whole book, 2 the top of book and trades |
| 16 | `LatencySample` | latency stamps |
| 17, 18, 19 | `OutNewOrder`, `OutCancel`, `OutReplace` | copies of sent orders; the `[ab]` arm at 92 (`OutNewOrder`) and 144 (`OutReplace`): 0 none, k + 1 arm k |
| 20 to 23 | `OrderAddL3`, `OrderExecL3`, `OrderCancelL3`, `OrderReplaceL3` | L3 order book events |
| 24 | `OptionTicker` | mark, implied volatilities, greeks |
| 25 | `EngineTime` | [Engine clock](#engine-clock) |
| 26 | `ParamUpdate` | [Parameter updates](#parameter-updates) |
| 27 | `Funding` (128 B) | signed amount in the settlement asset at 64, the venue's funding id, the asset; flag bit 0: from the venue's history |
| 28 | `Balance` (128 B) | free, locked, total, equity, maintenance at 64 to 96; asset at 104; flags at 113: bit 0 snapshot, bit 1 snapshot end, bit 2 account-wide margin |
| 29 | `PerpState` (128 B) | mark at 64, index at 72, funding rate (f64, per interval) at 80, interval (ns) at 88, next funding time at 96, open interest at 104; fields carried at 112: bit 0 mark, 1 index, 2 funding, 3 open interest |
| 30 | `StrategyState` | [Strategy state](#strategy-state) |
| 31 | `AccountFlow` (128 B, v4) | signed amount at 64, positive in; asset at 72; the venue's id at 81; `venue` is the account, `exch_ts` the venue's time |
| 32 | `OwnLevels` (v5) | a book delta's layout: our quantity at each price from then on, zero for none |
| 33 | `InstrumentRules` (128 B, v6) | tick at 64, lot at 72, min quantity at 80, max quantity at 88, min notional at 96, max notional at 104, trading status at 112 (0 trading, 1 halted, 2 closed, 3 reduce-only); the fields that changed at 113: bit 0 tick, 1 lot, 2 min quantity, 3 max quantity, 4 min notional, 5 max notional, 6 status; cause at 114: 0 the periodic read, 1 a read after a refusal |
| 34 | `InstrumentList` (256 B, v7) | an instrument joined the table while the session ran: the `Instrument` at 64, its tier at 192 (0 known, 1 watched, 2 quoted), its cause at 193 (0 asked for, 1 a `[[universe]]` rule, 2 a backtest's first data). A connector's message has no instrument id and is an input; one from `fastmm-gateway` or a backtest names the id the table gives it. The engine's own record (`kSynthetic`) carries the id it took |
| 35 | `Input` (128 to 512 B, v7) | a record of an `[[inputs]]` stream: the stream's index in the configuration (u16) at 64, the record's size (u16) at 66, the record at 72. `instrument` is the key (invalid for a stream without keys), `exch_ts` the producer's timestamp, `venue_seq` its sequence number |
| 36 | `Output` (128 to 512 B, v7) | a record the strategy sent on an `[[outputs]]` stream (`kSynthetic`), laid out as `Input` with the output's index; a replay does not read it |

`AccountFlow` is money in or out of an account other than by trades and funding. Binance Spot reports it as `balanceUpdate`; Binance USDⓈ-M as the `bc` of an `ACCOUNT_UPDATE` that is not for an order or funding.

## Trades

A `Trade` message (`TradeMsg`) is 128 bytes: price at offset 64, quantity at 72, the venue's trade id at 80, the aggressor's side at 88. Where the venue publishes who traded (Hyperliquid, Lighter), the record is 192 bytes and carries `TradeParties` at offset 128: the buyer at 128 and the seller at 160, 32 bytes each.

| Offset in the party | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 1 | `kind` | 0 not named, 1 `Account` (a numeric account id), 2 `Address` (an address or public key) |
| 1 | 1 | `len` | bytes of `bytes` in use: 8 for an account, the address's length (20 on Hyperliquid) |
| 2 | 30 | `bytes` | an account as a little-endian `uint64`; an address as its raw bytes, first byte first |

`hdr.len` tells the two sizes apart. A journal without parties reads as trades that name nobody, and an older reader skips the extra 64 bytes.

## Engine clock

- Every consumed event and every fired timer (a synthetic `Timer` message) carries `kEngineTime` and a delta from the previous such record.
- An `EngineTime` message (128 bytes) holds the absolute engine clock in `engine_ts` (offset 64) with `kind` (offset 72): 0 `Sync` before an event whose delta does not fit in int32 ns (a gap of more than 2.1 s) or whose predecessor was lost, 1 `Start`, 2 `Finish`.
- The engine clock may step backwards (TSC recalibration); replay sets the simulated clock to it.
- Sequence numbers count `EngineTime` records too.

## Strategy state

A `StrategyState` message (type 30, 128 bytes followed by its bytes, padded to 64) records what a replay or a backtest can start from. It is never dispatched to the engine.

| Offset | Size | Field | Meaning |
|---|---|---|---|
| 64 | 8 | `id` | the n-th state the session wrote; the records of one state share it |
| 72 | 4 | `total` | bytes of the part |
| 76 | 4 | `offset` | where this record's bytes go in the part |
| 80 | 4 | `bytes` | bytes after the 128-byte head, at most 16384 |
| 84 | 1 | `kind` | 0 `Restored`: the bytes the strategy was handed to `restore()` at the start; 1 `Snapshot`: a checkpoint |
| 85 | 1 | `part` | 0 the strategy's bytes, 1 positions, 2 open orders (v4); below |
| 86 | 1 | `flags` | bit 0 (`Restored`): the strategy took the bytes |
| 88 | 4 | `version` | the strategy's `state_version` ([Strategy API](strategy-api.md#state-across-sessions)); 0 in journals written before it was recorded |

| `part` | Entry | Fields |
|---:|---:|---|
| 0 | | the strategy's bytes; none for a strategy that keeps no state |
| 1 | 24 B | instrument id (u32), venue (u8), 3 pad, quantity and average price (fixed point, i64) |
| 2 | 32 B | client order id (u64), instrument id (u32), the account's venue id (u8), side, `OrderState` and order flags (u8 each), price and quantity left (fixed point, i64) |

| `kind` | Written | Parts |
|---|---|---|
| `Restored` | once, after `on_start`, when `[strategy] state_file` held something | 0 |
| `Snapshot` | every `[engine] checkpoint_s` ([Configuration](configuration.md#engine)), after a synthetic `Timer` record when the strategy called `ctx.request_checkpoint()`, and at a warm standby's take-over right after the `TakeOver` record | 0, 1, 2 (v3: 0, 1) |

`recv_ts` is the engine time of the state, and its records are written back to back. The `[strategy] state_file` holds the same strategy bytes after a 16-byte head: `FMSTATE1`, the `state_version` as a little-endian `uint32` and 4 zero bytes; a file without it is read whole as version 0. `fastmm-replay` stages the strategy bytes of the checkpoint after each `TakeOver` for the take-over to restore.

## Parameter updates

A `ParamUpdate` message (448 bytes) is an engine input with new strategy parameter values; the engine assigns all of them at that event.

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 8 | 4 | `instrument` | the target instrument; `0xFFFFFFFF` for all instruments |
| 64 | 4 | `count` | pairs used, at most 32 |
| 68 | 1 | `origin` | 0 the strategy's own publisher (or not recorded), 1 the control socket (`fastmm-ctl param`), 2 the `[ab]` test, 3 `[strategy.overrides]` |
| 69 | 1 | `arm` | the `[ab]` arm it puts its instruments in: 0 none named, k + 1 arm k, 255 out of the test |
| 70 | 1 | `flags` | bit 0, reset: the named parameters stop being the instrument's own and take the shared value (`value` carries it); for all instruments, every instrument's own value of them is dropped |
| 72 | 8 | `publish_seq` | the publisher's sequence number, from 1 |
| 80 | 64 | `field` | `uint16` each: the parameter's index in the parameter table |
| 144 | 40 | `source` | who asked for it (`fastmm-ctl param --source`), NUL-terminated; empty when not given |
| 192 | 256 | `value` | `int64` each: the raw value |

An update for all instruments that is not a reset leaves the values instruments hold as their own; one with an arm is a reset ([Strategy API](strategy-api.md#parameters-per-instrument)). An older journal reads with origin 0, no arm, no flags and an empty source.

| Parameter type | Raw value |
|---|---|
| `int`, `bool` | the value |
| `decimal`, `bps` | raw fixed point (1 bp = 10000) |
| `ms` | nanoseconds |
| `double` | the IEEE-754 bits |

Replay maps each field by name and type to the replaying strategy's parameter, and drops a field that has none.

## Tools

| Command | Does |
|---|---|
| `python3 tools/journal_dump.py <file.fmj> [--first 20] [--type OrderFill] [--no-crc]` | prints the header, instruments, parameter table, events and a count per type |
| `python3 tools/pnl_report.py <file.fmj>` | fills, fees and PnL ([Journals, replay and PnL](../how-to/operations/journals-replay-pnl.md)) |
| `fastmm-replay --journal <file.fmj> --verify` | replays and verifies it ([Determinism](../explanation/determinism.md)); `--allow-incomplete` for a file never closed |
| `fastmm-pnl`, `fastmm.open_store()` | the same questions from the [store](storage.md), with no replay |
