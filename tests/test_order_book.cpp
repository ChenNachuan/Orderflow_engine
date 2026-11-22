#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "orderflow_engine/order.h"
#include "orderflow_engine/order_book.h"
#include "orderflow_engine/price_level.h"
#include "orderflow_engine/types.h"

namespace {

    using orderflow_engine::Event;
    using orderflow_engine::EventType;
    using orderflow_engine::Order;
    using orderflow_engine::OrderBook;
    using orderflow_engine::PriceLevel;
    using orderflow_engine::Side;

    constexpr uint64_t kTime0920Ns = 92'000'000ULL * 1'000'000ULL;
    constexpr uint64_t kTime0930Ns = 93'000'000ULL * 1'000'000ULL;
    constexpr uint64_t kTime1000Ns = 100'000'000ULL * 1'000'000ULL;
    constexpr uint64_t kTime1457Ns = 145'700'000ULL * 1'000'000ULL;

    struct TestCase {
        std::string name;
        void (*fn)();
    };

    std::vector<TestCase>& registry() {
        static std::vector<TestCase> cases;
        return cases;
    }

    struct Registrar {
        Registrar(const char* name, void (*fn)()) {
            registry().push_back({name, fn});
        }
    };

    struct TestFailure : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    void check(bool cond, const char* expr, int line) {
        if (!cond) {
            throw TestFailure("Assertion failed at line " + std::to_string(line) + ": " + expr);
        }
    }

    template <typename A, typename B>
    void check_eq(const A& a, const B& b, const char* expr_a, const char* expr_b, int line) {
        if (!(a == b)) {
            throw TestFailure("Equality failed at line " + std::to_string(line) + ": " + expr_a + " != " + expr_b);
        }
    }

#define TEST_CASE(name)                                      \
    static void test_##name();                               \
    static Registrar reg_##name(#name, &test_##name);        \
    static void test_##name()

#define EXPECT_TRUE(cond) check(static_cast<bool>(cond), #cond, __LINE__)
#define EXPECT_FALSE(cond) check(!static_cast<bool>(cond), "!(" #cond ")", __LINE__)
#define EXPECT_EQ(a, b) check_eq((a), (b), #a, #b, __LINE__)

    Event make_event(uint64_t ts, uint64_t seq, uint64_t id, int64_t price, int64_t vol, EventType type, Side side) {
        return Event{
            .timestamp = ts,
            .seq = seq,
            .order_id = id,
            .price = price,
            .volume = vol,
            .type = type,
            .side = side
        };
    }

    int64_t ahead_volume(const Order* target) {
        int64_t sum = 0;
        for (const Order* cur = target->prev; cur != nullptr; cur = cur->prev) {
            sum += cur->volume;
        }
        return sum;
    }

    int64_t behind_volume(const Order* target) {
        int64_t sum = 0;
        for (const Order* cur = target->next; cur != nullptr; cur = cur->next) {
            sum += cur->volume;
        }
        return sum;
    }

    // #1 SingleOrder
    TEST_CASE(SingleOrder) {
        OrderBook book;
        book.apply(make_event(kTime0930Ns, 1, 101, 100000, 300, EventType::ADD, Side::BUY));

        EXPECT_TRUE(book.is_good());
        EXPECT_FALSE(book.in_batch_auction());
        EXPECT_EQ(book.ob_state(), 0);
        EXPECT_EQ(book.order_count(), size_t{1});
        EXPECT_EQ(book.bid_level_count(), size_t{1});
        EXPECT_EQ(book.ask_level_count(), size_t{0});
        EXPECT_TRUE(book.best_bid().has_value());
        EXPECT_EQ(*book.best_bid(), 100000);
        EXPECT_FALSE(book.best_ask().has_value());
        EXPECT_EQ(*book.bid_volume_at(100000), 300);

        const Order* o = book.get_order(101);
        EXPECT_TRUE(o != nullptr);
        EXPECT_EQ(o->prev, nullptr);
        EXPECT_EQ(o->next, nullptr);
        EXPECT_EQ(ahead_volume(o), 0);
        EXPECT_EQ(behind_volume(o), 0);

        const auto& lv = book.bid()->at(100000);
        EXPECT_EQ(lv.head(), o);
        EXPECT_EQ(lv.tail(), o);
        EXPECT_EQ(lv.order_count(), 1);
    }

    // #2 FrontOfQueue, #3 MiddleOfQueue, #4 BackOfQueue
    TEST_CASE(QueuePositions_FrontMiddleBack) {
        OrderBook book;
        book.apply(make_event(kTime0930Ns, 1, 1, 100000, 300, EventType::ADD, Side::BUY));
        book.apply(make_event(kTime0930Ns, 2, 2, 100000, 500, EventType::ADD, Side::BUY));
        book.apply(make_event(kTime0930Ns, 3, 3, 100000, 200, EventType::ADD, Side::BUY));

        const Order* o1 = book.get_order(1);
        const Order* o2 = book.get_order(2);
        const Order* o3 = book.get_order(3);
        const auto& lv = book.bid()->at(100000);

        // FrontOfQueue
        EXPECT_EQ(lv.head(), o1);
        EXPECT_EQ(o1->prev, nullptr);
        EXPECT_EQ(o1->next, o2);
        EXPECT_EQ(ahead_volume(o1), 0);
        EXPECT_EQ(behind_volume(o1), 700);

        // MiddleOfQueue
        EXPECT_EQ(o2->prev, o1);
        EXPECT_EQ(o2->next, o3);
        EXPECT_EQ(ahead_volume(o2), 300);
        EXPECT_EQ(behind_volume(o2), 200);

        // BackOfQueue
        EXPECT_EQ(lv.tail(), o3);
        EXPECT_EQ(o3->prev, o2);
        EXPECT_EQ(o3->next, nullptr);
        EXPECT_EQ(ahead_volume(o3), 800);
        EXPECT_EQ(behind_volume(o3), 0);
        EXPECT_EQ(lv.total_volume(), 1000);
        EXPECT_EQ(lv.order_count(), 3);
    }

    // #5 AskSide
    TEST_CASE(AskSide) {
        OrderBook book;
        book.apply(make_event(kTime0930Ns, 1, 1, 100500, 100, EventType::ADD, Side::SELL));
        book.apply(make_event(kTime0930Ns, 2, 2, 100200, 200, EventType::ADD, Side::SELL));
        book.apply(make_event(kTime0930Ns, 3, 3, 100200, 300, EventType::ADD, Side::SELL));

        EXPECT_TRUE(book.is_good());
        EXPECT_TRUE(book.best_ask().has_value());
        EXPECT_EQ(*book.best_ask(), 100200);
        EXPECT_EQ(book.ask_level_count(), size_t{2});
        EXPECT_EQ(*book.ask_volume_at(100200), 500);
        EXPECT_EQ(*book.ask_volume_at(100500), 100);
    }

    // #6 MultiplePriceLevels
    TEST_CASE(MultiplePriceLevels) {
        OrderBook book;
        book.apply(make_event(kTime0930Ns, 1, 1, 100000, 100, EventType::ADD, Side::BUY));
        book.apply(make_event(kTime0930Ns, 2, 2, 100000, 200, EventType::ADD, Side::BUY));
        book.apply(make_event(kTime0930Ns, 3, 3, 99900, 300, EventType::ADD, Side::BUY));

        EXPECT_EQ(*book.best_bid(), 100000);
        EXPECT_EQ(*book.bid_volume_at(100000), 300);
        EXPECT_EQ(*book.bid_volume_at(99900), 300);

        // 撤掉 10.00 的第一笔单，不影响 9.99
        book.apply(make_event(kTime0930Ns, 4, 1, 0, 0, EventType::CANCEL, Side::UNKNOWN));
        EXPECT_TRUE(book.is_good());
        EXPECT_EQ(*book.best_bid(), 100000);
        EXPECT_EQ(*book.bid_volume_at(100000), 200);
        EXPECT_EQ(*book.bid_volume_at(99900), 300);

        // 撤光 10.00，最优买价下移至 9.99
        book.apply(make_event(kTime0930Ns, 5, 2, 0, 0, EventType::CANCEL, Side::UNKNOWN));
        EXPECT_TRUE(book.is_good());
        EXPECT_FALSE(book.bid_volume_at(100000).has_value());
        EXPECT_EQ(book.bid_level_count(), size_t{1});
        EXPECT_EQ(*book.best_bid(), 99900);
        EXPECT_EQ(*book.bid_volume_at(99900), 300);
    }

    // #7 AfterCancel（分别覆盖 PriceLevel 指针重置 + OrderBook 撤头/中/尾）
    TEST_CASE(AfterCancel) {
        // 1. PriceLevel 直接验证节点摘除后 prev/next/level 清零
        {
            PriceLevel level(100000);
            Order o1{.order_id = 1, .timestamp = kTime0930Ns, .price = 100000, .volume = 100, .original_volume = 100, .side = Side::BUY};
            Order o2{.order_id = 2, .timestamp = kTime0930Ns, .price = 100000, .volume = 200, .original_volume = 200, .side = Side::BUY};
            Order o3{.order_id = 3, .timestamp = kTime0930Ns, .price = 100000, .volume = 300, .original_volume = 300, .side = Side::BUY};

            level.add_order(&o1);
            level.add_order(&o2);
            level.add_order(&o3);

            // 撤队中
            level.remove_order(&o2);
            EXPECT_EQ(o2.prev, nullptr);
            EXPECT_EQ(o2.next, nullptr);
            EXPECT_EQ(o2.level, nullptr);
            EXPECT_EQ(o1.next, &o3);
            EXPECT_EQ(o3.prev, &o1);
            EXPECT_EQ(level.total_volume(), 400);
            EXPECT_EQ(level.order_count(), 2);

            // 撤队首
            level.remove_order(&o1);
            EXPECT_EQ(o1.prev, nullptr);
            EXPECT_EQ(o1.next, nullptr);
            EXPECT_EQ(o1.level, nullptr);
            EXPECT_EQ(level.head(), &o3);
            EXPECT_EQ(level.tail(), &o3);
            EXPECT_EQ(o3.prev, nullptr);

            // 撤队尾（仅剩一笔）
            level.remove_order(&o3);
            EXPECT_TRUE(level.is_empty());
            EXPECT_EQ(level.head(), nullptr);
            EXPECT_EQ(level.tail(), nullptr);
            EXPECT_EQ(level.total_volume(), 0);
        }

        // 2. OrderBook 撤队首、撤队尾
        {
            OrderBook book;
            book.apply(make_event(kTime0930Ns, 1, 1, 100000, 100, EventType::ADD, Side::BUY));
            book.apply(make_event(kTime0930Ns, 2, 2, 100000, 200, EventType::ADD, Side::BUY));
            book.apply(make_event(kTime0930Ns, 3, 3, 100000, 300, EventType::ADD, Side::BUY));

            // 撤队首 1 -> 2 变队首
            book.apply(make_event(kTime0930Ns, 4, 1, 100000, 100, EventType::CANCEL, Side::BUY));
            EXPECT_EQ(book.get_order(1), nullptr);
            EXPECT_EQ(book.bid()->at(100000).head(), book.get_order(2));
            EXPECT_EQ(book.get_order(2)->prev, nullptr);
            EXPECT_EQ(*book.bid_volume_at(100000), 500);

            // 撤队尾 3 -> 2 变队尾
            book.apply(make_event(kTime0930Ns, 5, 3, 100000, 300, EventType::CANCEL, Side::BUY));
            EXPECT_EQ(book.get_order(3), nullptr);
            EXPECT_EQ(book.bid()->at(100000).tail(), book.get_order(2));
            EXPECT_EQ(book.get_order(2)->next, nullptr);
            EXPECT_EQ(*book.bid_volume_at(100000), 200);
        }
    }

    // #8 AfterPartialExecute
    TEST_CASE(AfterPartialExecute) {
        OrderBook book;
        book.apply(make_event(kTime0930Ns, 1, 10, 100000, 500, EventType::ADD, Side::BUY));
        book.apply(make_event(kTime0930Ns, 2, 20, 100000, 100, EventType::ADD, Side::BUY));

        // 第一次部分成交 200 股
        book.apply(make_event(kTime0930Ns, 3, 10, 100000, 200, EventType::EXECUTE, Side::BUY));
        EXPECT_TRUE(book.is_good());
        const Order* o10 = book.get_order(10);
        EXPECT_TRUE(o10 != nullptr);
        EXPECT_EQ(o10->volume, 300);
        EXPECT_EQ(o10->original_volume, 500);
        EXPECT_EQ(book.bid()->at(100000).head(), o10);
        EXPECT_EQ(book.bid()->at(100000).order_count(), 2);
        EXPECT_EQ(*book.bid_volume_at(100000), 400);

        // 第二次把剩余 300 股成交完
        book.apply(make_event(kTime0930Ns, 4, 10, 100000, 300, EventType::EXECUTE, Side::BUY));
        EXPECT_TRUE(book.is_good());
        EXPECT_EQ(book.get_order(10), nullptr);
        EXPECT_EQ(book.order_count(), size_t{1});
        EXPECT_EQ(*book.bid_volume_at(100000), 100);
        EXPECT_EQ(book.bid()->at(100000).head(), book.get_order(20));

        // 20 也全成 -> 价位变空被清除
        book.apply(make_event(kTime0930Ns, 5, 20, 100000, 100, EventType::EXECUTE, Side::BUY));
        EXPECT_EQ(book.order_count(), size_t{0});
        EXPECT_EQ(book.bid_level_count(), size_t{0});
        EXPECT_FALSE(book.best_bid().has_value());
    }

    // #9 PendingTrade（含部分抵扣、分批到达与全额抵消）
    TEST_CASE(PendingTrade) {
        OrderBook book;

        // 1. 成交先于委托到达（连续两笔共 200 股）
        book.apply(make_event(kTime0930Ns, 1, 500, 100000, 120, EventType::EXECUTE, Side::BUY));
        book.apply(make_event(kTime0930Ns, 2, 500, 100000, 80, EventType::EXECUTE, Side::BUY));
        EXPECT_TRUE(book.is_good());
        EXPECT_TRUE(book.ob_state() > 0); // 存在未核销 pending trade

        // 2. 委托到达（500 股），抵扣后挂 300 股入簿
        book.apply(make_event(kTime0930Ns, 3, 500, 100000, 500, EventType::ADD, Side::BUY));
        EXPECT_TRUE(book.is_good());
        EXPECT_EQ(book.ob_state(), 0);
        EXPECT_EQ(book.order_count(), size_t{1});
        const Order* o = book.get_order(500);
        EXPECT_TRUE(o != nullptr);
        EXPECT_EQ(o->volume, 300);
        EXPECT_EQ(o->original_volume, 500);
        EXPECT_EQ(*book.bid_volume_at(100000), 300);

        // 3. 提前成交量恰好等于委托量 -> 完全抵消不入簿
        book.apply(make_event(kTime0930Ns, 4, 600, 100200, 400, EventType::EXECUTE, Side::SELL));
        book.apply(make_event(kTime0930Ns, 5, 600, 100200, 400, EventType::ADD, Side::SELL));
        EXPECT_TRUE(book.is_good());
        EXPECT_EQ(book.ob_state(), 0);
        EXPECT_EQ(book.get_order(600), nullptr);
        EXPECT_EQ(book.ask_level_count(), size_t{0});
    }

    // #10 OrderNotFound
    TEST_CASE(OrderNotFound) {
        OrderBook book;
        book.apply(make_event(kTime0930Ns, 1, 1, 100000, 300, EventType::ADD, Side::BUY));
        book.apply(make_event(kTime0930Ns, 2, 99999, 100000, 100, EventType::CANCEL, Side::BUY));

        EXPECT_FALSE(book.is_good());
        // 已有挂单未被污染
        EXPECT_EQ(book.order_count(), size_t{1});
        EXPECT_EQ(*book.bid_volume_at(100000), 300);
    }

    // TESTING.md 第四部分：5 步最小手算验证序列
    TEST_CASE(HandCalculatedSequence) {
        OrderBook book;

        // 步骤 1: ADD id=1, BUY, 10.00 x 300
        book.apply(make_event(kTime0930Ns, 1, 1, 100000, 300, EventType::ADD, Side::BUY));
        EXPECT_EQ(*book.best_bid(), 100000);
        EXPECT_EQ(*book.bid_volume_at(100000), 300);
        EXPECT_EQ(book.bid()->at(100000).order_count(), 1);
        EXPECT_FALSE(book.best_ask().has_value());

        // 步骤 2: ADD id=2, BUY, 10.00 x 500
        book.apply(make_event(kTime0930Ns, 2, 2, 100000, 500, EventType::ADD, Side::BUY));
        EXPECT_EQ(*book.best_bid(), 100000);
        EXPECT_EQ(*book.bid_volume_at(100000), 800);
        EXPECT_EQ(book.bid()->at(100000).order_count(), 2);
        EXPECT_EQ(book.bid()->at(100000).head(), book.get_order(1));
        EXPECT_EQ(book.bid()->at(100000).tail(), book.get_order(2));

        // 步骤 3: ADD id=3, SELL, 10.02 x 400
        book.apply(make_event(kTime0930Ns, 3, 3, 100200, 400, EventType::ADD, Side::SELL));
        EXPECT_EQ(*book.best_bid(), 100000);
        EXPECT_EQ(*book.best_ask(), 100200);
        EXPECT_EQ(*book.best_ask() - *book.best_bid(), 200);

        // 步骤 4: EXECUTE id=1, BUY, 10.00 x 100
        book.apply(make_event(kTime0930Ns, 4, 1, 100000, 100, EventType::EXECUTE, Side::BUY));
        EXPECT_EQ(book.get_order(1)->volume, 200);
        EXPECT_EQ(*book.bid_volume_at(100000), 700);
        EXPECT_EQ(book.bid()->at(100000).order_count(), 2);
        EXPECT_EQ(book.bid()->at(100000).head(), book.get_order(1));

        // 步骤 5: CANCEL id=1, BUY, 10.00 x 200
        book.apply(make_event(kTime0930Ns, 5, 1, 100000, 200, EventType::CANCEL, Side::BUY));
        EXPECT_EQ(book.get_order(1), nullptr);
        EXPECT_EQ(book.bid()->at(100000).head(), book.get_order(2));
        EXPECT_EQ(*book.best_bid(), 100000);
        EXPECT_EQ(*book.bid_volume_at(100000), 500);
        EXPECT_EQ(book.bid()->at(100000).order_count(), 1);
        EXPECT_EQ(*book.best_ask(), 100200);
        EXPECT_EQ(*book.ask_volume_at(100200), 400);
        EXPECT_TRUE(book.is_good());
        EXPECT_EQ(book.ob_state(), 0);
    }

    // 集合竞价状态机、交叉盘口检测与收盘跳过
    TEST_CASE(AuctionStateAndCrossedBook) {
        OrderBook book;

        // 09:20 开盘集合竞价：允许买价 >= 卖价
        book.apply(make_event(kTime0920Ns, 1, 1, 100500, 100, EventType::ADD, Side::BUY));
        book.apply(make_event(kTime0920Ns, 2, 2, 100000, 100, EventType::ADD, Side::SELL));
        EXPECT_TRUE(book.in_batch_auction());
        EXPECT_EQ(book.ob_state(), 0);

        // 09:30 进入连续竞价：此时依然 crossed，触发 ob_state_ 累加
        book.apply(make_event(kTime0930Ns, 3, 3, 99900, 50, EventType::ADD, Side::BUY));
        EXPECT_FALSE(book.in_batch_auction());
        EXPECT_EQ(book.ob_state(), 1);

        // 撤掉造成交叉的买单 1 -> 恢复买一(9.99) < 卖一(10.00)，ob_state_ 归零
        book.apply(make_event(kTime1000Ns, 4, 1, 100500, 100, EventType::CANCEL, Side::BUY));
        EXPECT_EQ(book.ob_state(), 0);

        // 14:57 进入收盘集合竞价 -> 跳过事件，不再修改订单簿
        book.apply(make_event(kTime1457Ns, 5, 4, 101000, 500, EventType::ADD, Side::BUY));
        EXPECT_TRUE(book.in_batch_auction());
        EXPECT_EQ(book.get_order(4), nullptr);
        EXPECT_EQ(*book.best_bid(), 99900);
    }

    // 负值防御与异常事件过滤
    TEST_CASE(NegativeDefenseAndInvalidInputs) {
        // 超额成交不产生负值，并标记 is_good = false
        {
            OrderBook book;
            book.apply(make_event(kTime0930Ns, 1, 1, 100000, 100, EventType::ADD, Side::BUY));
            book.apply(make_event(kTime0930Ns, 2, 1, 100000, 150, EventType::EXECUTE, Side::BUY));
            EXPECT_FALSE(book.is_good());
            EXPECT_EQ(book.get_order(1)->volume, 100);
        }

        // 重复 order_id
        {
            OrderBook book;
            book.apply(make_event(kTime0930Ns, 1, 1, 100000, 100, EventType::ADD, Side::BUY));
            book.apply(make_event(kTime0930Ns, 2, 1, 100100, 200, EventType::ADD, Side::BUY));
            EXPECT_FALSE(book.is_good());
            EXPECT_EQ(book.order_count(), size_t{1});
            EXPECT_EQ(book.get_order(1)->volume, 100);
        }

        // 提前成交超过委托申报量
        {
            OrderBook book;
            book.apply(make_event(kTime0930Ns, 1, 700, 100000, 500, EventType::EXECUTE, Side::BUY));
            book.apply(make_event(kTime0930Ns, 2, 700, 100000, 300, EventType::ADD, Side::BUY));
            EXPECT_FALSE(book.is_good());
            EXPECT_EQ(book.order_count(), size_t{0});
        }
    }

} // namespace

int main() {
    int passed = 0;
    int failed = 0;

    for (const auto& tc : registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << '\n';
            ++passed;
        } catch (const std::exception& ex) {
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << '\n';
            ++failed;
        }
    }

    std::cout << "Summary: " << passed << " passed, " << failed << " failed.\n";
    return failed == 0 ? 0 : 1;
}
