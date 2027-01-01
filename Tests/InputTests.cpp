#include "Guest.hpp"
#include "Devices/Input.hpp"

static std::vector<InputStream::Event> events(Guest &g, int fd) {
    using Event = InputStream::Event;
    auto bytes = Guest::call(g.p, 63, fd, Guest::buffer, pageSize);
    assert(bytes > 0 && bytes % sizeof(Event) == 0);
    std::vector<Event> result;
    for (s64 offset = 0; offset < bytes; offset += sizeof(Event))
        result.push_back(g.p.get<Event>(Guest::buffer + offset));
    return result;
}

static void contacts(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr auto addr = Guest::buffer;
    int fd = Guest::call(p, 56, -100, g.text("/dev/input/event0"), 0x800);
    int other = Guest::call(p, 56, -100, addr, 0x800);
    assert(fd >= 0 && other > fd);
    assert(Guest::call(p, 29, fd, 0x8018456f, addr) == 0);
    assert(p.get<int>(addr + 8) == SMMaxTouches - 1);
    auto slots = [&] {
        int tracking = 57;
        p.put(addr, &tracking, 4);
        assert(Guest::call(p, 29, fd, 0x802c450a, addr) == 0);
        return p.get<std::array<int, SMMaxTouches>>(addr + 4);
    };

    sm_device_touch(&g.device, 0.25f, 0.2f, true);
    sm_device_contact(&g.device, 3, 0.75f, 0.4f, true);
    g.kernel.deliverInput();
    auto first = slots();
    assert(first[0] >= 0 && first[1] == -1 && first[3] >= 0 && first[0] != first[3]);
    assert(Guest::call(p, 29, fd, 0x80184540, addr) == 0);
    assert(p.get<int>(addr) == (SMDevice::mode.width - 1) / 4);
    sm_device_touch(&g.device, 0, 0, false);
    sm_device_contact(&g.device, 3, 0.5f, 0.5f, true);
    g.kernel.deliverInput();
    auto second = slots();
    assert(second[0] == -1 && second[3] == first[3]);
    assert(Guest::call(p, 29, fd, 0x80184540, addr) == 0);
    assert(p.get<int>(addr) == (SMDevice::mode.width - 1) / 2);
    sm_device_contact(&g.device, 3, 0, 0, false);
    g.kernel.deliverInput();
    assert(slots()[3] == -1);
    for (auto reader : {fd, other}) {
        std::vector<int> pressed;
        int frames = 0;
        for (auto e : events(g, reader)) {
            if (e.type == 1 && e.code == 330)
                pressed.push_back(e.value);
            if (!e.type && !e.code)
                ++frames;
        }
        assert(frames == 5 && pressed == std::vector<int>({1, 0}));
    }
}

static void keyboard(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr auto addr = Guest::buffer;
    auto watch = Guest::call(p, 26, 0x800);
    assert(Guest::call(p, 27, watch, g.text("/dev/input"), 0x300) > 0);
    auto open = [&] { return (int)Guest::call(p, 56, -100, g.text("/dev/input/event2"), 0x800); };
    assert(open() == -2);
    sm_device_keyboard(&g.device, true);
    g.kernel.deliverInput();
    assert(Guest::call(p, 63, watch, addr, 32) == 32);
    assert(p.get<int>(addr + 4) == 0x100 && p.stringAt(addr + 16) == "event2");
    auto fd = open();
    int buttons = Guest::call(p, 56, -100, g.text("/dev/input/event1"), 0x800);
    assert(fd >= 0 && buttons >= 0);
    sm_device_key(&g.device, sm_keyboard_code(0xe1), true);
    sm_device_key(&g.device, sm_keyboard_code(4), true);
    sm_device_key(&g.device, sm_keyboard_code(4), false);
    assert(sm_keyboard_code(0x4f) == 106 && sm_keyboard_code(0x58) == 96);
    assert(sm_keyboard_code(0xffff) == 0);
    bool shift = false;
    assert(sm_keyboard_character('W', &shift) == 17 && shift);
    assert(sm_keyboard_character('a', &shift) == 30 && !shift);
    assert(sm_keyboard_character('@', &shift) == 3 && shift);
    assert(sm_keyboard_character('?', &shift) == 53 && shift);
    assert(sm_keyboard_character('\n', &shift) == 28 && !shift);
    for (int c = 32; c <= 126; ++c)
        assert(sm_keyboard_character(c, &shift) != 0);
    sm_device_key(&g.device, 172, true);
    g.kernel.deliverInput();
    auto keys = events(g, fd);
    assert(keys.size() == 6 && keys[0].code == 42 && keys[2].code == 30 && !keys[4].value);
    auto home = events(g, buttons);
    assert(home.size() == 2 && home[0].code == 172);
    auto pressed = [&](int device, int code) {
        assert(Guest::call(p, 29, device, 0x80604518, addr) == 96);
        return p.get<u8>(addr + code / 8) & (1 << (code % 8));
    };
    assert(pressed(fd, 42) && !pressed(fd, 172) && pressed(buttons, 172));
    sm_device_keyboard(&g.device, false);
    sm_device_keyboard(&g.device, true);
    g.kernel.deliverInput();
    assert(Guest::call(p, 63, watch, addr, 64) == 64);
    assert(p.get<int>(addr + 4) == 0x200 && p.get<int>(addr + 36) == 0x100);
    assert(Guest::call(p, 63, fd, addr, 24) == -19 && p.ready(p.table->get(fd)) == 0x18);
    assert(!pressed(open(), 42) && pressed(buttons, 172));
}

void inputTests(const char *firmware) {
    contacts(firmware);
    keyboard(firmware);
}
