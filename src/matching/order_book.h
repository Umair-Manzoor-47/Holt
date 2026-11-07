#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <unordered_map>

#include "core/memory_pool.h"
#include "core/types.h"
#include "matching/events.h"
#include "matching/level.h"

namespace holt::matching {
    struct OrderRecord {
        Order *order{nullptr};
        core::OrderStatus last_status{core::OrderStatus::NEW};
    };
    static_assert(std::is_trivially_copyable_v<OrderRecord>);

    struct PriceLevelView {
        core::Price price{0};
        core::Quantity qty{0};
    };

    static_assert(std::is_trivially_copyable_v<PriceLevelView>);

    class OwnedMonotonicBuffer {
    public:
        explicit OwnedMonotonicBuffer(std::size_t bytes)
        : storage_(std::make_unique<std::byte[]>(bytes)),
          resource_(storage_.get(), bytes, std::pmr::null_memory_resource()) {}

        OwnedMonotonicBuffer(const OwnedMonotonicBuffer &) = delete;
        OwnedMonotonicBuffer &operator=(const OwnedMonotonicBuffer &) = delete;
        OwnedMonotonicBuffer(OwnedMonotonicBuffer &&) = delete;
        OwnedMonotonicBuffer &operator=(OwnedMonotonicBuffer &&) = delete;
        [[nodiscard]] std::pmr::memory_resource *resource() noexcept { return &resource_;  }

    private:
        std::unique_ptr<std::byte[]> storage_;
        std::pmr::monotonic_buffer_resource resource_;
    };

    template <
        std::size_t OrderCapacity = 1'000'000, std::size_t LevelCapacity = 10'000,
        std::size_t EventCapacity = 262'144, std::size_t StopCapacity = 65'536>
    class OrderBook {
        using BidMap = std::pmr::map<core::Price, Level *, std::greater<core::Price>>;
        using AskMap = std::pmr::map<core::Price, Level *, std::less<core::Price>>;
        using StopMap = std::pmr::multimap<core::Price, Order *>;
        using OrderMap = std::pmr::unordered_map<core::OrderID, OrderRecord>;

    private:
        core::Symbol symbol_{};

        OwnedMonotonicBuffer order_index_buffer;
        OwnedMonotonicBuffer bid_index_buffer;
        OwnedMonotonicBuffer ask_index_buffer;
        OwnedMonotonicBuffer stop_buy_index_buffer;
        OwnedMonotonicBuffer stop_sell_index_buffer;

        static constexpr std::size_t ORDER_INDEX_BYTES = (OrderCapacity * 128U) + (OrderCapacity * 16U);
        static constexpr std::size_t LEVEL_INDEX_BYTES = LevelCapacity * 128U;
        static constexpr std::size_t STOP_INDEX_BYTES = StopCapacity * 128U;

        BidMap bids;
        AskMap asks;
        StopMap stop_buys;
        StopMap stop_sells;
        OrderMap orders;

        Level *best_bid{nullptr};
        Level *best_ask{nullptr};

        core::MemoryPool<Order, OrderCapacity> order_pool{};
        core::MemoryPool<Level, LevelCapacity> level_pool{};

        std::unique_ptr<Event[]> event_storage;
        std::size_t event_count{0};

        core::MatchID next_match_id{1};
        core::Price last_trade_price{0};

    private:
        void reset_events() noexcept { event_count = 0; }
        [[nodiscard]] std::span<const Event> events() const {
            return std::span<const Event>(event_storage.get(), event_count);
        }

        void push_event(const Event &event) noexcept {
            if (event_count >= EventCapacity) [[unlikely]] {
                std::abort();
            }
            event_storage[event_count++] = event;
        }

        [[nodiscard]] const Level* opposite_best_level(core::Side side) const noexcept {
            return side == core::Side::BUY ? best_ask : best_bid;
        }
        [[nodiscard]] static bool allows_resting(core::OrderType type) noexcept {
            return type == core::OrderType::LIMIT || type == core::OrderType::GTC ||
                   type == core::OrderType::ICEBERG ||
                   type == core::OrderType::POST_ONLY ||
                   type == core::OrderType::STOP_LIMIT;
        }

        [[nodiscard]] bool would_cross(core::Side side,
                                       core::Price price) const noexcept {
            const Level *best_opposite = opposite_best_level(side);
            if (best_opposite == nullptr)
                return false;
            if (side == core::Side::BUY)
                return best_opposite->price <= price;
            return best_opposite->price >= price;
        }
        [[nodiscard]] core::Quantity
        available_liquidity(core::Side side, core::Price limit_price) const noexcept {
            std::uint64_t available = 0;

            if (side == core::Side::BUY) {
                for (const auto &[price, level] : asks) {
                    if (level == nullptr)
                        continue;
                    if (price > limit_price)
                        break;
                    available += level->total_qty;
                }
            } else {
                for (const auto &[price, level] : bids) {
                    if (level == nullptr)
                        continue;
                    if (price < limit_price)
                        break;
                    available += level->total_qty;
                }
            }

            return static_cast<core::Quantity>(std::min<std::uint64_t>(
                available, std::numeric_limits<core::Quantity>::max()));
        }
        [[nodiscard]] Order *find_active_order(core::OrderID order_id) noexcept {
            const auto it = orders.find(order_id);
            if (it == orders.end()) {
                return nullptr;
            }
            return it->second.order;
        }

        [[nodiscard]] ReasonCode
        lookup_reject_reason(core::OrderID order_id) const noexcept {
            const auto it = orders.find(order_id);
            if (it == orders.end()) {
                return ReasonCode::ORDER_NOT_FOUND;
            }
            return ReasonCode::ORDER_NOT_ACTIVE;
        }
        void emit_rejected(core::Timestamp timestamp, core::OrderID order_id,
                   ReasonCode reason) {
            push_event(Event::make(OrderRejected{
                .sequence_number = next_sequence(), // TODO: ADD Sequence number when
                                                    // Sequencer is added!
                .timestamp = timestamp,
                .order_id = order_id,
                .reason_code = reason,
            }));
        }
        void prepare_visible_slice(Order &order) noexcept {
            if (order.type != core::OrderType::ICEBERG) {
                order.display_qty = order.qty;
                order.hidden_qty = 0;
                return;
            }

            order.display_qty = std::min(order.qty, order.peak_qty);
            order.hidden_qty = order.qty - order.display_qty;
        }


    public:
        explicit OrderBook(core::Symbol symbol)
        : symbol_(symbol), order_index_buffer(ORDER_INDEX_BYTES),
          bid_index_buffer(LEVEL_INDEX_BYTES),
          ask_index_buffer(LEVEL_INDEX_BYTES),
          stop_buy_index_buffer(STOP_INDEX_BYTES),
          stop_sell_index_buffer(STOP_INDEX_BYTES),
          bids(std::greater<core::Price>{}, bid_index_buffer.resource()),
          asks(std::less<core::Price>{}, ask_index_buffer.resource()),
          stop_buys(stop_buy_index_buffer.resource()),
          stop_sells(stop_sell_index_buffer.resource()),
          orders(order_index_buffer.resource()),
          event_storage(std::make_unique<Event[]>(EventCapacity)) {
                orders.reserve(OrderCapacity);
         }

        OrderBook(const OrderBook &) = delete;
        OrderBook &operator=(const OrderBook &) = delete;
        OrderBook(OrderBook &&) = delete;
        OrderBook &operator=(OrderBook &&) = delete;

        std::span<const Event>

        AddOrder(core::OrderID order_id, core::Side side, core::Price price,
                  core::Quantity qty, core::OrderType order_type,
                  core::Timestamp timestamp, core::ParticipantID participant_id,
                  core::Price trigger_price = 0, core::Quantity display_qty = 0) {
            reset_events();

            if (const auto reason =
           validate_new_order(order_id, side, price, qty, order_type,
                              trigger_price, display_qty)) {
                emit_rejected(timestamp, order_id, *reason);
                return events();
                              }
           Order *order = order_pool.allocate();
           if (order == nullptr) [[unlikely]] {
                emit_rejected(timestamp, order_id, ReasonCode::ORDER_POOL_EXHAUSTED);
                return events();
           }

           const core::Quantity peak_qty =
                order_type == core::OrderType::ICEBERG ? display_qty : 0U;

           order = std::construct_at(order, Order{
                                                 .id = order_id,
                                                 .side = side,
                                                 .price = price,
                                                 .qty = qty,
                                                 .original_qty = qty,
                                                 .display_qty = qty,
                                                 .hidden_qty = 0,
                                                 .timestamp = timestamp,
                                                 .type = order_type,
                                                 .status = core::OrderStatus::NEW,
                                                 .participant_id = participant_id,
                                                 .trigger_price = trigger_price,
                                                 .peak_qty = peak_qty,
                                             });

           prepare_visible_slice(*order);
           orders.insert_or_assign(
                order_id,
                OrderRecord{.order = order, .last_status = core::OrderStatus::NEW});

            //execute_inbound_order(*order, timestamp, true); // TODO: implement execution of inbound order
            return events();
        }
        [[nodiscard]] std::optional<ReasonCode>
          validate_new_order(core::OrderID order_id, core::Side side, core::Price price,
                             core::Quantity qty, core::OrderType order_type,
                             core::Price trigger_price,
                             core::Quantity display_qty) const noexcept {
            if (qty == 0) {
                return ReasonCode::ZERO_QUANTITY;
            }

            if (orders.contains(order_id)) {
                return ReasonCode::DUPLICATE_ORDER_ID;
            }

            const bool requires_limit_price =
                order_type == core::OrderType::LIMIT ||
                order_type == core::OrderType::IOC ||
                order_type == core::OrderType::FOK ||
                order_type == core::OrderType::GTC ||
                order_type == core::OrderType::STOP_LIMIT ||
                order_type == core::OrderType::ICEBERG ||
                order_type == core::OrderType::POST_ONLY;

            if (requires_limit_price && price <= 0) {
                return ReasonCode::NEGATIVE_PRICE;
            }

            if ((order_type == core::OrderType::STOP ||
                 order_type == core::OrderType::STOP_LIMIT) &&
                trigger_price <= 0) {
                return ReasonCode::NEGATIVE_PRICE;
                }

            if (order_type == core::OrderType::ICEBERG &&
                (display_qty == 0 || display_qty > qty)) {
                return ReasonCode::INVALID_ICEBERG_DISPLAY;
                }

            if (order_type == core::OrderType::MARKET &&
                opposite_best_level(side) == nullptr) {
                return ReasonCode::BOOK_EMPTY;
                }

            if (order_type == core::OrderType::POST_ONLY && would_cross(side, price)) {
                return ReasonCode::POST_ONLY_WOULD_CROSS;
            }

            if (order_type == core::OrderType::FOK &&
                available_liquidity(side, price) < qty) {
                return ReasonCode::FOK_INSUFFICIENT_LIQUIDITY;
                }

            return std::nullopt;
        }

    };
}
