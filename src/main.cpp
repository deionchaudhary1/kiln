#include "kiln/store.hpp"

#include <cctype>
#include <charconv>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace {
void usage() {
    std::cout << "Kiln — a local log-structured key-value store\n\n"
              << "Usage: kiln --db DIRECTORY COMMAND [ARGUMENTS]\n\n"
              << "  put KEY VALUE   Persist a value (empty values allowed)\n"
              << "  put-many KEY VALUE [KEY VALUE ...]   Persist one atomic batch\n"
              << "  batch (put KEY VALUE | delete KEY)...   Commit in order with one sync\n"
              << "  get KEY         Print a value; exit 2 if missing\n"
              << "  delete KEY      Persist a deletion; exit 2 if missing\n"
              << "  scan [PREFIX]   Print sorted, quoted key/value pairs\n"
              << "  scan-page LIMIT [PREFIX [AFTER]]   Read 1-4096 rows, up to 16 MiB\n"
              << "  stats           Show log size and reclaimable bytes\n"
              << "  compact         Rewrite only live records\n"
              << "  shell           Read commands, with quoted arguments, until quit or EOF\n";
}

int execute(kiln::Store& store, const std::vector<std::string>& args) {
    if (args.empty()) return 0;
    const auto& command = args[0];
    if (command == "put" && args.size() == 3) {
        store.put(args[1], args[2]); std::cout << "OK\n";
    } else if (command == "put-many" && args.size() >= 3 && args.size() % 2 == 1) {
        std::vector<std::pair<std::string, std::string>> pairs;
        for (std::size_t i = 1; i < args.size(); i += 2) pairs.emplace_back(args[i], args[i+1]);
        store.put_many(pairs);
        std::cout << "OK\n";
    } else if (command == "batch") {
        std::vector<kiln::Mutation> changes;
        for (std::size_t i = 1; i < args.size();) {
            if (args[i] == "put" && args.size() - i >= 3) {
                changes.emplace_back(args[i+1], args[i+2]);
                i += 3;
            } else if (args[i] == "delete" && args.size() - i >= 2) {
                changes.emplace_back(args[i+1], std::nullopt);
                i += 2;
            } else {
                throw std::invalid_argument("expected put KEY VALUE or delete KEY in batch");
            }
        }
        store.write_batch(changes);
        std::cout << "OK\n";
    } else if (command == "get" && args.size() == 2) {
        const auto value = store.get(args[1]);
        if (!value) { std::cout << "NOT FOUND\n"; return 2; }
        std::cout << *value << '\n';
    } else if (command == "delete" && args.size() == 2) {
        if (!store.erase(args[1])) { std::cout << "NOT FOUND\n"; return 2; }
        std::cout << "OK\n";
    } else if (command == "scan" && args.size() <= 2) {
        for (const auto& item : store.scan(args.size() == 2 ? args[1] : ""))
            std::cout << std::quoted(item.first) << ' ' << std::quoted(item.second) << '\n';
    } else if (command == "scan-page" && args.size() >= 2 && args.size() <= 4) {
        std::size_t limit = 0;
        const auto end = args[1].data() + args[1].size();
        const auto parsed = std::from_chars(args[1].data(), end, limit);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            throw std::invalid_argument("expected an integer page limit");
        const auto page = store.scan_page(args.size() >= 3 ? args[2] : "", limit,
            args.size() == 4 ? std::optional<std::string>(args[3]) : std::nullopt);
        for (const auto& item : page.rows)
            std::cout << std::quoted(item.first) << ' ' << std::quoted(item.second) << '\n';
        if (page.next) std::cout << "NEXT " << std::quoted(*page.next) << '\n';
    } else if (command == "stats" && args.size() == 1) {
        const auto stats = store.stats();
        std::cout << "keys: " << stats.keys << "\nrecords: " << stats.records
                  << "\nlog_bytes: " << stats.log_bytes << "\nlive_bytes: " << stats.live_bytes
                  << "\nreclaimable_bytes: " << stats.log_bytes - stats.live_bytes
                  << "\nrecovered_tail_bytes: " << stats.recovered_tail_bytes << '\n';
    } else if (command == "compact" && args.size() == 1) {
        store.compact(); std::cout << "OK\n";
    } else { throw std::invalid_argument("unknown command or wrong argument count; use --help"); }
    return 0;
}

std::vector<std::string> parse(const std::string& line) {
    std::istringstream input(line);
    std::vector<std::string> args;
    while (input >> std::ws && !input.eof()) {
        std::string arg;
        if (!(input >> std::quoted(arg))) throw std::invalid_argument("unterminated quoted argument");
        if (input.peek() != EOF && !std::isspace(static_cast<unsigned char>(input.peek())))
            throw std::invalid_argument("arguments must be separated by whitespace");
        args.push_back(std::move(arg));
    }
    return args;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--help") { usage(); return 0; }
        if (argc < 4 || std::string(argv[1]) != "--db") { usage(); return 1; }
        const std::vector<std::string> args(argv + 3, argv + argc);
        kiln::Store store(argv[2]);
        if (args == std::vector<std::string>{"shell"}) {
            const bool interactive = ::isatty(STDIN_FILENO);
            std::string line;
            while (true) {
                if (interactive) std::cout << "kiln> " << std::flush;
                if (!std::getline(std::cin, line)) break;
                try {
                    const auto tokens = parse(line);
                    if (tokens == std::vector<std::string>{"quit"} || tokens == std::vector<std::string>{"exit"}) break;
                    execute(store, tokens);
                } catch (const std::exception& error) { std::cerr << "error: " << error.what() << '\n'; }
                std::cout << std::flush;
                std::cerr << std::flush;
            }
            return 0;
        }
        return execute(store, args);
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
}
