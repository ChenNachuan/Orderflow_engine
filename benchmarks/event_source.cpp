#include "event_source.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace orderflow_engine::bench {

    namespace {

        constexpr uint64_t kNsPerMs = 1'000'000ULL;
        constexpr uint64_t kMorningDurationMs = 2ULL * 60ULL * 60ULL * 1000ULL; // 09:30 - 11:30 (7,200,000 ms)
        constexpr uint64_t kContinuousTradingMs = 14'220'000ULL;                // 09:30 - 11:30 + 13:00 - 14:57

        uint64_t encode_hhmmssmmm_ns(uint32_t hh, uint32_t mm, uint32_t ss, uint32_t mmm) {
            const uint64_t hhmmssmmm =
                static_cast<uint64_t>(hh) * 10'000'000ULL +
                static_cast<uint64_t>(mm) * 100'000ULL +
                static_cast<uint64_t>(ss) * 1'000ULL +
                static_cast<uint64_t>(mmm);
            return hhmmssmmm * kNsPerMs;
        }

        uint64_t continuous_session_ns(uint64_t trading_offset_ms) {
            const uint64_t clamped_ms = std::min(trading_offset_ms, kContinuousTradingMs - 1ULL);
            uint32_t base_seconds = 0;
            uint64_t session_ms = 0;
            if (clamped_ms < kMorningDurationMs) {
                base_seconds = 9U * 3600U + 30U * 60U; // 09:30:00
                session_ms = clamped_ms;
            } else {
                base_seconds = 13U * 3600U;            // 13:00:00
                session_ms = clamped_ms - kMorningDurationMs;
            }

            const uint32_t total_sec = base_seconds + static_cast<uint32_t>(session_ms / 1000ULL);
            const uint32_t hh = total_sec / 3600U;
            const uint32_t mm = (total_sec % 3600U) / 60U;
            const uint32_t ss = total_sec % 60U;
            const uint32_t mmm = static_cast<uint32_t>(session_ms % 1000ULL);
            return encode_hhmmssmmm_ns(hh, mm, ss, mmm);
        }

        uint64_t open_auction_ns(uint64_t offset_ms) {
            // 09:15:00.000 - 09:24:59.999 (600,000 ms)
            const uint64_t clamped_ms = std::min(offset_ms, 599'999ULL);
            const uint32_t total_sec = 9U * 3600U + 15U * 60U + static_cast<uint32_t>(clamped_ms / 1000ULL);
            const uint32_t hh = total_sec / 3600U;
            const uint32_t mm = (total_sec % 3600U) / 60U;
            const uint32_t ss = total_sec % 60U;
            const uint32_t mmm = static_cast<uint32_t>(clamped_ms % 1000ULL);
            return encode_hhmmssmmm_ns(hh, mm, ss, mmm);
        }

        struct ActiveOrder {
            uint64_t order_id;
            int64_t price_tick;
            int64_t volume;
            Side side;
        };

        class MockBookTracker {
        public:
            [[nodiscard]] size_t total_active() const {
                return bids_.size() + asks_.size();
            }

            [[nodiscard]] bool has_bids() const { return !bids_.empty(); }
            [[nodiscard]] bool has_asks() const { return !asks_.empty(); }

            [[nodiscard]] int64_t best_bid_tick(int64_t fallback_mid_tick) const {
                if (bid_level_counts_.empty()) {
                    return fallback_mid_tick - 1;
                }
                return bid_level_counts_.rbegin()->first;
            }

            [[nodiscard]] int64_t best_ask_tick(int64_t fallback_mid_tick) const {
                if (ask_level_counts_.empty()) {
                    return fallback_mid_tick + 1;
                }
                return ask_level_counts_.begin()->first;
            }

            uint64_t add_order(Side side, int64_t price_tick, int64_t volume) {
                const uint64_t id = next_order_id_++;
                if (side == Side::BUY) {
                    bids_.push_back(ActiveOrder{id, price_tick, volume, side});
                    ++bid_level_counts_[price_tick];
                } else {
                    asks_.push_back(ActiveOrder{id, price_tick, volume, side});
                    ++ask_level_counts_[price_tick];
                }
                return id;
            }

            ActiveOrder pop_random(Side side, std::mt19937_64& rng) {
                auto& vec = (side == Side::BUY) ? bids_ : asks_;
                const size_t idx = rng() % vec.size();
                const ActiveOrder order = vec[idx];
                remove_at(side, idx);
                return order;
            }

            // 按最接近参考价格采样，用于模拟成交主要集中在盘口最优档附近
            size_t pick_near_bbo_index(Side side, int64_t target_tick, std::mt19937_64& rng) {
                const auto& vec = (side == Side::BUY) ? bids_ : asks_;
                size_t best_idx = rng() % vec.size();
                int64_t best_dist = std::abs(vec[best_idx].price_tick - target_tick);
                for (int k = 0; k < 3; ++k) {
                    const size_t cand = rng() % vec.size();
                    const int64_t dist = std::abs(vec[cand].price_tick - target_tick);
                    if (dist < best_dist) {
                        best_dist = dist;
                        best_idx = cand;
                    }
                }
                return best_idx;
            }

            // 按最远离参考价格采样，用于在 HighChurn 下清理远端陈旧挂单
            size_t pick_far_index(Side side, int64_t mid_tick, std::mt19937_64& rng) {
                const auto& vec = (side == Side::BUY) ? bids_ : asks_;
                size_t far_idx = rng() % vec.size();
                int64_t far_dist = std::abs(vec[far_idx].price_tick - mid_tick);
                for (int k = 0; k < 2; ++k) {
                    const size_t cand = rng() % vec.size();
                    const int64_t dist = std::abs(vec[cand].price_tick - mid_tick);
                    if (dist > far_dist) {
                        far_dist = dist;
                        far_idx = cand;
                    }
                }
                return far_idx;
            }

            ActiveOrder& at(Side side, size_t idx) {
                return (side == Side::BUY) ? bids_[idx] : asks_[idx];
            }

            void remove_at(Side side, size_t idx) {
                auto& vec = (side == Side::BUY) ? bids_ : asks_;
                auto& levels = (side == Side::BUY) ? bid_level_counts_ : ask_level_counts_;

                const int64_t price_tick = vec[idx].price_tick;
                auto it = levels.find(price_tick);
                if (it != levels.end()) {
                    if (--(it->second) == 0) {
                        levels.erase(it);
                    }
                }

                vec[idx] = vec.back();
                vec.pop_back();
            }

            // 寻找买一或卖一上的具体订单（用于开盘集合竞价撮合解交叉）
            size_t find_order_at_tick(Side side, int64_t tick) const {
                const auto& vec = (side == Side::BUY) ? bids_ : asks_;
                for (size_t i = 0; i < vec.size(); ++i) {
                    if (vec[i].price_tick == tick) {
                        return i;
                    }
                }
                return vec.size();
            }

        private:
            uint64_t next_order_id_ = 1;
            std::vector<ActiveOrder> bids_;
            std::vector<ActiveOrder> asks_;
            std::map<int64_t, size_t> bid_level_counts_;
            std::map<int64_t, size_t> ask_level_counts_;
        };

        std::string_view trim_sv(std::string_view s) {
            while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
                s.remove_prefix(1);
            }
            while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
                s.remove_suffix(1);
            }
            return s;
        }

        std::string to_lower_copy(std::string_view s) {
            std::string out(s);
            for (char& ch : out) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            return out;
        }

        template <typename IntT>
        IntT parse_int(std::string_view token, size_t line_no, const char* field_name) {
            token = trim_sv(token);
            if (token.empty()) {
                throw std::runtime_error("CSV line " + std::to_string(line_no) + ": empty field '" + field_name + "'");
            }
            IntT val{};
            const char* begin = token.data();
            const char* end = token.data() + token.size();
            const auto [ptr, ec] = std::from_chars(begin, end, val);
            if (ec != std::errc{} || ptr != end) {
                throw std::runtime_error(
                    "CSV line " + std::to_string(line_no) + ": invalid integer '" + std::string(token) +
                    "' for field '" + field_name + "'"
                );
            }
            return val;
        }

        EventType parse_event_type_token(std::string_view token, size_t line_no) {
            token = trim_sv(token);
            if (token == "1" || token == "ADD" || token == "add") {
                return EventType::ADD;
            }
            if (token == "2" || token == "CANCEL" || token == "cancel") {
                return EventType::CANCEL;
            }
            if (token == "3" || token == "EXECUTE" || token == "execute") {
                return EventType::EXECUTE;
            }
            if (token == "4" || token == "MODIFY" || token == "modify") {
                return EventType::MODIFY;
            }
            throw std::runtime_error(
                "CSV line " + std::to_string(line_no) + ": invalid EventType '" + std::string(token) + "'"
            );
        }

        Side parse_side_token(std::string_view token, size_t line_no) {
            token = trim_sv(token);
            if (token == "1" || token == "BUY" || token == "buy" || token == "B" || token == "b") {
                return Side::BUY;
            }
            if (token == "-1" || token == "SELL" || token == "sell" || token == "S" || token == "s") {
                return Side::SELL;
            }
            if (token == "0" || token == "UNKNOWN" || token == "unknown") {
                return Side::UNKNOWN;
            }
            throw std::runtime_error(
                "CSV line " + std::to_string(line_no) + ": invalid Side '" + std::string(token) + "'"
            );
        }

        bool looks_like_header(std::string_view first_col) {
            first_col = trim_sv(first_col);
            if (first_col.empty()) {
                return false;
            }
            for (char ch : first_col) {
                if (!std::isdigit(static_cast<unsigned char>(ch))) {
                    return true;
                }
            }
            return false;
        }

    } // namespace

    std::string_view scenario_to_string(MockScenario scenario) {
        switch (scenario) {
            case MockScenario::Normal:
                return "normal";
            case MockScenario::DeepBook:
                return "deep";
            case MockScenario::HighChurn:
                return "churn";
            case MockScenario::AuctionAndContinuous:
                return "auction";
        }
        return "normal";
    }

    MockScenario parse_scenario(std::string_view text) {
        const std::string lower = to_lower_copy(text);
        if (lower == "normal") {
            return MockScenario::Normal;
        }
        if (lower == "deep" || lower == "deep_book") {
            return MockScenario::DeepBook;
        }
        if (lower == "churn" || lower == "high_churn") {
            return MockScenario::HighChurn;
        }
        if (lower == "auction" || lower == "auction_and_continuous") {
            return MockScenario::AuctionAndContinuous;
        }
        throw std::invalid_argument("Unknown mock scenario: " + std::string(text));
    }

    MockEventSource::MockEventSource(MockConfig config)
        : config_(config) {
        if (config_.tick_size <= 0) {
            throw std::invalid_argument("MockConfig::tick_size must be positive");
        }
        if (config_.start_mid_price <= config_.tick_size * 20) {
            throw std::invalid_argument("MockConfig::start_mid_price is too small");
        }
    }

    DatasetMetadata MockEventSource::metadata() const {
        return DatasetMetadata{
            .source_name = std::string("mock:") + std::string(scenario_to_string(config_.scenario)),
            .description = "Synthetic A-share L2/L3 orderflow (count=" + std::to_string(config_.count) +
                           ", seed=" + std::to_string(config_.seed) + ")"
        };
    }

    std::vector<Event> MockEventSource::load() const {
        std::vector<Event> events;
        events.reserve(config_.count);
        if (config_.count == 0) {
            return events;
        }

        std::mt19937_64 rng(config_.seed);
        MockBookTracker book;

        const int64_t initial_mid_tick = config_.start_mid_price / config_.tick_size;
        int64_t mid_tick = initial_mid_tick;
        uint64_t seq = 1;

        auto random_volume = [&rng]() -> int64_t {
            // A 股常见整手股数（100 ~ 5000 股偏重尾）
            const uint64_t r = rng() % 100;
            if (r < 55) {
                return static_cast<int64_t>((1 + rng() % 5) * 100);
            }
            if (r < 85) {
                return static_cast<int64_t>((6 + rng() % 20) * 100);
            }
            return static_cast<int64_t>((26 + rng() % 75) * 100);
        };

        size_t continuous_start_idx = 0;

        // 若选择包含开盘集合竞价的场景，前 ~10% 生成 09:15-09:25 交叉挂单并在 09:25 撮合解交叉
        if (config_.scenario == MockScenario::AuctionAndContinuous && config_.count >= 20) {
            const size_t auction_add_budget = std::max<size_t>(4, config_.count / 12);
            for (size_t i = 0; i < auction_add_budget && events.size() < config_.count; ++i) {
                const uint64_t ts = open_auction_ns((i * 590'000ULL) / auction_add_budget);
                const Side side = (rng() % 2 == 0) ? Side::BUY : Side::SELL;
                const int64_t delta = static_cast<int64_t>(rng() % 7) - 3; // 允许买卖交叉
                const int64_t tick = std::max<int64_t>(20, mid_tick + delta);
                const int64_t vol = random_volume();
                const uint64_t oid = book.add_order(side, tick, vol);
                events.push_back(Event{
                    .timestamp = ts,
                    .seq = seq++,
                    .order_id = oid,
                    .price = tick * config_.tick_size,
                    .volume = vol,
                    .type = EventType::ADD,
                    .side = side
                });
            }

            // 09:25:00.000 集中撮合，消除所有买价 >= 卖价的交叉挂单
            const uint64_t ts_0925 = encode_hhmmssmmm_ns(9, 25, 0, 0);
            while (book.has_bids() && book.has_asks() && events.size() + 1 < config_.count) {
                const int64_t max_bid = book.best_bid_tick(mid_tick);
                const int64_t min_ask = book.best_ask_tick(mid_tick);
                if (max_bid < min_ask) {
                    break;
                }
                const size_t bi = book.find_order_at_tick(Side::BUY, max_bid);
                const size_t ai = book.find_order_at_tick(Side::SELL, min_ask);
                ActiveOrder& bo = book.at(Side::BUY, bi);
                ActiveOrder& ao = book.at(Side::SELL, ai);

                const int64_t match_vol = std::min(bo.volume, ao.volume);
                const int64_t clear_price = ((max_bid + min_ask) / 2) * config_.tick_size;

                events.push_back(Event{
                    .timestamp = ts_0925,
                    .seq = seq,
                    .order_id = bo.order_id,
                    .price = clear_price,
                    .volume = match_vol,
                    .type = EventType::EXECUTE,
                    .side = Side::BUY
                });
                events.push_back(Event{
                    .timestamp = ts_0925,
                    .seq = seq,
                    .order_id = ao.order_id,
                    .price = clear_price,
                    .volume = match_vol,
                    .type = EventType::EXECUTE,
                    .side = Side::SELL
                });
                ++seq;

                bo.volume -= match_vol;
                ao.volume -= match_vol;
                if (bo.volume == 0) {
                    book.remove_at(Side::BUY, bi);
                }
                if (ao.volume == 0) {
                    book.remove_at(Side::SELL, ai);
                }
            }
            continuous_start_idx = events.size();
        }

        // 连续竞价阶段：09:30:00.000 - 14:56:59.999
        const size_t remaining = (config_.count > continuous_start_idx) ? (config_.count - continuous_start_idx) : 0;
        const size_t target_resting = [&]() -> size_t {
            switch (config_.scenario) {
                case MockScenario::DeepBook:
                    return std::min<size_t>(50'000, std::max<size_t>(200, config_.count / 4));
                case MockScenario::HighChurn:
                    return 600;
                case MockScenario::Normal:
                case MockScenario::AuctionAndContinuous:
                    return 2'500;
            }
            return 2'500;
        }();

        const int64_t max_level_offset = (config_.scenario == MockScenario::DeepBook) ? 50 : 18;

        for (size_t i = 0; i < remaining; ++i) {
            const uint64_t offset_ms = (static_cast<uint64_t>(i) * (kContinuousTradingMs - 1ULL)) /
                                       std::max<size_t>(1, remaining);
            const uint64_t ts = continuous_session_ns(offset_ms);

            // 随机游走更新参考中间价
            if (config_.scenario == MockScenario::HighChurn) {
                if (rng() % 8 == 0) {
                    mid_tick += (rng() % 2 == 0) ? 1 : -1;
                }
            } else if (rng() % 32 == 0) {
                mid_tick += (rng() % 2 == 0) ? 1 : -1;
            }
            mid_tick = std::clamp<int64_t>(mid_tick, 200, 100'000);

            // 按场景决定 ADD / CANCEL / EXECUTE 比例
            int add_pct = 50;
            int cancel_pct = 30;
            if (book.total_active() < target_resting / 2) {
                add_pct = 82;
                cancel_pct = 10;
            } else if (book.total_active() > target_resting * 2) {
                add_pct = 32;
                cancel_pct = (config_.scenario == MockScenario::HighChurn) ? 52 : 43;
            } else if (config_.scenario == MockScenario::HighChurn) {
                add_pct = 45;
                cancel_pct = 40;
            } else if (config_.scenario == MockScenario::DeepBook) {
                add_pct = 55;
                cancel_pct = 27;
            }

            const int roll = static_cast<int>(rng() % 100);
            const bool can_remove = book.has_bids() || book.has_asks();

            if (!can_remove || roll < add_pct) {
                // ADD：严格保证连续竞价下买一 < 卖一（不制造人工交叉盘口）
                Side side = (rng() % 2 == 0) ? Side::BUY : Side::SELL;
                const int64_t bb = book.best_bid_tick(mid_tick);
                const int64_t ba = book.best_ask_tick(mid_tick);

                // 极端情况下若价位贴到底部无法再挂买单，则切为卖单
                if (side == Side::BUY && ba <= 25) {
                    side = Side::SELL;
                }

                // 偏重盘口前几档生成价格
                const int64_t depth_bias = static_cast<int64_t>(
                    (rng() % 100 < 70) ? (rng() % 5) : (rng() % static_cast<uint64_t>(max_level_offset))
                );

                int64_t tick = mid_tick;
                if (side == Side::BUY) {
                    const int64_t upper_bound = ba - 1;
                    int64_t anchor = std::min(bb, upper_bound);
                    if (ba - bb > 2 && rng() % 5 == 0) {
                        anchor = bb + 1; // 偶尔改善买一价
                    }
                    tick = std::max<int64_t>(20, std::min(upper_bound, anchor - depth_bias));
                } else {
                    const int64_t lower_bound = bb + 1;
                    int64_t anchor = std::max(ba, lower_bound);
                    if (ba - bb > 2 && rng() % 5 == 0) {
                        anchor = ba - 1; // 偶尔改善卖一价
                    }
                    tick = std::max(lower_bound, anchor + depth_bias);
                }

                const int64_t vol = random_volume();
                const uint64_t oid = book.add_order(side, tick, vol);
                events.push_back(Event{
                    .timestamp = ts,
                    .seq = seq++,
                    .order_id = oid,
                    .price = tick * config_.tick_size,
                    .volume = vol,
                    .type = EventType::ADD,
                    .side = side
                });
            } else if (roll < add_pct + cancel_pct) {
                // CANCEL：整单撤单（与 A 股语义一致）
                Side side = (rng() % 2 == 0) ? Side::BUY : Side::SELL;
                if (side == Side::BUY && !book.has_bids()) {
                    side = Side::SELL;
                } else if (side == Side::SELL && !book.has_asks()) {
                    side = Side::BUY;
                }

                ActiveOrder order{};
                if (config_.scenario == MockScenario::HighChurn) {
                    const size_t idx = book.pick_far_index(side, mid_tick, rng);
                    order = book.at(side, idx);
                    book.remove_at(side, idx);
                } else {
                    order = book.pop_random(side, rng);
                }

                events.push_back(Event{
                    .timestamp = ts,
                    .seq = seq++,
                    .order_id = order.order_id,
                    .price = order.price_tick * config_.tick_size,
                    .volume = order.volume,
                    .type = EventType::CANCEL,
                    .side = side
                });
            } else {
                // EXECUTE：偏向靠近最优档位的挂单发生部分或全部成交
                Side side = (rng() % 2 == 0) ? Side::BUY : Side::SELL;
                if (side == Side::BUY && !book.has_bids()) {
                    side = Side::SELL;
                } else if (side == Side::SELL && !book.has_asks()) {
                    side = Side::BUY;
                }

                const int64_t target_tick = (side == Side::BUY)
                    ? book.best_bid_tick(mid_tick)
                    : book.best_ask_tick(mid_tick);
                const size_t idx = book.pick_near_bbo_index(side, target_tick, rng);
                ActiveOrder& order = book.at(side, idx);

                int64_t exec_vol = order.volume;
                if (order.volume > 100 && rng() % 100 < 40) {
                    // 40% 概率发生部分成交（100 股整数倍），保留剩余量在簿上
                    const int64_t lots = order.volume / 100;
                    const int64_t part_lots = 1 + static_cast<int64_t>(rng() % static_cast<uint64_t>(lots - 1));
                    exec_vol = part_lots * 100;
                }

                const uint64_t oid = order.order_id;
                const int64_t exec_price = order.price_tick * config_.tick_size;
                order.volume -= exec_vol;
                if (order.volume == 0) {
                    book.remove_at(side, idx);
                }

                events.push_back(Event{
                    .timestamp = ts,
                    .seq = seq++,
                    .order_id = oid,
                    .price = exec_price,
                    .volume = exec_vol,
                    .type = EventType::EXECUTE,
                    .side = side
                });
            }
        }

        return events;
    }

    CsvEventSource::CsvEventSource(std::string file_path)
        : file_path_(std::move(file_path)) {}

    DatasetMetadata CsvEventSource::metadata() const {
        return DatasetMetadata{
            .source_name = "csv:" + file_path_,
            .description = "CSV cleaned L2/L3 event stream"
        };
    }

    std::vector<Event> CsvEventSource::load() const {
        std::ifstream ifs(file_path_);
        if (!ifs.is_open()) {
            throw std::runtime_error("Failed to open CSV event file: " + file_path_);
        }

        std::vector<Event> events;
        std::string line;
        size_t line_no = 0;
        bool checked_header = false;

        std::string_view fields[7];
        while (std::getline(ifs, line)) {
            ++line_no;
            std::string_view sv = trim_sv(line);
            if (sv.empty() || sv.front() == '#') {
                continue;
            }

            size_t col = 0;
            size_t start = 0;
            bool has_extra_cols = false;
            while (col < 7) {
                const size_t comma = sv.find(',', start);
                if (comma == std::string_view::npos) {
                    fields[col++] = sv.substr(start);
                    start = sv.size();
                    break;
                }
                fields[col++] = sv.substr(start, comma - start);
                start = comma + 1;
                if (col == 7) {
                    has_extra_cols = true;
                    break;
                }
            }

            if (col != 7 || has_extra_cols) {
                throw std::runtime_error(
                    "CSV line " + std::to_string(line_no) +
                    ": expected 7 columns (timestamp,seq,order_id,price,volume,type,side)"
                );
            }

            if (!checked_header) {
                checked_header = true;
                if (looks_like_header(fields[0])) {
                    continue;
                }
            }

            events.push_back(Event{
                .timestamp = parse_int<uint64_t>(fields[0], line_no, "timestamp"),
                .seq = parse_int<uint64_t>(fields[1], line_no, "seq"),
                .order_id = parse_int<uint64_t>(fields[2], line_no, "order_id"),
                .price = parse_int<int64_t>(fields[3], line_no, "price"),
                .volume = parse_int<int64_t>(fields[4], line_no, "volume"),
                .type = parse_event_type_token(fields[5], line_no),
                .side = parse_side_token(fields[6], line_no)
            });
        }

        return events;
    }

    BinaryEventSource::BinaryEventSource(std::string file_path)
        : file_path_(std::move(file_path)) {}

    DatasetMetadata BinaryEventSource::metadata() const {
        return DatasetMetadata{
            .source_name = "bin:" + file_path_,
            .description = "Binary 48-byte BinaryEventRecord stream"
        };
    }

    std::vector<Event> BinaryEventSource::load() const {
        std::ifstream ifs(file_path_, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) {
            throw std::runtime_error("Failed to open binary event file: " + file_path_);
        }

        const std::streamsize file_size = ifs.tellg();
        if (file_size < 0) {
            throw std::runtime_error("Failed to determine binary file size: " + file_path_);
        }
        if (static_cast<size_t>(file_size) % sizeof(BinaryEventRecord) != 0) {
            throw std::runtime_error(
                "Binary file size is not a multiple of 48 bytes (" + std::to_string(file_size) + " bytes): " +
                file_path_
            );
        }

        const size_t count = static_cast<size_t>(file_size) / sizeof(BinaryEventRecord);
        std::vector<BinaryEventRecord> records(count);
        ifs.seekg(0, std::ios::beg);
        if (count > 0 && !ifs.read(reinterpret_cast<char*>(records.data()), file_size)) {
            throw std::runtime_error("Failed to read binary event file: " + file_path_);
        }

        std::vector<Event> events;
        events.reserve(count);
        for (const auto& rec : records) {
            events.push_back(Event{
                .timestamp = rec.timestamp,
                .seq = rec.seq,
                .order_id = rec.order_id,
                .price = rec.price,
                .volume = rec.volume,
                .type = static_cast<EventType>(rec.type),
                .side = static_cast<Side>(rec.side)
            });
        }
        return events;
    }

    std::unique_ptr<IEventSource> create_file_event_source(
        const std::string& path,
        std::string_view format
    ) {
        std::string fmt = to_lower_copy(format);
        if (fmt == "auto") {
            const std::string ext = to_lower_copy(std::filesystem::path(path).extension().string());
            if (ext == ".csv" || ext == ".txt") {
                fmt = "csv";
            } else if (ext == ".bin" || ext == ".dat") {
                fmt = "bin";
            } else {
                throw std::invalid_argument(
                    "Cannot auto-detect format for '" + path + "'; please specify --format csv or --format bin"
                );
            }
        }

        if (fmt == "csv") {
            return std::make_unique<CsvEventSource>(path);
        }
        if (fmt == "bin" || fmt == "binary") {
            return std::make_unique<BinaryEventSource>(path);
        }
        throw std::invalid_argument("Unsupported --format: " + std::string(format));
    }

} // namespace orderflow_engine::bench
