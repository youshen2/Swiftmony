// SPDX-License-Identifier: Apache-2.0
// Swiftmony ARM64 block cache. The memory helpers are adapted from
// arm64emu-user src/jit/jit.c, Copyright 2026 Sylirre.
#include "NativeBlocks.hpp"
#if defined(__aarch64__) && !__has_feature(ptrauth_calls)
#include <algorithm>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>
extern "C" {
#include "../Arm64/ir.h"
}

namespace {
u32 jit_exec1(CPU *c, u64 pc, u32 insn) {
    c->cur_insn_pc = pc;
    c->pc = pc + 4;
    exec_a64(c, insn);
    ++c->icount;
    if (c->fpcr)
        fpcr_host_sync(c->fpcr);
    return c->m->exception || c->pc != pc + 4 || c->fpcr || c->stop || c->halted;
}

/* ---- memory slow paths (see jit_priv.h MDESC_*) ---- */

u32 jit_ld(CPU *c, u64 va, u64 pc, u32 desc) {
    c->cur_insn_pc = pc;
    if (desc & MDESC_PAIRBIT) {
        V128 pair;
        if (MDESC_SZLOG(desc) == 3) {
            if (!mem_read128(c, va, &pair)) {
                ++c->icount;
                return 1;
            }
        } else {
            if (!mem_read(c, va, 4, &pair.d[0]) || !mem_read(c, va + 4, 4, &pair.d[1])) {
                ++c->icount;
                return 1;
            }
            if (MDESC_SIGN(desc)) {
                pair.d[0] = (s32)pair.d[0];
                pair.d[1] = (s32)pair.d[1];
            }
        }
        set_x(c, MDESC_RT(desc), pair.d[0]);
        set_x(c, MDESC_RT2(desc), pair.d[1]);
        return 0;
    }
    unsigned rt = MDESC_RT(desc), sz = 1u << MDESC_SZLOG(desc);
    u64 v;
    if (!mem_read(c, va, sz, &v)) {
        c->icount++;
        return 1;
    }
    if (MDESC_SIGN(desc)) {
        unsigned b = sz * 8;
        v = (u64)((s64)(v << (64 - b)) >> (64 - b));
    }
    if (!MDESC_IS64(desc))
        v = (u32)v;
    set_x(c, rt, v);
    return 0;
}

u32 jit_st(CPU *c, u64 va, u64 val, u64 pc, u32 desc) {
    c->cur_insn_pc = pc;
    if (desc & MDESC_PAIRBIT) {
        V128 pair;
        pair.d[0] = val;
        pair.d[1] = reg_x(c, MDESC_RT(desc));
        if (mem_write128(c, va, &pair))
            return 0;
    } else if (mem_write(c, va, 1u << MDESC_SZLOG(desc), val))
        return 0;
    ++c->icount;
    return 1;
}

u32 jit_ldv(CPU *c, u64 va, u64 pc, u32 desc) {
    c->cur_insn_pc = pc;
    unsigned rt = MDESC_RT(desc), bytes = 1u << MDESC_VSZL(desc);
    if (bytes == 16) {
        V128 v;
        if (!mem_read128(c, va, &v)) {
            c->icount++;
            return 1;
        }
        c->v[rt] = v;
    } else {
        u64 t;
        if (!mem_read(c, va, bytes, &t)) {
            c->icount++;
            return 1;
        } /* zero-extended */
        c->v[rt].d[0] = t;
        c->v[rt].d[1] = 0;
    }
    return 0;
}

u32 jit_stv(CPU *c, u64 va, u64 pc, u32 desc) {
    c->cur_insn_pc = pc;
    unsigned rt = MDESC_RT(desc), bytes = 1u << MDESC_VSZL(desc);
    if (bytes == 16) {
        if (!mem_write128(c, va, &c->v[rt])) {
            c->icount++;
            return 1;
        }
        return 0;
    }
    if (!mem_write(c, va, bytes, c->v[rt].d[0])) {
        c->icount++;
        return 1;
    }
    return 0;
}

// The Apple callback takes no address or bytes from its argument. The only
// writer is the thread compiling this cache. All emitted control transfers
// target checked block entries, the common return thunk, or runtime helpers.
struct Emission {
    Emit cursor, slow;
    JitEnv *env;
    JBlock block;
    const IRBlock *ir;
};
thread_local Emission *pending;

int generate(void *argument) noexcept {
    if (argument || !pending)
        return -1;
    auto &job = *pending;
    pending = nullptr;
    if (job.ir)
        return be_emit_block(&job.cursor, &job.slow, job.env, &job.block, job.ir);
    be_emit_thunks(&job.cursor, job.env);
    return job.cursor.overflow ? -1 : 0;
}
PTHREAD_JIT_WRITE_ALLOW_CALLBACKS_NP(generate);
} // namespace

struct NativeBlocks::Cache {
    static constexpr size_t capacity = 128 << 20;
    // Every segment branches directly to the thunks at the mapping's start.
    static_assert(capacity <= (1u << 27), "AArch64 B displacement exceeds 128 MiB");
    static constexpr size_t reserve = 32 << 10;
    static constexpr size_t coldSize = 64 << 10;
    // Both CBNZ and B.cond can reach a target up to 1 MiB behind them.
    static constexpr size_t reach = (1 << 20) - reserve;
    Emit cold{};
    struct Page {
        u64 ticket = 0;
        // Offset zero belongs to the entry thunk and denotes a cold slot.
        std::array<u32, pageSize / 4> entries{};
    };
    // Keep frequently used image pages together. Moving the slot never
    // moves the table or the ticket referenced by a guest address space.
    struct Bucket {
        struct Slot {
            u64 identity = 0;
            std::unique_ptr<Page> page;
        };
        std::array<Slot, 8> slots;
        Slot &promote(size_t i) {
            auto slot = std::move(slots[i]);
            std::move_backward(slots.begin(), slots.begin() + i, slots.begin() + i + 1);
            slots.front() = std::move(slot);
            return slots.front();
        }
        Page *find(u64 identity) {
            if (slots.front().identity == identity)
                return slots.front().page.get();
            for (size_t i = 1; i < slots.size(); ++i)
                if (slots[i].identity == identity)
                    return promote(i).page.get();
            return nullptr;
        }
        Page &acquire(u64 identity) {
            auto &slot = promote(slots.size() - 1);
            slot.identity = identity;
            if (!slot.page)
                slot.page = std::make_unique<Page>();
            return *slot.page;
        }
    };
    static constexpr unsigned indexBits = 11, sampleBits = 14;
    std::array<Bucket, 1u << indexBits> pages;
    // Probe cold code without evicting a compiled page. These counters only
    // guide compilation. Only immutable image pages own native entries.
    struct Samples {
        u64 hash = 0;
        std::array<u8, pageSize / 4> heat{};
        BranchHistory history{};
    };
    std::array<Samples, 1u << sampleBits> samples{};
    JitEnv env{};
    IRBlock ir{};
    u8 *memory, *start, *next;
    static constexpr size_t segmentSize = JIT_SEGMENT_BYTES;
    std::array<std::vector<u32 *>, capacity / segmentSize> published;
    std::array<u64, capacity / segmentSize> hits{};
    size_t segment = 0;
    u64 ticket = 0;

    explicit Cache(u8 *address) : memory(address), next(address) {
        env.code_base = memory;
        env.helper_exec1 = jit_exec1;
        env.helper_ld = jit_ld;
        env.helper_st = jit_st;
        env.helper_ldv = jit_ldv;
        env.helper_stv = jit_stv;
        emit(nullptr, 0);
        start = next;
    }
    ~Cache() { munmap(memory, capacity); }

    const u8 *emit(const IRBlock *block, u64 pc, const u32 *targets = nullptr, bool splitStack = false) {
        if (__builtin_available(iOS 17.4, macOS 11.4, *)) {
            Emission job{{next, next, next + reserve, 0}, cold, &env, {pc, next, targets, splitStack}, block};
            pending = &job;
            int result = pthread_jit_write_with_callback_np(generate, nullptr);
            pending = nullptr;
            if (!result) {
                auto entry = next;
                next = job.cursor.rw;
                sys_icache_invalidate(entry, next - entry);
                if (block) {
                    sys_icache_invalidate(cold.rw, job.slow.rw - cold.rw);
                    cold = job.slow;
                }
                return entry;
            }
        }
        return nullptr;
    }

    // Native branches consult the page's stable target table. Before reusing
    // a segment, unlink entries that still point into it. A table slot may
    // have been reused by a different image since it was recorded here.
    void advance() {
        // Prefer colder segments. Decay the hit counts so a burst during
        // startup cannot pin code for the lifetime of the guest.
        size_t victim = (segment + 1) % published.size();
        for (size_t i = 0; i < hits.size(); ++i) {
            if (i != segment && hits[i] < hits[victim])
                victim = i;
        }
        for (auto &score : hits)
            score >>= 1;
        segment = victim;
        hits[segment] = 0;
        auto &slots = published[segment];
        for (auto slot : slots)
            if (*slot / segmentSize == segment)
                *slot = 0;
        slots.clear();
        next = segment ? memory + segment * segmentSize : start;
        cold = {};
    }

    const u8 *lookup(u64 pc, const u8 *code, u64 imagePage, AddressSpace &vm, PDEnt *decoded,
                     BranchHistory *&history, unsigned threshold, bool splitStack = false) {
        u64 base = down(pc);
        u64 hash = imagePage * 0x9e3779b97f4a7c15ULL;
        auto &bucket = pages[hash >> (64 - indexBits)];
        auto *page = bucket.find(imagePage);
        auto index = (pc - base) / 4;
        auto offset = page ? page->entries[index] : 0;
        if (!offset || splitStack) {
            auto &sample = samples[hash >> (64 - sampleBits)];
            if (sample.hash != hash)
                sample = {hash};
            history = &sample.history;
            auto &heat = sample.heat[index];
            // Foreground gestures reuse a small set of paths. Compile on
            // the second visit while keeping one-off boot code out of the cache.
            if (!splitStack && (heat == UINT8_MAX || ++heat < threshold))
                return nullptr;
            if (memory + (segment + 1) * segmentSize - next < reserve + coldSize)
                advance();
            if (!cold.rw || cold.rw_end - cold.rw < JIT_EXIT_RESERVE || next - cold.rw > reach) {
                cold = {next, next, next + coldSize, 0};
                next += coldSize;
            }
            const auto *targets = page ? page->entries.data() : nullptr;
            jit_fe_block(code, pc, &ir, decoded, JIT_MAX_BLOCK_INSNS, targets, history);
            auto entry = emit(&ir, pc, targets, splitStack);
            if (!entry) {
                heat = UINT8_MAX;
                return nullptr;
            }
            heat = 0;
            if (!page) {
                page = &bucket.acquire(imagePage);
                *page = {++ticket};
            }
            published[segment].push_back(&page->entries[index]);
            offset = u32(entry - memory);
            page->entries[index] = offset;
        } else {
            ++hits[offset / segmentSize];
        }
        env.targets = page->entries.data();
        auto &set = vm.executable[(base >> 12) % vm.executable.size()];
        if (set.first.base != base)
            set.second = set.first;
        set.first = {base, page->ticket, &page->ticket, env.targets};
        return memory + offset;
    }
};

NativeBlocks::NativeBlocks() {
    if (__builtin_available(iOS 17.4, macOS 11.4, *)) {
        auto *p = mmap(nullptr, Cache::capacity, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) {
            cache = std::make_unique<Cache>(static_cast<u8 *>(p));
            if (cache->next == cache->memory)
                cache.reset();
        }
    }
}

u32 NativeBlocks::run(CPU &cpu, PDEnt *decoded, const u8 *code, u64 imagePage, u64 limit,
                      bool interactive) {
    BranchHistory *history = nullptr;
    unsigned threshold = interactive ? 2 : 6;
    if (const auto *entry = cache->lookup(cpu.pc, code, imagePage, *cpu.m->vm, decoded, history, threshold)) {
        auto &env = cache->env;
        env.c = &cpu;
        auto dtlb = cpu.m->vm->dtlb();
        env.dtlb = dtlb.sets;
        env.dtlb_mask = dtlb.mask;
        env.itlb = cpu.m->vm->executable.data();
        env.limit = limit;
        cpu.m->native = &env;
        auto before = cpu.icount;
        u32 word = env.enter(&env, entry);
        // A rejected stack guard exits before the first instruction. Replace
        // this entry with individually checked accesses, so a frame crossing
        // a page boundary stays native on subsequent calls.
        if (!word && before == cpu.icount && before < limit && !cpu.m->exception) {
            auto retry = cache->lookup(cpu.pc, code, imagePage, *cpu.m->vm, decoded, history, threshold, true);
            if (!retry)
                return pd_run(&cpu, decoded, code, &cpu.m->exception, limit, dtlb, nullptr, false);
            word = env.enter(&env, retry);
        }
        if (word) {
            cpu.cur_insn_pc = cpu.pc - 4;
            pd_svc(&cpu, word);
            return word;
        }
        if (cpu.m->exception)
            if (auto *at = cpu.m->pointer(cpu.cur_insn_pc, Execute))
                memcpy(&word, at, sizeof word);
        return word;
    }
    // Sample cold code through the interpreter before spending code space.
    return pd_run(&cpu, decoded, code, &cpu.m->exception, std::min(limit, cpu.icount + 32),
                  cpu.m->vm->dtlb(), history, false);
}
#else
struct NativeBlocks::Cache {};
NativeBlocks::NativeBlocks() = default;
u32 NativeBlocks::run(CPU &cpu, PDEnt *decoded, const u8 *code, u64, u64 limit, bool) {
    return pd_run(&cpu, decoded, code, &cpu.m->exception, limit, cpu.m->vm->dtlb(), nullptr, false);
}
#endif
NativeBlocks::~NativeBlocks() = default;
