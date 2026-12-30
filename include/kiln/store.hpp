#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <shared_mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace kiln {

// A missing value deletes the key. An empty string stores a live value.
using Mutation = std::pair<std::string, std::optional<std::string>>;

struct ScanPage {
    std::vector<std::pair<std::string, std::string>> rows;
    // Resume strictly after this key. No snapshot is held between pages.
    std::optional<std::string> next;
};

struct Stats {
    std::uint64_t keys;
    std::uint64_t log_bytes;
    std::uint64_t live_bytes;
    std::uint64_t records;
    std::uint64_t recovered_tail_bytes;
};

// One owning process per directory. Reads can overlap. Mutations are exclusive.
class Store {
public:
    explicit Store(const std::filesystem::path& directory);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    Store(Store&&) = delete;
    Store& operator=(Store&&) = delete;

    void put(const std::string& key, const std::string& value);
    // One synchronized all-or-none group. Duplicate keys take the last value.
    void put_many(const std::vector<std::pair<std::string, std::string>>& pairs);
    void write_batch(const std::vector<Mutation>& mutations);
    std::optional<std::string> get(const std::string& key) const;
    bool erase(const std::string& key);
    std::vector<std::pair<std::string, std::string>> scan(const std::string& prefix = "") const;
    ScanPage scan_page(const std::string& prefix, std::size_t limit,
                       const std::optional<std::string>& after = std::nullopt) const;
    Stats stats() const;
    void compact();

private:
    struct Entry {
        std::uint64_t value_offset;
        std::uint32_t value_size;
        std::uint32_t record_size;
    };
    std::filesystem::path directory_;
    int lock_fd_ = -1;
    int data_fd_ = -1;
    int directory_fd_ = -1;
    std::map<std::string, Entry> index_;
    mutable std::shared_mutex mutex_;
    std::uint64_t log_bytes_ = 0;
    std::uint64_t records_ = 0;
    std::uint64_t recovered_tail_bytes_ = 0;
    bool poisoned_ = false;

    void recover();
    template<class Value>
    void commit_batch(const std::vector<std::pair<std::string, Value>>& pairs);
    void replay_record(std::uint64_t offset, const std::string& body, bool put_only);
    void persist(const std::string& bytes, std::size_t records);
    void check_healthy() const;
    Entry append(unsigned char operation, const std::string& key, const std::string& value);
    std::string read_value(const Entry& entry) const;
};

} // namespace kiln
