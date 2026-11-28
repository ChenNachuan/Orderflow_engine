#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "orderflow_engine/types.h"

namespace orderflow_engine::bench {

    enum class MockScenario {
        Normal,
        DeepBook,
        HighChurn,
        AuctionAndContinuous
    };

    struct MockConfig {
        MockScenario scenario = MockScenario::Normal;
        size_t count = 1'000'000;
        uint64_t seed = 42;
        int64_t start_mid_price = 100'000; // 10.0000 元（万分之一元整数）
        int64_t tick_size = 100;           // 0.0100 元（A 股最小价位变动）
    };

    struct DatasetMetadata {
        std::string source_name;
        std::string description;
    };

    // 统一数据源接口：所有计时工作在调用 load() 之后单独进行，避免 I/O 混入引擎耗时
    // 后续接入真实数据（如 Parquet、QDC 原始二进制或内存映射文件）只需继承此接口并实现 load()
    class IEventSource {
    public:
        virtual ~IEventSource() = default;

        [[nodiscard]] virtual DatasetMetadata metadata() const = 0;
        [[nodiscard]] virtual std::vector<Event> load() const = 0;
    };

    // 内置确定性 A 股逐笔模拟数据源
    class MockEventSource final : public IEventSource {
    public:
        explicit MockEventSource(MockConfig config = {});

        [[nodiscard]] DatasetMetadata metadata() const override;
        [[nodiscard]] std::vector<Event> load() const override;

    private:
        MockConfig config_;
    };

    // 真实数据 CSV 接口：读取 Python 清洗层导出的标准化 Event 流
    // 默认列顺序：timestamp,seq,order_id,price,volume,type,side（自动跳过首行表头）
    // type 支持数字 (1/2/3/4) 或字符串 (ADD/CANCEL/EXECUTE/MODIFY)
    // side 支持数字 (1/-1/0) 或字符串 (BUY/SELL/B/S)
    class CsvEventSource final : public IEventSource {
    public:
        explicit CsvEventSource(std::string file_path);

        [[nodiscard]] DatasetMetadata metadata() const override;
        [[nodiscard]] std::vector<Event> load() const override;

    private:
        std::string file_path_;
    };

    // 与 orderflow_engine::Event 二进制完全对齐的 48 字节记录结构（小端序）
    // Python 侧可直接通过 struct.pack('<QQQqqbb6x', ...) 或 NumPy structured dtype 零解析写出
    struct BinaryEventRecord {
        uint64_t timestamp;
        uint64_t seq;
        uint64_t order_id;
        int64_t price;
        int64_t volume;
        uint8_t type;
        int8_t side;
        uint8_t reserved[6]{};
    };
    static_assert(sizeof(BinaryEventRecord) == 48, "BinaryEventRecord must be 48 bytes");

    // 真实数据二进制接口：批量读取定长 48 字节 BinaryEventRecord 文件
    class BinaryEventSource final : public IEventSource {
    public:
        explicit BinaryEventSource(std::string file_path);

        [[nodiscard]] DatasetMetadata metadata() const override;
        [[nodiscard]] std::vector<Event> load() const override;

    private:
        std::string file_path_;
    };

    // 根据文件路径和格式标识（auto / csv / bin）创建对应数据源
    [[nodiscard]] std::unique_ptr<IEventSource> create_file_event_source(
        const std::string& path,
        std::string_view format = "auto"
    );

    [[nodiscard]] std::string_view scenario_to_string(MockScenario scenario);
    [[nodiscard]] MockScenario parse_scenario(std::string_view text);

} // namespace orderflow_engine::bench
