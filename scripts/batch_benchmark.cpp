// Rotate order, keep data identical, and verify recovery outside the timer.
#include "kiln/store.hpp"
#include "benchmark_support.hpp"

#include <array>

namespace {
using Pairs = std::vector<std::pair<std::string, std::string>>;

void run(std::size_t round, const Pairs& input, std::size_t width) {
    bench::Scratch scratch;
    const auto path = scratch.path / "db";
    std::vector<Pairs> groups;
    for (std::size_t i = 0; i < input.size(); i += width)
        groups.emplace_back(input.begin() + i, input.begin() + std::min(i + width, input.size()));
    double elapsed;
    std::uint64_t bytes;
    {
        kiln::Store db(path);
        const auto start = bench::Clock::now();
        for (const auto& group : groups) {
            if (width == 1) db.put(group.front().first, group.front().second);
            else db.put_many(group);
        }
        elapsed = bench::micros(start);
        bytes = db.stats().log_bytes;
    }
    kiln::Store reopened(path);
    if (reopened.scan() != input || reopened.stats().records != input.size() ||
        reopened.stats().log_bytes != bytes || reopened.stats().recovered_tail_bytes)
        throw std::runtime_error("batch recovery mismatch");
    std::cout << round << ',' << width << ',' << input.size() << ',' << groups.size() << ','
              << bytes << ',' << input.size() * 1e6 / elapsed << ',' << elapsed / groups.size() << '\n';
}
} // namespace

int main() {
    try {
        Pairs input;
        for (int i = 0; i < 512; ++i) {
            const auto id = std::to_string(10000000 + i);
            input.emplace_back("key:" + id, id + std::string(120, 'a'));
        }
        std::array<std::size_t, 3> widths{1, 8, 64};
        std::cout << std::fixed << std::setprecision(2)
                  << "round,width,keys,acknowledgements,bytes,keys_per_sec,mean_us_per_call\n";
        for (std::size_t r = 1; r <= widths.size(); ++r) {
            for (auto width : widths) run(r, input, width);
            std::rotate(widths.begin(), widths.begin() + 1, widths.end());
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
