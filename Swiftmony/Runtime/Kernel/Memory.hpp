#pragma once
extern "C" {
#include "../Arm64/mmu.h"
#include "../Arm64/predecode.h"
#include "../Arm64/jit_priv.h"
#include "../Arm64/esr.h"
#include "../Arm64/sysreg.h"
void fpcr_host_sync(u32);
void fpsr_clear(void);
void fpsr_sync(CPU *);
}
#include "../Filesystem/Storage.hpp"
#include <array>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

constexpr int Read = 1, Write = 2, Execute = 4;
constexpr u64 signalReturnPC = 0xffff0000;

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
    explicit AddressSpace(Resident usage = std::make_shared<u64>())
        : residentKiB(std::move(usage)), cache(A64_DTLB_ENTRIES), alternate(A64_DTLB_ENTRIES), fast(A64_DTLB_ENTRIES) {}
    // Keep the payload in the 4 KiB allocation class. On the simulator,
    // even one extra pointer moves it into the 5 KiB class.
    struct alignas(16) Page {
        u8 data[pageSize];
    };
    std::shared_ptr<Page> copyPage(const u8 *source) const;
    std::map<u64, Region> regions;
    // Copy only the page table root on fork. Detach a leaf before a write,
    // then copy the physical page if another process still references it.
    struct PrivatePages {
        static constexpr size_t slots = 16;
        static constexpr u64 span = slots * pageSize;
        struct Leaf {
            std::array<std::shared_ptr<Page>, slots> frames{};
            size_t used = 0;
        };
        std::map<u64, std::shared_ptr<Leaf>> table;
        size_t count = 0;
        size_t size() const { return count; }
        static u64 key(u64 base) { return base & ~(span - 1); }
        static size_t index(u64 base) { return (base / pageSize) % slots; }
        static void detach(std::shared_ptr<Leaf> &leaf) {
            if (leaf.use_count() > 1)
                leaf = std::make_shared<Leaf>(*leaf);
        }
        void insert(u64 base, std::shared_ptr<Page> page);
        void discard(u64 at, u64 end, u64 moveTo = 0);
    } modified;
    bool privateBarrier = false;
    u64 heap = 0x60000000, nextMap = 0x200000000;
    struct Translation {
        // Guest addresses use 48 bits. Store access flags in the high bits
        // to keep each cached translation at 32 bytes.
        u64 base : 56;
        int protection : 4;
        bool writable : 1;
        u8 *page;
        Storage *file;
        u64 imagePage = 0;
        // Writable pages may be copied and shared files may resize on a store.
        bool stableCode() const { return !writable && !file; }
    };
    std::vector<Translation> cache, alternate;
    std::vector<FastSet> fast;
    u64 indexMask = A64_DTLB_ENTRIES - 1;
    size_t index(u64 base) const { return (base >> 12) & indexMask; }
    DataTLB dtlb() const { return {fast.data(), indexMask}; }
    void expandTranslations();
    std::array<CodeSet, A64_ITLB_ENTRIES> executable{};
    std::shared_ptr<Storage::Invalidate> onResize;
    void flush() {
        onResize.reset();
        cache.assign(cache.size(), {});
        alternate.assign(alternate.size(), {});
        fast.assign(fast.size(), {});
        executable.fill({});
    }
    void invalidate(const Storage *file);
    void invalidate(u64 at, u64 end);
    std::shared_ptr<AddressSpace> fork() {
        flush();
        return std::make_shared<AddressSpace>(*this);
    }
    void split(u64 at);
    void unmap(u64 at, u64 end);
    void install(u64 at, Region region);
    bool protect(u64 at, u64 end, int protection);
    u8 *translate(u64 base, int prot, size_t index);
    u8 *pointer(u64 addr, int prot) {
        auto base = down(addr);
        auto i = index(base);
        auto &slot = cache[i];
        auto *ptr = slot.base == base && base && (slot.protection & prot) == prot
                        ? slot.page
                        : translate(base, prot, i);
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
