#include "Guest.hpp"
#include "Devices/Input.hpp"
#include "../Drivers/GraphicsABI.hpp"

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

    auto set = Guest::call(p, 20);
    u64 watch[] = {0x80000001, 1}; // EPOLLET | EPOLLIN
    p.put(addr, watch, sizeof watch);
    assert(Guest::call(p, 21, set, 1, fd, addr) == 0);
    auto poll = [&] { return Guest::call(p, 22, set, addr, 1, 0); };
    sm_device_touch(&g.device, 0.25f, 0.2f, true);
    sm_device_contact(&g.device, 3, 0.75f, 0.4f, true);
    g.kernel.deliverInput();
    assert(poll() == 1 && poll() == 0);
    assert(g.kernel.displayPriorityUntil && g.kernel.displayPriorityUntil < g.kernel.interactionUntil);
    auto tick = g.kernel.interactionUntil - 1;
    p.backgroundUntil = tick + 100;
    p.backgroundElapsed = g.kernel.elapsed + 1;
    assert(p.deferForInput(tick) && !p.deferForInput(tick + 100));
    assert(g.kernel.interacting(tick + 1) && !g.kernel.interacting(tick + 4'000'000'001));
    g.kernel.elapsed = p.backgroundElapsed;
    assert(!p.deferForInput(tick));
    g.kernel.elapsed = g.kernel.interactionElapsed;
    p.backgroundElapsed = g.kernel.elapsed + 1;
    assert(p.deferForInput(tick) && !p.deferForInput(tick + 1));
    g.kernel.animationUntil = tick + 50;
    assert(p.deferForInput(tick + 1) && !p.deferForInput(tick + 50));
    g.kernel.animationUntil = tick + 13'000'000'000;
    assert(g.kernel.interacting(tick + 4'000'000'001));
    assert(!g.kernel.interacting(tick + 12'000'000'001));
    auto normal = p.quantum();
    p.group->clientUntil = p.now() + 1;
    assert(!p.deferForInput(tick));
    assert(p.quantum() == normal * (g.kernel.nativeBlocks.enabled() ? 8 : 1));
    p.group->clientUntil = 0;

    gpu::Request request{gpu::Op::MakeCurrent};
    p.put(addr, &request, sizeof request);
    assert(p.graphicsCall(gpu::Dispatch, addr) == 0 && !p.deferForInput(tick));
    int tid = (int)Guest::call(p, 220, 0x10900);
    auto &worker = *g.kernel.tasks.at(tid);
    assert(!worker.deferForInput(tick));
    worker.backgroundUntil = p.backgroundUntil;
    worker.backgroundElapsed = p.backgroundElapsed;
    assert(worker.deferForInput(tick) && worker.quantum(true) == normal);
    // The UI thread can be waiting for a worker to finish a collection.
    Guest::call(p, 98, addr, 128, p.get<u32>(addr)); // FUTEX_WAIT_PRIVATE
    assert(p.wait == Process::Wait::Futex && !worker.deferForInput(tick));
    assert(worker.quantum(true) == p.quantum());
    assert(Guest::call(worker, 98, addr, 129, 1) == 1);
    assert(p.wait == Process::Wait::None && worker.deferForInput(tick));
    worker.graphicsContext = 1;
    assert(!worker.deferForInput(tick) && worker.quantum(true) == p.quantum());
    worker.graphicsContext = 0;
    worker.priority = 1;
    assert(!worker.deferForInput(tick));
    worker.priority = 0;
    // A collector can also spin on sched_yield until the workers catch up.
    assert(Guest::call(p, 124) == 0);
    assert(!worker.deferForInput(tick) && worker.quantum(true) == p.quantum());
    auto first = slots();
    assert(first[0] >= 0 && first[1] == -1 && first[3] >= 0 && first[0] != first[3]);
    assert(Guest::call(p, 29, fd, 0x80184540, addr) == 0);
    assert(p.get<int>(addr) == (SMDevice::mode.width - 1) / 4);
    sm_device_touch(&g.device, 0, 0, false);
    sm_device_contact(&g.device, 3, 0.5f, 0.5f, true);
    g.kernel.deliverInput();
    // A new report wakes an edge-triggered reader even with data queued.
    assert(poll() == 1);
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
    assert(!p.deferForInput(tick) && !worker.deferForInput(tick));

    // A held move is delivered on its own deadline. Release flushes the final
    // position even if it arrives before the next scan.
    auto touch = [&](float x, bool down = true) {
        sm_device_touch(&g.device, x, 0.5f, down);
        g.kernel.deliverInput();
    };
    touch(0);
    touch(0.25f);
    touch(0.5f);
    assert(g.device.contacts[0].x == 0 && g.device.inputDeadline() > p.now());
    g.kernel.elapsed += g.device.inputDeadline() - p.now();
    g.kernel.deliverInput();
    touch(1);
    touch(0, false);
    std::vector<int> positions;
    for (auto e : events(g, fd))
        if (e.type == 3 && e.code == 53)
            positions.push_back(e.value);
    int last = SMDevice::mode.width - 1;
    assert(positions == std::vector<int>({0, last / 2, last}));
    assert(g.device.inputDeadline() == UINT64_MAX && !g.device.touching);
}

// libinput waits for reports and /dev/input hotplug in the same set.
static void inputWaits(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto &other = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x500 | 17));
    constexpr auto addr = Guest::buffer;
    auto watch = Guest::call(p, 26, 0x800);
    assert(Guest::call(p, 27, watch, g.text("/dev/input"), 0x300) > 0);
    auto set = Guest::call(p, 20), counter = Guest::call(p, 19);
    auto fd = Guest::call(p, 56, -100, g.text("/dev/input/event0"), 0x800);
    u64 entry[] = {0x80000001, 1};
    p.put(addr, entry, sizeof entry);
    assert(Guest::call(p, 21, set, 1, watch, addr) == 0);
    entry[1] = 2;
    p.put(addr, entry, sizeof entry);
    assert(Guest::call(p, 21, set, 1, fd, addr) == 0);
    Guest::call(p, 22, set, addr, 1, -1);
    assert(Guest::call(other, 64, counter, addr, 8) == 8 && p.waitRevision == p.waitToken());
    sm_device_keyboard(&g.device, true);
    g.kernel.deliverInput();
    assert(p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.cpu.x[0] == 1 && p.get<u64>(addr + 8) == 1);
    Guest::call(p, 22, set, addr, 1, -1);
    sm_device_touch(&g.device, .5, .5, true);
    g.kernel.deliverInput();
    assert(p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.cpu.x[0] == 1 && p.get<u64>(addr + 8) == 2);
    sm_device_keyboard(&g.device, false);
    g.kernel.deliverInput();
    assert(Guest::call(p, 22, set, addr, 1, 0) == 1 && p.get<u64>(addr + 8) == 1);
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
    // Physical keystrokes can arrive in the same batch as keyboard hotplug.
    sm_device_key(&g.device, sm_keyboard_code(0xe1), true);
    g.kernel.deliverInput();
    assert(Guest::call(p, 63, watch, addr, 32) == 32);
    assert(p.get<int>(addr + 4) == 0x100 && p.stringAt(addr + 16) == "event2");
    auto writer = Guest::call(p, 56, -100, g.text("/dev/input/event2"), 1);
    assert(writer >= 0 && !g.device.inputReady);
    sm_device_key(&g.device, sm_keyboard_code(4), true);
    auto fd = open();
    int buttons = Guest::call(p, 56, -100, g.text("/dev/input/event1"), 0x800);
    assert(fd >= 0 && buttons >= 0);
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
    assert(Guest::call(p, 63, writer, addr, 24) == -9);
    auto second = open();
    g.kernel.deliverInput();
    assert(Guest::call(p, 63, second, addr, 24) == -11);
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
    sm_device_type(&g.device, "Wi\b");
    g.kernel.deliverInput();
    auto attached = open();
    assert(!pressed(attached, 42) && pressed(buttons, 172));
    g.kernel.deliverInput();
    assert(g.device.textDeadline() > p.now() && Guest::call(p, 63, attached, addr, 24) == -11);
    g.kernel.elapsed += g.device.textDeadline() - p.now();
    g.kernel.deliverInput();
    keys = events(g, attached);
    assert(keys.size() == 8 && keys[0].code == 42 && keys[2].code == 17 && !keys[6].value);
    assert(g.device.textDeadline() == p.now() + 34'000'000);
    g.kernel.elapsed += g.device.textDeadline() - p.now();
    g.kernel.deliverInput();
    assert(events(g, attached).front().code == 23);
    sm_device_type(&g.device, nullptr);
    g.kernel.deliverInput();
    assert(g.device.textDeadline() == UINT64_MAX);
}

static void mouse(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr auto addr = Guest::buffer;
    sm_device_mouse(&g.device, true);
    g.kernel.deliverInput();
    auto fd = Guest::call(p, 56, -100, g.text("/dev/input/event3"), 0x800);
    assert(fd >= 0 && Guest::call(p, 29, fd, 0x80084522, addr) == 8);
    assert(p.get<u64>(addr) == 0x1943);
    sm_device_motion(&g.device, -8, 12);
    sm_device_key(&g.device, 0x110, true);
    sm_device_scroll(&g.device, 0, 70);
    sm_device_scroll(&g.device, -120, 50);
    g.kernel.deliverInput();
    auto batch = events(g, (int)fd);
    assert(batch.size() == 12);
    assert(batch[0].type == 2 && batch[0].code == 0 && batch[0].value == -8);
    assert(batch[1].code == 1 && batch[1].value == 12);
    assert(batch[3].type == 1 && batch[3].code == 0x110 && batch[3].value == 1);
    assert(batch[5].code == 11 && batch[5].value == 70);
    assert(batch[7].code == 6 && batch[7].value == -1);
    assert(batch[8].code == 8 && batch[8].value == 1);
    assert(Guest::call(p, 29, fd, 0x80604518, addr) == 96 && p.get<u8>(addr + 34) == 1);
    sm_device_mouse(&g.device, false);
    g.kernel.deliverInput();
    assert(Guest::call(p, 63, fd, addr, 24) == -19);
}

void inputTests(const char *firmware) {
    contacts(firmware);
    inputWaits(firmware);
    keyboard(firmware);
    mouse(firmware);
}
