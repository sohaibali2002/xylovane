# How to sweep parameters and read the statistics

One task: take a dataset, search a small parameter grid honestly, and understand
what the numbers do and do not say.

## 1. Generate a dataset

```sh
./build/xylovane_cli gen bars /tmp/bars.xylovane 200000 --threads 4 --seed 7
```

## 2. Sweep

```sh
./build/xylovane_cli sweep /tmp/bars.xylovane --fast 4:20:4 --slow 24:60:6 --mc-paths 300
```

Three things are printed and all three matter:

- **The winner** with its equity, Sharpe, drawdown and trade counts.
- **`stability`**, the fraction of grid neighbours that score at least half as
  well. A spike surrounded by losses scores low; a plateau scores high. It is a
  description of the parameter surface, not a probability.
- **`deflated`**, the Sharpe deflated by the number of combinations searched
  (35 here), and **`bootstrap`**, the drawdown and terminal-return percentiles
  from 300 resampled paths.

Read them together. On the synthetic dataset above the winner loses 2.245 %, has
`sharpe -0.017`, `stability 1.00` and `DSR 0.016`: a smooth surface, no edge, and
the best of 35 searches is indistinguishable from luck. That is a normal result —
the tool is doing its job by saying so.

If `DSR` is high *and* stability is high *and* the out-of-sample walk-forward is
not catastrophic, you have something worth a second look. You still do not have
evidence of a market edge: the data is synthetic and the model is simple.

## 3. Walk-forward

```sh
./build/xylovane_cli walk-forward /tmp/bars.xylovane --train 40000 --holdout 20000 \
    --fast 4:12:4 --slow 24:48:8
```

Each window optimises on 40,000 bars and then trades the next 20,000 with the
winning pair. `in-sharpe` is what the optimiser saw (selection-biased);
`oos-return` is what happened afterwards. The summary compounds the
out-of-sample returns and counts profitable windows. On the same dataset it
reports `compounded -8.513 %, mean sharpe -1.694, 2/4 profitable windows`.

## 4. Tuning the knobs

| Flag | Effect |
|---|---|
| `--fast A:B:S`, `--slow A:B:S` | Grid axes, inclusive, step `S`. Larger grids raise the deflation bar. |
| `--long-only` | Disables the short leg; a long-only sweep is a different claim about the data. |
| `--threads N` | Lanes. Results are identical for every thread count; only wall time changes. |
| `--trials N` | Overrides the deflation count. Leave it at the grid size unless you are deflating a larger search. |
| `--mc-paths N` | Bootstrap paths, clamped to 4096. |
| `--slippage-bps`, `--taker-fee-bps` | Execution costs. A sweep without costs flatters turnover-heavy rules. |

## 5. What to distrust

- A winner whose `stability` is near zero: a spike, likely noise.
- A `DSR` printed without its `trials`: the number is meaningless without it.
- A walk-forward with fewer than three windows: not enough out-of-sample history
  to say anything.
- Any positive number at all: the market model is synthetic. See
  [the execution model](../explanation/execution-model.md).
