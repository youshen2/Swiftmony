#include "Guest.hpp"
#include "../Drivers/GraphicsABI.hpp"
#include <iostream>

void filesystemTests(const char *firmware);
void inputTests(const char *firmware);
void displayTests(const char *firmware);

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

    // Reaping a child does not change the pending SIGCHLD payload.
    u64 mask = 1ull << 16;
    p.put(addr, &mask, sizeof mask);
    assert(Guest::call(p, 137, addr, addr + 8) == 17);
    assert(p.get<int>(addr + 16) == 1 && p.get<int>(addr + 24) == child);
    assert(p.get<int>(addr + 32) == 7 && p.get<u64>(addr + 40) == 123);
}

static void sharedPages(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    g.text("parent");
    constexpr auto src = Guest::buffer + pageSize, dest = src + pageSize;
    p.map(src, 2 * pageSize, Read | Write);
    p.put(src, "shared", 7);
    p.put(dest, "replaced", 9);
    auto available = g.kernel.freeKiB();
    auto &child = *g.kernel.tasks.at((int)Guest::call(p, 220, 17));
    assert(g.kernel.freeKiB() == available && child.peakRSS() == p.peakRSS());
    // A read through the forked leaf must not install a writable translation.
    assert(child.stringAt(Guest::buffer) == "parent");
    assert(Guest::call(child, 216, src, pageSize, pageSize, 3, dest) == dest);
    assert(!child.pointer(src, Read) && child.stringAt(dest) == "shared");
    assert(child.vm->modified.size() + 1 == p.vm->modified.size());
    assert(p.stringAt(src) == "shared" && p.stringAt(dest) == "replaced");
    child.put(Guest::buffer, "child", 6);
    assert(g.kernel.freeKiB() + pageSize / 1024 == available);
    assert(p.stringAt(Guest::buffer) == "parent" && child.stringAt(Guest::buffer) == "child");
    assert(Guest::call(child, 233, Guest::buffer, 1, 8) == 0); // MADV_FREE rounds up to a page
    assert(g.kernel.freeKiB() == available && child.get<int>(Guest::buffer) == 0);
    assert(Guest::call(child, 233, dest, pageSize, 8) == 0 && p.stringAt(src) == "shared");
    child.put(dest, "new", 4);
    assert(child.stringAt(dest) == "new" && p.stringAt(dest) == "replaced");
    child.terminate(0, true);
    g.kernel.reap();
    assert(g.kernel.freeKiB() == available);
}

static void translations(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 a = Guest::buffer, b = a + A64_DTLB_ENTRIES * pageSize;
    p.map(b, pageSize, Read | Write);
    g.text("first");
    p.put(b, "second", 7);
    assert(p.stringAt(a) == "first" && p.stringAt(b) == "second");
    constexpr auto slot = (a >> 12) % A64_DTLB_ENTRIES;
    p.map(b + pageSize, b - a, Read);
    assert(p.vm->protect(b + pageSize, b + pageSize + (b - a), Read | Write));
    assert(p.vm->fast[slot].first.write_tag && p.vm->fast[slot].second.write_tag);
    assert(Guest::call(p, 226, a, pageSize, Read) == 0);
    assert(p.vm->cache[slot].base == b && p.vm->fast[slot].first.write_tag);
    assert(!p.pointer(a, Write) && p.stringAt(a) == "first");
    assert(Guest::call(p, 233, b, pageSize, 4) == 0);
    assert(p.get<int>(b) == 0 && p.stringAt(a) == "first");
    assert(Guest::call(p, 215, a, pageSize) == 0);
    assert(!p.pointer(a, Read) && p.pointer(b, Write));
    assert(Guest::call(p, 233, a, pageSize, 8) == -12); // hole
    assert(Guest::call(p, 222, a, pageSize, Read | Write, 0x31, -1) == a); // shared anonymous
    assert(Guest::call(p, 233, a, pageSize, 8) == -22);
}

static void mappedResize(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto fd = Guest::call(p, 279, g.text("shared"), 0);
    assert(fd >= 0 && Guest::call(p, 46, fd, pageSize) == 0);
    auto &storage = *p.table->get(fd)->bytes;
    storage.bytes.deferWrite([dest = storage.bytes.data()] { dest[0] = 19; });
    assert(storage.resize(2 * pageSize) && storage.bytes.data()[0] == 19);
    // Two aliases compete for the same translation slot. A child also holds
    // the shared page when the parent moves its backing allocation.
    constexpr u64 a = 0x20000, b = a + A64_DTLB_ENTRIES * pageSize;
    constexpr auto slot = a / pageSize % A64_DTLB_ENTRIES;
    assert(Guest::call(p, 222, a, pageSize, Read | Write, 0x11, fd) == a);
    assert(Guest::call(p, 222, b, pageSize, Read, 0x12, fd) == b);
    assert(Guest::call(p, 233, b, pageSize, 8) == -22); // private file mapping
    auto child = p.vm->fork();
    *child->pointer(a, Write) = 42;
    assert(p.get<u8>(a) == 42 && p.get<u8>(b) == 42);
    assert(child->fast[slot].first.write_tag && p.vm->fast[slot].first.read_tag);
    assert(p.vm->fast[slot].second.read_tag);
    assert(Guest::call(p, 46, fd, 256 * 1024) == 0);
    assert(!p.vm->fast[slot].second.read_tag);
    assert(!child->fast[slot].first.write_tag && !p.vm->fast[slot].first.read_tag);
    assert(p.get<u8>(a) == 42 && *child->pointer(a, Read) == 42);
    assert(Guest::call(p, 46, fd, 0) == 0);
    assert(!p.pointer(a, Read) && !p.pointer(b, Read) && !child->pointer(a, Read));
}

static void fusedFlags() {
    Machine m;
    auto &cpu = m.cpu;
    cpu.v[1].s[0] = 0x3f800000; // 1.0
    cpu.v[2].s[0] = 0x7f800000; // +inf
    exec_a64(&cpu, 0xd51b443f); // msr fpsr, xzr
    exec_a64(&cpu, 0x1f020820); // fmadd s0, s1, s2, s2
    exec_a64(&cpu, 0xd53b4420); // mrs x0, fpsr
    assert(cpu.v[0].s[0] == 0x7f800000 && cpu.x[0] == 0);
    exec_a64(&cpu, 0x1f028820); // fmsub s0, s1, s2, s2
    exec_a64(&cpu, 0xd53b4420);
    assert(cpu.x[0] == 1); // invalid only for +inf - 1.0 * +inf
    exec_a64(&cpu, 0xd51b443f);
}

static void threadFlags(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 pc = 0x20000;
    // Clear FPSR, compute +inf - 1.0 * +inf, yield, read FPSR into x9 and yield.
    u32 code[] = {0xd51b443f, 0x1f028820, 0xd4000001, 0xd53b4429, 0xd4000001};
    p.map(pc, pageSize, Read | Write);
    p.put(pc, code, sizeof code);
    assert(p.vm->protect(pc, pc + pageSize, Read | Execute));
    int tid = (int)Guest::call(p, 220, 0x10900);
    auto &other = *g.kernel.tasks.at(tid);
    p.cpu.v[1].s[0] = 0x3f800000;
    p.cpu.v[2].s[0] = 0x7f800000;
    p.cpu.x[8] = other.cpu.x[8] = 124; // sched_yield
    p.cpu.pc = pc;
    other.cpu.pc = pc + 12;
    p.runSlice();
    other.runSlice();
    p.runSlice();
    assert(other.cpu.x[9] == 0 && p.cpu.x[9] == 1);
}

static void vectorScan(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    // LD1 {v31.16b, v0.16b}, [x2], #32 wraps the register list.
    PDEnt e;
    pd_fill(&e, 0x4cdfa05f);
    assert(e.op == PD_LDPQPOST && e.rd == 31 && e.rm == 0 && e.imm == 32);
    pd_fill(&e, 0x0c00ac41); // ST1 {v1.1d, v2.1d}, [x2]
    assert(e.op == PD_STPD && e.rm == 2 && e.imm == 0);
    pd_fill(&e, 0x4cc3a05f); // register writeback uses X3
    assert(e.op == PD_GENERIC);

    // Byte scan followed by LD1R {v4.2d}, [x14], #8 and LD1R {v6.4h}, [x14].
    // Mix two- and three-register SHA-256 and AES forms, including Vd == Vn.
    u32 code[] = {0x4e010c20, 0x4e040c90, 0x6e208c25, 0x4e209844, 0x6ee71ca3, 0x4e301c71,
                  0x4e32be31, 0x4e083e25, 0x4ddfcdc4, 0x0d40c5c6, 0x5e114020, 0x5e115041,
                  0x5e282887, 0x5e0660a7, 0x4e2848e4, 0x4e286884, 0x4e285880, 0x4e287802,
                  0x6e75b6b9, 0x2ea4473b, 0x6e25743a, 0x6e6304e9, 0x6e7a2c2a,
                  // LD4 and ST4 interleave bytes, then LD1 replaces one 32-bit lane.
                  0x0cdf01c8, 0x0c9f01e8, 0x4dc481c8,
                  // FCVTL, FCVTN, then scalar and vector fixed point with six fractional bits.
                  0x0e617a9c, 0x0e616b9d, 0x1e18eba9, 0x0f3affbe, 0x0f3ae7df,
                  // TBL wraps from V31 to V0 with Rd == Rn == Rm. TBX preserves invalid indices.
                  0x4e1e63de, 0x0e0410c6,
                  // PMULL uses the low halves. PMULL2 aliases each source in turn.
                  0x0ee2e08d, 0x4ee2e084, 0x4ee2e1a2,
                  // FMOV X10,D20 then pass through D, S, and W. Narrowing clears high bits.
                  0x9e66028a, 0x9e67014c, 0x1e60418e, 0x1e2041ce, 0x1e2601cb, 0x1e2703ef};
    pd_fill(&e, code[8]);
    assert(e.op == PD_LD1R);
    u8 data[44];
    for (int i = 0; i < 44; ++i)
        data[i] = u8(i + 1);
    p.put(Guest::buffer, data, sizeof data);
    p.cpu.v[6].d[1] = ~0ull;
    constexpr u64 pc = 0x20000;
    u32 svc = 0xd4000001;
    File::Bytes bytes(pageSize);
    memcpy(bytes.data(), code, sizeof code);
    memcpy(bytes.data() + sizeof code, &svc, sizeof svc);
    auto image = std::make_shared<Storage>(std::move(bytes), true);
    p.vm->install(pc, {pc + pageSize, Read | Execute, false, image, 0, "/system/test"});
    p.group->clientUntil = p.now() + 1000000;
    p.cpu.x[8] = 124; // sched_yield
    p.cpu.x[1] = 0x41;
    p.cpu.x[4] = 0x40100401;
    p.cpu.v[1].d[0] = 0x4142004144410041;
    p.cpu.v[2].d[1] = 0x0100000000000020;
    p.cpu.v[7].d[0] = 0xff00ff00ff00ff00;
    p.cpu.v[18].d[1] = 0x0204050801020408;
    // SQRDMULH of two minimum signed halfwords saturates and sets FPSR.QC.
    p.cpu.v[21].h[0] = 0x8000;
    p.cpu.v[20].d[0] = 0xbf80000040100000; // 2.25, -1.0
    CPU expected = p.cpu;
    // The second visit can enter a native block. Check both against the
    // single-instruction decoder with the previous results as inputs.
    for (int i = 0; i < 2; ++i) {
        p.cpu.pc = pc;
        p.cpu.fpsr = 8;
        expected.x[14] = p.cpu.x[14] = Guest::buffer;
        expected.x[15] = Guest::buffer + 128;
        p.cpu.x[15] = Guest::buffer + 256;
        for (auto word : code)
            exec_a64(&expected, word);
        p.runSlice(true);
        assert(!p.exception && p.cpu.x[5] == expected.x[5] && p.cpu.x[14] == expected.x[14]);
        assert(p.cpu.x[10] == expected.x[10] && p.cpu.x[11] == expected.x[11]);
        assert(!memcmp(p.cpu.v, expected.v, sizeof expected.v));
        assert(p.cpu.fpsr == (8 | (1u << 27)));
        assert(p.cpu.x[15] == Guest::buffer + 288);
        assert(p.cpu.x[9] == 144 && p.cpu.v[31].d[0] == p.cpu.v[20].d[0]);
        assert(!memcmp(p.pointer(Guest::buffer + 256, Read), data + 8, 32));
    }
}

static void interpreterState(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    // Four increments, MRS x3,CNTVCT_EL0, then a faulting LDR x2,[x1].
    // The timer observes only the instructions before MRS.
    u32 code[pageSize / 4] = {0x91000421, 0x91000421, 0x91000421, 0x91000421, 0xd53be043, 0xf9400022};
    p.cpu.cntkctl_el1 = 2;
    auto run = [&](u64 limit) {
        pd_run(&p.cpu, g.kernel.decoded.get(), reinterpret_cast<const u8 *>(code), &p.exception, limit,
               p.vm->dtlb(), nullptr, false);
    };
    // Stack saves and restores can chain, but must stop at the slice limit.
    // stp x0,x1,[sp] / stp x2,x3,[sp,#16] / ldp x4,x5,[sp] / ldp x6,x7,[sp,#16]
    u32 stack[] = {0xa90007e0, 0xa9010fe2, 0xa94017e4, 0xa9411fe6};
    memcpy(code + 8, stack, sizeof stack);
    p.cpu.pc = 0x20020;
    p.cpu.sp_el[0] = Guest::buffer;
    for (int i = 0; i < 4; ++i)
        p.cpu.x[i] = 0x100000000ull + i;
    p.cpu.x[6] = 0;
    run(3);
    assert(!p.exception && p.cpu.pc == 0x2002c && p.cpu.x[5] == p.cpu.x[1] && !p.cpu.x[6]);
    run(4);
    assert(!p.exception && p.cpu.x[6] == p.cpu.x[2] && p.cpu.x[7] == p.cpu.x[3]);
    // Read TLS, pre-index a signed halfword, then post-index a signed
    // byte into W3. The second sign extension must clear the upper word.
    u32 indexed[] = {0xd53bd041, 0x789fec22, 0x38c01423, 0x78002422};
    memcpy(code + 12, indexed, sizeof indexed);
    p.cpu.tpidr[0] = Guest::buffer + 2;
    u16 value = 0xff80;
    p.put(Guest::buffer, &value, sizeof value);
    run(8);
    assert(!p.exception && p.cpu.x[1] == Guest::buffer + 3 && p.cpu.x[2] == (u64)-128);
    assert(p.cpu.x[3] == 0xffffff80 && p.get<u16>(Guest::buffer + 1) == value);
    // DC ZVA rounds X1 down to a cache line and preserves the next line.
    code[16] = 0xd50b7421;
    p.cpu.sctlr[1] |= SCTLR_DZE;
    p.put(Guest::buffer + 63, &value, sizeof value);
    run(9);
    assert(!p.exception && p.cpu.icount == 9 && p.get<u64>(Guest::buffer) == 0);
    assert(p.get<u16>(Guest::buffer + 63) == 0xff00);
    // LDAXR / ADD / STLXR / CBNZ / LDAR / LDAPRB. A write between
    // slices invalidates the first attempt. The loop retries with fresh data.
    u32 exclusive[] = {0x885ffd2a, 0x1100054a, 0x8808fd2a, 0x35ffffa8, 0xc8dffd2b, 0x38bfc12c};
    memcpy(code + 17, exclusive, sizeof exclusive);
    p.cpu.x[9] = Guest::buffer;
    run(10);
    u32 changed = 0x123;
    p.put(Guest::buffer, &changed, sizeof changed);
    run(12);
    assert(p.cpu.x[8] == 1 && !p.cpu.excl_valid && p.get<u32>(Guest::buffer) == changed);
    run(19);
    assert(!p.exception && !p.cpu.x[8] && p.cpu.x[11] == 0x124 && p.cpu.x[12] == 0x24);
    p.cpu.icount = 0;
    p.cpu.x[1] = 0;
    // The compare fast path must stop before fetching across a page boundary.
    code[pageSize / 4 - 1] = 0xf100003f; // cmp x1, #0
    p.cpu.pc = 0x20ffc;
    run(2);
    assert(!p.exception && p.cpu.cur_insn_pc == 0x20ffc && p.cpu.pc == 0x21000 && p.cpu.icount == 1);
    p.cpu.pc = 0x20000;
    p.cpu.icount = 0;
    run(5);
    assert(!p.exception && p.cpu.x[3] == 1 && p.cpu.pc == 0x20014 && p.cpu.icount == 5);
    run(8);
    assert(p.exception == EC_DABORT_LOWER + 1 && p.faultAddress == 4);
    assert(p.cpu.cur_insn_pc == 0x20014 && p.cpu.pc == p.cpu.cur_insn_pc && p.cpu.icount == 6);
}

static void executableImages(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 pc = 0x20000, alias = pc + 0x4802000000;
    static_assert((alias - pc) % (pageSize * A64_ITLB_ENTRIES) == 0);
    // Different libraries reuse the same address across exec and unmap.
    for (u32 value : {17, 42}) {
        // ADR, ADRP, a literal load and BL must follow the active mapping.
        u32 code[] = {0x1000000a, 0xb000000b, 0x18000069, 0x94000001, 0xd4000001, value};
        File::Bytes bytes(pageSize);
        memcpy(bytes.data(), code, sizeof code);
        // The second call skips a trap and still links to the next word.
        u32 jump[] = {code[0], code[1], 0x18000089, 0x94000002, 0xd4200000, 0xd4000001, value};
        memcpy(bytes.data() + 32, jump, sizeof jump);
        auto image = std::make_shared<Storage>(std::move(bytes), true);
        p.vm->install(pc, {pc + pageSize, Read | Execute, false, image, 0, "/system/test"});
        p.vm->install(alias, {alias + pageSize, Read | Execute, false, image, 0, "/system/test"});
        auto &slot = p.vm->executable[(pc >> 12) % p.vm->executable.size()];
        assert(!slot.first.targets && !slot.second.targets);
        bool foreground = value == 42;
        p.group->clientUntil = foreground ? p.now() + 1000000 : 0;
        for (int i = 0; i < 16; ++i) {
            auto base = (i & 2) ? alias : pc;
            auto entry = base + (i % 2) * 32;
            p.cpu.pc = entry;
            p.cpu.x[8] = 124; // sched_yield
            p.cpu.x[9] = 0;
            auto before = p.cpu.icount;
            // The first visit can predate the gesture. Only the rendering
            // client should compile the shared block on its second visit.
            p.runSlice(i == 2);
            if (i == 2 && g.kernel.nativeBlocks.enabled())
                assert(bool(slot.first.targets) == foreground);
            assert(p.cpu.icount == before + 5 && p.cpu.x[10] == entry && p.cpu.x[11] == base + pageSize);
            assert(p.cpu.x[9] == value && p.cpu.x[30] == entry + 16 && p.cpu.pc == entry + (i % 2 ? 24 : 20));
        }
        if (g.kernel.nativeBlocks.enabled()) {
            assert(slot.first.base == alias && slot.second.base == pc);
            assert(slot.first.targets && slot.first.targets[0]);
            assert(slot.first.targets == slot.second.targets);
            assert(p.vm->protect(alias, alias + pageSize, Read));
            assert(slot.first.base == pc && slot.first.targets && !slot.second.targets);
        }
    }
}

static void chainedPages(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 pc = 0x20000;
    // Load and add in one code page, store and branch back from the next.
    u32 first[] = {0xf9400083, 0x8b000063, 0x140003fe};
    u32 second[] = {0xf9000083, 0xf1000400, 0x54ff7fc1, 0xd4000001};
    // cmp xzr,xzr / ldp x3,x5,[x1] / stp x3,x5,[x2] / cmp x1,#0 / svc #0
    u32 pair[] = {0xeb1f03ff, 0xa9401423, 0xa9001443, 0xf100003f, 0xd4000001};
    // adds x3,x9,#0 / b.eq done / add x3,x3,#2 / tbz x9,#1,done / subs x3,x3,#1 / done: svc
    u32 guards[] = {0xb1000123, 0x54000080, 0x91000863, 0x36080049, 0xf1000463, 0xd4000001};
    // ldp w4,w5,[x9] / ldpsw x6,x7,[x9] / ldrsh x3,[x9,#2] / ldrsb w9,[x9] / ldrsw x10,[x10] / svc
    u32 extend[] = {0x29401524, 0x69401d26, 0x79800523, 0x39c00129, 0xb980014a, 0xd4000001};
    // ldp x4,x5,[sp] / add x6,x4,x5 / str x6,[sp,#16] / add x5,x6,#1
    // ldr x4,[sp,#8] / add sp,sp,#16 / b readStack
    u32 stack[] = {0xa94017e4, 0x8b050086, 0xf9000be6, 0x910004c5, 0xf94007e4, 0x910043ff, 0x14000012};
    u32 readStack[] = {0xf94003e7, 0xd4000001}; // ldr x7,[sp] / svc
    // ldr x4,[x9] / str x4,[x9,#8] / ldr x9,[x9,#8] / svc
    u32 mixed[] = {0xf9400124, 0xf9000524, 0xf9400529, 0xd4000001};
    // add x6,x6,x9 / subs x9,x9,#1 / b.ne -8 / svc
    u32 loop[] = {0x8b0900c6, 0xf1000529, 0x54ffffc1, 0xd4000001};
    // ldp q0,q1,[x9] / stp q1,q0,[x9,#32] / ldr d0,[x9,#32] / svc
    u32 vectors[] = {0xad400520, 0xad010121, 0xfd401120, 0xd4000001};
    File::Bytes bytes(pageSize * 2);
    memcpy(bytes.data() + 352, vectors, sizeof vectors);
    memcpy(bytes.data() + 320, readStack, sizeof readStack);
    memcpy(bytes.data() + 288, loop, sizeof loop);
    memcpy(bytes.data() + 256, mixed, sizeof mixed);
    memcpy(bytes.data() + 224, stack, sizeof stack);
    memcpy(bytes.data() + 192, extend, sizeof extend);
    memcpy(bytes.data() + 128, guards, sizeof guards);
    memcpy(bytes.data() + 160, guards, sizeof guards);
    memcpy(bytes.data(), first, sizeof first);
    memcpy(bytes.data() + pageSize, second, sizeof second);
    memcpy(bytes.data() + 64, pair, sizeof pair);
    auto image = std::make_shared<Storage>(std::move(bytes), true);
    p.vm->install(pc, {pc + 2 * pageSize, Read | Execute, false, image, 0, "/system/test"});
    p.map(Guest::buffer + pageSize, pageSize, Read | Write);
    // An interpreter slice may follow a cached page through a back edge,
    // but must stop at the branch if the target loses execute permission.
    auto interpret = [&] {
        p.cpu.pc = pc;
        p.cpu.x[0] = 2;
        p.cpu.x[4] = Guest::buffer;
        pd_run(&p.cpu, g.kernel.decoded.get(), p.pointer(pc, Execute), &p.exception,
               p.cpu.icount + 6, p.vm->dtlb(), nullptr, true);
    };
    assert(p.pointer(pc + pageSize, Execute));
    interpret();
    assert(p.cpu.pc == pc && p.cpu.icount == 6 && p.get<u64>(Guest::buffer) == 2);
    assert(p.vm->protect(pc + pageSize, pc + 2 * pageSize, Read));
    interpret();
    assert(p.cpu.pc == pc + pageSize && p.cpu.icount == 9);
    assert(p.vm->protect(pc + pageSize, pc + 2 * pageSize, Read | Execute));
    // Reuse the same native blocks after growing the renderer's table.
    constexpr u64 high = Guest::buffer + A64_DTLB_ENTRIES * pageSize;
    p.map(high, pageSize, Read | Write);
    for (auto address : {Guest::buffer, high, Guest::buffer + pageSize - 1}) {
        if (address == high) {
            p.vm->expandTranslations();
            assert(p.vm->index(high) != p.vm->index(Guest::buffer));
        }
        u64 zero = 0;
        p.put(address, &zero, sizeof zero);
        auto before = p.cpu.icount;
        p.cpu.pc = pc;
        p.cpu.x[0] = 32;
        p.cpu.x[4] = address;
        p.cpu.x[8] = 124;
        p.runSlice();
        assert(p.cpu.icount == before + 32 * 6 + 1 && p.get<u64>(address) == 528);
        assert(p.cpu.pc == pc + pageSize + sizeof second);
    }
    // Warm the back edge, then exit from each iteration of the native block.
    for (unsigned n : {40u, 1u, 2u, 3u, 4u, 5u}) {
        auto before = p.cpu.icount;
        p.cpu.pc = pc + 288;
        p.cpu.x[6] = 0;
        p.cpu.x[9] = n;
        p.runSlice();
        assert(p.cpu.icount == before + 3 * n + 1 && p.cpu.x[6] == n * (n + 1) / 2);
        assert(p.cpu.x[9] == 0 && p.cpu.nzcv == 0x60000000);
    }
    // Warm opposite paths in two copies, then exercise each exit. Neither
    // path may see the later flags, register value or retirement count.
    for (int i = 0; i < 22; ++i) {
        int step = i / 2;
        unsigned value = step < 8 ? (i % 2 ? 0 : 2) : step - 8;
        auto before = p.cpu.icount;
        p.cpu.pc = pc + (i % 2 ? 160 : 128);
        p.cpu.x[9] = value;
        p.runSlice();
        assert(p.cpu.icount == before + (value == 0 ? 3 : value == 1 ? 5 : 6));
        assert(p.cpu.x[3] == (value ? 3 : 0));
        assert(p.cpu.nzcv == (value == 0 ? 0x40000000 : value == 1 ? 0 : 0x20000000));
    }
    // Both the fused and single loads overwrite their base. Exercise the
    // same signed extensions on a cache hit and a cross-page helper call.
    for (int i = 0; i < 9; ++i) {
        u64 address = Guest::buffer + (i == 8 ? pageSize - 1 : 0);
        u64 data = 0xf00d000180010080;
        p.put(address, &data, sizeof data);
        p.cpu.pc = pc + 192;
        p.cpu.x[9] = p.cpu.x[10] = address;
        p.runSlice();
        assert(p.cpu.x[4] == 0x80010080 && p.cpu.x[5] == 0xf00d0001);
        assert(p.cpu.x[6] == 0xffffffff80010080 && p.cpu.x[7] == 0xfffffffff00d0001);
        assert(p.cpu.x[3] == 0xffffffffffff8001 && p.cpu.x[9] == 0xffffff80);
        assert(p.cpu.x[10] == 0xffffffff80010080);
    }
    // The last iteration splits the first vector pair across two pages.
    for (int i = 0; i < 9; ++i) {
        u64 address = Guest::buffer + (i == 8 ? pageSize - 16 : 0);
        u64 data[] = {11, 22, 33, 44};
        p.put(address, data, sizeof data);
        p.cpu.pc = pc + 352;
        p.cpu.x[9] = address;
        p.runSlice();
        assert(p.get<u64>(address + 40) == 44 && p.get<u64>(address + 48) == 11);
        assert(p.cpu.v[0].d[0] == 33 && p.cpu.v[0].d[1] == 0);
    }
    u64 words[] = {123, 456};
    // The same stack accesses fit one writable page, then span two pages.
    // The next block must see the updated SP in both cases.
    for (int i = 0; i < 9; ++i) {
        u64 base = Guest::buffer + (i == 8 ? pageSize - 16 : 0);
        p.put(base, words, sizeof words);
        p.cpu.sp_el[0] = base;
        p.cpu.pc = pc + 224;
        p.runSlice();
        assert(p.cpu.sp_el[0] == base + 16 && p.cpu.x[4] == 456 && p.cpu.x[7] == 579);
    }
    // Warm both execution paths, then fault only the second half of a pair.
    // The fault identifies the start of the access, and LDP commits neither register.
    p.put(Guest::buffer, words, sizeof words);
    for (int i = 0; i < 8; ++i) {
        p.cpu.pc = pc + 64;
        p.cpu.x[1] = Guest::buffer;
        p.cpu.x[2] = Guest::buffer + 16;
        p.runSlice();
    }
    assert(p.get<u64>(Guest::buffer + 24) == 456);
    constexpr u64 alias = 0x4802223000;
    p.vm->install(alias, {alias + pageSize, Read | Execute, false, image, 0, "/system/test"});
    constexpr u64 edge = Guest::buffer + 2 * pageSize - 8;
    for (int reg : {1, 2}) {
        auto before = p.cpu.icount;
        p.cpu.pc = alias + 64;
        p.cpu.x[1] = Guest::buffer;
        p.cpu.x[reg] = edge;
        p.cpu.x[3] = p.cpu.x[5] = 99;
        p.cpu.nzcv = 0;
        p.exception = 0;
        try {
            p.runSlice();
            assert(false);
        } catch (const std::runtime_error &) {
            assert(p.exception == EC_DABORT_LOWER + 1 && p.faultAddress == edge);
            assert(p.cpu.cur_insn_pc == alias + 64 + reg * 4);
            assert(p.cpu.icount == before + reg + 1);
            assert(p.cpu.nzcv == 0x60000000);
            if (reg == 1)
                assert(p.cpu.x[3] == 99 && p.cpu.x[5] == 99);
        }
    }
    // Run the same hot blocks after mprotect. The load must still succeed
    // while the store faults. An empty cache slot must never match page zero.
    assert(p.vm->protect(Guest::buffer, Guest::buffer + pageSize, Read));
    for (u64 address : {Guest::buffer, u64(0)}) {
        p.cpu.pc = pc;
        p.cpu.x[0] = 1;
        p.cpu.x[4] = address;
        p.exception = 0;
        try {
            p.runSlice();
            assert(false);
        } catch (const std::runtime_error &) {
            assert(p.exception == EC_DABORT_LOWER + 1 && p.faultAddress == address);
            assert(p.cpu.pc == (address ? pc + pageSize : pc));
        }
    }
    // A shared probe must preserve the load's result on a later store
    // fault, and a cached write-only page must never admit that load.
    constexpr auto data = Guest::buffer + pageSize;
    p.put(data, words, sizeof words);
    for (int i = 0; i < 8; ++i) {
        p.exception = 0;
        p.cpu.pc = pc + 256;
        p.cpu.x[9] = data;
        p.runSlice();
        assert(p.cpu.x[9] == words[0]);
    }
    for (int mode : {Read, Write}) {
        assert(p.vm->protect(data, data + pageSize, mode) && p.pointer(data, mode));
        p.cpu.pc = pc + 256;
        p.cpu.x[9] = data;
        p.cpu.x[4] = 0;
        p.exception = 0;
        try {
            p.runSlice();
            assert(false);
        } catch (const std::runtime_error &) {
            assert(p.faultAddress == data + (mode == Read ? 8 : 0));
            assert(p.cpu.x[4] == (mode == Read ? words[0] : 0));
        }
    }
}

static void activityRecognition(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr auto addr = Guest::buffer;
    p.uid = p.gid = 3034;
    p.capabilities[0] = 0;
    auto fd = Guest::call(p, 56, -100, g.text("/dev/ar"), 2);
    assert(fd >= 0 && Guest::call(p, 63, fd, addr, 1024) == 4);
    assert(p.get<u32>(addr) == 0 && Guest::call(p, 63, fd, addr, 1024) == 0);

    auto events = Guest::call(p, 198, 16, 3 | 04000, 16);
    u32 endpoint[] = {16, 0x20000u | u32(p.pid), 0};
    p.put(addr, endpoint, sizeof endpoint);
    assert(Guest::call(p, 200, events, addr, sizeof endpoint) == 0);
    assert(Guest::call(p, 29, fd, 0x464cfff4, addr + 4) == 0);
    assert(p.table->get(fd)->activityPort == endpoint[1]);
    assert(Guest::call(p, 207, events, addr, 128) == -11);
}

static void motionHub(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto address = Guest::buffer;
    p.capabilities[0] = 0;
    assert(Guest::call(p, 56, -100, g.text("/dev/motionhub"), 2) == -13);
    p.uid = p.gid = 3033;
    auto fd = Guest::call(p, 56, -100, address, 2);
    assert(fd >= 0);
    auto control = [&](u32 command, u16 motion) {
        p.put(address, &motion, sizeof motion);
        return Guest::call(p, 29, fd, command, address);
    };
    assert(control(0x4002b107, 25) == 0 && control(0x4002b101, 35) == 0);
    assert(p.table->get(fd)->motion->enabled[35]);
    assert(control(0x4002b101, 255) == -22 && control(0x4002b102, 35) == 0);

    assert(!p.table->get(fd)->motion->enabled[35]);
    // A stationary board should leave the reader asleep across unrelated I/O.
    assert(p.ready(p.table->get(fd)) == 0);
    assert(Guest::call(p, 25, fd, 4, 04002) == 0);
    assert(Guest::call(p, 63, fd, address, 1024) == -11);
    assert(Guest::call(p, 25, fd, 4, 2) == 0);
    Guest::call(p, 63, fd, address, 1024);
    ++g.kernel.revision;
    assert(p.wait == Process::Wait::IO && p.waitRevision == p.waitToken());
}

static void watchdog(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto &wd = g.kernel.watchdog;
    p.uid = p.gid = 1100;
    p.capabilities[0] = 0;
    auto open = [&] { return Guest::call(p, 56, -100, g.text("/dev/watchdog"), 2); };
    auto fd = open();
    auto alias = Guest::call(p, 23, fd);
    assert(fd >= 0 && alias >= 0 && Guest::call(p, 57, fd) == 0 && open() == -16);
    auto control = [&](u32 command, int value = 0) {
        p.put(Guest::buffer, &value, sizeof value);
        return Guest::call(p, 29, alias, command, Guest::buffer);
    };
    assert(control(0xc0045706, 30) == 0 && control(0xc0045708, 30) == -22);
    assert(control(0xc0045708, 5) == 0);
    g.kernel.elapsed += 25'000'000'000;
    assert(wd.alert == p.now() && control(0x8004570a) == 0 && p.get<int>(Guest::buffer) == 5);
    wd.check(p);
    assert(control(0x80045701) == 0 && (p.get<int>(Guest::buffer) & 0x200));
    assert(wd.alert == wd.deadline && control(0x80045705) == 0);
    g.kernel.elapsed += 10'000'000'000;
    assert(Guest::call(p, 64, alias, Guest::buffer, 1) == 1);
    g.kernel.elapsed += 30'000'000'000;
    assert(wd.deadline == p.now());
    wd.check(p);
    assert(!wd.alert && control(0x5705) == 0 && wd.alert);
    assert(Guest::call(p, 57, alias) == 0 && wd.owner.expired() && open() >= 0);
}

static void eventWaits(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto &other = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x500 | 17)); // CLONE_VM | CLONE_FILES
    auto set = Guest::call(p, 20);
    auto counter = Guest::call(p, 19);
    auto timer = Guest::call(p, 85, 1);
    constexpr auto addr = Guest::buffer;
    u64 mask[] = {1, 42}, alarm[] = {0, 0, 0, 1000000};
    p.put(addr, mask, sizeof mask);
    p.put(addr + 64, alarm, sizeof alarm);
    auto outer = Guest::call(p, 20);
    assert(Guest::call(p, 21, outer, 1, set, addr) == 0);
    Guest::call(p, 22, outer, addr + 32, 1, -1);
    assert(Guest::call(other, 21, set, 1, counter, addr) == 0 && p.waitRevision != p.waitToken());
    p.dispatch();
    assert(Guest::call(other, 86, timer, 0, addr + 64) == 0);
    assert(p.wait == Process::Wait::IO && p.waitRevision == p.waitToken());
    assert(Guest::call(other, 64, counter, addr, 8) == 8 && p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.cpu.x[0] == 1 && p.get<u64>(addr + 40) == 42);
    assert(Guest::call(p, 22, set, addr + 32, 1, 0) == 1);
    assert(Guest::call(other, 63, counter, addr + 32, 8) == 8);
    Guest::call(p, 22, set, addr + 32, 1, -1);
    assert(Guest::call(other, 21, set, 1, timer, addr) == 0 && p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.wakeTime == p.now() + 1000000);
    assert(Guest::call(other, 86, timer, 0, addr + 64) == 0 && p.waitRevision != p.waitToken());
    p.dispatch();
    g.kernel.elapsed += 1000000;
    p.dispatch();
    assert(p.wait == Process::Wait::None && p.cpu.x[0] == 1);
    assert(Guest::call(other, 63, timer, addr + 32, 8) == 8);
    Guest::call(p, 22, set, addr + 32, 1, -1);
    assert(Guest::call(other, 57, set) == 0 && p.waitRevision != p.waitToken());
    p.dispatch();
    assert((s64)p.cpu.x[0] == -9);
}

static void blockingReads(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto &other = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x500 | 17));
    constexpr auto addr = Guest::buffer;
    auto counter = Guest::call(p, 19), unrelated = Guest::call(p, 19);
    assert(Guest::call(p, 199, 1, 1, 0, addr + 64) == 0);
    u64 value = 1;
    p.put(addr, &value, 8);
    auto transfer = [&](int reader, int writer) {
        Guest::call(p, 63, reader, addr + 8, 8);
        assert(p.wait == Process::Wait::IO);
        assert(Guest::call(other, 64, unrelated, addr, 8) == 8 && p.waitToken() == p.waitRevision);
        assert(Guest::call(other, 64, writer, addr, 8) == 8 && p.waitToken() != p.waitRevision);
        p.dispatch();
        assert(p.cpu.x[0] == 8 && p.get<u64>(addr + 8) == value);
    };
    transfer(counter, counter);
    transfer(p.get<int>(addr + 64), p.get<int>(addr + 68));
}

static void processEvents(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr auto addr = Guest::buffer;
    u64 mask[] = {1, 42}, bits = 1ull << 9;
    p.put(addr, mask, sizeof mask);
    p.put(addr + 16, &bits, 8);
    p.blocked = ~0ull;
    auto signals = Guest::call(p, 74, -1, addr + 16, 8);
    auto set = Guest::call(p, 20), counter = Guest::call(p, 19);
    int child = (int)Guest::call(p, 220, 0x500 | 17);
    auto &other = *g.kernel.tasks.at(child);
    auto process = Guest::call(p, 434, child);
    assert(Guest::call(p, 21, set, 1, signals, addr) == 0);
    assert(Guest::call(p, 21, set, 1, process, addr) == 0);
    Guest::call(p, 22, set, addr + 32, 1, -1);
    assert(Guest::call(other, 64, counter, addr, 8) == 8 && p.waitRevision == p.waitToken());
    assert(g.kernel.signal(child, 10) == 0 && p.waitRevision == p.waitToken());
    assert(g.kernel.signal(p.tid, 10, true) == 0 && p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.cpu.x[0] == 1 && Guest::call(p, 63, signals, addr + 32, 128) == 128);
    assert(p.get<int>(addr + 32) == 10);

    assert(g.kernel.signal(p.pid, 1) == 0);
    Guest::call(p, 63, signals, addr + 32, 128);
    assert(p.wait == Process::Wait::IO);
    assert(Guest::call(other, 74, signals, addr, 8) == signals && p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.cpu.x[0] == 128 && p.get<int>(addr + 32) == 1);
    Guest::call(p, 22, set, addr + 32, 1, -1);
    other.terminate(0, true);
    g.kernel.reap();
    assert(p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.cpu.x[0] == 1 && p.ready(p.table->get(process)) == 1);
    assert(Guest::call(p, 260, child) == child && p.ready(p.table->get(process)) == 17);

    // Standard signals coalesce, even when a different child is now waitable.
    int next = (int)Guest::call(p, 220, 17);
    g.kernel.tasks.at(next)->terminate(9, true);
    g.kernel.reap();
    bits = 1ull << 16;
    p.put(addr, &bits, 8);
    assert(Guest::call(p, 74, signals, addr, 8) == signals);
    assert(Guest::call(p, 63, signals, addr, 128) == 128);
    assert(p.get<int>(addr + 12) == child && p.get<int>(addr + 8) == 1);
    assert(Guest::call(p, 95, 1, next, addr, 4) == 0);
    assert(p.get<int>(addr + 8) == 2 && p.get<int>(addr + 24) == 9);

    (*p.group->actions)[17].flags = 2; // SA_NOCLDWAIT
    next = (int)Guest::call(p, 220, 17);
    g.kernel.tasks.at(next)->terminate(15, true);
    g.kernel.reap();
    assert(Guest::call(p, 260, next) == -10);
    assert(Guest::call(p, 63, signals, addr, 128) == 128);
    assert(p.get<int>(addr + 12) == next && p.get<int>(addr + 8) == 2 && p.get<int>(addr + 40) == 15);
}

static void pollWaits(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto &other = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x500 | 17));
    constexpr auto addr = Guest::buffer;
    auto fd = Guest::call(p, 19), otherFD = Guest::call(p, 19);
    u64 value = 1;
    p.put(addr, &value, 8);
    for (int nr : {72, 73}) {
        auto mask = nr == 72 ? 1ull << fd : (1ull << 32) | fd;
        p.put(addr + 8, &mask, 8);
        if (nr == 72)
            Guest::call(p, nr, fd + 1, addr + 8);
        else
            Guest::call(p, nr, addr + 8, 1);
        assert(p.wait == Process::Wait::IO);
        assert(Guest::call(other, 64, otherFD, addr, 8) == 8 && p.waitRevision == p.waitToken());
        assert(Guest::call(other, 64, fd, addr, 8) == 8 && p.waitRevision != p.waitToken());
        p.dispatch();
        assert(p.cpu.x[0] == 1 && p.eventSources.empty());
        assert(p.get<u64>(addr + 8) == (nr == 72 ? mask : mask | (1ull << 48)));
        assert(Guest::call(p, 63, fd, addr + 16, 8) == 8);
    }
    u64 delay[] = {0, 500000};
    p.put(addr, delay, sizeof delay);
    Guest::call(p, 73, 0, 0, addr);
    assert(p.wait == Process::Wait::Timer && p.deadline == p.now() + delay[1]);
}

static void socketEdges(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 addr = Guest::buffer;
    assert(Guest::call(p, 199, 1, 1, 0, addr + 64) == 0); // UNIX stream pair
    auto reader = p.get<int>(addr + 64), writer = p.get<int>(addr + 68);
    auto &other = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x100 | 17));
    assert(Guest::call(p, 57, writer) == 0);
    auto set = Guest::call(p, 20);
    u64 mask[] = {0x80000001, 37};
    p.put(addr, mask, sizeof mask);
    assert(Guest::call(p, 21, set, 1, reader, addr) == 0);
    Guest::call(p, 22, set, addr + 32, 1, -1);
    auto counter = Guest::call(other, 19);
    assert(Guest::call(other, 64, counter, addr, 8) == 8);
    assert(p.wait == Process::Wait::IO && p.waitRevision == p.waitToken());
    // A second send wakes edge-triggered readers even with unread bytes.
    for (int i = 0; i < 2; ++i) {
        assert(Guest::call(other, 64, writer, addr, 1) == 1 && p.waitRevision != p.waitToken());
        p.dispatch();
        assert(p.cpu.x[0] == 1 && p.get<u64>(addr + 40) == 37);
        Guest::call(p, 22, set, addr + 32, 1, -1);
        assert(p.wait == Process::Wait::IO);
    }
    // Last close in a different descriptor table must wake the peer.
    assert(Guest::call(other, 57, writer) == 0 && p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.cpu.x[0] == 1 && (p.get<u32>(addr + 32) & 16));
}

static void genericNetlink(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr auto addr = Guest::buffer;
    auto fd = Guest::call(p, 198, 16, 3 | 04000, 16); // NETLINK_GENERIC
    u32 endpoint[] = {16, 0x20001, 0};
    p.put(addr, endpoint, sizeof endpoint);
    assert(fd >= 0 && Guest::call(p, 200, fd, addr, sizeof endpoint) == 0);
    assert(Guest::call(p, 207, fd, addr, 128) == -11);

    // Resolve nlctrl by name, then enumerate the families with a multipart dump.
    u32 query[] = {32, (1u << 16) | 16, 42, 0, 3, (2u << 16) | 11, 0, 0};
    memcpy(query + 6, "nlctrl", 7);
    auto request = [&] {
        p.put(addr, query, query[0]);
        assert(Guest::call(p, 206, fd, addr, query[0]) == query[0]);
        return Guest::call(p, 207, fd, addr, 128);
    };
    assert(request() >= 40 && p.get<u32>(addr + 8) == 42 && p.get<u32>(addr + 12) == endpoint[1]);
    assert(p.get<u8>(addr + 16) == 1 && p.get<u16>(addr + 24) == 16 && p.stringAt(addr + 32) == "nlctrl");
    memcpy(query + 6, "absent", 7);
    assert(request() >= 36 && p.get<u16>(addr + 4) == 2 && p.get<int>(addr + 16) == -2);
    query[0] = 20;
    query[1] |= 0x300u << 16;
    assert(request() >= 40 && p.get<u16>(addr + 6) == 2);
    assert(Guest::call(p, 207, fd, addr, 128) == 20 && p.get<u16>(addr + 4) == 3);
}

static void ueventEdges(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto &other = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x500 | 17));
    constexpr auto addr = Guest::buffer;
    auto fd = Guest::call(p, 198, 16, 2, 15); // NETLINK_KOBJECT_UEVENT
    auto set = Guest::call(p, 20), counter = Guest::call(p, 19);
    u64 mask[] = {0x80000001, 42};
    p.put(addr, mask, sizeof mask);
    assert(Guest::call(p, 21, set, 1, fd, addr) == 0);
    Guest::call(p, 22, set, addr + 32, 1, -1);
    assert(Guest::call(other, 64, counter, addr, 8) == 8 && p.waitRevision == p.waitToken());
    u32 subscription[] = {16, 0, 1};
    p.put(addr, subscription, sizeof subscription);
    assert(Guest::call(other, 200, fd, addr, sizeof subscription) == 0 && p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.cpu.x[0] == 1 && p.get<u64>(addr + 40) == 42);
    assert(Guest::call(p, 22, set, addr, 1, 0) == 0);
    sm_device_keyboard(&g.device, true);
    g.kernel.deliverInput();
    assert(Guest::call(p, 22, set, addr, 1, 0) == 1);
}

static void counterEdges(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr auto addr = Guest::buffer;
    auto counter = Guest::call(p, 19);
    auto set = Guest::call(p, 20);
    u64 mask[] = {0x80000001, 9};
    p.put(addr, mask, sizeof mask);
    assert(Guest::call(p, 21, set, 1, counter, addr) == 0);
    auto poll = [&] { return Guest::call(p, 22, set, addr + 32, 1, 0); };
    u64 value = 1;
    p.put(addr, &value, sizeof value);
    assert(Guest::call(p, 64, counter, addr, 8) == 8 && poll() == 1 && poll() == 0);
    // A drain followed by another write need not have an intervening poll.
    assert(Guest::call(p, 63, counter, addr, 8) == 8);
    assert(Guest::call(p, 64, counter, addr, 8) == 8 && poll() == 1);
    assert(Guest::call(p, 64, counter, addr, 8) == 8 && poll() == 1);
    value = ~u64(3);
    p.put(addr, &value, sizeof value);
    assert(Guest::call(p, 64, counter, addr, 8) == 8);
    assert(p.ready(p.table->get(counter)) == 1);
}

static void binderWaits(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto fd = Guest::call(p, 56, -100, g.text("/dev/binder"), 2);
    assert(fd >= 0);
    constexpr u64 addr = Guest::buffer;
    // A poll gains interest in Binder even through a nested epoll set.
    auto outer = Guest::call(p, 20);
    auto inner = Guest::call(p, 20);
    u64 mask[] = {1, 7};
    p.put(addr, mask, sizeof mask);
    assert(Guest::call(p, 21, outer, 1, inner, addr) == 0);
    Guest::call(p, 22, outer, addr + 32, 1, -1);
    ++g.kernel.binderRevision;
    assert(p.wait == Process::Wait::IO && p.waitRevision == p.waitToken());
    p.finishWait(-4);
    assert(Guest::call(p, 21, inner, 1, fd, addr) == 0);
    Guest::call(p, 22, outer, addr + 32, 1, -1);
    auto &queue = g.kernel.binder(0).peers[p.pid].queue;
    queue.push_back({0x7206});
    ++g.kernel.binderRevision;
    assert(p.wait == Process::Wait::IO && p.waitRevision != p.waitToken());
    p.dispatch();
    assert(p.cpu.x[0] == 1 && p.get<u64>(addr + 40) == 7);
    queue.clear();

    u64 request[] = {0, 0, 0, 64, 0, addr + 64};
    p.put(addr, request, sizeof request);
    Guest::call(p, 29, fd, 0xc0306201, addr);
    auto &peer = g.kernel.binder(0).peers.at(p.pid);
    auto &thread = peer.threads.at(p.tid);
    assert(p.wait == Process::Wait::Binder);
    ++g.kernel.revision;
    assert(p.waitRevision == p.waitToken());
    peer.queue.push_back({0x7206}); // BR_TRANSACTION_COMPLETE
    assert(!p.binderReader.ready(p.table->closed)); // not a looper
    thread.queue.push_back({0x7206});
    assert(p.binderReader.ready(p.table->closed));
    p.dispatch();
    assert(p.wait == Process::Wait::None && p.get<u64>(addr + 32) == 8);
    peer.queue.clear();
    thread.looper = true;
    p.put(addr, request, sizeof request);
    Guest::call(p, 29, fd, 0xc0306201, addr);
    assert(thread.sleeping && !p.binderReader.ready(p.table->closed));
    peer.queue.push_back({0x7206});
    assert(p.binderReader.ready(p.table->closed));
    peer.queue.clear();
    assert(p.table->close(fd) == 0 && p.binderReader.ready(p.table->closed));
    assert(p.waitRevision != p.waitToken());
    p.dispatch();
    assert(!thread.sleeping && p.wait == Process::Wait::None && (s64)p.cpu.x[0] == -9);
}

static void binderPriority(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto &server = *g.kernel.tasks.at((int)Guest::call(p, 220, 17));
    auto &b = g.kernel.binder(0);
    for (auto task : {&p, &server})
        assert(b.map(*task, 0x20000, pageSize) == 0x20000);
    assert(b.ioctl(server, 0x6207, 0, false) == 0); // BINDER_SET_CONTEXT_MGR
    auto &client = b.peers.at(p.pid).threads[p.tid];
    auto &worker = b.peers.at(server.pid).threads[server.tid];
    worker.looper = true;
    p.nice = -10;
    server.nice = 5;
    g.kernel.interactionUntil = server.backgroundUntil = server.backgroundElapsed = 1000;
    assert(server.deferForInput(1));
    auto receive = [&](Process &task, Binder::Thread &thread) {
        u64 used = 0;
        assert(b.read(task, thread, Guest::buffer, 256, used, true) == 0 && used >= 72);
    };
    // A launch can enter top-app after the service has accepted the call.
    assert(!b.transact(p, client, {}, false, 0));
    receive(server, worker);
    assert(server.deferForInput(1));
    p.topAppUntil = p.now() + 1;
    assert(!server.deferForInput(1));
    assert(!b.transact(server, worker, {}, true, 0));
    receive(p, client);
    u64 completed = 0;
    assert(b.read(server, worker, Guest::buffer, 256, completed, true) == 0 && completed == 8);
    assert(server.deferForInput(1));
    p.topAppUntil = 0;

    // The caller owns graphics state but has never presented a surface.
    // A callback must not mark the server as a rendering client.
    gpu::Request request{gpu::Op::MakeCurrent};
    p.put(Guest::buffer, &request, sizeof request);
    assert(p.graphicsCall(gpu::Dispatch, Guest::buffer) == 0);
    Binder::Transaction tx{};
    tx.flags = 1; // TF_ONE_WAY
    assert(!b.transact(p, client, tx, false, 0));
    receive(server, worker);
    assert(server.effectiveNice() == 5 && server.deferForInput(1));

    assert(!b.transact(p, client, {}, false, 0));
    receive(server, worker);
    assert(server.effectiveNice() == -10 && !server.deferForInput(1));
    // The foreground request needs another thread in the server to release a lock.
    auto &peer = *g.kernel.tasks.at((int)Guest::call(server, 220, 0x10900));
    peer.backgroundUntil = peer.backgroundElapsed = 1000;
    assert(peer.deferForInput(1));
    constexpr u64 lock = Guest::buffer + 512;
    Guest::call(server, 98, lock, 128, server.get<u32>(lock));
    assert(server.wait == Process::Wait::Futex && !peer.deferForInput(1));
    peer.servedFutex = peer.group->foregroundFutexGeneration;
    assert(peer.deferForInput(1) && Guest::call(peer, 98, lock, 129, 1) == 1);
    Guest::call(server, 98, lock, 128, server.get<u32>(lock));
    assert(!peer.deferForInput(1));
    assert(Guest::call(peer, 98, lock, 129, 1) == 1 && peer.deferForInput(1));
    auto &child = *g.kernel.tasks.at((int)Guest::call(server, 220, 17));
    assert(child.effectiveNice() == 5 && !child.binderPriority.foreground);

    // A synchronous callback goes directly to the blocked caller.
    auto node = std::make_shared<Binder::Node>(Binder::Node{p.pid, 1, 0, 0});
    b.peers.at(server.pid).handles[1] = {node, 1};
    assert(!b.transact(server, worker, {.target = 1}, false, 0));
    receive(p, client);
    assert(p.binderPriority.nice == -10 && p.binderPriority.foreground);
    assert(!b.transact(p, client, {}, true, 0));
    receive(server, worker);
    assert(!p.binderPriority.foreground && !server.deferForInput(1));
    assert(!b.transact(server, worker, {}, true, 0));
    assert(server.effectiveNice() == 5 && server.deferForInput(1));
}

static void syscallFilters(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    p.noNewPrivileges = true;
    struct Op {
        u16 op;
        u8 yes, no;
        u32 value;
    };
    auto install = [&](std::initializer_list<Op> code) {
        u64 header[] = {code.size(), Guest::buffer + 16};
        p.put(Guest::buffer, header, sizeof header);
        p.put(header[1], code.begin(), code.size() * sizeof(Op));
        assert(Guest::call(p, 277, 1, 0, Guest::buffer) == 0);
    };
    // getpid is fixed. Other decisions depend on argument zero.
    install({{0x20, 0, 0, 0}, {0x15, 0, 1, 172}, {6, 0, 0, 0x50009},
             {0x20, 0, 0, 16}, {0x15, 0, 1, 7}, {6, 0, 0, 0x50016}, {6, 0, 0, 0x7fff0000}});
    assert(Guest::call(p, 172) == -9 && Guest::call(p, 172, 7) == -9);
    assert(Guest::call(p, 173) == p.group->parent);
    assert(Guest::call(p, 173, 7) == -22);
    // A new child filter checks the PC. Keep the parent's dynamic rule too.
    install({{0x20, 0, 0, 8}, {0x15, 0, 1, 0x5000}, {6, 0, 0, 0x5000d}, {6, 0, 0, 0x7fff0000}});
    assert(Guest::call(p, 173) == p.group->parent);
    assert(Guest::call(p, 173, 7) == -22);
    p.cpu.pc = 0x5000;
    assert(Guest::call(p, 173) == -13);
}

static void scheduling(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 addr = Guest::buffer;
    int priority = 10;
    p.put(addr, &priority, 4);
    assert(Guest::call(p, 167, 30) == 50000);
    assert(Guest::call(p, 167, 29, 80000) == 0 && p.latestWake(10000) == 90000);
    auto normal = p.quantum();
    assert(Guest::call(p, 119, 0, 0x40000002, addr) == 0);
    assert(p.latestWake(10000) == 10000);
    assert(Guest::call(p, 120) == 0x40000002 && p.quantum() > normal);
    assert(Guest::call(p, 275, 0, addr, 48) == 0 && p.get<int>(addr + 20) == 10);
    assert(Guest::call(p, 127, 0, addr + 48) == 0 && p.get<u64>(addr + 56) == p.nanoseconds(p.quantum()));
    int child = (int)Guest::call(p, 220, 17);
    auto &c = *g.kernel.tasks.at(child);
    assert(Guest::call(c, 167, 30) == 80000 && c.latestWake(10000) == 90000);
    assert(Guest::call(c, 167, 29, 1) == 0 && Guest::call(c, 167, 29, 0) == 0);
    assert(Guest::call(c, 167, 30) == 80000);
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

static void futexOrder(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto thread = [&]() -> Process & { return *g.kernel.tasks.at((int)Guest::call(p, 220, 0x10900)); };
    auto &later = thread(), &first = thread(), &realtime = thread();
    constexpr u64 queue = Guest::buffer, other = queue + 4;
    int priority = 2;
    p.put(queue + 8, &priority, 4);
    assert(Guest::call(p, 119, realtime.tid, 1, queue + 8) == 0);

    // Move a regular waiter behind a higher TID already on the destination.
    Guest::call(first, 98, queue, 128, 0);
    Guest::call(later, 98, other, 128, 0);
    assert(Guest::call(p, 98, other, 131, 0, 1, queue) == 1);
    Guest::call(realtime, 98, queue, 128, 0);
    for (auto *next : {&realtime, &first, &later}) {
        assert(Guest::call(p, 98, queue, 129, 1) == 1);
        assert(next->wait == Process::Wait::None);
    }
    assert(g.kernel.futexWaiters.empty());
}

static void sleepingThread(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto &thread = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x10900));
    constexpr u64 addr = Guest::buffer;
    Guest::call(thread, 98, addr, 128, 0); // FUTEX_WAIT_PRIVATE
    assert(thread.wait == Process::Wait::Futex);

    auto fd = Guest::call(p, 56, -100, g.text("/dev/binder", 128), 2);
    auto &reader = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x10d00)); // also share files
    u64 request[] = {0, 0, 0, 64, 0, addr + 256};
    p.put(addr + 128, request, sizeof request);
    Guest::call(reader, 29, fd, 0xc0306201, addr + 128);
    assert(reader.wait == Process::Wait::Binder);

    // Wake both waiters without rebuilding the round or changing the Binder
    // revision. The reader saves its ioctl result in x9 before sched_yield.
    const u32 loop[] = {0xd4000001, 0x17ffffff, 0xaa0003e9, 0xd2800f88, 0xd4000001};
    p.map(addr + pageSize, pageSize, Read | Write | Execute);
    p.put(addr + pageSize, loop, sizeof loop);
    p.cpu.pc = thread.cpu.pc = addr + pageSize;
    reader.cpu.pc = p.cpu.pc + 8;
    p.cpu.x[8] = thread.cpu.x[8] = 124;
    __block int round = 0;
    p.running = ^bool(u64) {
        if (++round == 2) {
            assert(p.kernel->wake(thread.futex, 1) == 1);
            assert(p.table->close(fd) == 0);
        }
        if (round == 3) {
            assert(thread.cpu.icount == 1);
            assert(reader.cpu.icount == 3 && (s64)reader.cpu.x[9] == -9);
            p.terminate(0, true);
        }
        return true;
    };
    g.kernel.run(std::move(g.kernel.tasks.at(1)));
    assert(round == 3);
}

static void controlGroups(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto &thread = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x10900));
    const std::string root = "/dev/cpuset", top = root + "/top-app";
    p.scratch->mountGroups(root, "cpuset");
    p.scratch->addGroup(top, root, "cpuset");
    assert(thread.writeControl(top + "/tasks", "0") == 1);
    assert(thread.groupPath(root) == top && p.groupPath(root) == root);
    assert(thread.rendering() && !p.rendering());
    // Only a new foreground leader may extend an ongoing input window.
    auto tick = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    g.kernel.interactionUntil = tick;
    assert(!g.kernel.interacting(tick));
    assert(p.writeControl(top + "/cgroup.procs", "0") == 1);
    g.kernel.elapsed += 3'000'000'000;
    auto end = g.kernel.launchUntil;
    assert(p.rendering() && g.kernel.interacting(tick + 5'000'000'000));
    assert(!g.kernel.interacting(end));
    // Rewriting the same cpuset must not keep a dormant client boosted.
    assert(p.writeControl(top + "/cgroup.procs", "0") == 1);
    g.kernel.elapsed += 1'000'000'000;
    assert(p.groupPath(root) == top && !p.rendering() && !thread.rendering());
    p.group->clientUntil = p.now() + 1;
    assert(p.rendering() && thread.rendering());
    ++g.kernel.elapsed;
    // A top-app renderer must respond to the first touch after an idle pause.
    assert(p.rendering() && thread.rendering());
    assert(p.writeControl(root + "/cgroup.procs", "0") == 1);
    assert(thread.groupPath(root) == root && p.groupPath(root) == root);
    assert(!thread.rendering() && !p.rendering());
    assert(p.writeControl(top + "/tasks", "0") == 1 && p.rendering());
    assert(g.kernel.launchUntil == end);
}

static void threadQoS(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 addr = Guest::buffer;
    constexpr char path[] = "/proc/thread-self/sched_qos_ctrl";
    p.put(addr, path, sizeof path);
    auto fd = Guest::call(p, 56, -100, addr, 2);
    assert(fd >= 0);
    int thread = (int)Guest::call(p, 220, 0x10900); // CLONE_THREAD | CLONE_SIGHAND | CLONE_VM
    assert(Guest::call(p, 140, 0, thread, 4) == 0);
    auto qos = [&](int op, int level = 0) {
        int request[] = {thread, op, level, -1};
        p.put(addr, request, sizeof request);
        return Guest::call(p, 29, fd, 0xc010cc01, addr);
    };
    assert(qos(3) == -3);
    assert(qos(1, 5) == 0 && Guest::call(p, 141, 0, thread) == 28);
    assert(qos(3) == 0 && p.get<int>(addr + 12) == 5);
    assert(qos(1, 7) == -22);
    assert(qos(1, 0) == 0 && Guest::call(p, 141, 0, thread) == 10);
    assert(qos(2) == 0 && Guest::call(p, 141, 0, thread) == 16 && p.nice == 0);
}

static void keyringIds(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto ring = [](Process &task, int id, bool create = false) {
        return Guest::call(task, 219, 0, id, create);
    };
    assert(ring(p, -1) == -126);
    int local = (int)ring(p, -1, true);
    int process = (int)ring(p, -2, true);
    int session = (int)ring(p, -3, true);
    assert(local > 0 && local != process && process != session);
    auto &thread = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x10900));
    assert(ring(thread, -2) == process && ring(thread, local) == -126);
    auto &child = *g.kernel.tasks.at((int)Guest::call(p, 220, 17));
    assert(ring(child, -3) == session && ring(child, -2) == -126);
    assert(ring(child, -2, true) != process);
}

static void utsNames(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    constexpr u64 addr = Guest::buffer;
    constexpr char path[] = "/proc/self/ns/uts";
    p.put(addr, path, sizeof path);
    auto fd = Guest::call(p, 56, -100, addr);
    assert(fd >= 0 && Guest::call(p, 97, 0x04000000) == 0);
    p.put(addr, "device", 6);
    assert(Guest::call(p, 161, addr, 6) == 0);
    assert(p.writeProc("/proc/sys/kernel/domainname", "local\n") == 6);
    assert(Guest::call(p, 160, addr) == 0);
    assert(p.stringAt(addr + 65) == "device" && p.stringAt(addr + 325) == "local");
    assert(Guest::call(p, 268, fd, 0x04000000) == 0);
    assert(Guest::call(p, 160, addr) == 0 && p.stringAt(addr + 65) == "swiftmony");
    p.capabilities[0] = 0;
    assert(Guest::call(p, 161, addr, 6) == -1);
}

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    resources(argv[1]);
    sharedPages(argv[1]);
    translations(argv[1]);
    mappedResize(argv[1]);
    fusedFlags();
    threadFlags(argv[1]);
    vectorScan(argv[1]);
    interpreterState(argv[1]);
    executableImages(argv[1]);
    chainedPages(argv[1]);
    activityRecognition(argv[1]);
    motionHub(argv[1]);
    watchdog(argv[1]);
    eventWaits(argv[1]);
    blockingReads(argv[1]);
    processEvents(argv[1]);
    pollWaits(argv[1]);
    socketEdges(argv[1]);
    genericNetlink(argv[1]);
    ueventEdges(argv[1]);
    counterEdges(argv[1]);
    binderWaits(argv[1]);
    binderPriority(argv[1]);
    syscallFilters(argv[1]);
    scheduling(argv[1]);
    futexOrder(argv[1]);
    sleepingThread(argv[1]);
    controlGroups(argv[1]);
    threadQoS(argv[1]);
    keyringIds(argv[1]);
    utsNames(argv[1]);
    filesystemTests(argv[1]);
    inputTests(argv[1]);
    displayTests(argv[1]);
    std::cout << "Guest kernel tests passed\n";
}
