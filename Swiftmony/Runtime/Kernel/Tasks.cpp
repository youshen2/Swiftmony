#include "Process.hpp"
#include <bit>

int Process::openPidFD(int target, int flags) {
    auto fd = std::make_shared<Descriptor>(File{"anon_inode:[pidfd]", 0700, 0, {}}, flags | 2);
    fd->observedPid = target;
    return table->add(fd, 0x80000);
}

s64 Process::cloneTask() {
    auto x = cpu.x;
    u64 flags = x[0], stack = x[1], parentTid = x[2], tls = x[3], childTid = x[4];
    u64 pidfd = parentTid;
    if (x[8] == 435) {
        struct Clone {
            u64 flags, pidfd, child, parent, signal, stack, size, tls;
        };
        if (x[1] < sizeof(Clone))
            return -22;
        auto a = get<Clone>(x[0]);
        pidfd = a.pidfd;
        flags = a.flags | a.signal;
        stack = a.stack + a.size;
        parentTid = a.parent;
        childTid = a.child;
        tls = a.tls;
    }
    if (kernel->tasks.size() >= 4096)
        return -11;
    bool thread = flags & 0x10000;
    if ((flags & 0x1000) && (thread || ((flags & 0x100000) && pidfd == parentTid)))
        return -22;
    if (thread && !(flags & 0x100))
        return -22;
    int id = kernel->nextId++;
    auto child = std::make_unique<Process>(*this);
    child->tid = id;
    child->cpu.m = child.get();
    child->cpu.excl_valid = false;
    child->cpu.x[0] = 0;
    child->cpu.icount = 0;
    child->graphicsContext = 0;
    if ((flags & 0x100) && !(flags & 0x4000))
        child->signalStack = {};
    child->robustList = 0;
    child->inheritedNice = 20;
    child->pending = 0;
    child->signals.clear();
    child->deadline = child->wakeTime = child->wallDeadline = 0;
    child->clearTid = (flags & 0x200000) ? childTid : 0;
    if (stack)
        child->cpu.sp_el[0] = stack;
    if (flags & 0x80000)
        child->cpu.tpidr[0] = tls;
    if (!(flags & 0x100))
        child->vm = vm->fork();
    if (!(flags & 0x400))
        child->table = std::make_shared<DescriptorTable>(*table);
    if (!(flags & 0x200) || (flags & 0x20000))
        child->directories = std::make_shared<Directories>(*directories);
    if (flags & 0x20000)
        child->copyNamespace();
    if (flags & 0x40000000)
        child->network = kernel->nextNamespace++;
    if (!thread) {
        child->pid = id;
        child->group = std::make_shared<Group>(*group);
        child->group->cpuTime = 0;
        child->group->timers.clear();
        child->group->timerSignals.clear();
        child->group->nextTimer = 0;
        child->group->graphics.reset();
        child->group->parent = (flags & 0x8000) ? group->parent : pid;
        child->group->pending = 0;
        child->group->signals.clear();
        child->group->exitSignal = flags & 255;
        child->group->children.clear();
        if (!(flags & 0x800))
            child->group->actions = std::make_shared<std::array<Action, 65>>(*group->actions);
    }
    if (flags & 0x1000000)
        child->put(childTid, &id, 4);
    if (flags & 0x100000)
        put(parentTid, &id, 4);
    if (flags & 0x1000) {
        int fd = openPidFD(id, 0);
        if (fd < 0)
            return fd;
        if (!transfer(pidfd, &fd, 4, true, Write)) {
            table->close(fd);
            return -14;
        }
    }
    if (flags & 0x4000)
        vforkChild = id;
    kernel->tasks.emplace(id, std::move(child));
    yielded = true;
    return id;
}

Futex Process::keyFor(u64 address, bool local) {
    if (!local) {
        auto it = vm->regions.upper_bound(address);
        if (it != vm->regions.begin()) {
            auto &r = (--it)->second;
            if (r.shared && address < r.end)
                return {r.file.get(), r.offset + address - it->first};
        }
    }
    return {vm.get(), address};
}

// Priority inheritance is scoped to the guest. A higher priority waiter
// donates its time quantum along the lock chain until handoff or timeout.
void Process::inheritPriority() {
    int highest = 20;
    for (auto &[_, other] : kernel->tasks)
        if (other->piOwner == tid)
            highest = std::min(highest, other->effectiveNice());
    if (highest == inheritedNice)
        return;
    inheritedNice = highest;
    if (piOwner && kernel->tasks.contains(piOwner))
        kernel->tasks.at(piOwner)->inheritPriority();
}

s64 Process::handOffPriority(Futex key, u64 address, int owner, bool died) {
    Process *next = nullptr;
    for (auto &[_, p] : kernel->tasks) {
        if (p->piOwner != owner || p->futex != key || p->exited)
            continue;
        if (!next || p->effectiveNice() < next->effectiveNice() ||
            (p->effectiveNice() == next->effectiveNice() && p->piQueued < next->piQueued))
            next = p.get();
    }
    u32 value = (died ? 0x40000000u : 0) | (next ? 0x80000000u | (u32)next->tid : 0);
    if (!transfer(address, &value, 4, true, Write))
        return -14;
    if (next) {
        for (auto &[_, p] : kernel->tasks)
            if (p.get() != next && p->piOwner == owner && p->futex == key)
                p->piOwner = next->tid;
        next->finishWait(0);
        next->inheritPriority();
    }
    return 0;
}

// Linux robust futex ABI. A dying thread can leave a shared mutex locked,
// including a lock being added to or removed from the list at exit.
void Process::releaseMutexes() {
    if (wait == Wait::Futex)
        finishWait(-4);
    for (auto &[_, p] : kernel->tasks) {
        if (p->piOwner == tid && p->handOffPriority(p->futex, p->cpu.x[0], tid, true))
            p->finishWait(-14);
    }
    if (!robustList)
        return;
    auto head = std::exchange(robustList, 0);
    struct List {
        u64 first, offset, pending;
    } list;
    if (!transfer(head, &list, sizeof list, false, Read))
        return;
    auto release = [&](u64 entry, bool pending) {
        constexpr u32 waiters = 1u << 31, died = 1u << 30;
        u64 address = entry + list.offset;
        u32 value;
        if (address % 4 || !transfer(address, &value, 4, false, Read))
            return;
        if (pending && value == 0) {
            kernel->wake(keyFor(address, false), 1);
            return;
        }
        if ((value & (died - 1)) != (u32)tid)
            return;
        value = (value & waiters) | died;
        if (transfer(address, &value, 4, true, Write) && (value & waiters))
            kernel->wake(keyFor(address, false), 1);
    };
    auto entry = list.first & ~1ull;
    auto pending = list.pending & ~1ull;
    for (int n = 0; entry != head && n < 2048; ++n) {
        u64 next;
        if (!transfer(entry, &next, 8, false, Read))
            break;
        if (entry != pending)
            release(entry, false);
        entry = next & ~1ull;
    }
    if (pending)
        release(pending, true);
}

int Kernel::wake(Futex key, int max, u32 mask) {
    int woken = 0;
    auto it = futexWaiters.lower_bound({key, 0});
    while (woken < max && it != futexWaiters.end() && it->first == key) {
        // finishWait removes the current entry.
        auto &p = tasks.at((it++)->second);
        if (p->futexMask & mask) {
            p->finishWait(0);
            ++woken;
        }
    }
    return woken;
}

s64 Process::futexCall() {
    auto x = cpu.x;
    if (x[0] % 4)
        return -22;
    int op = x[1] & 127;
    auto key = keyFor(x[0], x[1] & 128);
    if (op == 1 || op == 10)
        return kernel->wake(key, (int)x[2], op == 10 ? (u32)x[5] : ~0u);
    if (op == 3 || op == 4) {
        if (op == 4 && get<u32>(x[0]) != (u32)x[5])
            return -11;
        int count = kernel->wake(key, (int)x[2]);
        int moved = 0;
        auto destination = keyFor(x[4], x[1] & 128);
        auto &waiters = kernel->futexWaiters;
        auto it = waiters.lower_bound({key, 0});
        while (moved < (int)x[3] && it != waiters.end() && it->first == key) {
            auto node = waiters.extract(it++);
            kernel->tasks.at(node.value().second)->futex = destination;
            node.value().first = destination;
            waiters.insert(std::move(node));
            ++moved;
        }
        return count + moved;
    }
    bool pi = op == 6 || op == 7 || op == 8 || op == 13;
    if (!pi && op != 0 && op != 9)
        return -38;
    u32 value = get<u32>(x[0]);
    int owner = value & 0x3fffffff;
    if (pi) {
        if (op == 7) {
            if (owner != tid)
                return -1;
            if (value & 0x80000000u)
                return handOffPriority(key, x[0], tid, false);
            value = 0;
            put(x[0], &value, 4);
            return 0;
        }
        if (!owner) {
            value = (value & 0x40000000u) | (u32)tid;
            put(x[0], &value, 4);
            return 0;
        }
        for (int id = owner; id; id = kernel->tasks.at(id)->piOwner) {
            if (id == tid)
                return -35;
            if (!kernel->tasks.contains(id) || kernel->tasks.at(id)->exited)
                return -3;
        }
        if (op == 8)
            return -11;
    } else if (value != (u32)x[2])
        return -11;
    u64 duration = 0;
    if (x[3]) {
        auto ts = get<timespec>(x[3]);
        if (ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000 || ts.tv_sec < 0)
            return -22;
        duration = (u64)ts.tv_sec * 1000000000 + ts.tv_nsec;
        bool wall = op != 0 && (op == 6 || (x[1] & 256));
        u64 origin = op == 0 ? 0 : wall ? kernel->clock(0) : now();
        if (duration <= origin)
            return -110;
        if (wall)
            wallDeadline = std::exchange(duration, 0);
        else
            duration -= origin;
    }
    futexMask = op == 9 ? (u32)x[5] : ~0u;
    if (!futexMask)
        return -22;
    futex = key;
    if (pi) {
        value |= 0x80000000u;
        put(x[0], &value, 4);
        piOwner = owner;
        piQueued = now();
        kernel->tasks.at(owner)->inheritPriority();
    } else
        kernel->futexWaiters.emplace(key, tid);
    return suspend(Wait::Futex, duration);
}

int Kernel::signal(int id, int sig, bool thread, const SignalInfo *info) {
    if (sig < 0 || sig > 64)
        return -22;
    auto target = thread ? (tasks.contains(id) ? tasks.at(id).get() : nullptr) : find(id);
    if (!target || target->exited)
        return -3;
    if (!sig)
        return 0;
    auto &pending = thread ? target->pending : target->group->pending;
    if (info && (sig >= 32 || !(pending & (1ull << (sig - 1))))) {
        auto &queue = (thread ? target->signals : target->group->signals)[sig];
        if (queue.size() >= 1024)
            return -11;
        queue.push_back(*info);
    }
    pending |= 1ull << (sig - 1);
    ++revision;
    return 0;
}

SignalInfo Process::takeSignal(int number) {
    u64 bit = 1ull << (number - 1);
    bool local = pending & bit;
    auto &bits = local ? pending : group->pending;
    auto &queue = local ? signals : group->signals;
    auto it = queue.find(number);
    if (it == queue.end()) {
        bits &= ~bit;
        return {number, 0, 0, 0, pid, uid, 0};
    }
    auto info = it->second.front();
    it->second.pop_front();
    if (it->second.empty()) {
        queue.erase(it);
        bits &= ~bit;
    }
    return info;
}

namespace {
// Linux AArch64 rt_sigframe, followed by the saved frame pointer and link register.
// Only guest-visible registers are stored on the application's signal stack.
struct SignalFrame {
    u64 info[16];
    u64 flags, link;
    Process::AltStack stack;
    u64 mask, reserved[15];
    alignas(16) u64 fault;
    u64 regs[31], sp, pc, pstate;
    struct FPSIMD {
        u32 magic, size, fpsr, fpcr;
        V128 vectors[32];
    };
    alignas(16) FPSIMD fp;
    u8 extensions[4096 - sizeof(FPSIMD)];
    u64 framePointer, returnAddress;
};
static_assert(offsetof(SignalFrame, fault) == 304 && offsetof(SignalFrame, fp) == 592);
static_assert(offsetof(SignalFrame, framePointer) == 4688);
constexpr u32 fpsimdMagic = 0x46508001;
constexpr u64 unmaskable = (1ull << 8) | (1ull << 18);
} // namespace

bool Process::deliverSignal() {
    auto mask = suspending ? signalMask : blocked;
    u64 bits = (pending | group->pending) & ~mask;
    if (!bits)
        return false;
    int sig = std::countr_zero(bits) + 1;
    u64 bit = 1ull << (sig - 1);
    auto info = takeSignal(sig);
    auto action = (*group->actions)[sig];
    if (action.handler < 2)
        group->timerSignals.erase(sig);
    if (action.handler == 1)
        return false;
    if (!action.handler) {
        // The PID namespace's init accepts user signals only if it installed a handler.
        if (pid == 1 || sig == 17 || sig == 18 || sig == 23 || sig == 28)
            return false;
        terminate(sig, true);
        return true;
    }
    if (wait != Wait::None)
        finishWait(-4);
    suspending = false;
    bool onStack = signalStack.active(cpu.sp_el[0]);
    bool alternate = (action.flags & 0x08000000) && signalStack.base && !onStack;
    auto top = alternate ? signalStack.base + signalStack.size : cpu.sp_el[0];
    SignalFrame saved{};
    u64 stack = (top - sizeof saved) & ~15ull;
    auto &frame = saved.info;
    memcpy(frame, &info, sizeof info);
    if (sig == 31 && trapData >= 0) {
        frame[0] |= u64(trapData) << 32;
        frame[1] = 1;
        frame[2] = cpu.pc;
        frame[3] = (u32)cpu.x[8] | (0xc00000b7ull << 32);
        trapData = -1;
    } else if (sig == 17 && !group->children.empty()) {
        auto [id, child] = *group->children.begin();
        frame[1] = (child.code & 127) ? 2 : 1;
        frame[2] = (u32)id | (u64(child.uid) << 32);
        frame[3] = (child.code & 127) ? child.code & 127 : child.code >> 8;
    }
    timerInfo(sig, frame);
    saved.stack = signalStack;
    if (onStack)
        saved.stack.flags |= 1;
    saved.mask = blocked;
    memcpy(saved.regs, cpu.x, sizeof cpu.x);
    saved.sp = cpu.sp_el[0];
    saved.pc = cpu.pc;
    saved.pstate = cpu.nzcv;
    fpsr_sync(&cpu);
    saved.fp.magic = fpsimdMagic;
    saved.fp.size = sizeof saved.fp;
    saved.fp.fpsr = cpu.fpsr;
    saved.fp.fpcr = cpu.fpcr;
    memcpy(saved.fp.vectors, cpu.v, sizeof cpu.v);
    saved.framePointer = cpu.x[29];
    saved.returnAddress = cpu.x[30];
    if (((alternate || onStack) && !signalStack.active(stack)) ||
        !transfer(stack, &saved, sizeof saved, true, Write)) {
        terminate(11, true);
        return true;
    }
    if (action.flags & 0x80000000) // SA_RESETHAND
        (*group->actions)[sig].handler = 0;
    if (signalStack.flags & 0x80000000) // SS_AUTODISARM
        signalStack = {};
    blocked = (mask | action.mask | ((action.flags & 0x40000000) ? 0 : bit)) & ~unmaskable;
    cpu.excl_valid = false;
    cpu.sp_el[0] = stack;
    cpu.x[0] = sig;
    cpu.x[1] = stack;
    cpu.x[2] = stack + offsetof(SignalFrame, flags);
    cpu.x[29] = stack + offsetof(SignalFrame, framePointer);
    cpu.x[30] = (action.flags & 0x04000000) && action.restorer ? action.restorer : signalReturn;
    cpu.pc = action.handler;
    return true;
}

s64 Process::returnFromSignal() {
    SignalFrame saved;
    if ((cpu.sp_el[0] & 15) || !transfer(cpu.sp_el[0], &saved, sizeof saved, false, Read) ||
        saved.fp.magic != fpsimdMagic || saved.fp.size != sizeof saved.fp || (saved.pstate & 31)) {
        terminate(11, true);
        return 0;
    }
    blocked = saved.mask & ~unmaskable;
    signalStack = saved.stack;
    signalStack.flags &= ~1u;
    memcpy(cpu.x, saved.regs, sizeof cpu.x);
    cpu.sp_el[0] = saved.sp;
    cpu.pc = saved.pc;
    cpu.nzcv = saved.pstate & 0xf0000000;
    cpu.excl_valid = false;
    fpsr_sync(&cpu);
    cpu.fpsr = saved.fp.fpsr;
    cpu.fpcr = saved.fp.fpcr;
    memcpy(cpu.v, saved.fp.vectors, sizeof cpu.v);
    fpcr_host_sync(cpu.fpcr);
    return cpu.x[0];
}

s64 Process::signalCall() {
    auto x = cpu.x;
    if (x[8] == 132) {
        auto old = signalStack;
        if (old.active(cpu.sp_el[0]))
            old.flags |= 1;
        if (x[0]) {
            if (old.flags & 1)
                return -1;
            auto next = get<AltStack>(x[0]);
            if (next.flags & ~0x80000002u)
                return -22;
            if (next.flags & 2)
                next = {};
            else if (next.size < 5120)
                return -12;
            signalStack = next;
        }
        if (x[1])
            put(x[1], &old, sizeof old);
        return 0;
    }
    if (x[8] == 129 || x[8] == 130 || x[8] == 131 || x[8] == 138 || x[8] == 240 || x[8] == 424) {
        bool grouped = x[8] == 131 || x[8] == 240;
        bool directed = grouped || x[8] == 130;
        int target = (int)x[grouped ? 1 : 0], sig = (int)x[grouped ? 2 : 1];
        if (x[8] == 424) {
            if (x[3])
                return -22;
            auto d = table->get(target);
            if (!d || !d->observedPid)
                return -9;
            target = d->observedPid;
        }
        // Only kill(2) accepts a process group. In particular, a missing TID
        // in a watchdog's queued diagnostic signal must never become a broadcast.
        if (x[8] != 129 && (target <= 0 || (grouped && (int)x[0] <= 0)))
            return -22;
        bool queued = x[8] == 138 || x[8] == 240 || (x[8] == 424 && x[2]);
        SignalInfo info{sig, 0, directed ? -6 : 0, 0, pid, uid, 0};
        if (queued) {
            auto supplied = get<SignalInfo>(x[grouped ? 3 : 2]);
            if ((supplied.code >= 0 || supplied.code == -6) && target != tid)
                return -1;
            info.code = supplied.code;
            info.error = supplied.error;
            info.value = supplied.value;
        }
        auto canSignal = [&](Process &other) {
            return pid == other.pid || uid == other.uid || (capabilities[0] & (1u << 5)) ||
                   (sig == 18 && group->sid == other.group->sid);
        };
        if (target > 0) {
            auto it = kernel->tasks.find(target);
            auto *other =
                directed ? (it == kernel->tasks.end() ? nullptr : it->second.get()) : kernel->find(target);
            if (!other || (grouped && other->pid != (int)x[0]))
                return -3;
            if (!canSignal(*other))
                return -1;
            return kernel->signal(target, sig, directed, &info);
        }
        int result = -3;
        for (auto &[id, task] : kernel->tasks)
            if (id == task->pid &&
                (target == -1 ? id != pid && id != 1
                              : task->group->pgid == (target ? -(s64)target : group->pgid))) {
                if (canSignal(*task))
                    result = kernel->signal(id, sig, false, &info);
                else if (result == -3)
                    result = -1;
            }
        return result;
    }
    if (x[8] == 133) {
        suspending = true;
        signalMask = get<u64>(x[0]);
        return suspend(Wait::Signal);
    }
    if (x[8] == 134) {
        if (!x[0] || x[0] > 64 || (x[1] && (x[0] == 9 || x[0] == 19)))
            return -22;
        auto &action = (*group->actions)[x[0]];
        auto next = x[1] ? get<Action>(x[1]) : action;
        if (x[2])
            put(x[2], &action, sizeof action);
        action = next;
        return 0;
    }
    if (x[8] == 135) {
        u64 mask = x[1] ? get<u64>(x[1]) : 0;
        if (x[2])
            put(x[2], &blocked, 8);
        if (x[1])
            blocked = (x[0] == 0 ? (blocked | mask) : x[0] == 1 ? (blocked & ~mask) : mask) & ~unmaskable;
        return 0;
    }
    if (x[8] == 136) {
        auto mask = pending | group->pending;
        put(x[0], &mask, 8);
        return 0;
    }
    if (x[8] == 137) {
        auto mask = get<u64>(x[0]) & (pending | group->pending);
        if (!mask) {
            u64 duration = 0;
            if (x[2]) {
                auto ts = get<timespec>(x[2]);
                duration = ts.tv_sec * 1000000000ull + ts.tv_nsec;
                if (!duration || timeout())
                    return -11;
            }
            return suspend(Wait::Signal, duration);
        }
        int sig = std::countr_zero(mask) + 1;
        auto received = takeSignal(sig);
        int info[32] = {};
        memcpy(info, &received, sizeof received);
        timerInfo(sig, info);
        if (x[1])
            put(x[1], info, sizeof info);
        return sig;
    }
    return -38;
}

s64 Process::lockCall() {
    struct Record {
        short type, whence;
        int pad;
        s64 start, length;
        int pid, reserved;
    };
    auto x = cpu.x;
    auto file = table->get((int)x[0]);
    auto r = get<Record>(x[2]);
    auto &list = kernel->locks[file->file.path];
    s64 start = r.start + (r.whence == 1 ? file->offset : r.whence == 2 ? file->file.size : 0);
    if (start < 0 || r.length < 0 || r.length > INT64_MAX - start || r.type < 0 || r.type > 2)
        return -22;
    s64 end = r.length ? start + r.length : INT64_MAX;
    auto overlap = [=](const Lock &l) { return start < l.end && l.start < end; };
    for (auto &l : list) {
        if (l.pid == pid || !overlap(l) || r.type == 2 || !(r.type || l.type))
            continue;
        if (x[1] == 5) {
            r = {l.type, 0, 0, l.start, l.end == INT64_MAX ? 0 : l.end - l.start, l.pid, 0};
            put(x[2], &r, sizeof r);
            return 0;
        }
        return x[1] == 7 ? suspend(Wait::IO) : -11;
    }
    if (x[1] == 5) {
        r.type = 2;
        put(x[2], &r, sizeof r);
    } else {
        std::erase_if(list, [&](auto &l) { return l.pid == pid && overlap(l); });
        if (r.type != 2)
            list.push_back({pid, start, end, r.type});
        ++kernel->revision;
    }
    return 0;
}

s64 Process::timeCall() {
    auto x = cpu.x;
    auto nr = x[8];
    if (nr == 115 || nr == 101 || nr == 112 || nr == 170) {
        if (nr == 170 && !x[0])
            return 0;
        auto t = get<timespec>(nr == 115 ? x[2] : nr == 112 ? x[1] : x[0]);
        auto scale = nr == 170 ? 1000 : 1;
        if (t.tv_nsec < 0 || t.tv_nsec >= 1000000000 / scale || t.tv_sec < 0)
            return -22;
        u64 ns = t.tv_sec * 1000000000ull + t.tv_nsec * scale;
        if (nr == 112 || nr == 170) {
            if ((nr == 112 && x[0] != 0) || t.tv_sec >= INT64_MAX / 1000000000)
                return -22;
            if (uid)
                return -1;
            kernel->realtimeOffset = (s64)ns - (s64)clock_gettime_nsec_np(CLOCK_REALTIME);
            return 0;
        }
        bool absolute = nr == 115 && (x[1] & 1);
        if (absolute && Kernel::wallClock((int)x[0])) {
            if (ns <= kernel->clock(0))
                return 0;
            wallDeadline = ns;
            return suspend(Wait::Timer);
        }
        u64 origin = absolute ? kernel->clock((int)x[0]) : 0;
        return ns > origin ? suspend(Wait::Timer, ns - origin) : 0;
    }
    u64 time = nr == 114 ? 1 : kernel->clock(nr == 169 ? 0 : (int)x[0]);
    if (nr == 113 && x[0] == 2)
        time = group->cpuTime + sliceNanoseconds();
    if (nr == 113 && x[0] == 3)
        time = nanoseconds(cpu.icount);
    timespec t{(long)(time / 1000000000), (long)(time % 1000000000)};
    if (nr == 169)
        t.tv_nsec /= 1000;
    if (auto address = nr == 169 ? x[0] : x[1])
        put(address, &t, sizeof t);
    return 0;
}
