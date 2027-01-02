#include "Process.hpp"
#include <charconv>

// The cgroup v1 hierarchy and all counters refer to guest tasks only.
void Scratch::addGroup(const std::string &path, const std::string &root, const std::string &controller) {
    auto [it, added] = cgroups.try_emplace(path, ControlGroup{root, controller, {}});
    if (!added)
        return;
    auto &settings = it->second.settings;
    auto file = [&](std::string name, std::string value = {}, bool writable = true) {
        auto &node = nodes[path + "/" + name];
        node = makeNode(S_IFREG | (writable ? 0644 : 0444));
        node->control = true;
        if (!value.empty())
            settings.emplace(name, std::move(value));
    };
    file("cgroup.procs");
    file("tasks");
    file("notify_on_release", "0");
    if (controller == "memory") {
        file("memory.name", path == root ? "root" : path.substr(path.rfind('/') + 1));
        file("memory.app_score", "0");
        file("memory.zswapd_single_memcg_param", "0 0 0");
        file("memory.usage_in_bytes", "", false);
        file("memory.stat", "", false);
        file("memory.oom_control", "oom_kill_disable 0\nunder_oom 0\noom_kill 0");
        file("memory.pressure_level");
        file("cgroup.event_control");
        if (path == root) {
            file("memory.reclaim_wmark_swap", "0");
            file("memory.avail_lru_anon_wmark", "0");
            file("memory.psi_report_dynamic_param", "0");
            file("memory.zswapd_presure_show", "0");
            file("memory.zswapd_avail_buffers", "0 0 0 0");
            file("memory.zswapd_memcgs_param", "0");
        }
    } else if (controller == "cpuset") {
        file("cpus", "0");
        file("mems", "0");
        file("cpuset.cpus", "0");
        file("cpuset.mems", "0");
    } else if (controller == "cpu" || controller.starts_with("cpu,")) {
        file("cpu.shares", "1024");
        file("cpuacct.usage", "", false);
    } else if (controller == "freezer") {
        file("freezer.state", "THAWED");
    } else if (controller == "pids") {
        file("pids.current", "", false);
        file("pids.max", "max");
    } else if (controller == "blkio")
        file("blkio.weight", "500");
}

void Scratch::mountGroups(const std::string &path, const std::string &options) {
    auto controller = options.substr(0, options.find(','));
    if (controller.empty())
        controller = path.substr(path.rfind('/') + 1);
    addGroup(path, path, controller);
    auto prefix = path + "/";
    for (auto it = nodes.lower_bound(prefix); it != nodes.end() && it->first.starts_with(prefix); ++it)
        if (S_ISDIR(it->second->mode))
            addGroup(it->first, path, controller);
}

std::string Process::groupPath(const std::string &root) const {
    auto it = membership.find(root);
    return it == membership.end() ? root : it->second;
}

std::string Process::groupList() const {
    std::string list;
    int i = 0;
    for (auto &[path, g] : scratch->cgroups) {
        if (g.root != path)
            continue;
        auto location = groupPath(path).substr(path.size());
        list += std::to_string(++i) + ":" + g.controller + ":" + (location.empty() ? "/" : location) + "\n";
    }
    return list;
}

std::string Process::readControl(const std::string &path) {
    auto directory = Scratch::parent(path);
    const auto &g = scratch->cgroups.at(directory);
    auto name = path.substr(directory.size() + 1);
    if (auto it = g.settings.find(name); it != g.settings.end())
        return it->second + "\n";

    std::string list;
    std::set<int> processes;
    u64 threads = 0, bytes = 0, time = 0;
    for (auto &[id, t] : kernel->tasks) {
        auto assigned = t->groupPath(g.root);
        if (assigned != directory && !assigned.starts_with(directory + "/"))
            continue;
        ++threads;
        if (assigned == directory && name == "tasks")
            list += std::to_string(id) + "\n";
        if (name == "cgroup.procs" && assigned != directory)
            continue;
        if (processes.insert(t->pid).second) {
            if (name == "cgroup.procs")
                list += std::to_string(t->pid) + "\n";
            bytes += t->vm->modified.size() * pageSize;
            time += t->group->cpuTime;
        }
    }
    if (name == "memory.usage_in_bytes")
        return std::to_string(bytes) + "\n";
    if (name == "memory.stat")
        return "rss " + std::to_string(bytes) + "\ntotal_rss " + std::to_string(bytes) + "\n";
    if (name == "cpuacct.usage")
        return std::to_string(time) + "\n";
    if (name == "pids.current")
        return std::to_string(threads) + "\n";
    return list;
}

s64 Process::writeControl(const std::string &path, std::string input) {
    auto directory = Scratch::parent(path);
    auto &g = scratch->cgroups.at(directory);
    auto name = path.substr(directory.size() + 1);
    auto count = input.size();
    if (count > 4096)
        return -22;
    while (!input.empty() && (input.back() == '\n' || input.back() == 0))
        input.pop_back();
    bool manage = !uid || (capabilities[0] & (1u << 21)) || uid == scratch->nodes.at(path)->uid ||
                  (g.controller == "memory" && uid == 1111);
    if (name == "tasks" || name == "cgroup.procs") {
        int id;
        auto result = std::from_chars(input.data(), input.data() + input.size(), id);
        if (result.ec != std::errc{} || id < 0)
            return -22;
        if (!id)
            id = tid;
        auto target = kernel->tasks.find(id);
        if (target == kernel->tasks.end())
            return -3;
        if (!manage && uid != target->second->uid)
            return -13;
        auto assign = [&](Process &task) {
            task.membership[g.root] = directory;
            if (g.controller == "cpuset") {
                bool top = directory == g.root + "/top-app";
                // Widgets can stay in top-app long after a page transition.
                // Boost startup once, then let active display clients renew
                // their priority through RenderService transactions.
                if (!top) {
                    task.topAppUntil = 0;
                } else if (!task.topAppUntil) {
                    task.topAppUntil = task.now() + 4'000'000'000;
                    // Starting a process can use up much of the input window
                    // before the app even reaches top-app. Allow one launch
                    // per interaction without moving the animation deadline.
                    if (task.pid == task.tid && kernel->interactionUntil && !kernel->launchUntil &&
                        !task.group->drivesUI()) {
                        auto tick = clock_gettime_nsec_np(CLOCK_MONOTONIC);
                        if (tick < kernel->interactionUntil + 4'000'000'000)
                            kernel->launchUntil = tick + 6'000'000'000;
                    }
                }
            }
            if (g.controller == "freezer")
                task.frozen = g.settings["freezer.state"] == "FROZEN";
        };
        if (name == "tasks")
            assign(*target->second);
        else
            for (auto &[_, task] : kernel->tasks)
                if (task->pid == target->second->pid)
                    assign(*task);
    } else {
        if (!manage)
            return -13;
        if (name == "freezer.state") {
            if (input != "FROZEN" && input != "THAWED")
                return -22;
            for (auto &[id, t] : kernel->tasks)
                if (t->groupPath(g.root) == directory && t->pid != 1)
                    t->frozen = input == "FROZEN";
        }
        if (name == "memory.pressure_level" || name == "cgroup.event_control")
            return -95;
        g.settings[name] = std::move(input);
    }
    return count;
}

int Process::removeGroup(const std::string &path) {
    auto &g = scratch->cgroups.at(path);
    if (path == g.root)
        return -16;
    for (auto &[id, t] : kernel->tasks)
        if (t->groupPath(g.root) == path)
            return -16;
    auto prefix = path + "/";
    auto &nodes = scratch->nodes;
    auto first = nodes.lower_bound(prefix), end = first;
    while (end != nodes.end() && end->first.starts_with(prefix)) {
        if (!end->second->control)
            return -16;
        ++end;
    }
    nodes.erase(first, end);
    scratch->cgroups.erase(path);
    return 0;
}
