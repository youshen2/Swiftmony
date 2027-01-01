#pragma once
#include "Storage.hpp"
#include "../Kernel/Processor.hpp"
#include <sys/stat.h>

struct Endpoint;
struct Scratch {
    struct Entry {
        uint32_t mode;
        std::shared_ptr<Storage> data;
        uint32_t uid = 0, gid = 0;
        timespec accessed{}, modified{}, changed{};
        bool control = false;
        uint32_t project = 0;
        bool inheritProject = false;
        File file(const std::string &path) const {
            return {path, mode, data ? data->length : 0,
                    [data = data] { return data ? data->read() : File::Bytes{}; }};
        }
    };
    bool systemBoot = false;
    std::shared_ptr<size_t> available = std::make_shared<size_t>(512 << 20);
    std::shared_ptr<size_t> dataFree = std::make_shared<size_t>(4ull << 30);
    std::map<std::string, Entry> nodes;
    struct ControlGroup {
        std::string root, controller;
        std::map<std::string, std::string> settings;
    };
    std::map<std::string, ControlGroup> cgroups;
    void addGroup(const std::string &path, const std::string &root, const std::string &controller);
    void mountGroups(const std::string &path, const std::string &controller);
    std::map<std::string, std::map<std::string, File::Bytes>> attributes;
    std::map<std::string, std::weak_ptr<Storage>> cached;
    std::map<std::string, std::weak_ptr<Endpoint>> sockets;
    std::vector<std::weak_ptr<Endpoint>> ueventListeners;
    unsigned long long ueventSequence = 0;
    void emitUevent(const std::string &path, const std::string &action, Endpoint *destination = nullptr);
    void inputDevices();
    void putText(const std::string &path, const std::string &value, uint32_t mode = S_IFREG | 0444) {
        nodes[path] = {mode, std::make_shared<Storage>(File::Bytes(value.begin(), value.end()))};
    }
    int rename(const std::string &oldPath, const std::string &newPath, uint32_t flags);
    Scratch() {
        for (auto path : {"/data",
                          "/data/local",
                          "/data/local/tmp",
                          "/tmp",
                          "/dev",
                          "/dev/unix",
                          "/mnt",
                          "/mnt/sandbox",
                          "/module_update",
                          "/mnt/data",
                          "/data/storage",
                          "/data/storage/el1",
                          "/data/storage/el2",
                          "/storage",
                          "/config",
                          "/log",
                          "/dev/shm",
                          "/dev/pts",
                          "/dev/block",
                          "/dev/socket",
                          "/run",
                          "/var",
                          "/var/tmp",
                          "/sys",
                          "/sys/fs",
                          "/sys/kernel",
                          "/sys/class",
                          "/sys/devices",
                          "/sys/devices/virtual",
                          "/sys/devices/system"})
            nodes[path] = {S_IFDIR | 0755, {}};
        nodes["/dev/swiftmony"] = {S_IFDIR | 0755, {}};
        nodes["/sys/fs/cgroup"] = {S_IFDIR | 0755, {}};
        nodes["/dev/swiftmony/display"] = {S_IFCHR | 0660, {}};
        nodes["/dev/swiftmony/gpu"] = {S_IFCHR | 0660, {}};
        nodes["/dev/swiftmony/video"] = {S_IFCHR | 0660, {}};
        nodes["/dev/swiftmony/keys"] = {S_IFCHR | 0400, {}};
        inputDevices();
        for (auto path : {"/sys/devices/system/cpu", "/sys/devices/virtual/power_supply",
                          "/sys/devices/virtual/power_supply/battery", "/sys/class/power_supply"})
            nodes[path] = {S_IFDIR | 0755, {}};
        const std::string cpus = "/sys/devices/system/cpu/";
        for (auto path : {"online", "possible", "present"})
            putText(cpus + path, "0-" + std::to_string(Processor::count - 1) + "\n");
        for (unsigned i = 0; i < Processor::count; ++i) {
            auto path = cpus + "cpu" + std::to_string(i);
            nodes[path] = {S_IFDIR | 0755, {}};
            putText(path + "/online", "1\n");
        }
        const std::string battery = "/sys/devices/virtual/power_supply/battery";
        putText("/sys/class/power_supply/battery", battery, S_IFLNK | 0777);
        putText(battery + "/type", "Battery\n");
        putText(battery + "/present", "1\n");
        putText(battery + "/status", "Full\n");
        putText(battery + "/capacity", "100\n");
        putText(battery + "/health", "Good\n");
        putText(battery + "/technology", "Li-ion\n");
        putText(battery + "/uevent",
                "POWER_SUPPLY_NAME=battery\nPOWER_SUPPLY_STATUS=Full\nPOWER_SUPPLY_PRESENT=1\nPOWER_SUPPLY_"
                "CAPACITY=100\n",
                S_IFREG | 0644);
        putText(battery + "/subsystem", "/sys/class/power_supply", S_IFLNK | 0777);
        putText(battery + "/voltage_now", "4200000\n");
        putText(battery + "/temp", "250\n");
        for (auto name : {"binder", "hwbinder", "vndbinder", "ashmem", "access_token_id", "null", "zero",
                          "random", "urandom", "kmsg", "console", "tty"})
            nodes[std::string("/dev/") + name] = {S_IFCHR | 0666, {}};
    }
    std::shared_ptr<Storage> contents(const File &f) {
        auto it = nodes.find(f.path);
        if (it != nodes.end() && it->second.data)
            return it->second.data;
        bool immutable = S_ISREG(f.mode) && !f.path.starts_with("/proc/") && !f.path.starts_with("/sys/") &&
                         f.path != "/system/lib64/ndk/libteec.so";
        if (immutable) {
            if (auto item = cached[f.path].lock())
                return item;
        }
        auto data = std::make_shared<Storage>(f.read(), immutable);
        if (immutable)
            cached[f.path] = data;
        return data;
    }
    static std::string parent(const std::string &path) {
        auto n = path.rfind('/');
        return n ? path.substr(0, n) : "/";
    }
    static bool configGroup(const std::string &path) {
        return path == "@config/hmdfs" || path == "@config/sharefs";
    }
    int add(const std::string &path, uint32_t mode) {
        if (nodes.contains(path))
            return -17;
        auto dir = nodes.find(parent(path));
        if (dir == nodes.end())
            return -2;
        if (!S_ISDIR(dir->second.mode))
            return -20;
        if (nodes.size() >= 65536)
            return -28;
        bool disk = path.starts_with("/data/") || path.starts_with("/storage/") || path.starts_with("/log/");
        nodes[path] = {mode, S_ISREG(mode) ? std::make_shared<Storage>(disk ? dataFree : available, disk)
                                           : nullptr};
        if (dir->second.inheritProject) {
            nodes[path].project = dir->second.project;
            nodes[path].inheritProject = S_ISDIR(mode);
        }
        if (S_ISDIR(mode)) {
            if (configGroup(dir->first)) {
                nodes[path + "/appid"] = {S_IFREG | 0644, std::make_shared<Storage>(available)};
                if (dir->first == "@config/hmdfs")
                    nodes[path + "/debug_type"] = {S_IFREG | 0644, std::make_shared<Storage>(available)};
            }
            auto group = cgroups.find(dir->first);
            if (group != cgroups.end())
                addGroup(path, group->second.root, group->second.controller);
        }
        return 0;
    }
};
