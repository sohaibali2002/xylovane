# Strategy AST reference (`strategy_ast.hpp`)

A strategy as data: a fixed-size array of expression nodes plus four rule slots.
It exists so a sweep can build thousands of parameter variants without a new
class per family.

```cpp
xylovane::AstProgram program = xylovane::make_ema_cross_program(8, 26);
xylovane::AstStrategy strategy(program, {.allocation = 0.95});
const auto result = xylovane::run_bars(dataset, strategy, config);
```

## Program layout

| Limit | Value |
|---|---|
| Nodes per program | 64 |
| Indicator series per program | 12 |
| Rule slots | 4 (long entry, long exit, short entry, short exit) |
| Storage | Trivially copyable; copying a program is a memcpy |

Nodes are stored in evaluation order. A node may only reference *earlier*
indices, and `AstProgram::valid()` rejects anything else, which is what lets the
interpreter do one forward pass with no recursion and no stack of its own.

## Operators

| Group | Ops |
|---|---|
| Leaves | `constant`, `price_open`, `price_high`, `price_low`, `price_close`, `price_volume` |
| Series | `ema`, `sma`, `stddev`, `rsi`, `atr`, `boll_mid`, `boll_upper`, `boll_lower` |
| Arithmetic | `add`, `sub`, `mul`, `div` |
| Comparison | `gt`, `lt`, `ge`, `le`, `eq` |
| Edge-triggered | `cross_above`, `cross_below` (compare this event against the previous) |
| Logic | `logic_and`, `logic_or`, `logic_not` |

Conditions evaluate to 1.0 (true) or 0.0 (false); any value greater than zero is
true for the logic ops.

## Semantics that matter when reading results

- **NaN is false.** An indicator in warm-up produces NaN, and every comparison
  against NaN is false, so a rule cannot fire on an undefined value. No special
  case is needed and none is applied.
- **Rules are targets, not orders.** A true entry rule means "hold the configured
  fraction long/short", a true exit means "be flat". The strategy trades the
  difference between that target and the current position, so a condition that
  stays true does not send an order every bar.
- **Exits run before entries.** A bar that would both close a long and open a
  short produces the close first; the short opens on a later event. That keeps
  each fill explainable by one rule.
- **Indicators are computed once, over the whole dataset** in `on_start`,
  including for a windowed run. A walk-forward window therefore sees the history
  before it rather than a cold start; the cost is that indicator memory is sized
  by the dataset, not the window.
- **Bollinger bands** use a fixed width of 2.0 standard deviations. The width is
  not a node parameter; the period is.

## Builders

| Function | Program |
|---|---|
| `make_ema_cross_program(fast, slow)` | Long while fast EMA is above slow, short while below, edge-triggered on the cross. Requires `0 < fast < slow`. |
| `make_rsi_program(period, oversold, exit_level)` | Long below `oversold`, flat above `exit_level`, long only. Requires `exit_level > oversold`. |

`AstStrategyConfig` carries `allocation` (fraction of equity), `min_trade_notional`
(ignore rebalances below this) and `allow_short`.

## Failure modes

`on_start` returns with `ready() == false` when the schema lacks the columns the
program needs (for example an ATR program on a tick dataset, or an exhausted
run arena). A run then reports `RunStatus::unknown_schema` instead of trading
nothing and looking successful.

## Not verified

- Only the EMA-cross and RSI programs are exercised in the suite; other operator
  combinations are evaluated by unit tests of the node semantics, not by a full
  backtest each.
