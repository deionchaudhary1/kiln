// Each run creates its own store. Every measured put uses the production sync path.
#include "kiln/store.hpp"

#include "benchmark_support.hpp"

using namespace bench;

int main(int argc, char** argv) {
    try {
        const std::string arg = argc == 2 ? argv[1] : "1000";
        if (argc > 2 || arg.empty() || arg.size() > 7 ||
            arg.find_first_not_of("0123456789") != std::string::npos ||
            std::stoul(arg) < 100 || std::stoul(arg) > 1000000)
            throw std::invalid_argument("usage: benchmark [keys from 100 to 1000000]");
        const auto count = std::stoul(arg);
        Scratch scratch;
        const auto directory = scratch.path / "db";
        const std::string original(128, 'a'), updated(128, 'b');
        std::vector<std::string> keys, misses;
        std::vector<std::size_t> reads;
        std::mt19937 rng(2026);
        for (std::size_t i = 0; i < count; ++i) {
            auto id = std::to_string(10000000 + i);
            keys.push_back("key:" + id);
            misses.push_back("abs:" + id);
            reads.push_back(rng() % count);
        }
        std::cout << std::fixed << std::setprecision(2)
                  << "operation,count,ops_per_second,p50_us,p99_us\n";
        {
            kiln::Store store(directory);
            measure("insert", count, [&](auto i) { store.put(keys[i], original); });
            measure("overwrite", count, [&](auto i) { store.put(keys[i % 100], updated); });
            measure("get_hit", count, [&](auto i) {
                auto j = reads[i];
                if (store.get(keys[j]) != (j < 100 ? updated : original))
                    throw std::runtime_error("bad read");
            });
            measure("get_miss", count, [&](auto i) {
                if (store.get(misses[i])) throw std::runtime_error("unexpected hit");
            });
        }
        auto start = Clock::now();
        kiln::Store reopened(directory);
        const auto reopen_us = micros(start);
        const auto before = reopened.stats();
        start = Clock::now();
        reopened.compact();
        const auto compact_us = micros(start);
        const auto after = reopened.stats();
        if (before.keys != count || before.records != count * 2 ||
            after.records != count || after.log_bytes != before.live_bytes)
            throw std::runtime_error("unexpected record counts or sizes");
        for (std::size_t i = 0; i < count; ++i) {
            if (reopened.get(keys[i]) != (i < 100 ? updated : original))
                throw std::runtime_error("incorrect compacted value");
        }
        std::cerr << "reopen_us=" << reopen_us << " compact_us=" << compact_us
                  << " before_bytes=" << before.log_bytes << " after_bytes=" << after.log_bytes << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
