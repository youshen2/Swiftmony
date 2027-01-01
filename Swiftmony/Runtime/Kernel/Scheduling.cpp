#include "Process.hpp"

namespace {
constexpr int resetOnFork = 0x40000000;
constexpr u64 reset = 1, keepPolicy = 8, keepParams = 16;
struct Attributes {
    u32 size;
    int policy;
    u64 flags;
    int nice, priority;
    u64 runtime, deadline, period;
};
static_assert(sizeof(Attributes) == 48);

bool canRaise(const Process &task, int nice) {
    return nice >= task.nice || (u64)(20 - nice) <= task.group->limits[13].current;
}
} // namespace

s64 Process::schedulingCall() {
    auto x = cpu.x;
    bool privileged = capabilities[0] & (1u << 23); // CAP_SYS_NICE
    if (x[8] == 140 || x[8] == 141) {
        int which = (int)x[0], who = (int)x[1];
        if (which < 0 || which > 2)
            return -22;
        if (!who)
            who = which == 0 ? tid : which == 1 ? group->pgid : uid;
        int value = std::clamp((int)x[2], -20, 19);
        int result = -3;
        for (auto &[id, task] : kernel->tasks) {
            if (task->exited || (which == 0 ? id : which == 1 ? task->group->pgid : task->uid) != who)
                continue;
            if (x[8] == 141) {
                result = std::max(result, 20 - task->nice);
                continue;
            }
            if (!privileged && uid != task->uid)
                return -1;
            if (!privileged && !canRaise(*task, value))
                return -13;
            task->nice = value;
            if (task->piOwner)
                kernel->tasks.at(task->piOwner)->inheritPriority();
            result = 0;
        }
        return result;
    }

    if ((int)x[0] < 0)
        return -22;
    auto it = kernel->tasks.find(x[0] ? (int)x[0] : tid);
    if (it == kernel->tasks.end() || it->second->exited)
        return -3;
    auto &t = *it->second;
    Attributes a{sizeof(Attributes), t.policy, t.resetPolicy ? reset : 0, t.nice, t.priority};
    switch (x[8]) {
    case 120:
        return t.policy | (t.resetPolicy ? resetOnFork : 0);
    case 121:
        put(x[1], &t.priority, sizeof t.priority);
        return 0;
    case 127: {
        timespec interval{0, t.policy == 1 ? 0L : (long)nanoseconds(t.quantum())};
        put(x[1], &interval, sizeof interval);
        return 0;
    }
    case 275:
        if (x[3] || x[2] < sizeof a || x[2] > pageSize)
            return -22;
        put(x[1], &a, sizeof a);
        return 0;
    case 118:
        a.priority = get<int>(x[1]);
        break;
    case 119:
        a.policy = (int)x[1] & ~resetOnFork;
        a.flags = x[1] & resetOnFork ? reset : 0;
        a.priority = get<int>(x[2]);
        break;
    case 274: {
        if (x[2])
            return -22;
        u32 size = get<u32>(x[1]);
        if (!size)
            size = sizeof a;
        auto badSize = [&] {
            put(x[1], &a.size, sizeof a.size);
            return -7;
        };
        if (size < sizeof a || size > pageSize)
            return badSize();
        for (size_t i = sizeof a; i < size; ++i)
            if (get<u8>(x[1] + i))
                return badSize();
        a = get<Attributes>(x[1]);
        if (a.flags & ~(reset | keepPolicy | keepParams))
            return -22;
        if (a.flags & keepPolicy)
            a.policy = t.policy;
        if (a.flags & keepParams) {
            a.nice = t.nice;
            a.priority = t.priority;
        }
        a.nice = std::clamp(a.nice, -20, 19);
        break;
    }
    }
    bool realtime = a.policy == 1 || a.policy == 2;
    if (a.policy == 6)
        return -95; // No deadline reservation on a cooperative CPU.
    if (!realtime && a.policy != 0 && a.policy != 3 && a.policy != 5)
        return -22;
    if (realtime ? a.priority < 1 || a.priority > 99 : a.priority != 0)
        return -22;
    if (!privileged) {
        if (uid != t.uid || (t.resetPolicy && !(a.flags & reset)) || (!realtime && !canRaise(t, a.nice)))
            return -1;
        if (realtime && (a.policy != t.policy || a.priority > t.priority) &&
            (u64)a.priority > t.group->limits[14].current)
            return -1;
    }
    t.policy = a.policy;
    t.priority = a.priority;
    t.resetPolicy = a.flags & reset;
    if (!realtime)
        t.nice = a.nice;
    if (t.piOwner)
        kernel->tasks.at(t.piOwner)->inheritPriority();
    return 0;
}

// HarmonyOS resourceschedule_qos_manager uses /proc/thread-self/sched_qos_ctrl.
// Follow Droidmony's runtime/dev.cc level ordering on the guest scheduler.
s64 Process::qosCall(u32 command, u64 address) {
    if (((command >> 8) & 255) != 0xcc)
        return -25;
    if ((command & 255) == 2)
        return 0;
    struct Request {
        int tid, action, level, result;
    };
    if ((command & 255) != 1 || ((command >> 16) & 0x3fff) < sizeof(Request))
        return -22;
    auto r = get<Request>(address);
    auto it = kernel->tasks.find(r.tid > 0 ? r.tid : tid);
    if (it == kernel->tasks.end() || it->second->exited)
        return -3;
    auto &t = *it->second;
    if (t.pid != pid && uid != t.uid && !(capabilities[0] & (1u << 23)))
        return -1;
    if (r.action == 3) {
        if (t.qosLevel < 0)
            return -3;
        put(address + offsetof(Request, result), &t.qosLevel, sizeof t.qosLevel);
        return 0;
    }
    if (r.action == 1) {
        static constexpr int levels[] = {10, 5, 0, -3, -6, -8, 0};
        if ((unsigned)r.level >= std::size(levels))
            return -22;
        if (t.qosLevel < 0)
            t.beforeQoS = t.nice;
        t.qosLevel = r.level;
        t.nice = levels[r.level];
    } else if (r.action == 2) {
        if (t.qosLevel < 0)
            return 0;
        t.qosLevel = -1;
        t.nice = t.beforeQoS;
    } else
        return -22;
    if (t.piOwner)
        kernel->tasks.at(t.piOwner)->inheritPriority();
    return 0;
}
