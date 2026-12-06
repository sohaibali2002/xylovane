# Execution engine reference

Header: `include/xylovane/engine.hpp` · implementation: `src/engine.cpp`

The engine turns a mapped dataset into a strategy simulation: it delivers market
events on an engine clock, enforces a simulated order latency, matches orders
against a top-of-book model, and hands every fill to a `Portfolio`. It contains
no virtual functions; strategies are concrete types dispatched at compile time.

## Types

### `RunMode`

```cpp
enum class RunMode : std::uint8_t { bars = 0, ticks = 1 };
```

Bars and ticks differ in the columns they read and in how orders are matched
(see [execution model](../explanation/execution-model.md)).

### `MarketEvent`

```cpp
struct MarketEvent {
  std::int64_t ts_ns = 0;   // exchange timestamp
  double price = 0.0;       // trade print / bar close
  double open = 0.0;        // bars only
  double high = 0.0;
  double low = 0.0;
  double volume = 0.0;
  double quote_price = 0.0; // ticks only: level price of a quote update
  double quote_size = 0.0;  // ticks only: resting size at that level
  std::int8_t side = 0;     // ticks: aggressor (+1 buy, -1 sell); bars: 0
  std::uint8_t kind = 0;    // 0 bar, 1 trade tick, 2 quote tick
  std::uint64_t index = 0;  // row index in the dataset
};
```

For ticks, `kind == 1` is a trade (price and size are the print), `kind == 2` is
a quote update for one side: `side > 0` updates the ask, `side < 0` the bid.

### `ExecutionConfig`

| Field | Default | Meaning |
|---|---|---|
| `portfolio.initial_cash` | `1'000'000` | Starting cash; the first equity sample |
| `feed_latency_ns` | `20'000` (20 µs) | Added to every exchange timestamp to form the engine clock |
| `order_latency_ns` | `50'000` (50 µs) | Delay between submitting an order and it becoming executable |
| `latency_jitter_ns` | `0` | Uniform jitter `[0, jitter]` added per order, from a xoshiro stream |
| `latency_seed` | `0x9E3779B97F4A7C15` | Seed for that stream |
| `slippage_bps` | `0` | Adverse move applied to taker fills |
| `taker_fee_bps` | `0` | Fee on aggressive fills |
| `maker_fee_bps` | `0` | Fee on fills of previously resting orders |
| `max_resting_orders` | `256` | Hard cap on resting orders (`<= 1024`) |
| `latency_sample_capacity` | `262144` | Latency samples kept; the rest are counted as overflow |
| `order_slots` | `4096` | Order table size, must be a power of two |
| `arena_bytes` | `0` | Scratch arena size; `0` derives one from the event count |

Fees are charged in cash as `price * quantity * bps / 10'000`. Slippage moves
the taker price against the order and is capped by the limit price when one
applies.

### `BacktestResult`

| Field | Meaning |
|---|---|
| `status` | `RunStatus`: `ok`, `empty_dataset`, `unknown_schema`, `out_of_memory`, `invalid_config`, `invariants_violated` |
| `events` | Events processed |
| `orders_submitted`, `orders_filled`, `orders_rejected`, `orders_cancelled` | Order lifecycles |
| `fills`, `partial_fills` | Fills emitted; fills that left part of an order unfilled |
| `initial_equity`, `final_equity`, `fees_paid` | Ledger totals |
| `final_position`, `final_average_cost`, `last_price` | Final position, average cost and mark |
| `metrics` | `Metrics` from [portfolio reference](portfolio-and-metrics.md) |
| `latency` | `samples`, `overflow`, `mean_ns`, `p50_ns`, `p99_ns`, `p999_ns`, `max_ns` |
| `wall_seconds`, `events_per_second` | Measured wall-clock time of the run loop |
| `invariant_violations` | Non-zero means a fill broke an engine invariant: treat as a bug, not a market outcome |

`ok()` is `status == RunStatus::ok`.

The ledger identity the run satisfies, checked by the test suite:

```
final_equity = initial_equity
             + realized_pnl
             + final_position * (last_price - final_average_cost)
             - fees_paid
```

## Strategy interface

```cpp
template <class S>
concept StrategyConcept = requires(S& strategy, StrategyContext& context,
                                   const MarketEvent& event) {
  { strategy.on_start(context) } -> std::same_as<void>;
  { strategy.on_event(event, context) } -> std::same_as<void>;
  { strategy.on_finish(context) } -> std::same_as<void>;
};
```

### `StrategyContext`

| Member | Meaning |
|---|---|
| `dataset()` | The `MappedDataset` being run (for precomputing indicator columns) |
| `scratch()` | Arena allocator that lives for the whole run |
| `mode()` | `RunMode::bars` or `RunMode::ticks` |
| `now_ns()` | Engine clock of the event being handled |
| `submit(request)` | Queue an order; returns its id, or `0` if rejected |
| `portfolio()`, `position()`, `equity()`, `cash()` | Read-only account state |
| `orders_submitted()` | Orders accepted so far |

`submit()` stamps the order with `now_ns()`; the order becomes executable at the
first event whose engine time is at least `now + order_latency_ns` (plus
jitter). A zero return means the order never entered the queue — bad quantity,
full pending queue — so a strategy can retry or stand down.

## Run loops

```cpp
template <class Strategy>
BacktestResult run_bars(const MappedDataset& dataset, Strategy& strategy,
                        const ExecutionConfig& config = {});

template <class Strategy>
BacktestResult run_ticks(const MappedDataset& dataset, Strategy& strategy,
                         const ExecutionConfig& config = {});
```

Both precompute nothing about the strategy, feed every row in order, call
`on_event` after the engine has processed the event, mark the portfolio at the
event price, then call `on_finish` and `finish()` (which cancels live orders; the
position is **not** liquidated).

The run owns one arena: equity curve, timestamps, the order table, latency
samples and any columns the strategy claims in `on_start`. When the derived size
is too small, set `ExecutionConfig::arena_bytes`.

## Order types

| Type | Behaviour |
|---|---|
| `market` | Fills at top of book (bars: at the close) plus slippage, for as much size as is available, then cancels the remainder |
| `limit` | Fills when the market reaches `price`; the remainder rests and fills as maker at its own limit |
| `stop` | Rests until the last price touches `price`, then behaves as a market order |
| `ioc` | Marketable limit; fills what is available now, cancels the rest |
| `fok` | All or nothing at `price`; refused when top-of-book size is short |

Rejection reasons are numeric (`kRejectBadQuantity`, `kRejectNoDepth`,
`kRejectBookEmpty`, `kRejectFillOrKill`, `kRejectNoSlot`) on
`OrderState::rejection_reason`.

## `L1Book`

Top-of-book only: best bid/ask and resting size on each side. `update_quote()`
overwrites one or both sides; `on_trade()` consumes the resting size on the
passive side, so aggressive volume visibly thins depth; `top_of_book(taker,
price, size)` reports what a taker could hit. Deeper levels are not modelled.

## Determinism

Given the same dataset, config and strategy, two runs produce identical fills,
equity and latency samples. Jitter is drawn from a per-order xoshiro stream
seeded by `latency_seed + order_id`, so parallel or reordered submission cannot
change a result.
