#pragma once
#include "../Bridge.h"
#include "../../../Drivers/DisplayABI.hpp"
#include "../Filesystem/Storage.hpp"
#include <deque>
#include <atomic>
#include <mutex>
#include <optional>

struct Process;
struct Kernel;
struct SMDevice {
    static constexpr panel::Mode mode{720, 1560, 60, 0};
    std::mutex lock;
    SMState state{};
    bool network = false;
    bool audio = false;
    File::Bytes front, back;
    struct Touch {
        int x, y;
        bool down;
        uint16_t key = 0;
    };
    std::deque<Touch> events;
    struct Battery {
        uint8_t percent;
        bool charging, plugged;
    };
    std::optional<Battery> battery;
    std::atomic_bool inputReady = false;
    uint32_t power = 0;
    bool tracking = false;
    int contact = 0, lastX = 0, lastY = 0;
    bool present(Process &p, const panel::Frame &frame);
    void bootEvent(const std::string &line);
    void update(const Kernel &kernel);
};
