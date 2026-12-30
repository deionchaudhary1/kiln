#include "kiln/store.hpp"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error(std::string("check failed: ") + #condition + " at line " + std::to_string(__LINE__)); } while (false)

struct Temp {
    fs::path root;
    Temp() {
        std::string pattern = (fs::temp_directory_path() / "kiln-test-XXXXXX").string();
        auto* result = ::mkdtemp(pattern.data());
        if (!result) throw std::runtime_error("mkdtemp failed");
        root = result;
    }
    ~Temp() { std::error_code ignored; fs::remove_all(root, ignored); }
    fs::path db() const { return root / "db"; }
};

void throws(const std::function<void()>& operation, const std::string& contains) {
    try { operation(); } catch (const std::exception& error) {
        CHECK(std::string(error.what()).find(contains) != std::string::npos);
        return;
    }
    throw std::runtime_error("expected exception containing " + contains);
}

std::string bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write_bytes(const fs::path& path, const std::string& data) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!output) throw std::runtime_error("test fixture write failed");
}

void mutations_and_reopen() {
    Temp temp;
    {
        kiln::Store store(temp.db());
        CHECK(!store.get("missing"));
        CHECK(!store.erase("missing"));
        store.put("name", "first");
        store.put("name", "second");
        store.put("empty", "");
        store.put("deleted", "old");
        CHECK(store.erase("deleted"));
        CHECK(store.get("name") == "second");
        CHECK(store.get("empty") == "");
        CHECK(store.stats().keys == 2);
        CHECK(store.stats().records == 5);
    }
    kiln::Store reopened(temp.db());
    CHECK(reopened.get("name") == "second");
    CHECK(reopened.get("empty") == "");
    CHECK(!reopened.get("deleted"));
}

void binary_and_validation() {
    Temp temp;
    const std::string key("k\0ey", 4), value("\0\xff\n", 3);
    {
        kiln::Store store(temp.db());
        store.put(key, value);
        throws([&] { store.put("", "bad"); }, "empty");
        throws([&] { store.put("large", std::string(16 * 1024 * 1024, 'x')); }, "limit");
        CHECK(store.get(key) == value);
        CHECK(store.stats().records == 1);
    }
    kiln::Store store(temp.db());
    CHECK(store.get(key) == value);
}

void sorted_prefix() {
    Temp temp;
    kiln::Store store(temp.db());
    for (const auto& key : {"user:z", "users", "admin", "user:a"}) store.put(key, key);
    auto rows = store.scan("user:");
    CHECK(rows.size() == 2);
    CHECK(rows[0].first == "user:a");
    CHECK(rows[1].first == "user:z");
    CHECK(store.scan("zzz").empty());
    CHECK(store.scan().size() == 4);
}

void locking() {
    Temp temp;
    {
        kiln::Store first(temp.db());
        throws([&] { kiln::Store second(temp.db()); }, "lock");
        first.put("still", "working");
    }
    kiln::Store reopened(temp.db());
    CHECK(reopened.get("still") == "working");
}

void all_truncated_tails() {
    Temp temp;
    std::uint64_t first_size;
    {
        kiln::Store store(temp.db());
        store.put("acknowledged", "safe");
        first_size = store.stats().log_bytes;
        store.put("interrupted", "a payload whose every prefix is tested");
    }
    const auto full = bytes(temp.db() / "data.log");
    // Every possible tear point in the next record, including its header.
    for (std::size_t cut = first_size; cut < full.size(); ++cut) {
        write_bytes(temp.db() / "data.log", full.substr(0, cut));
        {
            kiln::Store store(temp.db());
            CHECK(store.get("acknowledged") == "safe");
            CHECK(!store.get("interrupted"));
            CHECK(store.stats().recovered_tail_bytes == cut - first_size);
            CHECK(store.stats().log_bytes == first_size);
            store.put("after-recovery", "works");
        }
        kiln::Store reopened(temp.db());
        CHECK(reopened.get("after-recovery") == "works");
    }
}

void corrupt_records_fail_closed() {
    Temp temp;
    {
        kiln::Store store(temp.db());
        store.put("key", "value");
        store.put("later", "record");
    }
    const auto full = bytes(temp.db() / "data.log");
    // Flip each byte of a complete record: header, length, both CRCs, and payload.
    const std::size_t first_length = 16 + 5 + 3 + 5;
    for (std::size_t position = 0; position < first_length; ++position) {
        auto damaged = full;
        damaged[position] ^= 0x40;
        write_bytes(temp.db() / "data.log", damaged);
        throws([&] { kiln::Store store(temp.db()); }, "corrupt log");
        CHECK(bytes(temp.db() / "data.log") == damaged);
    }
    auto damaged = full;
    damaged.back() ^= 1;
    write_bytes(temp.db() / "data.log", damaged);
    throws([&] { kiln::Store store(temp.db()); }, "checksum");
}

void compaction_and_empty_store() {
    Temp temp;
    {
        kiln::Store store(temp.db());
        store.compact();
        CHECK(store.stats().log_bytes == 0);
        for (int i = 0; i < 25; ++i) store.put("hot", std::to_string(i));
        store.put("gone", "remove me");
        store.erase("gone");
        store.put("empty", "");
        const auto before = store.stats().log_bytes;
        // A previous compaction may have died before rename.
        write_bytes(temp.db() / "compact.tmp", "incomplete garbage");
        store.compact();
        CHECK(store.stats().log_bytes < before);
        CHECK(store.stats().log_bytes == store.stats().live_bytes);
        CHECK(store.stats().records == 2);
        CHECK(store.get("hot") == "24");
        CHECK(store.get("empty") == "");
        CHECK(!store.get("gone"));
        store.put("after", "new");
    }
    {
        kiln::Store reopened(temp.db());
        CHECK(reopened.get("hot") == "24");
        CHECK(reopened.get("after") == "new");
        CHECK(!reopened.get("gone"));
        for (const auto& row : reopened.scan()) reopened.erase(row.first);
        reopened.compact();
        CHECK(reopened.stats().log_bytes == 0);
    }
    kiln::Store empty(temp.db());
    CHECK(empty.scan().empty());
}

void corruption_while_open() {
    Temp temp;
    kiln::Store store(temp.db());
    store.put("keep", "original");
    auto damaged = bytes(temp.db() / "data.log");
    damaged.back() ^= 1;
    write_bytes(temp.db() / "data.log", damaged);
    throws([&] { store.get("keep"); }, "checksum");
    throws([&] { store.scan(); }, "checksum");
    throws([&] { store.compact(); }, "checksum");
    CHECK(bytes(temp.db() / "data.log") == damaged);
}

void randomized_reference_model() {
    Temp temp;
    std::map<std::string, std::string> model;
    std::mt19937 random(1729);
    for (int epoch = 0; epoch < 6; ++epoch) {
        kiln::Store store(temp.db());
        for (int i = 0; i < 100; ++i) {
            const auto key = "key:" + std::to_string(random() % 25);
            switch (random() % 4) {
            case 0: case 1: {
                const auto value = std::to_string(random());
                store.put(key, value); model[key] = value; break;
            }
            case 2: CHECK(store.erase(key) == (model.erase(key) != 0)); break;
            default: {
                const auto value = store.get(key), expected = model.find(key) == model.end()
                    ? std::optional<std::string>{} : std::optional<std::string>{model.at(key)};
                CHECK(value == expected); break;
            }
            }
        }
        if (epoch % 2 == 0) store.compact();
        const std::vector<std::pair<std::string, std::string>> expected(model.begin(), model.end());
        CHECK(store.scan() == expected);
    }
}

void threaded_mutations_and_compaction() {
    Temp temp;
    std::atomic<bool> failed{false};
    {
        kiln::Store store(temp.db());
        std::vector<std::thread> writers;
        for (int writer = 0; writer < 4; ++writer) writers.emplace_back([&, writer] {
            try {
                for (int i = 0; i < 20; ++i) {
                    const auto key = std::to_string(writer) + ":" + std::to_string(i);
                    store.put(key, key);
                    if (store.get(key) != key) failed = true;
                    if (i % 7 == 0) store.compact();
                }
            } catch (...) { failed = true; }
        });
        for (auto& writer : writers) writer.join();
        CHECK(!failed);
        CHECK(store.stats().keys == 80);
    }
    kiln::Store reopened(temp.db());
    CHECK(reopened.stats().keys == 80);
}

void readers_during_replacement() {
    Temp temp;
    kiln::Store store(temp.db());
    const std::string a(512, 'a'), b(2048, 'b');
    store.put("live", a);
    store.put("stable", "anchor");
    std::atomic<bool> failed{false};
    std::atomic<int> ready{0};
    std::vector<std::thread> readers;
    for (int n = 0; n < 4; ++n) readers.emplace_back([&] {
        ++ready;
        while (ready < 5) std::this_thread::yield();
        try {
            for (int i = 0; i < 500; ++i) {
                const auto value = store.get("live");
                if ((value != a && value != b) || store.stats().keys != 2) failed = true;
                const auto rows = store.scan();
                if (rows.size() != 2 || (rows[0].second != a && rows[0].second != b) ||
                    rows[1].second != "anchor") failed = true;
            }
        } catch (...) { failed = true; }
    });
    ++ready;
    while (ready < 5) std::this_thread::yield();
    try {
        for (int i = 0; i < 30; ++i) {
            store.put("live", i % 2 ? a : b);
            if (i % 3 == 0) store.compact();
        }
    } catch (...) { failed = true; }
    for (auto& thread : readers) thread.join();
    CHECK(!failed);
    CHECK(store.get("live") == a);
}

void batch_validation_and_reopen() {
    Temp temp;
    const std::string key("a\0b", 3), value("a\0c", 3);
    {
        kiln::Store store(temp.db());
        store.put("old", "before");
        const auto before = store.stats();
        throws([&] { store.put_many({}); }, "4096");
        throws([&] { store.put_many({{"old", "wrong"}, {"", "bad"}}); }, "empty");
        throws([&] { store.put_many(std::vector<std::pair<std::string, std::string>>(4097, {"k", "v"})); }, "4096");
        const std::string block(8192, 'z');
        throws([&] {
            store.put_many(std::vector<std::pair<std::string, std::string>>(2048, {"k", block}));
        }, "encoded limit");
        CHECK(store.get("old") == "before");
        CHECK(fs::file_size(temp.db() / "data.log") == before.log_bytes);
        store.put_many({{key, value}, {"old", "first"}, {"blank", ""}, {"old", "last"}});
        CHECK(store.get("old") == "last");
        CHECK(store.get(key) == value);
        CHECK(store.stats().records == 5);
    }
    {
        kiln::Store store(temp.db());
        CHECK(store.get("old") == "last");
        CHECK(store.get(key) == value);
        CHECK(store.get("blank") == "");
        CHECK(store.stats().records == 5);
        CHECK(store.erase("blank"));
        store.put_many({{"old", "next"}});
        store.compact();
        CHECK(store.stats().log_bytes == store.stats().live_bytes);
        CHECK(store.stats().records == 2);
    }
    kiln::Store reopened(temp.db());
    CHECK(!reopened.get("blank"));
    CHECK(reopened.get("old") == "next");
    CHECK(reopened.get(key) == value);
}

void check_batch_tears(bool mixed) {
    Temp temp;
    const auto log = temp.db() / "data.log";
    std::size_t base;
    {
        kiln::Store store(temp.db());
        store.put("a", "old");
        base = store.stats().log_bytes;
        if (mixed) store.write_batch({{"a", std::nullopt}, {"b", "second"}, {"c", ""}});
        else store.put_many({{"a", "new"}, {"b", "second"}, {"c", "third"}});
    }
    const auto full = bytes(log);
    CHECK(full.substr(base, 4) == (mixed ? "KLB2" : "KLB1"));
    for (std::size_t pos = base; pos < full.size(); ++pos) {
        write_bytes(log, full.substr(0, pos));
        {
            kiln::Store store(temp.db());
            CHECK(store.stats().recovered_tail_bytes == pos - base);
            CHECK(store.stats().records == 1);
            CHECK(store.get("a") == "old");
            CHECK(!store.get("b") && !store.get("c"));
        }
        CHECK(bytes(log) == full.substr(0, base));
        auto damaged = full;
        damaged[pos] ^= 1;
        write_bytes(log, damaged);
        throws([&] { kiln::Store store(temp.db()); }, "corrupt log");
        CHECK(bytes(log) == damaged);
    }
    write_bytes(log, full);
    kiln::Store store(temp.db());
    if (mixed) CHECK(!store.get("a") && store.get("b") == "second" && store.get("c") == "");
    else CHECK(store.get("a") == "new" && store.get("b") == "second" && store.get("c") == "third");
}

void mixed_reference() {
    Temp temp;
    std::map<std::string, std::string> model;
    std::mt19937 gen(579);
    for (int epoch = 0; epoch < 6; ++epoch) {
        kiln::Store store(temp.db());
        const auto verify = [&] {
            const auto rows = store.scan();
            CHECK(rows == decltype(store.scan())(model.begin(), model.end()));
        };
        verify();
        const auto size = store.stats().log_bytes;
        throws([&] { store.write_batch({{"a", std::nullopt}, {"", "bad"}}); }, "empty");
        CHECK(store.stats().log_bytes == size);
        for (int step = 0; step < 10; ++step) {
            std::vector<kiln::Mutation> edits;
            for (int i = 0; i < 64; ++i) {
                const std::string key(1, static_cast<char>(gen() % 32));
                if (gen() % 3 == 0) {
                    edits.emplace_back(key, std::nullopt);
                    model.erase(key);
                } else {
                    const auto value = gen() % 2 ? std::to_string(gen()) : "";
                    edits.emplace_back(key, value);
                    model[key] = value;
                }
            }
            store.write_batch(edits);
            verify();
        }
        if (epoch % 2) store.compact();
        verify();
    }
}

void batch_reader_visibility() {
    Temp temp;
    kiln::Store store(temp.db());
    store.put_many({{"a", "0"}, {"b", "0"}});
    std::atomic<bool> failed{false}, ready{false};
    std::thread reader([&] {
        ready = true;
        try {
            for (int i = 0; i < 1000; ++i) {
                const auto rows = store.scan();
                if (rows.size() != 2 || rows[0].second != rows[1].second ||
                    rows[1].first != (std::stoi(rows[0].second) % 2 ? "c" : "b")) failed = true;
            }
        } catch (...) { failed = true; }
    });
    while (!ready) std::this_thread::yield();
    try {
        for (int i = 1; i <= 20; ++i)
            store.write_batch({{"a", std::to_string(i)}, {i % 2 ? "b" : "c", std::nullopt},
                               {i % 2 ? "c" : "b", std::to_string(i)}});
    } catch (...) { failed = true; }
    reader.join();
    CHECK(!failed);
    CHECK(store.get("a") == "20");
}

void paged_scan() {
    Temp temp;
    const std::string binary("p\0x", 3);
    {
        kiln::Store store(temp.db());
        CHECK(store.scan_page("", 1).rows.empty());
        store.put_many({{"a", "0"}, {"p", ""}, {binary, "1"}, {"pz", "2"}, {"q", "3"}});
        for (std::size_t n = 1; n <= 5; ++n) {
            std::optional<std::string> cursor;
            decltype(store.scan()) rows;
            do {
                auto page = store.scan_page("p", n, cursor);
                CHECK(!page.rows.empty() && page.rows.size() <= n);
                CHECK(!page.next || *page.next == page.rows.back().first);
                CHECK(!cursor || *cursor < page.rows.front().first);
                rows.insert(rows.end(), page.rows.begin(), page.rows.end());
                cursor = page.next;
            } while (cursor);
            CHECK(rows == store.scan("p"));
        }
        CHECK(store.erase(binary));
        store.put("pm", "late");
        store.compact();
    }
    kiln::Store reopened(temp.db());
    const auto page = reopened.scan_page("p", 2, binary);
    CHECK(!page.next && page.rows.size() == 2 && page.rows.front().first == "pm");
    CHECK(reopened.scan_page("p", 1, "pz").rows.empty());
    const std::string large(8 * 1024 * 1024, 'x');
    reopened.put("big1", large);
    reopened.put("big2", large);
    CHECK(reopened.scan_page("big", 2).next == "big1");
    CHECK(reopened.scan_page("big", 2, "big1").rows.front().second == large);
}

int main() {
    const std::vector<std::pair<std::string, std::function<void()>>> tests{
        {"batch validation, binary values, replay and compaction", batch_validation_and_reopen},
        {"all put batch truncations and byte flips", [] { check_batch_tears(false); }},
        {"all mixed batch truncations and byte flips", [] { check_batch_tears(true); }},
        {"mixed batches against ordered reference model", mixed_reference},
        {"batch visibility during concurrent scans", batch_reader_visibility},
        {"mutations and reopen", mutations_and_reopen},
        {"binary values and validation", binary_and_validation},
        {"sorted prefix scans", sorted_prefix},
        {"bounded prefix scans across deletes, compaction and reopen", paged_scan},
        {"exclusive ownership", locking},
        {"every incomplete tail boundary", all_truncated_tails},
        {"complete corrupt records fail closed", corrupt_records_fail_closed},
        {"compaction, stale temporary file, empty store", compaction_and_empty_store},
        {"reads and compaction reject corruption while open", corruption_while_open},
        {"randomized reference model across reopen", randomized_reference_model},
        {"concurrent mutations and compaction", threaded_mutations_and_compaction},
        {"readers during overwrites and compaction", readers_during_replacement},
    };
    int failures = 0;
    for (const auto& test : tests) {
        try { test.second(); std::cout << "PASS " << test.first << '\n'; }
        catch (const std::exception& error) { ++failures; std::cerr << "FAIL " << test.first << ": " << error.what() << '\n'; }
    }
    std::cout << tests.size() - failures << '/' << tests.size() << " engine tests passed\n";
    return failures == 0 ? 0 : 1;
}
