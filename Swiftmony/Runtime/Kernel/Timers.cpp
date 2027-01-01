#include "Process.hpp"

namespace {
constexpr u64 second = 1000000000;
struct Setting {
    timespec interval, value;
};
timespec parts(u64 ns, bool micro) {
    return {(long)(ns / second), (long)((ns % second) / (micro ? 1000 : 1))};
}
u64 timerClock(Process &p, const GuestTimer &timer) {
    if (timer.clock == 2)
        return p.group->cpuTime + p.sliceNanoseconds();
    if (timer.clock == 3) {
        auto it = p.kernel->tasks.find(timer.thread ? timer.thread : p.tid);
        return it == p.kernel->tasks.end() ? 0 : Machine::nanoseconds(it->second->cpu.icount);
    }
    return timer.relative ? p.now() : p.kernel->clock(timer.clock);
}
} // namespace

s64 Process::timerCall() {
    auto x = cpu.x;
    auto nr = x[8];
    auto &timers = group->timers;
    if (nr == 107) {
        int clock = (int)x[0];
        if (clock < 0 || clock > 9 || (clock > 3 && clock < 7))
            return -22;
        struct Event {
            u64 value;
            int signal, notify, thread;
        };
        int id = group->nextTimer;
        auto e = x[1] ? get<Event>(x[1]) : Event{(u64)id, 14, 0, 0};
        if (e.notify == 1)
            e.signal = 0;
        else if ((e.notify && e.notify != 4) || e.signal < 1 || e.signal > 64)
            return -22;
        if (e.notify == 4 && (!kernel->tasks.contains(e.thread) || kernel->tasks.at(e.thread)->pid != pid))
            return -22;
        if (timers.size() >= 1024)
            return -11;
        put(x[2], &id, 4);
        timers.emplace(id, GuestTimer{clock, e.signal, e.notify == 4 ? e.thread : 0, e.value});
        ++group->nextTimer;
        return 0;
    }
    bool legacy = nr == 102 || nr == 103;
    int id = (int)x[0];
    if (legacy) {
        constexpr int signals[] = {14, 26, 27};
        if (id < 0 || id > 2)
            return -22;
        timers.try_emplace(-id - 1, GuestTimer{id ? 2 : 1, signals[id]});
        id = -id - 1;
    } else if (id < 0 || !timers.contains(id))
        return -22;
    auto &timer = timers.at(id);
    if (nr == 109)
        return timer.overrun;
    if (nr == 111) {
        timers.erase(id);
        return 0;
    }

    auto time = timerClock(*this, timer);
    bool setting = nr == 103 || nr == 110;
    auto source = legacy ? x[1] : x[2];
    auto request = setting && source ? get<Setting>(source) : Setting{};
    auto old = setting ? (legacy ? x[2] : x[3]) : x[1];
    if (!setting || old) {
        Setting previous{parts(timer.interval, legacy),
                         parts(timer.expiry > time ? timer.expiry - time : 0, legacy)};
        put(old, &previous, sizeof previous);
    }
    if (!setting)
        return 0;
    auto unit = legacy ? 1000 : 1;
    auto valid = [=](timespec t) {
        return t.tv_sec >= 0 && (u64)t.tv_sec < UINT64_MAX / second && (u64)t.tv_nsec < second / unit;
    };
    if (!valid(request.value) || !valid(request.interval))
        return -22;
    timer.interval = request.interval.tv_sec * second + request.interval.tv_nsec * unit;
    auto duration = request.value.tv_sec * second + request.value.tv_nsec * unit;
    // A relative CLOCK_REALTIME interval must survive a calendar correction.
    timer.relative = legacy || !(x[1] & 1);
    timer.expiry = duration && timer.relative ? timerClock(*this, timer) + duration : duration;
    timer.overrun = 0;
    return 0;
}

void Process::fireTimers(u64 &next) {
    for (auto &[id, timer] : group->timers) {
        if (!timer.expiry)
            continue;
        u64 time = timer.clock == 2 ? group->cpuTime : timerClock(*this, timer);
        if (timer.expiry <= time) {
            auto extra = timer.interval ? (time - timer.expiry) / timer.interval : 0;
            timer.overrun = (int)std::min<u64>(extra, INT32_MAX);
            timer.expiry = timer.interval ? timer.expiry + (1 + extra) * timer.interval : 0;
            if (timer.signal) {
                if (id >= 0)
                    group->timerSignals.try_emplace(timer.signal, id);
                kernel->signal(timer.thread ? timer.thread : pid, timer.signal, timer.thread != 0);
            }
        }
        if (timer.clock != 2 && timer.clock != 3 && timer.expiry > time)
            next = std::min(next, now() + timer.expiry - time);
    }
}

void Process::timerInfo(int sig, void *data, bool descriptor) {
    auto signal = group->timerSignals.extract(sig);
    if (signal.empty())
        return;
    int id = signal.mapped();
    auto it = group->timers.find(id);
    if (it == group->timers.end())
        return;
    auto &timer = it->second;
    int fields[] = {id, timer.overrun}, code = -2;
    auto bytes = (u8 *)data;
    memcpy(bytes + 8, &code, 4);
    memcpy(bytes + (descriptor ? 24 : 16), fields, sizeof fields);
    memcpy(bytes + (descriptor ? 48 : 24), &timer.value, 8);
}
