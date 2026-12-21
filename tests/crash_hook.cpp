// Linked only into the instrumented integration-test executable.
#include <csignal>
#include <cstdlib>
#include <cstring>

namespace kiln {
void compaction_boundary(const char* phase) {
    const auto* target = std::getenv("KILN_TEST_CRASH");
    if (target && std::strcmp(phase, target) == 0) std::raise(SIGKILL);
}
} // namespace kiln
