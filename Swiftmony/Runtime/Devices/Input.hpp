#pragma once
#include "../Kernel/EventSource.hpp"
#include <memory>
#include <deque>

struct InputStream {
    struct Event {
        uint64_t seconds, micros;
        uint16_t type, code;
        int32_t value;
    };
    static_assert(sizeof(Event) == 24);
    std::deque<Event> queue;
    std::shared_ptr<EventSource> activity = std::make_shared<EventSource>();
    int index = 0;
    bool disconnected = false;
    int clock = 0;
};
