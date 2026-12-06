// Two reference strategies.
//
// They exist to show the interface and to give the CLI something honest to
// benchmark; they are not trading advice, and their parameters are defaults
// that were not tuned on any data. Both are CRTP-style concrete classes with
// no virtual functions: the run loop inlines on_event.
//
// Both keep their indicator columns in the run arena, claimed in on_start, so
// the per-event path performs no allocation.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

#include "xylovane/engine.hpp"
#include "xylovane/indicators.hpp"

namespace xylovane {

struct EmaCrossConfig {
  std::size_t fast_period = 12;
  std::size_t slow_period = 48;
  double allocation = 0.95;           // fraction of equity deployed
  double min_trade_notional = 100.0;  // ignore rebalances smaller than this
};

// Trend following on bars: hold long while the fast EMA is above the slow one,
// hold short while it is below, and trade only when the sign flips. Position
// size is a fixed fraction of current equity, so the test's ledger identity
// holds without any capital-budget bookkeeping.
class EmaCrossStrategy {
 public:
  using Config = EmaCrossConfig;

  explicit EmaCrossStrategy(const EmaCrossConfig& config = EmaCrossConfig{})
      : config_(config) {}

  void on_start(StrategyContext& context) {
    const std::span<const double> close =
        context.dataset().column_by_role<double>(ColumnRole::price, 3);
    if (config_.fast_period == 0 || config_.slow_period <= config_.fast_period ||
        close.size() <= config_.slow_period) {
      ready_ = false;
      return;
    }
    fast_ = context.scratch().allocate_array<double>(close.size());
    slow_ = context.scratch().allocate_array<double>(close.size());
    ready_ = xylovane::ema(close, config_.fast_period, fast_) &&
             xylovane::ema(close, config_.slow_period, slow_);
    warmup_ = config_.slow_period - 1;
  }

  void on_event(const MarketEvent& event, StrategyContext& context) {
    if (!ready_ || event.index < warmup_) return;
    const double fast = fast_[event.index];
    const double slow = slow_[event.index];
    if (!(fast > 0.0) || !(slow > 0.0)) return;  // NaN during warm-up

    const int regime = fast > slow ? 1 : -1;
    if (regime == regime_) return;
    regime_ = regime;

    const double price = event.price;
    if (!(price > 0.0)) return;
    const double target_quantity =
        std::floor(context.equity() * config_.allocation / price) *
        static_cast<double>(regime);
    const double delta = target_quantity - context.position();
    if (std::fabs(delta) * price < config_.min_trade_notional) return;

    OrderRequest request;
    request.side = delta > 0.0 ? Side::buy : Side::sell;
    request.type = OrderType::market;
    request.quantity = std::fabs(delta);
    request.client_id = event.index;
    if (context.submit(request) == 0) {
      // The order never reached the queue, so the regime did not really flip.
      regime_ = 0;
    }
  }

  void on_finish(StrategyContext&) {}

  [[nodiscard]] bool ready() const noexcept { return ready_; }
  [[nodiscard]] const EmaCrossConfig& config() const noexcept { return config_; }

 private:
  EmaCrossConfig config_{};
  std::span<double> fast_{};
  std::span<double> slow_{};
  std::size_t warmup_ = 0;
  int regime_ = 0;
  bool ready_ = false;
};

struct MeanReversionConfig {
  std::size_t window = 64;      // trades per rolling window
  double entry_z = 2.0;         // entry when price is this far below the mean
  double allocation = 0.10;     // fraction of equity per entry
  std::size_t cooldown_events = 100;
};

// Mean reversion on ticks: when a trade prints more than `entry_z` standard
// deviations below the rolling mean of trade prices, buy a fixed notional with
// an IOC limit that is marketable at the ask; exit with a market sell once the
// price recovers to the mean. One position at a time, with a cooldown between
// orders so a burst of prints cannot turn into a burst of orders.
class MeanReversionStrategy {
 public:
  using Config = MeanReversionConfig;

  explicit MeanReversionStrategy(
      const MeanReversionConfig& config = MeanReversionConfig{})
      : config_(config) {}

  void on_start(StrategyContext& context) {
    prices_ = context.scratch().allocate_array<double>(config_.window);
    ready_ = config_.window >= 8 && !prices_.empty();
  }

  void on_event(const MarketEvent& event, StrategyContext& context) {
    if (!ready_ || event.kind != 1) return;  // trade prints only
    const double price = event.price;
    if (!(price > 0.0)) return;

    // Ring of the last `window` trade prices with running sums.
    if (count_ < config_.window) {
      prices_[count_] = price;
      sum_ += price;
      sum_sq_ += price * price;
      ++count_;
      if (count_ < config_.window) return;
    } else {
      const double drop = prices_[next_];
      prices_[next_] = price;
      next_ = (next_ + 1) % config_.window;
      sum_ += price - drop;
      sum_sq_ += price * price - drop * drop;
    }

    if (event.index < last_order_index_ + config_.cooldown_events) return;

    const double n = static_cast<double>(config_.window);
    const double mean = sum_ / n;
    double variance = sum_sq_ / n - mean * mean;
    if (variance < 0.0) variance = 0.0;
    const double sd = std::sqrt(variance);
    if (!(sd > 0.0)) return;

    const double position = context.position();
    if (position <= 0.0) {
      const double z = (price - mean) / sd;
      if (z > -config_.entry_z) return;
      const double quantity =
          std::floor(context.equity() * config_.allocation / price);
      if (!(quantity > 0.0)) return;

      OrderRequest request;
      request.side = Side::buy;
      request.type = OrderType::ioc;  // a taker buy: fill now or not at all
      request.quantity = quantity;
      // 1 % through the reference price makes the limit marketable; the
      // engine fills at the book and never above this cap.
      request.price = price * 1.01;
      request.client_id = event.index;
      if (context.submit(request) != 0) last_order_index_ = event.index;
      return;
    }

    // Exit when the price has recovered to the mean.
    if (price >= mean) {
      OrderRequest request;
      request.side = Side::sell;
      request.type = OrderType::market;
      request.quantity = position;
      request.client_id = event.index;
      if (context.submit(request) != 0) last_order_index_ = event.index;
    }
  }

  void on_finish(StrategyContext&) {}

  [[nodiscard]] bool ready() const noexcept { return ready_; }
  [[nodiscard]] const MeanReversionConfig& config() const noexcept { return config_; }

 private:
  MeanReversionConfig config_{};
  std::span<double> prices_{};
  double sum_ = 0.0;
  double sum_sq_ = 0.0;
  std::size_t count_ = 0;
  std::size_t next_ = 0;
  std::uint64_t last_order_index_ = 0;
  bool ready_ = false;
};

}  // namespace xylovane
