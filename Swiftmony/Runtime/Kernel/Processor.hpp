#pragma once
#include <cstdint>

// A guest scheduler can multiplex several logical processors on one host
// thread. Keep the topology seen by libc and by worker pools consistent.
namespace Processor {
constexpr unsigned count = 4;
constexpr uint64_t online = (1ull << count) - 1;
inline unsigned select(int tid, uint64_t allowed) {
    unsigned preferred = unsigned(tid - 1) % count;
    return allowed & (1ull << preferred) ? preferred : __builtin_ctzll(allowed);
}
} // namespace Processor
