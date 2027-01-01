#include "Guest.hpp"
#include <iostream>

static void resources(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 addr = Guest::buffer;
    assert(Guest::call(p, 163, 7, addr) == 0);
    auto files = p.get<ResourceLimit>(addr);
    assert(files.current == 4096 && files.maximum == 4096);
    int child = (int)Guest::call(p, 220, 0x400 | 17); // CLONE_FILES | SIGCHLD
    auto &c = *g.kernel.tasks.at(child);
    files.current = 3;
    p.put(addr, &files, sizeof files);
    assert(Guest::call(p, 261, child, 7, addr, addr) == 0);
    assert(p.get<ResourceLimit>(addr).current == 4096);
    assert(Guest::call(c, 23, 1) == -24);
    assert(Guest::call(p, 23, 1) == 3);
    assert(Guest::call(c, 24, 2, 3) == -9 && p.table->get(3) == p.table->get(1));
    assert(Guest::call(c, 163, 16, addr) == -22);

    c.group->pgid = child;
    c.group->cpuTime = 1234567890;
    c.terminate(7 << 8, true);
    g.kernel.reap();
    assert(Guest::call(p, 260, 0, 0, 1) == -10);
    assert(Guest::call(p, 95, 2, child, addr, 0x01000004, addr + 128) == 0); // WEXITED | WNOWAIT
    assert(p.get<int>(addr + 16) == child && p.get<int>(addr + 24) == 7);
    assert(p.get<u64>(addr + 136) == 234567 && p.group->childrenTime == 0);
    assert(Guest::call(p, 260, -child, addr, 0, addr + 8) == child);
    assert(p.get<int>(addr) == 7 << 8 && p.get<u64>(addr + 8) == 1);
    assert(Guest::call(p, 165, -1, addr) == 0 && p.get<u64>(addr + 8) == 234567);
    assert(Guest::call(p, 153, addr) > 0 && p.get<u64>(addr + 16) == 123);
}

static void scheduling(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 addr = Guest::buffer;
    int priority = 10;
    p.put(addr, &priority, 4);
    auto normal = p.quantum();
    assert(Guest::call(p, 119, 0, 0x40000002, addr) == 0);
    assert(Guest::call(p, 120) == 0x40000002 && p.quantum() > normal);
    assert(Guest::call(p, 275, 0, addr, 48) == 0 && p.get<int>(addr + 20) == 10);
    assert(Guest::call(p, 127, 0, addr + 48) == 0 && p.get<u64>(addr + 56) == p.nanoseconds(p.quantum()));
    int child = (int)Guest::call(p, 220, 17);
    assert(Guest::call(p, 120, child) == 0);
    assert(Guest::call(p, 274, child, addr) == 0 && Guest::call(p, 120, child) == 0x40000002);
    assert(Guest::call(p, 121, child, addr) == 0 && p.get<int>(addr) == 10);
    assert(Guest::call(p, 274, 0, addr) == -7 && p.get<u32>(addr) == 48);
    assert(Guest::call(p, 121, 9999, addr) == -3);

    p.capabilities[0] = 0;
    assert(Guest::call(p, 118, 0, addr) == -1);
    assert(Guest::call(p, 140, 0, 0, -2) == -13);
    assert(Guest::call(p, 140, 1, 0, 7) == 0 && Guest::call(p, 141, 0, child) == 13);
}

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    resources(argv[1]);
    scheduling(argv[1]);
    std::cout << "Guest kernel tests passed\n";
}
