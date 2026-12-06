// Portfolio accounting and risk metrics.
//
// Built without -ffast-math: the equity identity below is asserted exactly in
// tests, and reassociated FP arithmetic would make that impossible.
#include "xylovane/portfolio.hpp"

#include <cmath>
#include <cstddef>
#include <limits>

namespace xylovane {
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

double sign_of(double v) noexcept { return v > 0.0 ? 1.0 : (v < 0.0 ? -1.0 : 0.0); }

}  // namespace

Portfolio::Portfolio(const PortfolioConfig& config) noexcept {
  initial_cash_ = config.initial_cash;
  cash_ = config.initial_cash;
  equity_ = config.initial_cash;
  high_water_ = config.initial_cash;
  mark_price_ = 0.0;
}

bool Portfolio::attach_equity_curve(std::span<double> equity,
                                    std::span<std::int64_t> timestamps) noexcept {
  if (equity.size() != timestamps.size()) return false;
  curve_ = equity;
  stamps_ = timestamps;
  samples_ = 0;
  return true;
}

void Portfolio::on_fill(const Fill& fill) noexcept {
  if (fill.quantity <= 0.0) return;

  const double direction = static_cast<double>(fill.side);  // +1 buy, -1 sell
  const double signed_qty = direction * fill.quantity;

  ++fills_;
  fees_paid_ += fill.fee;
  // Fees leave the account immediately; realised PnL is tracked gross and the
  // closing-fill statistics net of the proportional share, so neither view
  // double counts them.
  cash_ -= signed_qty * fill.price + fill.fee;

  const double previous = position_;
  if (previous == 0.0 || sign_of(previous) == direction) {
    // Opening or adding: blend the average cost.
    const double held = std::fabs(previous);
    const double total = held + fill.quantity;
    average_cost_ = (held * average_cost_ + fill.quantity * fill.price) / total;
    position_ = previous + signed_qty;
  } else {
    // Reducing, closing, or flipping through zero.
    const double held = std::fabs(previous);
    const double closing = fill.quantity < held ? fill.quantity : held;

    // Long: sold above the average cost is profit. Short: bought below is.
    const double gross = closing * (fill.price - average_cost_) * sign_of(previous);
    realized_pnl_ += gross;
    const double fee_share = fill.fee * (closing / fill.quantity);
    record_closing_pnl(gross - fee_share);

    if (fill.quantity > closing) {
      // Flipped: close everything, open the remainder at the fill price.
      position_ = direction * (fill.quantity - closing);
      average_cost_ = fill.price;
    } else {
      position_ += signed_qty;
      if (position_ == 0.0) average_cost_ = 0.0;  // avoid -0.0 / stale cost
    }
  }

  // Mark at the fill price until the next market event re-prices it.
  mark_price_ = fill.price;
  equity_ = cash_ + position_ * mark_price_;
  if (equity_ > high_water_) high_water_ = equity_;
}

void Portfolio::record_closing_pnl(double net_pnl) noexcept {
  ++closing_fills_;
  if (net_pnl > 0.0) {
    ++winning_fills_;
    gross_profit_ += net_pnl;
  } else if (net_pnl < 0.0) {
    ++losing_fills_;
    gross_loss_ += -net_pnl;
  }
}

void Portfolio::mark(double price, std::int64_t ts_ns) noexcept {
  if (price > 0.0) mark_price_ = price;
  equity_ = cash_ + position_ * mark_price_;
  if (equity_ > high_water_) high_water_ = equity_;

  if (samples_ < curve_.size()) {
    // Non-decreasing timestamps only: a duplicate or out-of-order stamp would
    // make the annualisation factor negative.
    if (samples_ == 0 || ts_ns >= stamps_[samples_ - 1]) {
      curve_[samples_] = equity_;
      stamps_[samples_] = ts_ns;
      ++samples_;
    }
  }
  // When storage is full the samples stop; the run's final equity is still
  // exact because metrics() uses equity_ for the last point.
}

void Portfolio::finish() noexcept {
  if (samples_ > 0) {
    // Replace the last sample with the true final equity so an unmarked
    // position still shows up in the curve.
    curve_[samples_ - 1] = equity_;
  }
}

Metrics compute_metrics(std::span<const double> equity,
                        std::span<const std::int64_t> timestamps,
                        double initial_cash) noexcept {
  Metrics m;
  m.initial_equity = initial_cash;
  m.samples = equity.size() < timestamps.size() ? equity.size() : timestamps.size();
  if (m.samples == 0) {
    m.final_equity = initial_cash;
    return m;
  }
  m.final_equity = equity[m.samples - 1];

  if (m.samples < 2 || initial_cash <= 0.0) return m;

  const double first = equity[0];
  const double last = equity[m.samples - 1];
  if (first <= 0.0 || last <= 0.0) return m;

  m.valid = true;
  m.total_return = last / first - 1.0;

  const double span_ns =
      static_cast<double>(timestamps[m.samples - 1] - timestamps[0]);
  m.years = span_ns > 0.0 ? span_ns / kNanosPerYear : 0.0;

  // Per-sample simple returns.
  double sum = 0.0;
  double sum_sq = 0.0;
  double downside_sq = 0.0;
  std::size_t count = 0;
  double peak = first;
  double max_dd = 0.0;
  for (std::size_t i = 1; i < m.samples; ++i) {
    const double prev = equity[i - 1];
    if (prev <= 0.0) continue;
    const double r = equity[i] / prev - 1.0;
    sum += r;
    sum_sq += r * r;
    if (r < 0.0) downside_sq += r * r;
    ++count;
    if (equity[i] > peak) peak = equity[i];
    if (peak > 0.0) {
      const double dd = 1.0 - equity[i] / peak;
      if (dd > max_dd) max_dd = dd;
    }
  }
  if (count < 2) return m;

  const double n = static_cast<double>(count);
  const double mean = sum / n;
  const double variance = (sum_sq - n * mean * mean) / (n - 1.0);
  const double stddev = variance > 0.0 ? std::sqrt(variance) : 0.0;
  const double downside = std::sqrt(downside_sq / n);

  m.max_drawdown = max_dd;
  if (m.years > 0.0) {
    const double steps_per_year = n / m.years;
    const double annualiser = std::sqrt(steps_per_year);
    m.annualised = m.years >= 1.0 / 365.0;  // at least one day of data
    if (!m.annualised) return m;
    m.annualized_volatility = stddev * annualiser;
    if (stddev > 0.0) m.sharpe = mean / stddev * annualiser;
    if (downside > 0.0) m.sortino = mean / downside * annualiser;
    m.cagr = std::pow(last / first, 1.0 / m.years) - 1.0;
    if (max_dd > 0.0) m.calmar = m.cagr / max_dd;
  }
  return m;
}

Metrics Portfolio::metrics() const noexcept {
  Metrics m = compute_metrics(curve_.first(samples_), stamps_.first(samples_),
                              initial_cash_);
  // The live equity is authoritative for the final point: a run that ends
  // holding an unmarked position still reports what it is worth.
  if (samples_ > 0) m.final_equity = equity_;

  m.realized_pnl = realized_pnl_;
  m.fees_paid = fees_paid_;
  m.fills = fills_;
  m.closing_fills = closing_fills_;
  m.winning_fills = winning_fills_;
  m.losing_fills = losing_fills_;
  m.gross_profit = gross_profit_;
  m.gross_loss = gross_loss_;

  if (closing_fills_ > 0) {
    m.win_rate = static_cast<double>(winning_fills_) /
                 static_cast<double>(closing_fills_);
  }
  if (gross_loss_ > 0.0) {
    m.profit_factor = gross_profit_ / gross_loss_;
  } else if (gross_profit_ > 0.0) {
    m.profit_factor = std::numeric_limits<double>::infinity();
  }
  return m;
}

double percentile(std::span<const std::uint64_t> sorted, double q) noexcept {
  if (sorted.empty()) return kNaN;
  if (q <= 0.0) return static_cast<double>(sorted.front());
  if (q >= 1.0) return static_cast<double>(sorted.back());
  const double pos = q * static_cast<double>(sorted.size() - 1);
  const std::size_t lo = static_cast<std::size_t>(pos);
  const std::size_t hi = lo + 1 < sorted.size() ? lo + 1 : lo;
  const double frac = pos - static_cast<double>(lo);
  return static_cast<double>(sorted[lo]) +
         (static_cast<double>(sorted[hi]) - static_cast<double>(sorted[lo])) * frac;
}

}  // namespace xylovane
