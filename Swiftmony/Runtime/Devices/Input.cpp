#include "../Kernel/Process.hpp"
#include "Display.hpp"
#include "Input.hpp"
#include <utility>

namespace {
constexpr int absX = 0, absY = 1, slot = 47, posX = 53, posY = 54, tracking = 57;
constexpr int touchKey = 330;
constexpr const char *names[] = {"Swiftmony Touchscreen", "Swiftmony Buttons", "Swiftmony Keyboard",
                                 "Swiftmony Mouse"};
constexpr const char *capabilities[] = {
    "PROP=2\nEV=b\nKEY=400 0 0 0 0 0\nABS=260800000000003\n",
    "PROP=0\nEV=3\nKEY=100040000000 1e000000000000 0\n",
    "PROP=0\nEV=100003\nKEY=6080ffffffffffff fffffffffffffffe\n",
    "PROP=0\nEV=7\nKEY=1f0000 0 0 0 0\nREL=1943\n",
};
int keyDevice(int key) {
    if (key >= 0x110)
        return 3;
    return ((key >= 113 && key <= 116) || key == 158 || key == 172) ? 1 : 2;
}
} // namespace

// USB HID usage page 0x07 (UIKey.keyCode) to Linux EV_KEY. Preserve
// physical key positions so the guest IME handles layout and modifiers.
uint16_t sm_keyboard_code(uint16_t usage) {
    static constexpr u8 keyboard[] = {
        30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50, // A-M
        49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44, // N-Z
        2, 3, 4, 5, 6, 7, 8, 9, 10, 11, // 1-0
        28, 1, 14, 15, 57, 12, 13, 26, 27, 43, 43, 39, 40, 41, 51, 52, 53, 58,
        59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88, // F1-F12
        99, 70, 119, 110, 102, 104, 111, 107, 109, 106, 105, 108, 103,
        69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71, 72, 73, 82, 83, 86,
    };
    static constexpr u8 modifiers[] = {29, 42, 56, 125, 97, 54, 100, 126};
    if (usage >= 4 && usage < 4 + std::size(keyboard))
        return keyboard[usage - 4];
    return usage >= 0xe0 && usage <= 0xe7 ? modifiers[usage - 0xe0] : 0;
}

uint16_t sm_keyboard_character(uint8_t c, bool *shift) {
    // The guest's keyboard layout is US. Compose Pinyin in its active IME.
    *shift = c >= 'A' && c <= 'Z';
    if (*shift || (c >= 'a' && c <= 'z'))
        return sm_keyboard_code(4 + c - (*shift ? 'A' : 'a'));
    if (c == '\r')
        c = '\n';
    // HID usages 0x1e–0x38 include two positions for the backslash key.
    constexpr std::string_view plain = "1234567890\n\x1b\b\t -=[]\\\\;'\x60,./";
    constexpr std::string_view upper = "!@#$%^&*()     _+{}||:\"~<>?";
    auto i = plain.find(c);
    if (i == plain.npos) {
        i = upper.find(c);
        *shift = i != upper.npos;
    }
    return i == plain.npos ? 0 : sm_keyboard_code(0x1e + i);
}

void sm_device_type(SMDevice *device, const char *text) {
    if (!text) {
        device->enqueue({SMDevice::Input::Text, 0, false});
        return;
    }
    // Publish one UIKit insertion with a single wakeup.
    std::lock_guard guard(device->lock);
    for (; *text; ++text) {
        bool shift;
        if (auto code = sm_keyboard_character(*text, &shift))
            device->events.push_back({SMDevice::Input::Text, code, shift});
    }
    if (!device->events.empty()) {
        device->inputReady = true;
        device->inputChanged.notify_one();
    }
}

void Scratch::inputDevices() {
    for (auto path :
         {"/dev/input", "/sys/devices/virtual/input", "/sys/class/input", "/sys/dev", "/sys/dev/char"})
        nodes[path] = makeNode(S_IFDIR | 0755);
    inputDevice(0);
    inputDevice(1);
    putText("/sys/devices/virtual/input/input0/size",
            std::to_string(SMDevice::mode.width) + " " + std::to_string(SMDevice::mode.height) + "\n");
}

void Scratch::inputDevice(int i) {
    auto suffix = std::to_string(i), minor = std::to_string(64 + i);
    auto path = "/sys/devices/virtual/input/input" + suffix, event = path + "/event" + suffix;
    nodes["/dev/input/event" + suffix] = makeNode(S_IFCHR | 0660);
    nodes[path] = makeNode(S_IFDIR | 0755);
    nodes[event] = makeNode(S_IFDIR | 0755);
    putText(path + "/name", std::string(names[i]) + "\n");
    putText(path + "/uevent",
            "PRODUCT=6/1/" + std::to_string(std::max(i, 1)) + "/1\nNAME=\"" + names[i] +
                "\"\nPHYS=\"swiftmony/input" + suffix + "\"\n" + capabilities[i],
            S_IFREG | 0644);
    putText(event + "/uevent", "MAJOR=13\nMINOR=" + minor + "\nDEVNAME=input/event" + suffix + "\n",
            S_IFREG | 0644);
    putText(event + "/dev", "13:" + minor + "\n");
    // libinput resolves the relative sysfs links returned by readlink(2).
    putText("/sys/class/input/input" + suffix, "../.." + path.substr(4), S_IFLNK | 0777);
    putText("/sys/class/input/event" + suffix, "../.." + event.substr(4), S_IFLNK | 0777);
    putText("/sys/dev/char/13:" + minor, "../.." + event.substr(4), S_IFLNK | 0777);
    putText(path + "/subsystem", "../../../../class/input", S_IFLNK | 0777);
    putText(event + "/subsystem", "../../../../../class/input", S_IFLNK | 0777);
    putText(event + "/device", "..", S_IFLNK | 0777);
}

// UIKit can deliver text before the guest handles the device notification.
// Prepend those transitions to the next batch, preserving their order and
// letting the reader select its event clock before we timestamp them.
void Kernel::keyboardOpened() {
    auto &d = *device;
    auto keys = std::exchange(d.openingKeys, std::nullopt);
    if (keys)
        d.textAt = now() + 400'000'000; // allow the guest IME to switch input modes
    if (keys && !keys->empty()) {
        std::lock_guard guard(d.lock);
        d.events.insert(d.events.begin(), keys->begin(), keys->end());
        d.inputReady = true;
    }
}

// Each evdev open has its own stream. A dup or a transferred FD retains that stream.
void Kernel::deliverInput() {
    auto &d = *device;
    std::deque<SMDevice::Input> items;
    std::optional<SMDevice::Battery> battery;
    {
        std::lock_guard guard(d.lock);
        items.swap(d.events);
        battery.swap(d.battery);
        d.inputReady = false;
    }
    // Flush the last position before a release, a second finger or a key.
    // A newer sample of the same contact can replace it directly.
    if (d.pendingMove) {
        if (items.empty() || items.front().kind != SMDevice::Input::Touch ||
            !items.front().down || items.front().code != d.pendingMove->code)
            items.push_front(*d.pendingMove);
        d.pendingMove.reset();
    }
    auto &root = *tasks.begin()->second;
    auto &fs = *root.scratch;
    auto connect = [&](int index, bool attached) {
        auto id = std::to_string(index);
        auto node = "/dev/input/event" + id;
        if (attached == fs.nodes.contains(node))
            return;
        auto path = "/sys/devices/virtual/input/input" + id;
        auto event = path + "/event" + id + "/uevent";
        if (attached) {
            if (index == 2)
                d.openingKeys.emplace();
            fs.inputDevice(index);
            fs.emitUevent(path + "/uevent", "add");
            fs.emitUevent(event, "add");
            root.notify(node, S_IFCHR, 0x100);
            return;
        }
        fs.emitUevent(event, "remove");
        fs.emitUevent(path + "/uevent", "remove");
        root.notify(node, S_IFCHR, 0x200);
        for (auto &weak : inputs)
            if (auto input = weak.lock(); input && input->index == index) {
                input->disconnected = true;
                ++input->activity->revision;
            }
        if (index == 2) {
            d.openingKeys.reset();
            d.typing.clear();
        }
        if (index == 3)
            d.wheelX = d.wheelY = 0;
        for (int k = 1; k < (int)d.pressed.size(); ++k)
            if (keyDevice(k) == index)
                d.pressed.reset(k);
        fs.nodes.erase(node);
        fs.nodes.erase("/sys/class/input/input" + id);
        fs.nodes.erase("/sys/class/input/event" + id);
        fs.nodes.erase("/sys/dev/char/13:" + std::to_string(64 + index));
        fs.nodes.erase(path);
        fs.nodes.erase(fs.nodes.lower_bound(path + "/"), fs.nodes.lower_bound(path + "0"));
    };
    if (battery)
        fs.setBattery(battery->percent, battery->charging, battery->plugged);
    std::erase_if(inputs, [](auto &stream) { return stream.expired(); });
    using Input = SMDevice::Input;
    while (!items.empty() || d.textDeadline() <= now()) {
        // UIKit can submit a whole word at once. Pace the synthetic strokes
        // on guest time while physical keys and touch remain immediate.
        if (items.empty()) {
            auto [code, shift] = d.typing.front();
            d.typing.pop_front();
            if (d.pressed.test(code))
                continue;
            shift = shift && !d.pressed.test(42);
            if (shift)
                items.push_back({Input::Key, 42, true});
            items.push_back({Input::Key, code, true});
            items.push_back({Input::Key, code, false});
            if (shift)
                items.push_back({Input::Key, 42, false});
            // Allow two refreshes for the IME to consume a stroke, including
            // the transition from deleting text to composing a new word.
            d.textAt = now() + 34'000'000;
        }
        auto item = items.front();
        items.pop_front();
        if (item.kind == SMDevice::Input::Connection) {
            connect(item.code, item.down);
            continue;
        }
        bool key = item.kind == Input::Key || item.kind == Input::Text;
        const int index = item.kind == Input::Touch ? 0 : key ? keyDevice(item.code) : 3;
        if ((index == 2 && !fs.nodes.contains("/dev/input/event2")) ||
            (index == 3 && !fs.nodes.contains("/dev/input/event3")))
            continue;
        if (index == 2 && d.openingKeys) {
            d.openingKeys->push_back(item);
            continue;
        }
        if (item.kind == Input::Text) {
            if (item.code)
                d.typing.push_back({item.code, item.down});
            else
                d.typing.clear();
            continue;
        }
        bool start = false;
        int horizontal = 0, vertical = 0;
        if (item.kind == Input::Key) {
            d.pressed.set(item.code, item.down);
        } else if (item.kind == Input::Scroll) {
            // Accumulate partial detents once per device, independent of the
            // number of evdev readers. Legacy clients still receive REL_WHEEL.
            auto detents = [](int &remainder, int delta) {
                auto value = (s64)remainder + delta;
                remainder = (int)(value % 120);
                return (int)(value / 120);
            };
            horizontal = detents(d.wheelX, item.x);
            vertical = detents(d.wheelY, item.y);
        } else if (item.kind == Input::Touch) {
            auto &contact = d.contacts[item.code];
            start = contact.id < 0;
            if (start && !item.down)
                continue;
            // One host refresh can span only a fraction of a guest refresh.
            // Keep the newest single-finger move until the next guest scan.
            if (item.down && (start ? !d.touching : d.touching == 1)) {
                if (!start && items.empty() && now() < d.moveAt) {
                    d.pendingMove = item;
                    continue;
                }
                d.moveAt = now() + 1'000'000'000 / SMDevice::mode.frequency;
            }
            d.currentSlot = item.code;
            if (start) {
                contact.id = d.nextContact = (d.nextContact + 1) & 65535;
                if (!d.touching)
                    d.primarySlot = item.code;
                ++d.touching;
            }
            if (!item.down) {
                --d.touching;
                contact.id = -1;
                if (d.touching && item.code == d.primarySlot) {
                    auto next = std::find_if(d.contacts.begin(), d.contacts.end(), [](auto &c) { return c.id >= 0; });
                    d.primarySlot = (int)(next - d.contacts.begin());
                }
            } else {
                contact.x = item.x;
                contact.y = item.y;
            }
        }
        auto tick = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        displayPriorityUntil = tick + 600'000'000;
        interactionUntil = tick + 2'000'000'000;
        interactionElapsed = elapsed + 1'200'000'000;
        launchUntil = 0;
        for (auto &stream : inputs) {
            auto input = stream.lock();
            if (!input || input->disconnected || input->index != index)
                continue;
            auto stamp = clock(input->clock);
            auto send = [&](u16 type, u16 code, int value) {
                input->queue.push_back({stamp / 1000000000, stamp / 1000 % 1000000, type, code, value});
            };
            if (input->queue.size() > 1024) {
                input->queue.clear();
                send(0, 3, 0);
            }
            if (item.kind == Input::Key)
                send(1, item.code, item.down);
            else if (item.kind == Input::Motion) {
                if (item.x)
                    send(2, 0, item.x);
                if (item.y)
                    send(2, 1, item.y);
            } else if (item.kind == Input::Scroll) {
                if (horizontal)
                    send(2, 6, horizontal);
                if (vertical)
                    send(2, 8, vertical);
                if (item.x)
                    send(2, 12, item.x);
                if (item.y)
                    send(2, 11, item.y);
            } else {
                if ((start && d.touching == 1) || (!item.down && !d.touching))
                    send(1, touchKey, item.down);
                send(3, slot, item.code);
                if (start || !item.down)
                    send(3, tracking, d.contacts[item.code].id);
                if (item.down) {
                    send(3, posX, item.x);
                    send(3, posY, item.y);
                }
                if (d.touching) {
                    send(3, absX, d.contacts[d.primarySlot].x);
                    send(3, absY, d.contacts[d.primarySlot].y);
                }
            }
            send(0, 0, 0);
            // Each SYN_REPORT wakes evdev readers, even with unread events.
            input->activity->readable();
        }
    }
    ++revision;
}

s64 Process::inputCall(Descriptor &d) {
    auto x = cpu.x;
    auto &stream = *d.input;
    if (stream.disconnected)
        return -19;
    if (x[8] == 63) {
        if (d.flags & 1)
            return -9;
        auto &q = stream.queue;
        constexpr auto size = sizeof(InputStream::Event);
        if (x[2] < size)
            return -22;
        if (q.empty())
            return d.flags & 0x800 ? -11 : waitForIO(d);
        auto n = std::min<u64>(q.size(), x[2] / size);
        group->handlesInputOrDisplay = true;
        for (size_t i = 0; i < n; ++i) {
            put(x[1] + size * i, &q.front(), size);
            q.pop_front();
        }
        return n * size;
    }
    auto &s = *kernel->device;
    bool touch = stream.index == 0, keyboard = stream.index == 2, mouse = stream.index == 3;
    u32 op = x[1] & 255, length = (x[1] >> 16) & 0x3fff;
    std::array<u32, 32> bits{};
    auto bit = [&](int k) { bits[k / 32] |= 1u << (k % 32); };
    auto copy = [&](const void *p, size_t n, bool variable = false) -> s64 {
        auto used = std::min<size_t>(length, n);
        put(x[2], p, used);
        return variable ? used : 0;
    };
    auto axisValue = [&](u32 axis, int index) {
        const auto &c = s.contacts[axis == absX || axis == absY ? s.primarySlot : index];
        if (axis == absX || axis == posX)
            return c.x;
        if (axis == absY || axis == posY)
            return c.y;
        return axis == tracking ? c.id : s.currentSlot;
    };
    if (touch && op >= 0x40 && op < 0x80) {
        auto a = op - 0x40;
        int max = a == absX || a == posX   ? s.mode.width - 1
                  : a == absY || a == posY ? s.mode.height - 1
                  : a == tracking          ? 65535
                  : a == slot              ? SMMaxTouches - 1
                                           : -1;
        if (max < 0)
            return -22;
        int axes[] = {axisValue(a, s.currentSlot), 0, max, 0, 0, a == slot || a == tracking ? 0 : 13};
        return copy(axes, sizeof axes);
    }
    switch (op) {
    case 1:
        bits[0] = 0x10001;
        return copy(bits.data(), 4);
    case 2: {
        u16 id[] = {6, 1, u16(std::max(stream.index, 1)), 1};
        return copy(id, sizeof id);
    }
    case 3:
        if (!keyboard)
            return -22;
        bits[0] = 250;
        bits[1] = 33;
        return copy(bits.data(), 8);
    case 6:
    case 7: {
        std::string name = op == 6 ? names[stream.index] : "swiftmony/input" + std::to_string(stream.index);
        return copy(name.c_str(), name.size() + 1, true);
    }
    case 8:
        return -2;
    case 9:
        if (touch)
            bit(1);
        break;
    case 10: {
        if (!touch || length < 4)
            return -22;
        auto code = get<u32>(x[2]);
        if (code != posX && code != posY && code != tracking)
            return -22;
        int slots[SMMaxTouches];
        for (int i = 0; i < SMMaxTouches; ++i)
            slots[i] = axisValue(code, i);
        put(x[2] + 4, slots, std::min<size_t>(sizeof slots, (length - 4) & ~3u));
        return 0;
    }
    case 0x18:
        if (touch && s.touching)
            bit(touchKey);
        if (!touch)
            for (int k = 1; k < (int)s.pressed.size(); ++k)
                if (keyDevice(k) == stream.index && s.pressed.test(k))
                    bit(k);
        break;
    case 0x19:
    case 0x1a:
    case 0x1b:
        break;
    case 0x20:
        bit(0);
        bit(1);
        if (touch)
            bit(3);
        if (keyboard)
            bit(20);
        if (mouse)
            bit(2);
        break;
    case 0x21:
        if (touch)
            bit(touchKey);
        else if (keyboard) {
            for (int k = 1; k <= 111; ++k)
                bit(k);
            bit(119);
            bit(125);
            bit(126);
        } else if (mouse) {
            for (int k = 0x110; k <= 0x114; ++k)
                bit(k);
        } else
            for (int k : {113, 114, 115, 116, 158, 172})
                bit(k);
        break;
    case 0x22:
        if (mouse)
            for (int axis : {0, 1, 6, 8, 11, 12})
                bit(axis);
        break;
    case 0x23:
        if (touch)
            for (int a : {absX, absY, slot, posX, posY, tracking})
                bit(a);
        break;
    case 0x90:
        return 0;
    case 0xa0:
        stream.clock = get<int>(x[2]);
        return 0;
    default:
        if (op < 0x20 || op >= 0x40)
            return -22;
    }
    return copy(bits.data(), op == 0x21 || op == 0x18 ? 96 : 8, true);
}
