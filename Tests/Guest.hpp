#pragma once
#include "Kernel/Process.hpp"
#include "Devices/Display.hpp"
#include <cassert>

// Exercise the guest ABI through the same registers and address space used
// by an SVC. Each test owns a fresh kernel and writable guest filesystem.
struct Guest {
    SMDevice device;
    Kernel kernel;
    Process &p;
    static constexpr u64 buffer = 0x10000;

    explicit Guest(const char *firmware)
        : p(*kernel.tasks.emplace(1, std::make_unique<Process>(firmware, "test", "test",
                                                              ^bool(uint64_t) { return true; },
                                                              ^(const char *) {})).first->second) {
        kernel.device = &device;
        p.kernel = &kernel;
        p.map(buffer, pageSize, Read | Write);
    }

    static s64 call(Process &task, u64 nr, u64 a = 0, u64 b = 0, u64 c = 0, u64 d = 0, u64 e = 0, u64 f = 0) {
        u64 args[] = {a, b, c, d, e, f};
        std::copy_n(args, 6, task.cpu.x);
        task.cpu.x[8] = nr;
        task.dispatch();
        return (s64)task.cpu.x[0];
    }

    u64 text(const char *value, u64 offset = 0) {
        p.put(buffer + offset, value, strlen(value) + 1);
        return buffer + offset;
    }
};
