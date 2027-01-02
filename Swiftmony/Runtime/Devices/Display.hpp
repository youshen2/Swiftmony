#pragma once
#include "../Bridge.h"
#include "../../../Drivers/DisplayABI.hpp"
#include "../Filesystem/Storage.hpp"
#include <algorithm>
#include <deque>
#include <atomic>
#include <array>
#include <bitset>
#include <condition_variable>
#include <mutex>
#include <optional>

struct Process;
struct Kernel;
struct SMDevice {
    static constexpr panel::Mode mode{720, 1560, 60, 0};
    std::mutex lock;
    std::condition_variable inputChanged;
    SMState state{};
    bool network = false;
    bool audio = false;
    using Buffer = std::shared_ptr<File::Bytes>;
    Buffer front, staging;
    struct Input {
        enum Kind { Touch, Key, Connection, Motion, Scroll, Text } kind;
        uint16_t code;
        bool down;
        int x = 0, y = 0;
    };
    std::deque<Input> events;
    // Owned by the guest thread between keyboard hotplug and the first open.
    std::optional<std::deque<Input>> openingKeys;
    struct Stroke {
        uint16_t code;
        bool shift;
    };
    std::deque<Stroke> typing;
    uint64_t textAt = 0;
    uint64_t textDeadline() const { return typing.empty() ? UINT64_MAX : textAt; }
    void enqueue(Input item);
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
    std::optional<Input> pendingMove;
    uint64_t moveAt = 0;
    uint64_t inputDeadline() const {
        return pendingMove ? std::min(moveAt, textDeadline()) : textDeadline();
    }
    std::array<Contact, SMMaxTouches> contacts;
    int currentSlot = 0, primarySlot = 0, nextContact = 0, touching = 0;
    std::bitset<0x115> pressed;
    int wheelX = 0, wheelY = 0;
    static void prepareGraphics();
    bool present(Process &p, const panel::Frame &frame);
    void bootEvent(const std::string &line);
    void update(const Kernel &kernel, unsigned groups);
};
