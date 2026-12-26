CXX ?= c++
CPPFLAGS := -Iinclude
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -Werror -O2 -pthread

.PHONY: all test sanitize demo clean
all: build/kiln

build:
	mkdir -p build

build/kiln: src/store.cpp src/main.cpp include/kiln/store.hpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/store.cpp src/main.cpp -o $@

build/store_tests: src/store.cpp tests/store_test.cpp include/kiln/store.hpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/store.cpp tests/store_test.cpp -o $@

build/crash_cli: src/store.cpp src/main.cpp tests/crash_hook.cpp include/kiln/store.hpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -DKILN_TEST_CRASH src/store.cpp src/main.cpp tests/crash_hook.cpp -o $@

.PHONY: crash-test
crash-test: build/kiln build/crash_cli
	python3 tests/crash_test.py --rounds 2100

test: build/kiln build/store_tests build/crash_cli
	./build/store_tests
	python3 tests/cli_test.py ./build/kiln
	python3 tests/crash_test.py

sanitize: | build
	$(CXX) $(CPPFLAGS) -std=c++17 -Wall -Wextra -Wpedantic -Werror -O1 -g -pthread -fsanitize=address,undefined -fno-omit-frame-pointer src/store.cpp tests/store_test.cpp -o build/store_tests_sanitized
	./build/store_tests_sanitized

demo: build/kiln
	python3 scripts/demo.py ./build/kiln

clean:
	rm -rf build

.PHONY: benchmark
KEYS ?= 1000
build/benchmark: src/store.cpp scripts/benchmark.cpp scripts/benchmark_support.hpp include/kiln/store.hpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/store.cpp scripts/benchmark.cpp -o $@

benchmark: build/benchmark
	./build/benchmark $(KEYS)

.PHONY: compare
ROUNDS ?= 2
build/compare: src/store.cpp scripts/compare.cpp scripts/benchmark_support.hpp include/kiln/store.hpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/store.cpp scripts/compare.cpp -lsqlite3 -o $@

compare: build/compare
	./build/compare $(KEYS) $(ROUNDS)

.PHONY: compare-test
compare-test: build/compare
	python3 tests/compare_test.py

.PHONY: batch-benchmark
build/batch_benchmark: src/store.cpp scripts/batch_benchmark.cpp scripts/benchmark_support.hpp include/kiln/store.hpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/store.cpp scripts/batch_benchmark.cpp -o $@

batch-benchmark: build/batch_benchmark
	./build/batch_benchmark
