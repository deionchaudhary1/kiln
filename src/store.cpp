#include "kiln/store.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace kiln {
#ifdef KILN_TEST_CRASH
void compaction_boundary(const char* phase);
#else
static inline void compaction_boundary(const char*) noexcept {}
#endif
namespace {
constexpr std::uint32_t max_payload = 16 * 1024 * 1024;
constexpr std::size_t max_batch = 4096;
constexpr std::size_t header_size = 16;
constexpr unsigned char put_op = 1;
constexpr unsigned char delete_op = 2;

// Borrow values from either public API without copying the input batch.
const std::string* value_ptr(const std::string& value) { return &value; }
const std::string* value_ptr(const std::optional<std::string>& value) {
    return value ? &*value : nullptr;
}

[[noreturn]] void io_error(const std::string& operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

void sync_file(int fd) {
    int result;
    do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
    if (result < 0) io_error("fsync");
#ifdef __APPLE__
    // macOS fsync alone does not ask the drive to flush its volatile cache.
    do { result = ::fcntl(fd, F_FULLFSYNC); } while (result < 0 && errno == EINTR);
    if (result < 0) io_error("F_FULLFSYNC");
#endif
}

void sync_directory(int fd) {
    int result;
    do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
    if (result < 0) io_error("fsync directory");
}

void write_at(int fd, const std::string& data, std::uint64_t offset) {
    std::size_t done = 0;
    while (done < data.size()) {
        const auto count = ::pwrite(fd, data.data() + done, data.size() - done,
                                    static_cast<off_t>(offset + done));
        if (count < 0) { if (errno == EINTR) continue; io_error("pwrite"); }
        if (count == 0) throw std::runtime_error("pwrite made no progress");
        done += static_cast<std::size_t>(count);
    }
}

std::string read_at(int fd, std::size_t size, std::uint64_t offset) {
    std::string result(size, '\0');
    std::size_t done = 0;
    while (done < size) {
        const auto count = ::pread(fd, result.data() + done, size - done,
                                   static_cast<off_t>(offset + done));
        if (count < 0) { if (errno == EINTR) continue; io_error("pread"); }
        if (count == 0) throw std::runtime_error("unexpected end of log");
        done += static_cast<std::size_t>(count);
    }
    return result;
}

std::uint32_t crc32(const std::string& data) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> values{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            auto c = i;
            for (int bit = 0; bit < 8; ++bit) c = (c >> 1) ^ (0xedb88320U & (0U - (c & 1U)));
            values[i] = c;
        }
        return values;
    }();
    std::uint32_t crc = 0xffffffffU;
    for (unsigned char byte : data) crc = (crc >> 8) ^ table[(crc ^ byte) & 255U];
    return crc ^ 0xffffffffU;
}

void add_u32(std::string& data, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) data.push_back(static_cast<char>(value >> shift));
}

std::uint32_t u32(const std::string& data, std::size_t offset) {
    std::uint32_t result = 0;
    for (int i = 0; i < 4; ++i) result |= static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + i])) << (8 * i);
    return result;
}

std::string frame(std::string record, const std::string& body) {
    add_u32(record, static_cast<std::uint32_t>(body.size()));
    add_u32(record, crc32(body));
    add_u32(record, crc32(record));
    return record + body;
}

std::string encode(unsigned char operation, const std::string& key, const std::string& value) {
    if (key.empty()) throw std::invalid_argument("keys cannot be empty");
    if (key.size() > max_payload - 5 || value.size() > max_payload - 5 - key.size())
        throw std::invalid_argument("key and value exceed the 16 MiB record limit");
    std::string body(1, static_cast<char>(operation));
    add_u32(body, static_cast<std::uint32_t>(key.size()));
    body += key;
    body += value;
    return frame("KLN1", body);
}

[[noreturn]] void corrupt(std::uint64_t offset, const std::string& reason) {
    throw std::runtime_error("corrupt log at byte " + std::to_string(offset) + ": " + reason);
}
} // namespace

Store::Store(const std::filesystem::path& directory) : directory_(directory) {
    try {
        // The parent must already exist so its directory entry has a clear owner.
        const bool created = std::filesystem::create_directory(directory_);
        if (created) {
            const auto parent = directory_.parent_path().empty() ? std::filesystem::path(".") : directory_.parent_path();
            const int parent_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (parent_fd < 0) io_error("open parent directory");
            try { sync_directory(parent_fd); } catch (...) { ::close(parent_fd); throw; }
            ::close(parent_fd);
        }
        directory_fd_ = ::open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_fd_ < 0) io_error("open database directory");
        lock_fd_ = ::open((directory_ / "LOCK").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (lock_fd_ < 0) io_error("open lock file");
        if (::flock(lock_fd_, LOCK_EX | LOCK_NB) < 0) io_error("database is already open (lock)");
        data_fd_ = ::open((directory_ / "data.log").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (data_fd_ < 0) io_error("open data log");
        sync_file(data_fd_);
        sync_directory(directory_fd_);
        recover();
    } catch (...) {
        if (data_fd_ >= 0) ::close(data_fd_);
        if (lock_fd_ >= 0) ::close(lock_fd_);
        if (directory_fd_ >= 0) ::close(directory_fd_);
        throw;
    }
}

Store::~Store() {
    if (data_fd_ >= 0) ::close(data_fd_);
    if (lock_fd_ >= 0) ::close(lock_fd_);
    if (directory_fd_ >= 0) ::close(directory_fd_);
}

void Store::check_healthy() const {
    if (poisoned_) throw std::runtime_error("store requires reopening after an I/O failure; last write outcome may be unknown");
}

void Store::replay_record(std::uint64_t offset, const std::string& body, bool put_only) {
    const auto length = static_cast<std::uint32_t>(body.size());
    const auto operation = static_cast<unsigned char>(body[0]);
    const auto key_size = u32(body, 1);
    if (key_size == 0 || key_size > length - 5) corrupt(offset, "invalid key length");
    const auto key = body.substr(5, key_size);
    const auto value_size = length - 5 - key_size;
    if (operation == put_op) {
        index_[key] = Entry{offset + header_size + 5 + key_size, value_size,
                            static_cast<std::uint32_t>(header_size + length)};
    } else if (!put_only && operation == delete_op && value_size == 0) {
        index_.erase(key);
    } else { corrupt(offset, "invalid operation"); }
    ++records_;
}

void Store::recover() {
    struct stat info{};
    if (::fstat(data_fd_, &info) < 0) io_error("stat data log");
    const auto size = static_cast<std::uint64_t>(info.st_size);
    std::uint64_t offset = 0;
    while (offset < size) {
        if (size - offset < header_size) break;
        const auto header = read_at(data_fd_, header_size, offset);
        const auto magic = header.substr(0, 4);
        const bool batch = magic == "KLB1" || magic == "KLB2";
        if ((!batch && magic != "KLN1") || u32(header, 12) != crc32(header.substr(0, 12)))
            corrupt(offset, "invalid header or header checksum");
        const auto length = u32(header, 4);
        if (length < (batch ? header_size + 6 : 6) || length > max_payload) corrupt(offset, "invalid payload length");
        if (size - offset - header_size < length) break;
        const auto body = read_at(data_fd_, length, offset + header_size);
        if (crc32(body) != u32(header, 8)) corrupt(offset, "payload checksum mismatch");
        if (!batch) {
            replay_record(offset, body, false);
        } else {
            // Only inspect members after the complete outer frame passed its CRC.
            // A malformed member is corruption, never a repairable torn tail.
            std::size_t pos = 0, count = 0;
            while (pos < length) {
                const auto member = offset + header_size + pos;
                if (++count > max_batch || length - pos < header_size)
                    corrupt(member, "invalid batch member");
                const auto inner = body.substr(pos, header_size);
                if (inner.substr(0, 4) != "KLN1" || u32(inner, 12) != crc32(inner.substr(0, 12)))
                    corrupt(member, "invalid batch member header");
                pos += header_size;
                const auto n = u32(inner, 4);
                if (n < 6 || n > length - pos) corrupt(member, "invalid batch member length");
                const auto payload = body.substr(pos, n);
                if (crc32(payload) != u32(inner, 8)) corrupt(member, "batch member checksum mismatch");
                replay_record(member, payload, magic == "KLB1");
                pos += n;
            }
        }
        offset += header_size + length;
    }
    recovered_tail_bytes_ = size - offset;
    if (recovered_tail_bytes_ != 0) {
        if (::ftruncate(data_fd_, static_cast<off_t>(offset)) < 0) io_error("truncate incomplete tail");
        sync_file(data_fd_);
    }
    log_bytes_ = offset;
}

void Store::persist(const std::string& bytes, std::size_t records) {
    try {
        write_at(data_fd_, bytes, log_bytes_);
        sync_file(data_fd_);
    } catch (...) { poisoned_ = true; throw; }
    log_bytes_ += bytes.size();
    records_ += records;
}

Store::Entry Store::append(unsigned char operation, const std::string& key, const std::string& value) {
    const auto record = encode(operation, key, value);
    const Entry entry{log_bytes_ + header_size + 5 + key.size(), static_cast<std::uint32_t>(value.size()),
                      static_cast<std::uint32_t>(record.size())};
    persist(record, 1);
    return entry;
}

void Store::put_many(const std::vector<std::pair<std::string, std::string>>& pairs) {
    commit_batch(pairs);
}

void Store::write_batch(const std::vector<Mutation>& mutations) {
    commit_batch(mutations);
}

template<class Value>
void Store::commit_batch(const std::vector<std::pair<std::string, Value>>& pairs) {
    std::unique_lock guard(mutex_);
    check_healthy();
    if (pairs.empty() || pairs.size() > max_batch)
        throw std::invalid_argument("batch requires 1 to 4096 pairs");
    std::string body;
    std::vector<Entry> entries;
    entries.reserve(pairs.size());
    bool has_delete = false;
    for (const auto& [key, item] : pairs) {
        const auto* value = value_ptr(item);
        if (!value) has_delete = true;
        const auto record = value ? encode(put_op, key, *value) : encode(delete_op, key, "");
        if (record.size() > max_payload - body.size())
            throw std::invalid_argument("batch exceeds the 16 MiB encoded limit");
        const auto offset = log_bytes_ + header_size + body.size();
        entries.push_back({offset + header_size + 5 + key.size(), value ? static_cast<std::uint32_t>(value->size()) : 0U,
                           static_cast<std::uint32_t>(record.size())});
        body += record;
    }
    persist(frame(has_delete ? "KLB2" : "KLB1", body), pairs.size());
    try {
        for (std::size_t i = 0; i < pairs.size(); ++i) {
            const auto& [key, item] = pairs[i];
            if (value_ptr(item)) index_[key] = entries[i];
            else index_.erase(key);
        }
    } catch (...) { poisoned_ = true; throw; }
}

void Store::put(const std::string& key, const std::string& value) {
    std::unique_lock guard(mutex_);
    check_healthy();
    const auto entry = append(put_op, key, value);
    try { index_[key] = entry; } catch (...) { poisoned_ = true; throw; }
}

std::string Store::read_value(const Entry& entry) const {
    const auto offset = entry.value_offset + entry.value_size - entry.record_size;
    const auto record = read_at(data_fd_, entry.record_size, offset);
    const auto header = record.substr(0, header_size);
    if (header.substr(0, 4) != "KLN1" || u32(header, 12) != crc32(header.substr(0, 12)))
        corrupt(offset, "invalid header or header checksum");
    const auto body = record.substr(header_size);
    if (u32(header, 4) != body.size() || crc32(body) != u32(header, 8))
        corrupt(offset, "payload checksum mismatch");
    return body.substr(body.size() - entry.value_size);
}

std::optional<std::string> Store::get(const std::string& key) const {
    std::shared_lock guard(mutex_);
    check_healthy();
    const auto found = index_.find(key);
    if (found == index_.end()) return std::nullopt;
    return read_value(found->second);
}

bool Store::erase(const std::string& key) {
    std::unique_lock guard(mutex_);
    check_healthy();
    const auto found = index_.find(key);
    if (found == index_.end()) return false;
    append(delete_op, key, "");
    index_.erase(found);
    return true;
}

std::vector<std::pair<std::string, std::string>> Store::scan(const std::string& prefix) const {
    std::shared_lock guard(mutex_);
    check_healthy();
    std::vector<std::pair<std::string, std::string>> rows;
    for (auto it = index_.lower_bound(prefix); it != index_.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it)
        rows.emplace_back(it->first, read_value(it->second));
    return rows;
}

ScanPage Store::scan_page(const std::string& prefix, std::size_t limit,
                          const std::optional<std::string>& after) const {
    if (!limit || limit > 4096) throw std::invalid_argument("page limit must be 1 to 4096");
    if (after && after->compare(0, prefix.size(), prefix) != 0)
        throw std::invalid_argument("cursor must start with the requested prefix");
    std::shared_lock guard(mutex_);
    check_healthy();
    ScanPage page;
    std::size_t remaining = max_payload; // Every valid key/value pair fits an empty page.
    auto it = after ? index_.upper_bound(*after) : index_.lower_bound(prefix);
    for (; it != index_.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it) {
        const auto bytes = it->first.size() + it->second.value_size;
        if (page.rows.size() == limit || bytes > remaining) {
            page.next = page.rows.back().first;
            break;
        }
        page.rows.emplace_back(it->first, read_value(it->second));
        remaining -= bytes;
    }
    return page;
}

Stats Store::stats() const {
    std::shared_lock guard(mutex_);
    check_healthy();
    std::uint64_t live = 0;
    for (const auto& item : index_) live += item.second.record_size;
    return Stats{index_.size(), log_bytes_, live, records_, recovered_tail_bytes_};
}

void Store::compact() {
    std::unique_lock guard(mutex_);
    check_healthy();
    const auto temporary = directory_ / "compact.tmp";
    int next_fd = ::open(temporary.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (next_fd < 0) io_error("open compaction file");
    std::map<std::string, Entry> next_index;
    std::uint64_t offset = 0;
    bool renamed = false;
    try {
        compaction_boundary("open");
        for (const auto& item : index_) {
            const auto value = read_value(item.second);
            const auto record = encode(put_op, item.first, value);
            write_at(next_fd, record, offset);
            if (offset == 0) compaction_boundary("first-record");
            next_index.emplace(item.first, Entry{offset + header_size + 5 + item.first.size(),
                               static_cast<std::uint32_t>(value.size()), static_cast<std::uint32_t>(record.size())});
            offset += record.size();
        }
        compaction_boundary("before-file-sync");
        sync_file(next_fd);
        compaction_boundary("before-rename");
        if (::rename(temporary.c_str(), (directory_ / "data.log").c_str()) < 0) io_error("rename compacted log");
        renamed = true;
        compaction_boundary("after-rename");
        // Switch descriptors before directory sync: the pathname now names the new file.
        ::close(data_fd_);
        data_fd_ = next_fd;
        next_fd = -1;
        index_.swap(next_index);
        log_bytes_ = offset;
        records_ = index_.size();
        compaction_boundary("before-directory-sync");
        sync_directory(directory_fd_);
        compaction_boundary("after-directory-sync");
    } catch (...) {
        if (next_fd >= 0) ::close(next_fd);
        if (renamed) poisoned_ = true;
        // An interrupted temporary file is ignored by recovery and overwritten next time.
        throw;
    }
}

} // namespace kiln
