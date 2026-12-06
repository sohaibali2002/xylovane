// Execution primitives: sides, order types, fills and the L1 book.
//
// Everything here is plain data with fixed-size arrays. The only stateful type
// is L1Book, and it stores exactly what a feed gives us at the top of book:
// best bid/ask price and resting size. Deeper levels are not simulated — the
// engine documents that as the matching assumption rather than pretending to a
// full limit order book.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace xylovane {

// Signed so that a fill's notional is qty * price * static_cast<int>(side)
// and portfolio accounting can read direction from the fill itself.
enum class Side : std::int8_t { buy = 1, sell = -1 };

[[nodiscard]] constexpr Side opposite(Side s) noexcept {
  return s == Side::buy ? Side::sell : Side::buy;
}

enum class OrderType : std::uint8_t {
  market,  // fill against top of book at arrival
  limit,   // rest at `price`, cross if the market is already through it
  stop,    // become a market order once `price` is touched
  ioc,     // immediate-or-cancel limit: fill what crosses, cancel the rest
  fok,     // fill-or-kill limit: either the full quantity crosses now or nothing
};

enum class OrderStatus : std::uint8_t {
  new_order,
  pending,          // staged, waiting out its simulated network latency
  resting,          // live in the book (limit / stop, not yet crossed)
  partially_filled,
  filled,
  cancelled,        // remainder cancelled (IOC, FOK miss, end of run)
  rejected,         // refused at submission (bad size, unknown side, no depth)
};

struct OrderRequest {
  Side side = Side::buy;
  OrderType type = OrderType::market;
  double quantity = 0.0;  // base units, always positive
  double price = 0.0;     // limit price, or stop trigger price
  std::uint64_t client_id = 0;
};

// One executed slice. A single order can produce several fills (partial fills
// against thin top-of-book size).
struct Fill {
  std::uint64_t order_id = 0;
  std::uint64_t client_id = 0;
  Side side = Side::buy;
  double price = 0.0;
  double quantity = 0.0;
  double fee = 0.0;
  bool maker = false;        // true when the order was already resting
  std::int64_t ts_ns = 0;    // simulated execution timestamp
  std::uint64_t event_index = 0;
};

// Lifetime view of one order. Stored in a fixed ring of slots keyed by
// order_id; old entries are overwritten by newer orders, which is why the
// accessor can return nullptr.
struct OrderState {
  std::uint64_t id = 0;
  std::uint64_t client_id = 0;
  OrderRequest request{};
  OrderStatus status = OrderStatus::new_order;
  double filled_quantity = 0.0;
  double average_price = 0.0;
  double fee_paid = 0.0;
  double notional = 0.0;  // sum(qty * price), used for the VWAP
  std::int64_t submitted_ts_ns = 0;
  std::int64_t arrival_ts_ns = 0;
  std::int64_t last_fill_ts_ns = 0;
  std::uint32_t fill_count = 0;
  std::uint32_t rejection_reason = 0;

  [[nodiscard]] double remaining() const noexcept {
    const double r = request.quantity - filled_quantity;
    return r > 0.0 ? r : 0.0;
  }
  [[nodiscard]] bool live() const noexcept {
    return status == OrderStatus::pending || status == OrderStatus::resting ||
           status == OrderStatus::partially_filled;
  }
};

// Reason codes for OrderStatus::rejected; kept numeric so the bridge can pass
// them through C without an enum ABI question.
enum : std::uint32_t {
  kRejectNone = 0,
  kRejectBadQuantity = 1,
  kRejectNoDepth = 2,
  kRejectBookEmpty = 3,
  kRejectFillOrKill = 4,
  kRejectNoSlot = 5,
};

// Top of book. Quotes overwrite it; trade prints consume the resting size on
// the passive side so that a burst of aggressive volume visibly thins depth
// instead of filling against a number that never moves.
class L1Book {
 public:
  void clear() noexcept {
    bid_ = 0.0;
    ask_ = 0.0;
    bid_size_ = 0.0;
    ask_size_ = 0.0;
    has_bid_ = false;
    has_ask_ = false;
  }

  void update_quote(double bid, double bid_size, double ask,
                    double ask_size) noexcept {
    if (bid > 0.0 && bid_size >= 0.0) {
      bid_ = bid;
      bid_size_ = bid_size;
      has_bid_ = true;
    }
    if (ask > 0.0 && ask_size >= 0.0) {
      ask_ = ask;
      ask_size_ = ask_size;
      has_ask_ = true;
    }
    // A crossed snapshot means the feed is momentarily inconsistent; keep the
    // tighter side rather than inventing a price.
    if (has_bid_ && has_ask_ && bid_ > ask_) {
      if (bid_size_ <= ask_size_) has_bid_ = false;
      else has_ask_ = false;
    }
  }

  // Aggressive print: `side` is the aggressor. Buying lifts the ask, selling
  // hits the bid.
  void on_trade(Side aggressor, double size) noexcept {
    if (size <= 0.0) return;
    if (aggressor == Side::buy) {
      if (!has_ask_) return;
      ask_size_ = ask_size_ > size ? ask_size_ - size : 0.0;
      last_trade_ = ask_;
    } else {
      if (!has_bid_) return;
      bid_size_ = bid_size_ > size ? bid_size_ - size : 0.0;
      last_trade_ = bid_;
    }
    ++trade_count_;
  }

  [[nodiscard]] bool has_bid() const noexcept { return has_bid_; }
  [[nodiscard]] bool has_ask() const noexcept { return has_ask_; }
  [[nodiscard]] double bid() const noexcept { return bid_; }
  [[nodiscard]] double ask() const noexcept { return ask_; }
  [[nodiscard]] double bid_size() const noexcept { return bid_size_; }
  [[nodiscard]] double ask_size() const noexcept { return ask_size_; }
  [[nodiscard]] double last_trade() const noexcept { return last_trade_; }
  [[nodiscard]] std::uint64_t trade_count() const noexcept { return trade_count_; }

  // Price a taker pays for `side` and the size available there. Returns false
  // when that side has no resting size.
  [[nodiscard]] bool top_of_book(Side taker, double& price, double& size) const noexcept {
    if (taker == Side::buy) {
      if (!has_ask_ || ask_size_ <= 0.0) return false;
      price = ask_;
      size = ask_size_;
    } else {
      if (!has_bid_ || bid_size_ <= 0.0) return false;
      price = bid_;
      size = bid_size_;
    }
    return true;
  }

  // Consume `size` from the side a taker of `side` would trade against.
  void consume(Side taker, double size) noexcept {
    if (taker == Side::buy) {
      ask_size_ = ask_size_ > size ? ask_size_ - size : 0.0;
    } else {
      bid_size_ = bid_size_ > size ? bid_size_ - size : 0.0;
    }
  }

 private:
  double bid_ = 0.0;
  double ask_ = 0.0;
  double bid_size_ = 0.0;
  double ask_size_ = 0.0;
  double last_trade_ = 0.0;
  std::uint64_t trade_count_ = 0;
  bool has_bid_ = false;
  bool has_ask_ = false;
};

}  // namespace xylovane
