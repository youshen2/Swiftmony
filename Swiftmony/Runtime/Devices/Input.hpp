#pragma once
#include <cstdint>
#include <deque>

struct InputStream {
    struct Event {
        uint64_t seconds, micros;
        uint16_t type, code;
        int32_t value;
    };
    static_assert(sizeof(Event) == 24);
    std::deque<Event> queue;
    uint64_t reports = 0;
    int index = 0;
    bool disconnected = false;
    int clock = 0;
};
