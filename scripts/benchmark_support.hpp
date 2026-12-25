#pragma once

#include <filesystem>
#include <string>
#include <vector>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>
#include <unistd.h>

namespace bench {
using Clock = std::chrono::steady_clock;

struct Scratch {
    std::filesystem::path path;
    Scratch() {
        auto name = (std::filesystem::temp_directory_path() / "kiln-bench-XXXXXX").string();
        if (!::mkdtemp(name.data())) throw std::runtime_error("cannot create benchmark directory");
        path = name;
    }
    ~Scratch() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

inline double micros(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

template<class Operation>
void measure(const std::string& name, std::size_t n, Operation operation) {
    std::vector<double> samples;
    samples.reserve(n);
    const auto start = Clock::now();
    for (std::size_t i = 0; i < n; ++i) {
        const auto t = Clock::now();
        operation(i);
        samples.push_back(micros(t));
    }
    const auto elapsed = micros(start);
    std::sort(samples.begin(), samples.end());
    std::cout << name << ',' << n << ',' << n * 1e6 / elapsed << ','
              << samples[(n - 1) / 2] << ',' << samples[(99 * n - 1) / 100] << '\n';
}
} // namespace bench
