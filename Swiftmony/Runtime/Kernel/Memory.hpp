#pragma once
extern "C" {
#include "../Arm64/mmu.h"
#include "../Arm64/predecode.h"
#include "../Arm64/jit_priv.h"
#include "../Arm64/esr.h"
#include "../Arm64/sysreg.h"
void fpcr_host_sync(u32);
}
#include "../Filesystem/Storage.hpp"
#include <array>
#include <stdexcept>
#include <string>
#include <unordered_map>

constexpr int Read = 1, Write = 2, Execute = 4;

// Virtual ranges are cheap, even when the runtime reserves several GiB for a heap.
// Only modified private pages consume RAM. A fork shares them until the first write.
struct AddressSpace {
    struct Region {
        u64 end;
        int protection;
        bool shared;
        std::shared_ptr<Storage> file;
        u64 offset;
        std::string path;
        bool mayWrite = true;
    };
    // Fork shares physical pages until a write. Account for each allocation
    // once per guest, while /proc/<pid>/status still reports every mapping.
    using Resident = std::shared_ptr<u64>;
    Resident residentKiB;
    explicit AddressSpace(Resident usage = std::make_shared<u64>()) : residentKiB(std::move(usage)) {}
    struct alignas(16) Page {
        u8 data[pageSize];
        Resident usage;
        Page(const Resident &count, const u8 *source) : usage(count) {
            memcpy(data, source, pageSize);
            *usage += pageSize / 1024;
        }
        ~Page() { *usage -= pageSize / 1024; }
    };
    std::map<u64, Region> regions;
    std::map<u64, std::shared_ptr<Page>> modified;
    bool privateBarrier = false;
    u64 heap = 0x60000000, nextMap = 0x200000000;
    struct Translation {
        u64 base;
        int protection;
        u8 *page;
        Storage *file;
        u64 offset;
        bool writable;
        u64 imagePage = 0;
    };
    std::array<Translation, A64_DTLB_ENTRIES> cache{}, alternate{};
    std::array<FastPage, A64_DTLB_ENTRIES> fast{};
    std::array<CodePage, A64_DTLB_ENTRIES> executable{};
    void flush() {
        cache.fill({});
        alternate.fill({});
        fast.fill({});
        executable.fill({});
    }
    void invalidate(u64 at, u64 end) {
        if (end - at >= cache.size() * pageSize)
            return flush();
        for (; at < end; at += pageSize) {
            auto index = (at >> 12) % cache.size();
            cache[index] = alternate[index] = {};
            fast[index] = {};
            executable[index] = {};
        }
    }
    std::shared_ptr<AddressSpace> fork() {
        flush();
        return std::make_shared<AddressSpace>(*this);
    }
    void split(u64 at);
    void unmap(u64 at, u64 end);
    void install(u64 at, Region region);
    bool protect(u64 at, u64 end, int protection);
    u8 *translate(u64 base, int prot, Translation &slot);
    u8 *pointer(u64 addr, int prot) {
        auto base = down(addr);
        auto &slot = cache[(addr >> 12) % cache.size()];
        u8 *ptr;
        if (slot.base != base || !base || (slot.protection & prot) != prot) {
            ptr = translate(base, prot, slot);
            // Resizable files are always accessed through the helper. For
            // forked pages slot.protection excludes writes until COW runs.
            if (ptr) {
                auto &entry = fast[(addr >> 12) % fast.size()];
                auto host = reinterpret_cast<uintptr_t>(ptr);
                u64 tag = ~(base >> 12), bias = host - base;
                entry = slot.file || (host & 7) ? FastPage{}
                                                : FastPage{slot.protection & Read ? tag : 0, bias,
                                                           slot.protection & Write ? tag : 0, bias};
            }
        } else if (slot.file)
            ptr = slot.offset < slot.file->length ? slot.file->bytes.data() + slot.offset : nullptr;
        else
            ptr = slot.page;
        return ptr ? ptr + (addr - base) : nullptr;
    }
};

struct Machine {
    std::shared_ptr<AddressSpace> vm = std::make_shared<AddressSpace>();
    CPU cpu{};
    JitEnv *native = nullptr;
    u64 counterOrigin = 0, sliceStart = 0;
    // A virtual 2 GHz core retiring two instructions per cycle. Use one
    // timebase for the architectural timer, Linux clocks and /proc statistics.
    static constexpr u64 nanoseconds(u64 instructions) { return instructions / 4; }
    u64 sliceNanoseconds() const { return nanoseconds(cpu.icount) - nanoseconds(sliceStart); }
    unsigned exception = 0;
    u64 faultAddress = 0;
    void map(u64 at, u64 size, int prot) {
        if (at < pageSize || at >= lastAddress || size > lastAddress - at)
            throw std::runtime_error("程序请求的地址范围无效");
        vm->install(down(at), {up(at + size), prot, false, nullptr, 0, {}});
    }
    u8 *pointer(u64 addr, int prot) { return vm->pointer(addr, prot); }
    bool transfer(u64 addr, void *data, u64 n, bool store, int prot) {
        auto buf = static_cast<u8 *>(data);
        while (n) {
            auto p = pointer(addr, prot);
            if (!p)
                return false;
            u64 chunk = std::min(n, pageSize - addr % pageSize);
            if (store)
                memcpy(p, buf, chunk);
            else
                memcpy(buf, p, chunk);
            buf += chunk;
            addr += chunk;
            n -= chunk;
        }
        return true;
    }
    void put(u64 addr, const void *data, u64 n) {
        if (!transfer(addr, const_cast<void *>(data), n, true, Write))
            throw std::out_of_range("guest write");
    }
    template <class T> T get(u64 addr) {
        T value;
        if (!transfer(addr, &value, sizeof value, false, Read))
            throw std::out_of_range("guest read");
        return value;
    }
    std::string stringAt(u64 addr) {
        std::string s;
        while (s.size() < 4096) {
            char ch = get<char>(addr++);
            if (!ch)
                return s;
            s += ch;
        }
        throw std::out_of_range("guest string");
    }
};
