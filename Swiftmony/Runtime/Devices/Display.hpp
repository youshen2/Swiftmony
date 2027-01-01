#pragma once
#include "../Bridge.h"
#include "../../../Drivers/DisplayABI.hpp"
#include "../Filesystem/Storage.hpp"
#include <deque>
#include <atomic>
#include <array>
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
        uint8_t slot = 0;
    };
    std::deque<Touch> events;
    struct Battery {
        uint8_t percent;
        bool charging, plugged;
    };
    std::optional<Battery> battery;
    std::atomic_bool inputReady = false;
    uint32_t power = 0;
    struct Contact {
        int id = -1, x = 0, y = 0;
    };
    std::array<Contact, SMMaxTouches> contacts;
    int currentSlot = 0, primarySlot = 0, nextContact = 0, touching = 0;
    bool present(Process &p, const panel::Frame &frame);
    void bootEvent(const std::string &line);
    void update(const Kernel &kernel);
};
