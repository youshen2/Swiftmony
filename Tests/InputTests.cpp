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

void inputTests(const char *firmware) {
    contacts(firmware);
}
