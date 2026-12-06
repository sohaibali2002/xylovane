# The execution model, and what it does not simulate

This page explains why a run produces the numbers it does. Everything here is
implemented in `src/engine.cpp`; the API surface is in the
[engine reference](../reference/engine-api.md).

## Two clocks

| Clock | Definition | Used for |
|---|---|---|
| Exchange clock | `MarketEvent::ts_ns`, verbatim from the dataset | What the strategy sees as market time |
| Engine clock | exchange time + `feed_latency_ns` | Fill timestamps, latency samples, equity samples, order arrival |

Feed latency is constant in this model. Because it shifts every engine
timestamp by the same amount, it cancels out of relative timing: an order still
fills on the first event at least `order_latency_ns` after the decision. It is
modelled at all so that the numbers a run reports are engine-time numbers and
not silently exchange-time ones.

Order latency is what delays execution. At `on_event` for an event at engine time
`T`, the engine:

1. updates the book from the event;
2. evaluates already-resting orders;
3. activates every order whose arrival `>= T` has come;
4. lets the strategy react (its orders are stamped `T`).

So an order can never trade on the event that caused it, and a run's p50 fill
latency is at least `order_latency_ns` — usually more, because fills can only
happen at events. With 60-second bars, a 500 µs order latency still waits for the
next bar; the reported 60 s is the data's granularity, not a bug.

## Matching

**Bar mode (no book).** The bar's close is the tradable price and size is
unconstrained. A market order fills in full at the close plus slippage; a limit
order crosses if the close is at or through its price. This is a conventional
bar backtest, and it is exactly as optimistic as that sounds: intrabar paths are
invisible, so a stop cannot be touched inside a bar, and one bar can fill an
order at a price that never existed at that moment.

**Tick mode (L1 book).** Quotes set best bid/ask and resting size; trade prints
consume the resting size on the passive side. A taker order fills against that
size and no more; the remainder is cancelled or rests depending on type. If the
side is empty (no quote yet, or the level was consumed), the order is rejected —
counted, never silently filled at a made-up price. That rejection rate is a
feature: on the synthetic feed, depth is thin and refreshes on only 12 % of
ticks, so thousands of rejections in a multi-million-tick run are expected.

**Resting orders** fill at their own limit price, as makers, with no price
improvement and no look-ahead. That is conservative: in a real book a resting
order can be filled better, and can also be beaten to the queue by other
participants, which this model does not simulate at all.

## Costs

`slippage_bps` moves a taker fill against the order (`buy: p·(1+s)`,
`sell: p·(1−s)`) and is capped by the limit price when one applies. Fees are
`price · quantity · bps / 10 000`, charged in cash, maker fee for fills of orders
that were already resting and taker fee otherwise. There is no borrow cost, no
financing, no market impact curve and no partial-fill queue position.

## Accounting

Average cost, one signed position, no rounding; see the
[portfolio reference](../reference/portfolio-and-metrics.md). Equity is
`cash + position × mark`, so a run's P&L is fully explained by its fills and
fees — the CLI prints that decomposition on the `ledger` line.

## Determinism

Given the same dataset, config and strategy, two runs are identical: no
threads, no clocks inside the decision path, jitter from a seeded per-order
stream. `tests/test_engine.cpp` asserts equality of equity, fills and order
counts across two runs.

## What this engine is not

The README says it plainly; this is the detail:

- **No order queue position.** A resting limit at the touch may fill in this
  model when a real book would have already had other size ahead of it.
- **No market impact.** Orders of any size move nothing except the visible
  depth they consume.
- **No borrowing or margin rules.** A short position simply has negative
  quantity; cash goes up by the proceeds and there is no financing charge.
- **No corporate actions, rolls or session calendars.** Timestamps are taken as
  given; gaps are not special-cased.
- **Latency is deterministic.** It models a hop, not a distribution with
  queueing, retries and exchange-side jitter. The optional jitter is uniform and
  seeded, present so the p99 tail is exercised.
- **No intra-bar modelling in bar mode** (see above). For intrabar realism, run
  ticks.

These limits are why the default strategies lose money on synthetic data and why
their numbers in the docs are presented as structural results, not strategy
performance.
