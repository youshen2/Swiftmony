#define __STDC_WANT_LIB_EXT1__ 1
#include "Process.hpp"
#include "../Devices/Display.hpp"
#include "Binder.hpp"
#include "../Filesystem/SystemData.hpp"
#include "../../../Drivers/GraphicsABI.hpp"
#include <chrono>
#include <memory>
#include <pthread.h>
#include <pthread/qos.h>
#include <type_traits>
#include <vector>

Kernel::Kernel() {
    arc4random_buf(mainKey.data(), mainKey.size());
    arc4random_buf(authKey.data(), authKey.size());
}

Kernel::~Kernel() {
    memset_s(mainKey.data(), mainKey.size(), 0, mainKey.size());
    memset_s(authKey.data(), authKey.size(), 0, authKey.size());
}

u64 Kernel::freeKiB() const {
    if (tasks.empty())
        return memoryKiB;
    const auto &task = *tasks.begin()->second;
    u64 used = *task.vm->residentKiB + (Scratch::memorySize - *task.scratch->available) / 1024;
    return memoryKiB - std::min(used, memoryKiB);
}

Process *Kernel::find(int pid) {
    auto it = tasks.find(pid);
    if (it != tasks.end() && !it->second->exited && it->second->pid == pid)
        return it->second.get();
    for (auto &[_, p] : tasks)
        if (!p->exited && p->pid == pid)
            return p.get();
    return nullptr;
}

void Process::finishWait(s64 result) {
    if (wait != Wait::None && roundIndex < kernel->waitHints.size())
        kernel->waitHints[roundIndex] = {};
    if (wait == Wait::IO)
        eventSources.clear();
    if (wait == Wait::Video)
        videoWork.reset();
    if (wait == Wait::Binder)
        binderReader.thread->sleeping = false;
    if (wait == Wait::Futex) {
        if (binderPriority.foreground)
            --group->foregroundFutexWaiters;
        if (!piOwner)
            kernel->futexWaiters.erase(std::exchange(futexWaiter, {}));
    }
    if (piOwner) {
        auto it = kernel->tasks.find(std::exchange(piOwner, 0));
        if (it != kernel->tasks.end())
            it->second->inheritPriority();
    }
    cpu.x[0] = result;
    wait = Wait::None;
    deadline = wakeTime = wallDeadline = 0;
    futex = {};
    waitRevision = 0;
}

void Process::dispatch() {
    if (wait == Wait::IO)
        eventSources.clear();
    if (wait == Wait::Binder)
        binderReader.thread->sleeping = false;
    wait = Wait::None;
    pollsBinder = false;
    wakeTime = wallDeadline = 0;
    auto nr = cpu.x[8];
    s64 result;
    try {
        result = filter ? filteredCall() : syscall();
    } catch (const std::out_of_range &) {
        result = -14;
    } catch (const std::system_error &e) {
        switch (e.code().value()) {
        case EBADF:
            result = -9;
            break;
        case ENOENT:
            result = -2;
            break;
        case ENOTDIR:
            result = -20;
            break;
        case ELOOP:
            result = -40;
            break;
        default:
            result = -5;
        }
    }
    if (wait == Wait::None) {
        finishWait(result);
        switch (nr) {
        case 29:
            // A synchronous graphics command changes no descriptor readiness.
            // A frame can issue hundreds of these between two real I/O events.
            if (cpu.x[1] == gpu::Dispatch || cpu.x[1] == 0xc0306201) // BINDER_WRITE_READ has its own token
                break;
            [[fallthrough]];
        case 21:
        case 24:
        case 35:
        case 57:
        case 63:
        case 64:
        case 65:
        case 66:
        case 68:
        case 74:
        case 86:
        case 93:
        case 94:
        case 129:
        case 130:
        case 131:
        case 200:
        case 201:
        case 202:
        case 203:
        case 206:
        case 207:
        case 210:
        case 211:
        case 212:
        case 220:
        case 221:
        case 242:
        case 243:
        case 269:
        case 138:
        case 240:
        case 424:
        case 435:
        case 436:
            if (result >= 0)
                ++kernel->revision;
            break;
        }
    } else
        waitRevision = waitToken();
}

void Process::terminate(int code, bool all) {
    for (auto &[id, task] : kernel->tasks) {
        if (id != tid && (!all || task->pid != pid))
            continue;
        task->status = code;
        task->exited = true;
        task->releaseMutexes();
        if (task->clearTid) {
            int zero = 0;
            if (task->transfer(task->clearTid, &zero, 4, true, Write))
                kernel->wake(task->keyFor(task->clearTid, false), 1);
        }
    }
}

void Kernel::reap() {
    std::set<int> reaped;
    for (auto it = tasks.begin(); it != tasks.end();) {
        auto &p = *it->second;
        if (!p.exited) {
            ++it;
            continue;
        }
        bool last = !find(p.pid) && reaped.insert(p.pid).second;
        for (auto &driver : binders)
            if (driver)
                driver->exit(p.pid, p.tid, last);
        if (last) {
            ++exitActivity->revision;
            ++binderRevision; // exit can queue dead replies and death notifications
            auto parent = find(p.group->parent);
            if (parent) {
                int sig = p.group->exitSignal;
                const auto &action = (*parent->group->actions)[17];
                bool ignored = sig == 17 && action.handler == 1;
                if (sig == 17 && !ignored && !(action.flags & 2)) // SA_NOCLDWAIT
                    parent->group->children.emplace(
                        p.pid, ChildStatus{p.status, p.uid, p.group->pgid, p.group->cpuTime + p.group->childrenTime,
                                           std::max(p.peakRSS(), p.group->childrenRSS)});
                if (sig > 0 && sig <= 64 && !ignored) {
                    auto info = SignalInfo::child(sig, p.pid, p.uid, p.status, p.group->cpuTime);
                    signal(parent->pid, sig, false, &info);
                }
                if (parent->vforkChild == p.pid)
                    parent->vforkChild = 0;
            }
            for (auto &[_, task] : tasks)
                if (task->group->parent == p.pid)
                    task->group->parent = 1;
            for (auto &[_, items] : locks)
                std::erase_if(items, [&](auto &l) { return l.pid == p.pid; });
        }
        ++revision;
        it = tasks.erase(it);
    }
}

// Every guest thread owns CPU state. The only scheduling boundaries are instruction
// quanta, explicit yields and blocking system calls. No host fork or guest host-FD access.
void Kernel::run(std::unique_ptr<Process> root) {
    // The next displayed frame depends on this worker. Hold one override
    // across a gesture and release it on timeout, cancellation or exception.
    using Override = std::remove_pointer_t<pthread_override_t>;
    std::unique_ptr<Override, decltype(&pthread_override_qos_class_end_np)> priority(
        nullptr, pthread_override_qos_class_end_np);
    auto progress = root->running;
    auto output = root->output;
    tasks[1] = std::move(root);
    std::vector<Process *> round;
    unsigned groups = 0;
    int code = 0;
    u64 nextStats = 0;
    constexpr u64 period = 1000000000 / SMDevice::mode.frequency;
    u64 lastTick = clock_gettime_nsec_np(CLOCK_MONOTONIC), lastElapsed = elapsed, credit = 0;
    while (!tasks.empty()) {
        if (device->inputReady || device->inputDeadline() <= now())
            deliverInput();
        if (watchdog.alert && now() >= watchdog.alert)
            watchdog.check(*tasks.begin()->second);
        // New threads join the next round. Reaping is the only operation
        // that removes tasks, and happens after the whole round completes.
        if (round.size() != tasks.size()) {
            round.clear();
            waitHints.assign(tasks.size(), {});
            groups = 0;
            for (auto &[id, task] : tasks) {
                task->roundIndex = (unsigned)round.size();
                round.push_back(task.get());
                groups += id == task->pid;
            }
        }
        if (instructions >= nextStats) {
            device->update(*this, groups);
            if (data && !data->installed && device->state.account)
                data->save(*tasks.begin()->second);
            nextStats = instructions + 4000000;
        }
        if (!progress(instructions)) {
            priority.reset();
            if (!data)
                throw std::runtime_error("已停止执行");
            if (device->state.account)
                data->save(*tasks.begin()->second);
            return;
        }
        bool active = false, haveExit = false;
        // Only running a guest slice advances monotonic time within a round.
        u64 current = now(), next = std::min(current + 10000000, device->inputDeadline());
        u64 wall = clock(0), nextWall = UINT64_MAX;
        u64 roundStart = clock_gettime_nsec_np(CLOCK_MONOTONIC), resume = UINT64_MAX;
        if (roundStart >= displayPriorityUntil)
            priority.reset();
        else if (!priority)
            priority.reset(pthread_override_qos_class_start_np(pthread_self(), QOS_CLASS_USER_INTERACTIVE, 0));
        Process *deferred = nullptr;
        for (size_t i = 0; i < round.size(); ++i) {
            auto &hint = waitHints[i];
            auto until = hint.deadlineOrToken;
            if (until > current && !hint.closed) {
                if (until < next)
                    next = std::min(next, round[i]->latestWake(until));
                continue;
            }
            // A driver-wide revision can change without waking this reader.
            // Keep the common no-work check out of the full dispatch path.
            bool binderReady = hint.closed != nullptr;
            if (binderReady) {
                auto token = binderRevision + *hint.closed;
                if (until == token)
                    continue;
                if (!round[i]->binderReader.ready(*hint.closed)) {
                    hint.deadlineOrToken = token;
                    continue;
                }
            }
            hint = {};
            auto &p = *round[i];
            int tid = p.tid;
            if (p.exited) {
                haveExit = true;
                continue;
            }
            if (p.vforkChild || (p.frozen && !((p.pending | p.group->pending) & (1ull << 8))))
                continue;
            try {
                if (p.pid == tid && !p.group->timers.empty())
                    p.fireTimers(next);
                if (p.pending || p.group->pending)
                    p.deliverSignal();
                if (!p.exited && p.wait == Process::Wait::Video)
                    p.pollVideo();
                else if (!p.exited && p.wait != Process::Wait::None) {
                    bool changed = p.waitRevision != p.waitToken();
                    if ((p.deadline && p.deadline <= current) || (p.wallDeadline && p.wallDeadline <= wall)) {
                        if (p.wait == Process::Wait::Futex)
                            p.finishWait(-110);
                        else if (p.wait == Process::Wait::Timer)
                            p.finishWait(0);
                        else
                            p.dispatch();
                    } else if (changed && p.wait == Process::Wait::Binder) {
                        if (binderReady || p.binderReader.ready(p.table->closed))
                            p.dispatch();
                        else
                            p.waitRevision = p.waitToken();
                    } else if ((changed && (p.wait != Process::Wait::Signal || p.cpu.x[8] == 137)) ||
                               (p.wakeTime && p.wakeTime <= current))
                        p.dispatch();
                }
                if (!p.exited && p.wait == Process::Wait::None) {
                    // Keep the earliest deferred thread eligible for idle gaps.
                    // Recheck its priority every round in case a UI task needs it.
                    if (p.deferForInput(roundStart)) {
                        if (p.backgroundUntil < resume) {
                            resume = p.backgroundUntil;
                            deferred = &p;
                        }
                        continue;
                    }
                    active = true;
                    unsigned core = p.processor();
                    p.sliceStart = p.cpu.icount;
                    p.counterOrigin = now();
                    activeCPU = &p;
                    p.runSlice(interacting(roundStart));
                    activeCPU = nullptr;
                    // Defer only after an entire CPU slice. Resume after four
                    // guest refreshes or 200 ms of host time, whichever is first.
                    if (p.wait == Process::Wait::None && p.yieldReason == Process::Yield::None) {
                        p.backgroundUntil = roundStart + 200'000'000;
                        p.backgroundElapsed = elapsed + 4 * period;
                        p.servedFutex = p.group->foregroundFutexGeneration;
                    } else
                        p.backgroundUntil = 0;
                    instructions += p.cpu.icount - p.sliceStart;
                    // Time spent by the host interpreter must not expire guest watchdogs.
                    elapsed += p.sliceNanoseconds();
                    current = now();
                    busyTime[core] += p.sliceNanoseconds();
                    p.group->cpuTime += p.sliceNanoseconds();
                    p.group->maxRSS = p.peakRSS();
                }
                // Signals and explicit wakes clear the hints. Leaders still
                // have to fire group timers on each pass.
                bool timed = p.wait == Process::Wait::Timer || p.wait == Process::Wait::Futex;
                if (p.pid != tid && (timed || p.wait == Process::Wait::Binder) &&
                    !p.wallDeadline && !p.wakeTime && !p.pending && !p.group->pending) {
                    if (timed)
                        hint.deadlineOrToken = p.deadline ? p.deadline : UINT64_MAX;
                    else if (!p.deadline)
                        hint = {p.waitRevision, &p.table->closed};
                }
                if (p.deadline && p.deadline < next)
                    next = std::min(next, p.latestWake(p.deadline));
                if (p.wakeTime && p.wakeTime < next)
                    next = p.wakeTime;
                if (p.wallDeadline && p.wallDeadline < nextWall) {
                    // Device and timerfd readiness have their own precision.
                    auto expiry = p.wait == Process::Wait::IO ? p.wallDeadline : p.latestWake(p.wallDeadline);
                    nextWall = std::min(nextWall, expiry);
                }
            } catch (const std::exception &e) {
                activeCPU = nullptr;
                if (p.pid == 1)
                    throw;
                p.log("[pid=" + std::to_string(p.pid) + " tid=" + std::to_string(tid) + "] " + p.program +
                      " · " + e.what() + "\n");
                p.terminate(11, true);
            }
            if (p.exited) {
                if (p.pid == 1)
                    code = p.status;
                haveExit = true;
            }
        }
        if (haveExit) {
            round.clear();
            reap();
            if (!find(1))
                break;
        } else if (!active && next > now()) {
            wall = clock(0);
            if (nextWall <= wall)
                continue;
            // Rendering and emulation already paid for part of the next idle
            // interval. Carry at most one refresh across short timer waits,
            // and never advance the clock past the next runnable guest task.
            u64 tick = clock_gettime_nsec_np(CLOCK_MONOTONIC);
            if (resume <= tick)
                continue;
            u64 spent = tick - lastTick + credit, accounted = elapsed - lastElapsed;
            credit = spent > accounted ? std::min(spent - accounted, period) : 0;
            u64 covered = std::min(next - now(), credit);
            credit -= covered;
            u64 wait = std::min({next - now() - covered, nextWall - wall, resume - tick});
            // Give one thread the idle gap before the next wakeup, leaving
            // short timer waits alone. The next round checks for input first.
            constexpr u64 minGap = 900'000; // allow for cold code and page translations
            if (deferred && wait > minGap) {
                deferred->backgroundUntil = 0;
                wait = 0;
            }
            if (wait) {
                std::unique_lock guard(device->lock);
                if (device->inputChanged.wait_for(guard, std::chrono::nanoseconds(wait),
                                                  [&] { return device->inputReady.load(); }))
                    wait = std::min<u64>(wait, clock_gettime_nsec_np(CLOCK_MONOTONIC) - tick);
            }
            // Measure any oversleep at the next idle boundary.
            lastTick = tick;
            elapsed += covered;
            lastElapsed = elapsed;
            elapsed += wait;
        }
    }
    auto summary = "\n退出码 " + std::to_string(code & 127 ? 128 + (code & 127) : code >> 8) + "  ·  " +
                   std::to_string(instructions) + " 条指令\n";
    output(summary.c_str());
}
