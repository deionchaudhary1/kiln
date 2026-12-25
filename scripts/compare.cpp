// Optional SQLite comparison. The production engine has no SQLite dependency.
#include "kiln/store.hpp"
#include "benchmark_support.hpp"

#include <memory>
#include <sqlite3.h>

namespace {
using Db = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

class SQLite {
    Db db{nullptr, sqlite3_close};
    Statement write{nullptr, sqlite3_finalize}, read{nullptr, sqlite3_finalize};

    void check(int status, int expected = SQLITE_OK) const {
        if (status != expected)
            throw std::runtime_error(db ? sqlite3_errmsg(db.get()) : sqlite3_errstr(status));
    }

    Statement prepare(const char* sql) const {
        sqlite3_stmt* ptr = nullptr;
        check(sqlite3_prepare_v2(db.get(), sql, -1, &ptr, nullptr));
        return Statement(ptr, sqlite3_finalize);
    }

    std::string scalar(const char* sql) const {
        auto statement = prepare(sql);
        check(sqlite3_step(statement.get()), SQLITE_ROW);
        const auto* value = sqlite3_column_text(statement.get(), 0);
        if (!value) throw std::runtime_error("missing SQLite setting or result");
        return reinterpret_cast<const char*>(value);
    }

    void bind(sqlite3_stmt* statement, int index, const std::string& bytes) {
        check(sqlite3_bind_blob(statement, index, bytes.data(), static_cast<int>(bytes.size()),
                                SQLITE_TRANSIENT));
    }

public:
    explicit SQLite(const std::filesystem::path& path) {
        sqlite3* handle = nullptr;
        const int status = sqlite3_open(path.c_str(), &handle);
        db.reset(handle);
        check(status);
        check(sqlite3_exec(handle,
            "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA fullfsync=ON;"
            "CREATE TABLE IF NOT EXISTS kv(k BLOB PRIMARY KEY, v BLOB NOT NULL) WITHOUT ROWID;",
            nullptr, nullptr, nullptr));
        if (scalar("PRAGMA journal_mode") != "wal" || scalar("PRAGMA synchronous") != "2" ||
            scalar("PRAGMA fullfsync") != "1" || !sqlite3_get_autocommit(handle))
            throw std::runtime_error("unexpected SQLite transaction or sync settings");
        write = prepare("INSERT INTO kv VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v");
        read = prepare("SELECT v FROM kv WHERE k=?");
    }

    void put(const std::string& key, const std::string& value) {
        bind(write.get(), 1, key);
        bind(write.get(), 2, value);
        check(sqlite3_step(write.get()), SQLITE_DONE);
        check(sqlite3_reset(write.get()));
    }

    std::optional<std::string> get(const std::string& key) {
        bind(read.get(), 1, key);
        std::optional<std::string> value;
        const int status = sqlite3_step(read.get());
        if (status == SQLITE_ROW) {
            const auto* bytes = static_cast<const char*>(sqlite3_column_blob(read.get(), 0));
            if (!bytes) throw std::runtime_error("missing SQLite payload");
            value.emplace(bytes, sqlite3_column_bytes(read.get(), 0));
        } else {
            check(status, SQLITE_DONE);
        }
        check(sqlite3_reset(read.get()));
        return value;
    }

    std::size_t count() const { return std::stoul(scalar("SELECT count(*) FROM kv")); }
};

std::size_t count(const SQLite& db) { return db.count(); }
std::size_t count(const kiln::Store& db) { return db.stats().keys; }

struct Workload {
    std::vector<std::string> keys, misses, inserts, updates;
    std::vector<std::size_t> reads, last;

    explicit Workload(std::size_t n) : last(100) {
        std::mt19937 rng(2026);
        for (std::size_t i = 0; i < n; ++i) {
            const auto id = std::to_string(10000000 + i);
            keys.push_back("key:" + id);
            misses.push_back("abs:" + id);
            inserts.push_back(id + std::string(120, 'a'));
            // Even repeated writes to the hot set change bytes on every transaction.
            updates.push_back(id + std::string(120, 'b'));
            last[i % 100] = i;
            reads.push_back(rng() % n);
        }
    }

    const std::string& expected(std::size_t i) const {
        return i < 100 ? updates[last[i]] : inserts[i];
    }
};

template<class Store>
void run(const Workload& w, std::size_t round, const char* name) {
    bench::Scratch scratch;
    const auto path = scratch.path / "db";
    const auto n = w.keys.size();
    const auto phase = [&](const char* op, auto perform) {
        std::cout << round << ',' << name << ',';
        bench::measure(op, n, perform);
    };
    {
        Store db(path);
        phase("insert", [&](auto i) { db.put(w.keys[i], w.inserts[i]); });
        phase("overwrite", [&](auto i) { db.put(w.keys[i % 100], w.updates[i]); });
        phase("get_hit", [&](auto i) {
            const auto key = w.reads[i];
            if (db.get(w.keys[key]) != w.expected(key)) throw std::runtime_error("incorrect hit");
        });
        phase("get_miss", [&](auto i) {
            if (db.get(w.misses[i])) throw std::runtime_error("unexpected hit");
        });
    }
    std::uintmax_t bytes = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(scratch.path))
        if (entry.is_regular_file()) bytes += entry.file_size();
    Store reopened(path);
    if (count(reopened) != n) throw std::runtime_error("incorrect reopened key count");
    for (std::size_t i = 0; i < n; ++i)
        if (reopened.get(w.keys[i]) != w.expected(i)) throw std::runtime_error("bad reopened value");
    std::cerr << "round=" << round << " engine=" << name << " verified=" << n
              << " closed_bytes=" << bytes << '\n';
}

std::size_t parse(const std::string& arg, std::size_t lo, std::size_t hi) {
    if (arg.empty() || arg.size() > 6 || arg.find_first_not_of("0123456789") != std::string::npos ||
        std::stoul(arg) < lo || std::stoul(arg) > hi)
        throw std::invalid_argument("expected 100-100000 keys and 1-20 rounds");
    return std::stoul(arg);
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 3) throw std::invalid_argument("usage: compare keys rounds");
        const auto rounds = parse(argv[2], 1, 20);
        const Workload workload(parse(argv[1], 100, 100000));
        std::cerr << "sqlite=" << sqlite3_libversion() << " WAL synchronous=FULL fullfsync=ON\n";
        std::cout << std::fixed << std::setprecision(3)
                  << "round,engine,operation,count,ops_per_second,p50_us,p99_us\n";
        for (std::size_t r = 1; r <= rounds; ++r) {
            if (r % 2) run<kiln::Store>(workload, r, "kiln");
            run<SQLite>(workload, r, "sqlite");
            if (!(r % 2)) run<kiln::Store>(workload, r, "kiln");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
