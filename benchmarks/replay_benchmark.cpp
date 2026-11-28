#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "event_source.h"
#include "orderflow_engine/order_book.h"
#include "orderflow_engine/types.h"

namespace {

    using Clock = std::chrono::steady_clock;
    using orderflow_engine::Event;
    using orderflow_engine::EventType;
    using orderflow_engine::OrderBook;
    using orderflow_engine::bench::IEventSource;
    using orderflow_engine::bench::MockConfig;
    using orderflow_engine::bench::MockEventSource;

    struct BenchmarkOptions {
        std::string input_path;
        std::string input_format = "auto";
        orderflow_engine::bench::MockScenario scenario = orderflow_engine::bench::MockScenario::Normal;
        size_t count = 1'000'000;
        uint64_t seed = 42;
        size_t runs = 5;
        size_t warmup = 1;
        size_t batch_size = 64;
    };

    struct EventStats {
        size_t total = 0;
        size_t add = 0;
        size_t cancel = 0;
        size_t execute = 0;
        size_t modify = 0;
    };

    struct BookSummary {
        bool is_good = false;
        bool in_batch_auction = false;
        int64_t ob_state = 0;
        size_t order_count = 0;
        size_t bid_levels = 0;
        size_t ask_levels = 0;
        std::optional<int64_t> best_bid;
        std::optional<int64_t> best_ask;
    };

    void print_usage(const char* prog) {
        std::cout
            << "Usage: " << prog << " [options]\n\n"
            << "Mock data options (default when --input is omitted):\n"
            << "  --scenario <name>     normal | deep | churn | auction (default: normal)\n"
            << "  --count <N>           number of mock events (default: 1000000)\n"
            << "  --seed <S>            RNG seed for mock generator (default: 42)\n\n"
            << "Real data options:\n"
            << "  --input <path>        load real events from .csv or .bin file\n"
            << "  --format <fmt>        auto | csv | bin (default: auto)\n\n"
            << "Benchmark options:\n"
            << "  --warmup <W>          untimed warmup passes (default: 1)\n"
            << "  --runs <R>            timed throughput passes (default: 5)\n"
            << "  --batch-size <B>      events per latency sample, 0 to skip (default: 64)\n"
            << "  -h, --help            show this help message\n";
    }

    size_t parse_size_arg(const char* value, const char* flag) {
        try {
            size_t pos = 0;
            const unsigned long long v = std::stoull(value, &pos, 10);
            if (value[pos] != '\0') {
                throw std::invalid_argument("trailing characters");
            }
            return static_cast<size_t>(v);
        } catch (const std::exception&) {
            throw std::invalid_argument(std::string("Invalid integer for ") + flag + ": " + value);
        }
    }

    uint64_t parse_u64_arg(const char* value, const char* flag) {
        try {
            size_t pos = 0;
            const unsigned long long v = std::stoull(value, &pos, 10);
            if (value[pos] != '\0') {
                throw std::invalid_argument("trailing characters");
            }
            return static_cast<uint64_t>(v);
        } catch (const std::exception&) {
            throw std::invalid_argument(std::string("Invalid uint64 for ") + flag + ": " + value);
        }
    }

    BenchmarkOptions parse_args(int argc, char** argv) {
        BenchmarkOptions opts;
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            auto need_value = [&](const char* flag) -> const char* {
                if (i + 1 >= argc) {
                    throw std::invalid_argument(std::string("Missing value for ") + flag);
                }
                return argv[++i];
            };

            if (arg == "-h" || arg == "--help") {
                print_usage(argv[0]);
                std::exit(0);
            } else if (arg == "--scenario") {
                opts.scenario = orderflow_engine::bench::parse_scenario(need_value("--scenario"));
            } else if (arg == "--count") {
                opts.count = parse_size_arg(need_value("--count"), "--count");
            } else if (arg == "--seed") {
                opts.seed = parse_u64_arg(need_value("--seed"), "--seed");
            } else if (arg == "--runs") {
                opts.runs = parse_size_arg(need_value("--runs"), "--runs");
            } else if (arg == "--warmup") {
                opts.warmup = parse_size_arg(need_value("--warmup"), "--warmup");
            } else if (arg == "--batch-size") {
                opts.batch_size = parse_size_arg(need_value("--batch-size"), "--batch-size");
            } else if (arg == "--input") {
                opts.input_path = need_value("--input");
            } else if (arg == "--format") {
                opts.input_format = need_value("--format");
            } else {
                throw std::invalid_argument("Unknown argument: " + std::string(arg));
            }
        }
        if (opts.runs == 0) {
            throw std::invalid_argument("--runs must be >= 1");
        }
        return opts;
    }

    EventStats compute_stats(const std::vector<Event>& events) {
        EventStats s;
        s.total = events.size();
        for (const auto& ev : events) {
            switch (ev.type) {
                case EventType::ADD:
                    ++s.add;
                    break;
                case EventType::CANCEL:
                    ++s.cancel;
                    break;
                case EventType::EXECUTE:
                    ++s.execute;
                    break;
                case EventType::MODIFY:
                    ++s.modify;
                    break;
            }
        }
        return s;
    }

    BookSummary summarize_book(const OrderBook& book) {
        return BookSummary{
            .is_good = book.is_good(),
            .in_batch_auction = book.in_batch_auction(),
            .ob_state = book.ob_state(),
            .order_count = book.order_count(),
            .bid_levels = book.bid_level_count(),
            .ask_levels = book.ask_level_count(),
            .best_bid = book.best_bid(),
            .best_ask = book.best_ask()
        };
    }

    // 防止 -O3 死代码消除：消费盘口最终状态并写入 volatile sink
    int64_t observe_book(const OrderBook& book) {
        int64_t acc = static_cast<int64_t>(book.order_count()) ^
                      (static_cast<int64_t>(book.bid_level_count()) << 16) ^
                      (static_cast<int64_t>(book.ask_level_count()) << 32);
        if (auto bb = book.best_bid()) {
            acc ^= *bb;
        }
        if (auto ba = book.best_ask()) {
            acc ^= (*ba * 3);
        }
        if (!book.is_good()) {
            acc ^= 0x5555'5555LL;
        }
        return acc;
    }

    double percentile_sorted(const std::vector<double>& sorted, double p) {
        if (sorted.empty()) {
            return 0.0;
        }
        const double idx = p * static_cast<double>(sorted.size() - 1);
        const size_t lo = static_cast<size_t>(idx);
        const size_t hi = std::min(lo + 1, sorted.size() - 1);
        const double frac = idx - static_cast<double>(lo);
        return sorted[lo] + (sorted[hi] - sorted[lo]) * frac;
    }

} // namespace

int main(int argc, char** argv) {
    try {
        const BenchmarkOptions opts = parse_args(argc, argv);

        std::unique_ptr<IEventSource> source;
        if (!opts.input_path.empty()) {
            source = orderflow_engine::bench::create_file_event_source(opts.input_path, opts.input_format);
        } else {
            MockConfig mock_cfg;
            mock_cfg.scenario = opts.scenario;
            mock_cfg.count = opts.count;
            mock_cfg.seed = opts.seed;
            source = std::make_unique<MockEventSource>(mock_cfg);
        }

        const auto meta = source->metadata();

        // 1. 数据准备与加载（完全在计时窗口外）
        const auto load_t0 = Clock::now();
        const std::vector<Event> events = source->load();
        const auto load_t1 = Clock::now();
        const double load_ms = std::chrono::duration<double, std::milli>(load_t1 - load_t0).count();

        if (events.empty()) {
            std::cerr << "Error: loaded 0 events from " << meta.source_name << "\n";
            return 1;
        }

        const EventStats stats = compute_stats(events);

        std::cout << "============================================================\n";
        std::cout << "Orderflow_engine Replay Benchmark\n";
        std::cout << "============================================================\n";
#ifndef NDEBUG
        std::cout << "[WARNING] Built without NDEBUG (likely Debug mode, no -O3).\n"
                  << "          Results are NOT representative of Release performance.\n\n";
#endif
        std::cout << "Source      : " << meta.source_name << "\n";
        std::cout << "Description : " << meta.description << "\n";
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "Load time   : " << load_ms << " ms\n";
        std::cout << "Events      : " << stats.total
                  << " (ADD=" << stats.add
                  << ", CANCEL=" << stats.cancel
                  << ", EXECUTE=" << stats.execute
                  << ", MODIFY=" << stats.modify << ")\n";
        std::cout << "Config      : warmup=" << opts.warmup
                  << ", runs=" << opts.runs
                  << ", batch_size=" << opts.batch_size << "\n\n";

        volatile int64_t anti_dce_sink = 0;

        // 2. 预热阶段（不计时）
        for (size_t w = 0; w < opts.warmup; ++w) {
            OrderBook warmup_book;
            for (const auto& ev : events) {
                warmup_book.apply(ev);
            }
            anti_dce_sink ^= observe_book(warmup_book);
        }

        // 3. 纯吞吐量计时（循环内不调用任何时钟函数，零计时底噪）
        std::vector<double> run_ms_list;
        run_ms_list.reserve(opts.runs);
        BookSummary final_summary;

        for (size_t r = 0; r < opts.runs; ++r) {
            OrderBook book;
            const auto t0 = Clock::now();
            for (const auto& ev : events) {
                book.apply(ev);
            }
            const auto t1 = Clock::now();

            anti_dce_sink ^= observe_book(book);
            const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            run_ms_list.push_back(elapsed_ms);

            if (r + 1 == opts.runs) {
                final_summary = summarize_book(book);
            }
        }

        std::vector<double> sorted_ms = run_ms_list;
        std::sort(sorted_ms.begin(), sorted_ms.end());
        const double min_ms = sorted_ms.front();
        const double median_ms = sorted_ms[sorted_ms.size() / 2];
        const double max_ms = sorted_ms.back();

        const double total_events = static_cast<double>(events.size());
        const double median_mps = (total_events / (median_ms / 1000.0)) / 1e6;
        const double best_mps = (total_events / (min_ms / 1000.0)) / 1e6;
        const double median_ns_per_event = (median_ms * 1e6) / total_events;

        std::cout << "[Throughput Results]\n";
        for (size_t r = 0; r < run_ms_list.size(); ++r) {
            const double mps = (total_events / (run_ms_list[r] / 1000.0)) / 1e6;
            const double ns_ev = (run_ms_list[r] * 1e6) / total_events;
            std::cout << "  Run " << (r + 1) << ": "
                      << std::setw(8) << run_ms_list[r] << " ms  |  "
                      << std::setw(6) << mps << " M events/s  |  "
                      << std::setw(7) << ns_ev << " ns/event\n";
        }
        std::cout << "  Median : " << median_ms << " ms  |  "
                  << median_mps << " M events/s  |  "
                  << median_ns_per_event << " ns/event\n";
        std::cout << "  Best   : " << min_ms << " ms  |  "
                  << best_mps << " M events/s\n";
        std::cout << "  Worst  : " << max_ms << " ms\n\n";

        // 4. 分批尾部延迟采样（单独一轮，避免污染上面的纯吞吐指标）
        if (opts.batch_size > 0 && events.size() >= opts.batch_size) {
            const size_t num_batches = events.size() / opts.batch_size;
            std::vector<double> batch_ns_per_event;
            batch_ns_per_event.reserve(num_batches);

            OrderBook hist_book;
            size_t idx = 0;
            for (size_t b = 0; b < num_batches; ++b) {
                const auto bt0 = Clock::now();
                for (size_t k = 0; k < opts.batch_size; ++k, ++idx) {
                    hist_book.apply(events[idx]);
                }
                const auto bt1 = Clock::now();
                const double dt_ns = static_cast<double>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(bt1 - bt0).count()
                );
                batch_ns_per_event.push_back(dt_ns / static_cast<double>(opts.batch_size));
            }
            for (; idx < events.size(); ++idx) {
                hist_book.apply(events[idx]);
            }
            anti_dce_sink ^= observe_book(hist_book);

            std::sort(batch_ns_per_event.begin(), batch_ns_per_event.end());
            std::cout << "[Amortized Latency Distribution (batch=" << opts.batch_size << " events)]\n";
            std::cout << "  P50    : " << percentile_sorted(batch_ns_per_event, 0.50) << " ns/event\n";
            std::cout << "  P90    : " << percentile_sorted(batch_ns_per_event, 0.90) << " ns/event\n";
            std::cout << "  P99    : " << percentile_sorted(batch_ns_per_event, 0.99) << " ns/event\n";
            std::cout << "  P99.9  : " << percentile_sorted(batch_ns_per_event, 0.999) << " ns/event\n";
            std::cout << "  Max    : " << batch_ns_per_event.back() << " ns/event\n\n";
        }

        // 5. 回放结束后的盘口健康度与终态摘要
        std::cout << "[Final OrderBook State]\n";
        std::cout << "  is_good          : " << (final_summary.is_good ? "true" : "false") << "\n";
        std::cout << "  in_batch_auction : " << (final_summary.in_batch_auction ? "true" : "false") << "\n";
        std::cout << "  ob_state         : " << final_summary.ob_state << "\n";
        std::cout << "  active_orders    : " << final_summary.order_count << "\n";
        std::cout << "  levels (bid/ask) : " << final_summary.bid_levels << " / " << final_summary.ask_levels << "\n";
        std::cout << "  best_bid         : "
                  << (final_summary.best_bid ? std::to_string(*final_summary.best_bid) : "none") << "\n";
        std::cout << "  best_ask         : "
                  << (final_summary.best_ask ? std::to_string(*final_summary.best_ask) : "none") << "\n";
        std::cout << "  sink_guard       : " << anti_dce_sink << "\n";

        if (!final_summary.is_good) {
            std::cerr << "\n[ERROR] OrderBook flagged is_good() == false during replay!\n";
            return 2;
        }
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }
}
