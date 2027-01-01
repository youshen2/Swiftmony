#include "Process.hpp"

// CLONE_FILES can share one table across processes with different rlimits.
// Always charge the insertion to the receiving process, including Binder FDs.
int Process::addFile(GuestHandle file, int flags, int first) {
    if (first < 0)
        return -22;
    auto &files = table->files;
    int fd = first;
    for (auto it = files.lower_bound(fd); it != files.end() && it->first == fd; ++it)
        ++fd;
    if ((u64)fd >= group->limits[7].current)
        return -24;
    files.emplace(fd, std::move(file));
    if (flags & 0x80000)
        table->closeOnExec.insert(fd);
    return fd;
}

// AArch64 rusage has two timevals followed by fourteen longs. Guest CPU
// time is measured in retired instructions, excluding time in host services.
void Process::putUsage(u64 destination, u64 duration, u64 rss) {
    u64 usage[18] = {duration / 1000000000, duration / 1000 % 1000000, 0, 0, rss};
    put(destination, usage, sizeof usage);
}

s64 Process::resourceCall() {
    auto x = cpu.x;
    if (x[8] == 153 || x[8] == 165) {
        auto elapsed = group->cpuTime + (kernel->activeCPU == this ? sliceNanoseconds() : 0);
        if (x[8] == 153) {
            // AT_CLKTCK and /proc/stat both use 100 Hz.
            u64 ticks[] = {elapsed / 10000000, 0, group->childrenTime / 10000000, 0};
            if (x[0])
                put(x[0], ticks, sizeof ticks);
            return now() / 10000000;
        }
        int who = (int)x[0];
        if (who == -1)
            putUsage(x[1], group->childrenTime, group->childrenRSS);
        else if (who == 0 || who == 1)
            putUsage(x[1], who ? nanoseconds(cpu.icount) : elapsed, peakRSS());
        else
            return -22;
        return 0;
    }

    bool prlimit = x[8] == 261;
    auto target = prlimit && (int)x[0] ? kernel->find((int)x[0]) : this;
    if (!target)
        return -3;
    if (target->pid != pid && (uid != target->uid || gid != target->gid) &&
        !(capabilities[0] & (1u << 19)))
        return -1;
    u32 resource = (u32)x[prlimit ? 1 : 0];
    if (resource >= group->limits.size())
        return -22;
    auto &limit = target->group->limits[resource];
    auto previous = limit;
    if (x[8] == 164 || (prlimit && x[2])) {
        auto requested = get<ResourceLimit>(x[prlimit ? 2 : 1]);
        if (requested.current > requested.maximum)
            return -22;
        if ((resource == 7 && requested.maximum > DescriptorTable::limit) ||
            (requested.maximum > limit.maximum && !(capabilities[0] & (1u << 24))))
            return -1;
        limit = requested;
    }
    if (x[8] == 163 || (prlimit && x[3]))
        put(x[prlimit ? 3 : 1], &previous, sizeof previous);
    return 0;
}
