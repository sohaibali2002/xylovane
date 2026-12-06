// Execution core: latency queue, matching against the L1 book, fill
// generation and hand-off to portfolio accounting.
//
// Built without -ffast-math. Every price and fee here reaches the ledger, and
// the tests assert the equity identity exactly, which reassociation would
// break.
//
// Execution rules, in the order on_event applies them (documented because they
// decide results as much as any strategy):
//
//   1. The book is updated from the event (quote overwrite, trade consumes
//      resting size on the passive side).
//   2. Already-resting orders are evaluated. Limits fill at their own limit
//      price (no price improvement, no look-ahead); stops trigger on the last
//      trade/close and execute as market orders.
//   3. Orders whose simulated arrival time has come are activated. A market
//      order takes top-of-book size at the book price plus slippage; a
//      marketable limit fills at the book price capped by its limit, and the
//      remainder either rests (limit) or is cancelled (IOC). FOK is refused
//      outright unless the full size is available.
//   4. Anything that could not trade is reported, never silently dropped.
#include "xylovane/engine.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "xylovane/rng.hpp"

namespace xylovane {

const char* run_status_message(RunStatus status) noexcept {
  switch (status) {
    case RunStatus::ok:
      return "ok";
    case RunStatus::empty_dataset:
      return "empty dataset";
    case RunStatus::unknown_schema:
      return "dataset schema does not match the requested mode";
    case RunStatus::out_of_memory:
      return "arena exhausted while preparing the run";
    case RunStatus::invalid_config:
      return "invalid execution config or engine buffers";
    case RunStatus::invariants_violated:
      return "execution invariants violated";
  }
  return "unknown status";
}

// ------------------------------------------------------- strategy ctx ----
StrategyContext::StrategyContext(const MappedDataset& dataset,
                                 ArenaAllocator& scratch,
                                 ExecutionEngine& engine, RunMode mode) noexcept
    : dataset_(dataset), arena_(scratch), engine_(engine), mode_(mode) {}

std::uint64_t StrategyContext::submit(const OrderRequest& request) noexcept {
  return engine_.submit(request, now_ns_);
}

const Portfolio& StrategyContext::portfolio() const noexcept {
  return engine_.portfolio();
}

double StrategyContext::position() const noexcept {
  return engine_.portfolio().position();
}

double StrategyContext::equity() const noexcept {
  return engine_.portfolio().equity();
}

double StrategyContext::cash() const noexcept {
  return engine_.portfolio().cash();
}

std::uint64_t StrategyContext::orders_submitted() const noexcept {
  return engine_.orders_submitted();
}

// ------------------------------------------------------------- engine ----
namespace {

constexpr double kInfinity = std::numeric_limits<double>::infinity();
constexpr double kPriceEpsilon = 1e-12;

bool is_power_of_two(std::size_t v) noexcept {
  return v != 0 && (v & (v - 1)) == 0;
}

}  // namespace

ExecutionEngine::ExecutionEngine(const ExecutionConfig& config, RunMode mode,
                                 std::span<double> equity_curve,
                                 std::span<std::int64_t> timestamps,
                                 std::span<OrderState> order_states,
                                 std::span<std::uint64_t> latency_samples) noexcept
    : config_(config), mode_(mode), portfolio_(config.portfolio) {
  valid_ = is_power_of_two(order_states.size()) && order_states.size() >= 2 &&
           config.max_resting_orders >= 1 &&
           config.max_resting_orders <= kMaxRestingOrders &&
           config.order_latency_ns >= 0 && config.feed_latency_ns >= 0 &&
           config.latency_jitter_ns >= 0 &&
           portfolio_.attach_equity_curve(equity_curve, timestamps);
  if (!valid_) return;

  orders_ = order_states;
  order_mask_ = orders_.size() - 1;
  latency_ = latency_samples;
  book_.clear();
}

const OrderState* ExecutionEngine::order(std::uint64_t order_id) const noexcept {
  if (order_id == 0 || orders_.empty()) return nullptr;
  const OrderState& slot = orders_[order_id & order_mask_];
  return slot.id == order_id ? &slot : nullptr;
}

std::uint64_t ExecutionEngine::submit(const OrderRequest& request,
                                      std::int64_t now_ns) noexcept {
  if (!valid_) return 0;
  if (!(request.quantity > 0.0) || !std::isfinite(request.quantity)) {
    ++rejected_;
    return 0;
  }
  if (request.type != OrderType::market && !(request.price > 0.0)) {
    ++rejected_;
    return 0;
  }

  // Order ids are monotonic; 0 is reserved for "rejected".
  if (next_order_id_ == 0) next_order_id_ = 1;
  const std::uint64_t id = next_order_id_++;

  OrderState& slot = orders_[id & order_mask_];
  slot = OrderState{};
  slot.id = id;
  slot.client_id = request.client_id;
  slot.request = request;
  slot.status = OrderStatus::pending;
  slot.submitted_ts_ns = now_ns;

  // Deterministic jitter: same seed, same sequence, same fills. Zero jitter
  // (the default) leaves the arrival time exactly at now + order_latency.
  std::int64_t jitter = 0;
  if (config_.latency_jitter_ns > 0) {
    Rng rng(config_.latency_seed + id);  // per-order stream: order-independent
    const double u = rng.next_double();
    jitter = static_cast<std::int64_t>(u * static_cast<double>(config_.latency_jitter_ns));
  }
  slot.arrival_ts_ns = now_ns + config_.order_latency_ns + jitter;

  PendingOrder pending{id, slot.arrival_ts_ns};
  if (!pending_.try_push(pending)) {
    // The queue is a fixed 4096-order pipeline; a strategy that overruns it is
    // told so instead of having orders vanish.
    slot.status = OrderStatus::rejected;
    slot.rejection_reason = kRejectNoSlot;
    ++rejected_;
    return 0;
  }
  ++submitted_;
  return id;
}

void ExecutionEngine::unlink_resting(std::size_t index) noexcept {
  if (index >= resting_count_) return;
  resting_[index] = resting_[resting_count_ - 1];
  --resting_count_;
}

void ExecutionEngine::rest(OrderState& order_state) noexcept {
  if (resting_count_ >= config_.max_resting_orders) {
    reject(order_state, kRejectNoSlot);
    return;
  }
  order_state.status = order_state.filled_quantity > 0.0
                           ? OrderStatus::partially_filled
                           : OrderStatus::resting;
  resting_[resting_count_++] = order_state.id;
}

void ExecutionEngine::reject(OrderState& order_state, std::uint32_t reason) noexcept {
  order_state.status = OrderStatus::rejected;
  order_state.rejection_reason = reason;
  ++rejected_;
}

void ExecutionEngine::cancel_remainder(OrderState& order_state) noexcept {
  if (!order_state.live()) return;
  order_state.status = OrderStatus::cancelled;
  ++cancelled_;
}

bool ExecutionEngine::executable_price(Side taker, double& price,
                                       double& size) const noexcept {
  return book_.top_of_book(taker, price, size);
}

bool ExecutionEngine::limit_crosses(Side side, double limit,
                                    const MarketEvent& event) const noexcept {
  if (mode_ == RunMode::bars) {
    return side == Side::buy ? limit + kPriceEpsilon >= event.price
                             : limit - kPriceEpsilon <= event.price;
  }
  if (side == Side::buy) {
    return book_.has_ask() && limit + kPriceEpsilon >= book_.ask();
  }
  return book_.has_bid() && limit - kPriceEpsilon <= book_.bid();
}

double ExecutionEngine::apply_slippage(Side taker, double price, double limit,
                                       bool enforce_limit) const noexcept {
  const double slip = config_.slippage_bps / 10'000.0;
  double filled = taker == Side::buy ? price * (1.0 + slip) : price * (1.0 - slip);
  if (enforce_limit) {
    // A marketable limit never trades through its own price.
    if (taker == Side::buy) filled = std::min(filled, limit);
    else filled = std::max(filled, limit);
  }
  return filled;
}

void ExecutionEngine::execute(OrderState& order_state, double price,
                             double quantity, bool maker, std::int64_t ts_ns,
                             std::uint64_t event_index) noexcept {
  if (!(quantity > 0.0) || !(price > 0.0) || !std::isfinite(price)) {
    ++violations_;
    return;
  }
  // An order may never trade before its simulated arrival.
  if (ts_ns < order_state.arrival_ts_ns) ++violations_;

  const double fee_bps = maker ? config_.maker_fee_bps : config_.taker_fee_bps;
  const double fee = price * quantity * fee_bps / 10'000.0;

  order_state.filled_quantity += quantity;
  order_state.notional += price * quantity;
  order_state.average_price = order_state.notional / order_state.filled_quantity;
  order_state.fee_paid += fee;
  order_state.last_fill_ts_ns = ts_ns;
  ++order_state.fill_count;
  order_state.status = order_state.remaining() > 0.0 ? OrderStatus::partially_filled
                                                      : OrderStatus::filled;
  if (order_state.status == OrderStatus::filled) ++filled_orders_;
  else ++partial_;
  ++fills_;

  Fill fill;
  fill.order_id = order_state.id;
  fill.client_id = order_state.client_id;
  fill.side = order_state.request.side;
  fill.price = price;
  fill.quantity = quantity;
  fill.fee = fee;
  fill.maker = maker;
  fill.ts_ns = ts_ns;
  fill.event_index = event_index;
  portfolio_.on_fill(fill);

  // Tick-to-trade sample: engine-clock time from decision to execution.
  const std::int64_t delta = ts_ns - order_state.submitted_ts_ns;
  if (latency_count_ < latency_.size()) {
    latency_[latency_count_++] = static_cast<std::uint64_t>(delta);
  } else {
    ++latency_overflow_;
  }
}

void ExecutionEngine::execute_taker(OrderState& order_state,
                                    const MarketEvent& event, std::int64_t now_ns,
                                    double limit_price,
                                    bool enforce_limit) noexcept {
  double price = 0.0;
  double available = kInfinity;

  if (mode_ == RunMode::ticks) {
    if (!executable_price(order_state.request.side, price, available)) {
      reject(order_state, kRejectBookEmpty);
      return;
    }
  } else {
    // Bar mode has no book: the bar's close is the tradable price and size is
    // unconstrained. Documented simplification, not an L1 simulation.
    price = event.price;
  }

  if (order_state.request.type == OrderType::fok &&
      available + kPriceEpsilon < order_state.remaining()) {
    reject(order_state, kRejectFillOrKill);
    return;
  }

  const double filled_price =
      apply_slippage(order_state.request.side, price, limit_price, enforce_limit);
  const double quantity = std::min(order_state.remaining(), available);
  if (!(quantity > 0.0)) {
    reject(order_state, kRejectNoDepth);
    return;
  }

  execute(order_state, filled_price, quantity, false, now_ns, event.index);
  if (mode_ == RunMode::ticks) {
    book_.consume(order_state.request.side, quantity);
  }

  if (enforce_limit) {
    const bool through = order_state.request.side == Side::buy
                             ? filled_price > limit_price + kPriceEpsilon
                             : filled_price < limit_price - kPriceEpsilon;
    if (through) ++violations_;
  }

  if (order_state.remaining() > 0.0) {
    if (order_state.request.type == OrderType::limit) {
      rest(order_state);
    } else {
      // Market, IOC and FOK never rest.
      cancel_remainder(order_state);
    }
  }
}

void ExecutionEngine::activate(OrderState& order_state, const MarketEvent& event,
                               std::int64_t now_ns) noexcept {
  switch (order_state.request.type) {
    case OrderType::market:
      execute_taker(order_state, event, now_ns, 0.0, false);
      return;
    case OrderType::stop:
      // A stop order waits in the book until its trigger price is touched.
      rest(order_state);
      return;
    case OrderType::limit:
      if (limit_crosses(order_state.request.side, order_state.request.price, event)) {
        execute_taker(order_state, event, now_ns, order_state.request.price, true);
      } else {
        rest(order_state);
      }
      return;
    case OrderType::ioc:
      if (limit_crosses(order_state.request.side, order_state.request.price, event)) {
        execute_taker(order_state, event, now_ns, order_state.request.price, true);
        cancel_remainder(order_state);
      } else {
        cancel_remainder(order_state);
      }
      return;
    case OrderType::fok:
      if (!limit_crosses(order_state.request.side, order_state.request.price, event)) {
        reject(order_state, kRejectFillOrKill);
        return;
      }
      execute_taker(order_state, event, now_ns, order_state.request.price, true);
      if (order_state.remaining() > 0.0) {
        // The depth check in execute_taker should have prevented this; if a
        // partial fill did happen, record it as an invariant breach rather
        // than pretending the order was all-or-nothing.
        ++violations_;
        cancel_remainder(order_state);
      }
      return;
  }
}

void ExecutionEngine::drain_arrivals(const MarketEvent& event,
                                     std::int64_t now_ns) noexcept {
  PendingOrder pending;
  while (pending_.peek() != nullptr && pending_.peek()->arrival_ts_ns <= now_ns) {
    if (!pending_.try_pop(pending)) break;
    const OrderState* slot = order(pending.order_id);
    if (slot == nullptr) continue;  // overwritten by a newer order; already dead
    activate(orders_[pending.order_id & order_mask_], event, now_ns);
  }
}

void ExecutionEngine::sweep_resting(const MarketEvent& event,
                                    std::int64_t now_ns) noexcept {
  std::size_t i = 0;
  while (i < resting_count_) {
    const std::uint64_t id = resting_[i];
    const OrderState* slot = order(id);
    if (slot == nullptr || !(slot->status == OrderStatus::resting ||
                             slot->status == OrderStatus::partially_filled)) {
      unlink_resting(i);
      continue;
    }
    // `slot` points into orders_; take a non-const reference for mutation.
    OrderState& order_state = orders_[id & order_mask_];

    if (order_state.request.type == OrderType::stop) {
      const bool triggered =
          order_state.request.side == Side::buy
              ? event.price + kPriceEpsilon >= order_state.request.price
              : event.price - kPriceEpsilon <= order_state.request.price;
      if (!triggered) {
        ++i;
        continue;
      }
      unlink_resting(i);
      execute_taker(order_state, event, now_ns, 0.0, false);
      continue;
    }

    // Resting limit: fills only when the visible market reaches its price, and
    // then always at its own limit (maker, no price improvement).
    if (!limit_crosses(order_state.request.side, order_state.request.price, event)) {
      ++i;
      continue;
    }
    double available = kInfinity;
    if (mode_ == RunMode::ticks) {
      double bid_or_ask = 0.0;
      if (!executable_price(order_state.request.side, bid_or_ask, available)) {
        ++i;
        continue;  // no depth on that side yet
      }
    }
    const double quantity = std::min(order_state.remaining(), available);
    if (!(quantity > 0.0)) {
      ++i;
      continue;
    }
    execute(order_state, order_state.request.price, quantity, true, now_ns,
            event.index);
    if (mode_ == RunMode::ticks) {
      book_.consume(order_state.request.side, quantity);
    }
    if (order_state.remaining() <= 0.0) unlink_resting(i);
    else ++i;
  }
}

void ExecutionEngine::on_event(const MarketEvent& event,
                               std::int64_t engine_ts_ns) noexcept {
  if (!valid_) return;

  // 1. Market data.
  if (event.price > 0.0) last_price_ = event.price;
  if (event.kind == 2) {
    // Quote ticks carry one side at a time: +1 is a resting ask, -1 a bid.
    if (event.side > 0) {
      book_.update_quote(0.0, 0.0, event.quote_price, event.quote_size);
    } else if (event.side < 0) {
      book_.update_quote(event.quote_price, event.quote_size, 0.0, 0.0);
    }
  } else if (event.kind == 1) {
    book_.on_trade(event.side >= 0 ? Side::buy : Side::sell, event.volume);
  }

  // 2. Existing resting orders see the new book.
  sweep_resting(event, engine_ts_ns);

  // 3. Orders that have finished their simulated network hop.
  drain_arrivals(event, engine_ts_ns);
}

void ExecutionEngine::finish() noexcept {
  PendingOrder pending;
  while (pending_.try_pop(pending)) {
    const OrderState* slot = order(pending.order_id);
    if (slot == nullptr) continue;
    cancel_remainder(orders_[pending.order_id & order_mask_]);
  }
  std::size_t i = 0;
  while (i < resting_count_) {
    const std::uint64_t id = resting_[i];
    const OrderState* slot = order(id);
    if (slot == nullptr) {
      unlink_resting(i);
      continue;
    }
    cancel_remainder(orders_[id & order_mask_]);
    unlink_resting(i);
  }
}

}  // namespace xylovane
