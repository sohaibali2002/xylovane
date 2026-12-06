// Portfolio accounting and risk metrics.
//
// The accounting model is average cost with a single signed position per
// instrument:
//
//   cash   -= side * quantity * price + fee        (side = +1 buy, -1 sell)
//   equity  = cash + position * mark_price
//
// There is no rounding anywhere: quantities are fractional and prices are
// whatever the fill produced, so equity is a pure arithmetic consequence of
// the fills. That makes the conservation identity testable exactly (not to a
// tolerance) and keeps the ledger free of accumulated drift — no fast-math is
// applied to this translation unit.
//
// Metrics are computed from the recorded equity samples, so they inherit
// whatever sampling the run used: bars give realistic annualisation, ticks
// give per-event returns whose annualised Sharpe is dominated by the higher
// sample count and should be read as a shape statistic, not a forecast.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "xylovane/order_book.hpp"

namespace xylovane {

inline constexpr double kSecondsPerYear = 365.0 * 24.0 * 60.0 * 60.0;
inline constexpr double kNanosPerSecond = 1e9;
inline constexpr double kNanosPerYear = kSecondsPerYear * kNanosPerSecond;

struct PortfolioConfig {
  double initial_cash = 1'000'000.0;
};

struct Metrics {
  bool valid = false;  // false when there are fewer than two equity samples

  // Annualised figures are only reported when the run spans at least a day;
  // annualising a 30-minute tick run produces a number, but not a meaningful
  // one, so the field is flagged instead.
  bool annualised = false;

  std::size_t samples = 0;
  double years = 0.0;
  double initial_equity = 0.0;
  double final_equity = 0.0;

  double total_return = 0.0;         // final/initial - 1
  double cagr = 0.0;                 // annualised compound growth
  double annualized_volatility = 0.0;
  double sharpe = 0.0;               // zero risk-free rate
  double sortino = 0.0;              // downside deviation below 0
  double max_drawdown = 0.0;         // positive fraction, peak-to-trough
  double calmar = 0.0;               // cagr / max_drawdown

  double realized_pnl = 0.0;         // gross of fees
  double fees_paid = 0.0;

  std::uint64_t fills = 0;
  std::uint64_t closing_fills = 0;   // fills that reduced an open position
  std::uint64_t winning_fills = 0;
  std::uint64_t losing_fills = 0;
  double gross_profit = 0.0;         // sum of winning closing fills, net of fee
  double gross_loss = 0.0;           // sum of losing closing fills, positive
  double win_rate = 0.0;
  double profit_factor = 0.0;        // gross_profit / gross_loss
};

class Portfolio {
 public:
  explicit Portfolio(const PortfolioConfig& config = {}) noexcept;

  // Engine-owned sample storage (one entry per market event that is marked).
  // Both spans must be the same length; returns false otherwise.
  [[nodiscard]] bool attach_equity_curve(std::span<double> equity,
                                         std::span<std::int64_t> timestamps) noexcept;

  // Apply one execution. Updates cash, position, average cost, realised PnL
  // and the trade statistics; never allocates and never throws.
  void on_fill(const Fill& fill) noexcept;

  // Re-price the open position and append one equity sample (if storage has
  // room and timestamps are non-decreasing).
  void mark(double price, std::int64_t ts_ns) noexcept;

  // Force the final mark and close the statistical window without flattening
  // the position: the run ends holding whatever it holds, marked at the last
  // price. Documented so nobody mistakes a run's end for a liquidation.
  void finish() noexcept;

  [[nodiscard]] Metrics metrics() const noexcept;

  [[nodiscard]] double cash() const noexcept { return cash_; }
  [[nodiscard]] double position() const noexcept { return position_; }
  [[nodiscard]] double average_cost() const noexcept { return average_cost_; }
  [[nodiscard]] double equity() const noexcept { return equity_; }
  [[nodiscard]] double realized_pnl() const noexcept { return realized_pnl_; }
  [[nodiscard]] double fees_paid() const noexcept { return fees_paid_; }
  [[nodiscard]] double initial_cash() const noexcept { return initial_cash_; }
  [[nodiscard]] double high_water_mark() const noexcept { return high_water_; }
  [[nodiscard]] std::size_t samples() const noexcept { return samples_; }
  [[nodiscard]] std::span<const double> equity_curve() const noexcept {
    return curve_.first(samples_);
  }

 private:
  void record_closing_pnl(double net_pnl) noexcept;

  double initial_cash_ = 0.0;
  double cash_ = 0.0;
  double position_ = 0.0;
  double average_cost_ = 0.0;
  double equity_ = 0.0;
  double high_water_ = 0.0;
  double realized_pnl_ = 0.0;
  double fees_paid_ = 0.0;
  double gross_profit_ = 0.0;
  double gross_loss_ = 0.0;
  double mark_price_ = 0.0;

  std::span<double> curve_{};
  std::span<std::int64_t> stamps_{};
  std::size_t samples_ = 0;

  std::uint64_t fills_ = 0;
  std::uint64_t closing_fills_ = 0;
  std::uint64_t winning_fills_ = 0;
  std::uint64_t losing_fills_ = 0;
};

// Percentile helpers live next to the metrics because the CLI and the bridge
// both report them: `sorted` must be ascending, returns NaN for an empty span.
double percentile(std::span<const std::uint64_t> sorted, double q) noexcept;

// Curve metrics without a portfolio: returns/volatility/Sharpe/Sortino/
// drawdown/CAGR from an equity series and the timestamps that go with it.
// `initial_cash` is what an empty series is worth; the trade statistics in the
// returned struct are left at zero. Both spans must be the same length and
// non-decreasing in time.
Metrics compute_metrics(std::span<const double> equity,
                        std::span<const std::int64_t> timestamps,
                        double initial_cash) noexcept;

}  // namespace xylovane
