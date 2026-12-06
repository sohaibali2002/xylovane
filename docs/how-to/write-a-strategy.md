# How to write a strategy

One task: implement a strategy against the compile-time interface and run it
over a dataset. The compiler enforces the interface through `StrategyConcept`,
so a missing callback is a build error, not a silent no-op.

## The three callbacks

```cpp
#include <cmath>
#include <span>

#include "xylovane/engine.hpp"
#include "xylovane/indicators.hpp"

struct MyStrategy {
  void on_start(xylovane::StrategyContext& context);                       // once
  void on_event(const xylovane::MarketEvent& event,
                xylovane::StrategyContext& context);                       // per row
  void on_finish(xylovane::StrategyContext& context);                      // once
};
```

`on_event` runs after the engine has applied the event to the book and filled
whatever was due. An order submitted inside `on_event` cannot trade on that same
event: it arrives at `now + order_latency_ns`.

## Claim your buffers once

The run arena lives for the whole simulation and is rewound between runs. Claim
in `on_start`, never inside `on_event`:

```cpp
#include "xylovane/engine.hpp"
#include "xylovane/indicators.hpp"

class SmaCrossStrategy {
 public:
  void on_start(xylovane::StrategyContext& context) {
    const auto close =
        context.dataset().column_by_role<double>(xylovane::ColumnRole::price, 3);
    fast_ = context.scratch().allocate_array<double>(close.size());
    slow_ = context.scratch().allocate_array<double>(close.size());
    if (fast_.empty() || slow_.empty()) {
      ready_ = false;
      return;
    }
    ready_ = xylovane::sma(close, 10, fast_) && xylovane::sma(close, 40, slow_);
    warmup_ = 39;
  }

  void on_event(const xylovane::MarketEvent& event,
                xylovane::StrategyContext& context) {
    if (!ready_ || event.index < warmup_) return;
    const bool long_signal = fast_[event.index] > slow_[event.index];
    if (long_signal == long_) return;
    long_ = long_signal;

    const double price = event.price;
    const double target = long_ ? context.equity() * 0.95 / price : 0.0;
    const double delta = target - context.position();
    if (delta == 0.0) return;

    xylovane::OrderRequest request;
    request.side = delta > 0.0 ? xylovane::Side::buy : xylovane::Side::sell;
    request.type = xylovane::OrderType::market;
    request.quantity = std::fabs(delta);
    if (context.submit(request) == 0) long_ = !long_signal;  // not queued: undo
  }

  void on_finish(xylovane::StrategyContext&) {}

 private:
  std::span<double> fast_{};
  std::span<double> slow_{};
  std::size_t warmup_ = 0;
  bool long_ = false;
  bool ready_ = false;
};
```

`column_by_role` finds a column by its schema role rather than its position, so
the strategy keeps working if a column is inserted elsewhere. Bars expose four
price columns (`open`, `high`, `low`, `close`); ticks expose one.

## Run it

```cpp
#include "xylovane/engine.hpp"

xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
xylovane::ExecutionConfig config;
config.order_latency_ns = 500'000;
config.taker_fee_bps = 0.5;

SmaCrossStrategy strategy;
const xylovane::BacktestResult result =
    xylovane::run_bars(*opened.dataset, strategy, config);
if (!result.ok()) {
  std::fprintf(stderr, "%s\n", xylovane::run_status_message(result.status));
}
```

The reference strategies in `include/xylovane/strategies.hpp`
(`EmaCrossStrategy`, `MeanReversionStrategy`) follow exactly this shape and are
what the CLI runs.

The example above was compiled against the library and run on the 1,000,000-bar
dataset from the backtest how-to:

```
status=ok fills=31713 equity=294734.71 invariants=0
```

It loses money, like the reference strategies, because a 10/40 SMA cross on a
random walk trades 31k times and pays fees on every flip. The point of the
example is the interface, not the edge.

## Rules that keep results honest

1. **Check the warm-up.** Indicators are `NaN` until they have seen `period`
   samples. Compare with `>` on a NaN and you silently skip bars.
2. **Size from `context.equity()` / `context.position()`, not from your own
   counters.** Orders fill later and partially; the portfolio is the truth.
3. **Handle `submit() == 0`.** It means the order was never queued, so any state
   you changed to reflect it must be undone.
4. **No allocation in `on_event`.** `context.scratch()` gives you a fixed arena;
   `new`, `std::vector` growth or `std::function` capture will show up in the
   throughput line.
5. **Do not keep your own copy of the price series.** The mapping is already in
   memory; a parallel copy doubles the cache footprint for nothing.

## Testing a strategy

Deterministic runs make assertions possible: run twice with the same config and
compare `final_equity`, `fills` and `orders_submitted`. Assert
`result.invariant_violations == 0`, and use the ledger identity

```
final_equity == initial_equity + realized_pnl
              + final_position * (last_price - final_average_cost) - fees_paid
```

as a regression check. `tests/test_engine.cpp` does both for the two reference
strategies.
