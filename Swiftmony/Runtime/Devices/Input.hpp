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
    bool keys = false;
    int clock = 0;
};
