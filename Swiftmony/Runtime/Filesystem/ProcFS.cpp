#include "../Kernel/Process.hpp"
#include "../Network/Ethernet.hpp"
#include <charconv>
#include <iomanip>

namespace {
// Linux renders anonymous shmem dentries this way in both fd links and
// maps. The musl prelinker uses that name to identify its relocation cache.
std::string procName(const std::string &path) {
    return path.starts_with("memfd:") ? "/" + path + " (deleted)" : path;
}
[[noreturn]] void missing() { throw std::system_error(ENOENT, std::generic_category()); }
int number(std::string_view name) {
    int value;
    auto end = name.data() + name.size();
    auto result = std::from_chars(name.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end)
        missing();
    return value;
}
struct Target {
    Process *task;
    std::string entry;
};
Target target(Process &p, const std::string &path) {
    if (path == "/proc/net" || path.starts_with("/proc/net/"))
        return {&p, path.substr(6)};
    auto pos = path.find('/', 6);
    auto id = path.substr(6, pos - 6);
    auto rest = pos == path.npos ? "" : path.substr(pos + 1);
    int tid = id == "self" ? p.pid : id == "thread-self" ? p.tid : number(id);
    if (rest.starts_with("task/")) {
        auto end = rest.find('/', 5);
        tid = number(rest.substr(5, end - 5));
        rest = end == path.npos ? "" : rest.substr(end + 1);
    }
    auto it = p.kernel->tasks.find(tid);
    auto *t = it != p.kernel->tasks.end() ? it->second.get() : p.kernel->find(tid);
    if (!t)
        missing();
    return {t, rest};
}
std::string *attribute(Process &p, const std::string &entry) {
    if (entry == "attr/current")
        return &p.label;
    if (entry == "attr/exec")
        return &p.execLabel;
    if (entry == "attr/sockcreate")
        return &p.socketLabel;
    if (entry == "attr/fscreate")
        return &p.fileLabel;
    return nullptr;
}
const std::string initialMounts =
    "rootfs / rootfs rw 0 0\nsystem /system erofs ro 0 0\nvendor /vendor erofs ro 0 0\n"
    "sys_prod /sys_prod erofs ro 0 0\nchip_prod /chip_prod erofs ro 0 0\ncust /cust erofs ro 0 0\n"
    "proc /proc proc rw 0 0\nsysfs /sys sysfs rw 0 0\ntmpfs /dev tmpfs rw 0 0\n"
    "/dev/block/by-name/userdata /data tmpfs rw,usrquota,grpquota,prjquota 0 0\n";
} // namespace

File Process::procFile(const std::string &path, bool follow) {
    std::string canonical = path;
    auto text = [&](const std::string &s, u32 mode = S_IFREG | 0444) {
        return File{canonical, mode, s.size(), [s] { return File::Bytes(s.begin(), s.end()); }};
    };
    if (path == "/proc" || path == "/proc/dsmm" || path == "/proc/sys" || path == "/proc/sys/kernel")
        return text("", S_IFDIR | 0555);
    if (path == "/proc/cmdline")
        return text("devmodel=" + model + " certifiedModel=" + model +
                    " vendorcountry=all/cn oemSn=" + serial + " ohos.boot.sn=" + serial +
                    " ohos.boot.mode=normal ohos.boot.hardware=swiftmony "
                    "ohos.boot.reboot_reason=AP_S_COLDBOOT console=tty0\n");
    if (path == "/proc/dsmm/dsl") {
        // init reads board defaults before the product configuration.
        // The virtual board has an SDR panel with EGL and no radio controllers.
        return text("const.product.model=" + model + "\nohos.boot.sn=" + serial +
                    "\nconst.nearlink.enable=false\npersist.bluetooth.switch_enable=0"
                    "\npersist.sys.graphic.GpuApitype=0\npersist.rosen.disableddgr.enabled=1\n"
                    "const.graphics.rgba_1010108_supported=false\nconst.display.hdr_picture_support=false\n"
                    "persist.sys.graphic.hdrimage.enabled=0\npersist.sys.graphic.hdrvideo.enabled=0\n");
    }
    if (path == "/proc/mounts")
        return text((directories->root.empty() ? initialMounts : "") + mounts->describe(directories->root));
    if (path == "/proc/filesystems")
        return text("nodev\tproc\nnodev\tsysfs\nnodev\ttmpfs\nnodev\tcgroup\n\terofs\n\text4\n");
    if (path == "/proc/cgroups") {
        std::string entries = "#subsys_name\thierarchy\tnum_cgroups\tenabled\n";
        int i = 0;
        for (auto &[root, cg] : scratch->cgroups) {
            if (root != cg.root)
                continue;
            auto count = std::count_if(scratch->cgroups.begin(), scratch->cgroups.end(),
                                       [&](auto &entry) { return entry.second.root == root; });
            entries += cg.controller + "\t" + std::to_string(++i) + "\t" + std::to_string(count) + "\t1\n";
        }
        return text(entries);
    }
    if (path == "/proc/sys/kernel/hostname" || path == "/proc/sys/kernel/domainname")
        return text((path.ends_with("/hostname") ? uts->hostname : uts->domain) + "\n", S_IFREG | 0644);
    if (path == "/proc/sys/kernel/osrelease")
        return text("5.10.0\n");
    if (path == "/proc/sys/kernel/cap_last_cap")
        return text("40\n");
    if (path == "/proc/version")
        return text("Linux version 5.10.0 (Swiftmony)\n");
    if (path == "/proc/uptime")
        return text(std::to_string(now() / 1e9) + " " +
                    std::to_string((now() * Processor::count - nanoseconds(kernel->instructions)) / 1e9) +
                    "\n");
    if (path == "/proc/meminfo") {
        auto free = std::to_string(kernel->freeKiB()) + " kB\n";
        return text(
            "MemTotal:       " + std::to_string(Kernel::memoryKiB) + " kB\nMemFree:        " + free +
            "MemAvailable:   " + free +
            "Buffers:        0 kB\nCached:         0 kB\nSwapTotal:      0 kB\nSwapFree:       0 kB\n");
    }
    if (path == "/proc/stat") {
        std::ostringstream stats;
        auto ticks = [&](u64 busy, u64 total) {
            stats << busy / 10000000 << " 0 0 " << (total - busy) / 10000000 << " 0 0 0 0 0 0\n";
        };
        stats << "cpu  ";
        ticks(nanoseconds(kernel->instructions), now() * Processor::count);
        for (unsigned i = 0; i < Processor::count; ++i) {
            stats << "cpu" << i << " ";
            ticks(kernel->busyTime[i], now());
        }
        stats << "btime " << ((s64)kernel->bootRealtime + kernel->realtimeOffset) / 1000000000 << "\n";
        return text(stats.str());
    }
    if (path == "/proc/cpuinfo") {
        std::ostringstream info;
        for (unsigned i = 0; i < Processor::count; ++i)
            info << "processor\t: " << i
                 << "\nFeatures\t: fp asimd aes pmull sha1 sha2 crc32 atomics\nCPU architecture: 8\n\n";
        return text(info.str());
    }
    if (path == "/proc/self" && !follow)
        return text(std::to_string(pid), S_IFLNK | 0777);
    if (path == "/proc/net" && !follow)
        return text("self/net", S_IFLNK | 0777);
    if (path == "/proc/thread-self" && !follow)
        return text(std::to_string(pid) + "/task/" + std::to_string(tid), S_IFLNK | 0777);
    auto [t, name] = target(*this, path);
    canonical = "/proc/" + std::to_string(t->tid);
    if (!name.empty())
        canonical += "/" + name;
    if (name.empty() || name == "fd" || name == "task" || name == "attr" || name == "ns" || name == "net")
        return text("", S_IFDIR | 0555);
    if (name == "net/dev")
        return text(Ethernet::devices(t->network ? nullptr : kernel->ethernet.get()));
    if (name == "net/route")
        return text(Ethernet::routes(t->network ? nullptr : kernel->ethernet.get()));
    if (name == "net/if_inet6")
        return text("00000000000000000000000000000001 01 80 10 80       lo\n");
    if (name == "ns/uts")
        return text("uts:[" + std::to_string(t->uts->id) + "]", follow ? S_IFREG | 0444 : S_IFLNK | 0777);
    if (name == "ns/mnt")
        return text("mnt:[" + std::to_string(t->mounts->id) + "]", follow ? S_IFREG | 0444 : S_IFLNK | 0777);
    if (name == "mounts")
        return text((t->directories->root.empty() ? initialMounts : "") +
                    t->mounts->describe(t->directories->root));
    if (name == "cgroup")
        return text(t->groupList());
    if (name == "exe" || name == "cwd" || name == "root") {
        auto p = name == "exe" ? t->program : name == "cwd" ? t->directories->cwd : "/";
        return follow ? t->openFile(t->translate(p, true)) : text(p, S_IFLNK | 0777);
    }
    if (name.starts_with("fd/")) {
        auto h = t->table->get(number(name.substr(3)));
        if (!h)
            missing();
        return follow ? h->file : text(procName(h->file.path), S_IFLNK | 0777);
    }
    if (auto value = attribute(*t, name)) {
        // SELinux process attributes contain a NUL-terminated security
        // context. A trailing newline is part of the range to context_new.
        return text(value->empty() ? "" : *value + '\0', S_IFREG | 0666);
    }
    if (name == "sched_qos_ctrl")
        return text("", S_IFREG | 0666);
    if (name == "comm")
        return text(t->threadName + "\n", S_IFREG | 0644);
    if (name == "oom_score_adj")
        return text(std::to_string(t->group->oomScore) + "\n", S_IFREG | 0644);
    if (name == "cmdline" || name == "environ") {
        // appspawn replaces its own argument bytes after a fork. The original
        // exec arguments no longer identify the app running in that child.
        bool args = name == "cmdline";
        u64 start = args ? t->argvStart : t->envStart;
        u64 end = args ? t->envStart : t->envEnd;
        auto *last = args && end > start ? t->pointer(end - 1, Read) : nullptr;
        bool extendedTitle = last && *last;
        std::string s(extendedTitle ? std::min(pageSize, t->envEnd - start) : end - start, '\0');
        if (!t->transfer(start, s.data(), s.size(), false, Read))
            return text("");
        if (extendedTitle) {
            if (auto pos = s.find('\0'); pos != s.npos)
                s.resize(pos + 1);
        }
        return text(s);
    }
    std::ostringstream result;
    if (name == "limits") {
        static constexpr const char *names[] = {
            "CPU time", "file size", "data size", "stack size", "core file size", "resident set",
            "processes", "open files", "locked memory", "address space", "file locks", "pending signals",
            "msgqueue size", "nice priority", "realtime priority", "realtime timeout"};
        static constexpr const char *units[] = {
            "seconds", "bytes", "bytes", "bytes", "bytes", "bytes", "processes", "files",
            "bytes", "bytes", "locks", "signals", "bytes", "", "", "us"};
        auto value = [](u64 limit) { return limit == UINT64_MAX ? "unlimited" : std::to_string(limit); };
        result << std::left << std::setw(26) << "Limit" << std::setw(21) << "Soft Limit" << std::setw(21)
               << "Hard Limit" << "Units\n";
        for (size_t i = 0; i < t->group->limits.size(); ++i) {
            auto &limit = t->group->limits[i];
            result << std::setw(26) << (std::string("Max ") + names[i]) << std::setw(21)
                   << value(limit.current) << std::setw(21) << value(limit.maximum) << units[i] << "\n";
        }
        return text(result.str());
    }
    if (name == "status" || name == "stat") {
        auto threads = std::count_if(kernel->tasks.begin(), kernel->tasks.end(),
                                     [&](auto &item) { return item.second->pid == t->pid; });
        if (name == "stat") {
            auto &group = *t->group;
            bool leader = t->tid == t->pid && path.find("/task/") == path.npos;
            auto cpuTime = leader ? group.cpuTime : nanoseconds(t->cpu.icount);
            auto priority = t->priority ? -1 - t->priority : t->nice + 20;
            result << t->tid << " (" << t->threadName << ") " << (t->wait == Wait::None ? 'R' : 'S')
                   << " " << group.parent << " " << group.pgid << " " << group.sid << " 0 0 0 0 0 0 0 "
                   << cpuTime / 10000000 << " 0 " << group.childrenTime / 10000000 << " 0 " << priority
                   << " " << t->nice << " " << threads << " 0 0 0 " << t->vm->modified.size();
            for (int field = 25; field <= 52; ++field)
                result << " " << (field == 39 ? (int)t->processor() : field == 40 ? t->priority
                                                                      : field == 41 ? t->policy : 0);
            return text(result.str() + "\n");
        }
        result << "Name:\t" << t->threadName << "\nState:\t" << (t->wait == Wait::None ? "R" : "S")
               << "\nTgid:\t" << t->pid << "\nPid:\t" << t->tid << "\nPPid:\t" << t->group->parent
               << "\nTracerPid:\t0\nUid:";
        for (int i = 0; i < 4; ++i)
            result << "\t" << t->uid;
        result << "\nGid:";
        for (int i = 0; i < 4; ++i)
            result << "\t" << t->gid;
        result << "\nGroups:";
        for (auto g : t->groups)
            result << " " << g;
        result << "\nThreads:\t" << threads << "\nVmRSS:\t" << t->vm->modified.size() * 4 << " kB\n";
        result << "Cpus_allowed:\t" << std::hex << std::setw(8) << std::setfill('0') << t->affinity
               << std::dec << "\nCpus_allowed_list:\t";
        const char *sep = "";
        for (unsigned i = 0; i < Processor::count; ++i) {
            if (!(t->affinity & (1ull << i)))
                continue;
            result << sep << i;
            sep = ",";
        }
        result << "\n";
        return text(result.str());
    }
    if (name == "maps") {
        for (auto &[va, r] : t->vm->regions)
            result << std::hex << va << "-" << r.end << " " << (r.protection & Read ? 'r' : '-')
                   << (r.protection & Write ? 'w' : '-') << (r.protection & Execute ? 'x' : '-')
                   << (r.shared ? 's' : 'p') << " " << std::setfill('0') << std::setw(8) << r.offset
                   << " 00:00 0 " << procName(r.path) << "\n";
        return text(result.str());
    }
    missing();
}

s64 Process::writeProc(const std::string &path, std::string value) {
    if (path == "/proc/sys/kernel/hostname" || path == "/proc/sys/kernel/domainname") {
        if (!(capabilities[0] & (1u << 21)))
            return -1;
        (path.ends_with("/hostname") ? uts->hostname : uts->domain) =
            value.substr(0, std::min<size_t>(64, value.find_first_of("\n\0", 0, 2)));
        return value.size();
    }
    auto [t, entry] = target(*this, path);
    if (t->pid != pid && uid != 0)
        return -13;
    auto length = value.size();
    while (!value.empty() && (value.back() == 0 || value.back() == '\n'))
        value.pop_back();
    if (auto ptr = attribute(*t, entry)) {
        if (t->tid != tid || value.size() > 4096)
            return -22;
        *ptr = value;
    } else if (entry == "comm")
        t->threadName = value.substr(0, 15);
    else if (entry == "oom_score_adj") {
        int score = number(value);
        if (score < -1000 || score > 1000)
            return -22;
        t->group->oomScore = score;
    } else
        return -13;
    return length;
}

std::vector<File> Process::listProc(const std::string &path) {
    std::vector<File> entries;
    auto add = [&](const std::string &name) { entries.push_back(procFile(path + "/" + name, false)); };
    if (path == "/proc") {
        for (auto name : {"self", "thread-self", "mounts", "cmdline", "filesystems", "version", "uptime",
                          "cpuinfo", "sys", "net"})
            add(name);
        for (auto &[id, task] : kernel->tasks)
            if (task->pid == id)
                add(std::to_string(id));
        return entries;
    }
    if (path == "/proc/sys") {
        add("kernel");
        return entries;
    }
    if (path == "/proc/sys/kernel") {
        for (auto name : {"osrelease", "cap_last_cap", "hostname", "domainname"})
            add(name);
        return entries;
    }
    if (path == "/proc/dsmm")
        return entries;
    auto [t, entry] = target(*this, path);
    if (entry == "task") {
        for (auto &[id, task] : kernel->tasks)
            if (task->pid == t->pid)
                add(std::to_string(id));
    } else if (entry == "fd") {
        for (auto &[fd, handle] : t->table->files)
            add(std::to_string(fd));
    } else if (entry.empty()) {
        for (auto name : {"task", "fd", "attr", "ns", "exe", "root", "cwd", "cmdline", "stat", "status",
                          "maps", "comm", "oom_score_adj", "environ", "net", "limits", "sched_qos_ctrl"})
            add(name);
    } else if (entry == "net") {
        add("dev");
        add("route");
        add("if_inet6");
    } else if (entry == "ns") {
        add("mnt");
        add("uts");
    } else if (entry == "attr") {
        for (auto name : {"current", "exec", "sockcreate", "fscreate"})
            add(name);
    }
    return entries;
}
