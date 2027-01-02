#pragma once
#include <cstdint>

// A blocked epoll reader retains only the wakeup counters. Retaining the
// endpoint itself would hide the last close from its peer.
struct EventSource {
    uint64_t revision = 0, readEdge = 0, writeEdge = 0;
    void readable() { readEdge = ++revision; }
    void writable() { writeEdge = ++revision; }
};
