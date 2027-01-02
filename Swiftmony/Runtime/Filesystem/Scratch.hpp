#pragma once
#include "Storage.hpp"
#include "../Kernel/Processor.hpp"
#include <sys/stat.h>

struct Endpoint;
struct Scratch {
    struct Entry {
        uint32_t mode;
        uint64_t id;
        uint32_t links = 1;
        std::shared_ptr<Storage> data;
        uint32_t uid = 0, gid = 0;
        timespec accessed{}, modified{}, changed{};
        std::map<std::string, File::Bytes> attributes;
        bool control = false;
        uint32_t project = 0;
        bool inheritProject = false;
        File file(const std::string &path) const {
            return {path, mode, data ? data->length : 0,
                    [data = data] { return data ? data->read() : File::Bytes{}; }};
        }
    };
    bool systemBoot = false;
    static constexpr size_t memorySize = 512 << 20, diskSize = 4ull << 30;
    std::shared_ptr<size_t> available = std::make_shared<size_t>(memorySize);
    std::shared_ptr<size_t> dataFree = std::make_shared<size_t>(diskSize);
    static bool onDisk(std::string_view path) {
        return path == "/data" || path.starts_with("/data/") || path == "/storage" ||
               path.starts_with("/storage/") || path == "/log" || path.starts_with("/log/");
    }
    // Directory entries and open descriptors share an inode. Its link count
    // counts names only, independently of descriptors and file mappings.
    uint64_t nextInode = 1;
    std::map<std::string, std::shared_ptr<Entry>> nodes;
    std::shared_ptr<Entry> makeNode(uint32_t mode, std::shared_ptr<Storage> data = {}) {
        auto entry = std::make_shared<Entry>();
        entry->mode = mode;
        entry->id = nextInode++;
        entry->data = std::move(data);
        return entry;
    }
    std::shared_ptr<Entry> inode(const std::string &path) const {
        auto it = nodes.find(path);
        return it == nodes.end() ? nullptr : it->second;
    }
    uint64_t number(const std::string &path) const {
        auto node = inode(path);
        return node ? node->id : std::hash<std::string>{}(path);
    }
    struct ControlGroup {
        std::string root, controller;
        std::map<std::string, std::string> settings;
    };
    std::map<std::string, ControlGroup> cgroups;
    void addGroup(const std::string &path, const std::string &root, const std::string &controller);
    void mountGroups(const std::string &path, const std::string &controller);
    std::map<std::string, std::map<std::string, File::Bytes>> imageAttributes;
    std::map<std::string, std::weak_ptr<Storage>> cached;
    std::map<std::string, std::weak_ptr<Endpoint>> sockets;
    std::vector<std::weak_ptr<Endpoint>> ueventListeners;
    unsigned long long ueventSequence = 0;
    void emitUevent(const std::string &path, const std::string &action, Endpoint *destination = nullptr);
    void inputDevices();
    void inputDevice(int index);
    void powerDevices();
    void setBattery(uint8_t percent, bool charging, bool plugged);
    void putText(const std::string &path, const std::string &value, uint32_t mode = S_IFREG | 0444) {
        auto &node = nodes[path];
        if (!node)
            node = makeNode(mode);
        node->data = std::make_shared<Storage>(File::Bytes(value.begin(), value.end()));
    }
    int link(const std::string &from, const std::string &to, const std::shared_ptr<Entry> &entry);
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
                          "/dev/block/by-name",
                          "/dev/socket",
                          "/run",
                          "/var",
                          "/var/tmp",
                          "/sys",
                          "/sys/fs",
                          "/sys/fs/bpf",
                          "/sys/kernel",
                          "/sys/class",
                          "/sys/devices",
                          "/sys/devices/virtual",
                          "/sys/devices/system"})
            nodes[path] = makeNode(S_IFDIR | 0755);
        nodes["/dev/block/by-name/userdata"] = makeNode(S_IFBLK | 0600);
        nodes["/dev/swiftmony"] = makeNode(S_IFDIR | 0755);
        nodes["/sys/fs/cgroup"] = makeNode(S_IFDIR | 0755);
        nodes["/dev/swiftmony/display"] = makeNode(S_IFCHR | 0660);
        nodes["/dev/swiftmony/gpu"] = makeNode(S_IFCHR | 0660);
        nodes["/dev/swiftmony/video"] = makeNode(S_IFCHR | 0660);
        nodes["/dev/swiftmony/audio"] = makeNode(S_IFCHR | 0660);
        nodes["/dev/swiftmony/keys"] = makeNode(S_IFCHR | 0400);
        auto device = [&](const char *path, unsigned owner) {
            auto node = makeNode(S_IFCHR | 0660);
            node->uid = node->gid = owner;
            nodes[path] = std::move(node);
        };
        device("/dev/watchdog", 1100);
        device("/dev/motionhub", 3033); // sensor_host
        device("/dev/ar", 3034);        // vibrator_host
        inputDevices();
        powerDevices();
        nodes["/sys/devices/system/cpu"] = makeNode(S_IFDIR | 0755);
        const std::string cpus = "/sys/devices/system/cpu/";
        for (auto path : {"online", "possible", "present"})
            putText(cpus + path, "0-" + std::to_string(Processor::count - 1) + "\n");
        for (unsigned i = 0; i < Processor::count; ++i) {
            auto path = cpus + "cpu" + std::to_string(i);
            nodes[path] = makeNode(S_IFDIR | 0755);
            putText(path + "/online", "1\n");
        }
        for (auto name : {"binder", "hwbinder", "vndbinder", "ashmem", "access_token_id", "null", "zero",
                          "random", "urandom", "kmsg", "console", "tty"})
            nodes[std::string("/dev/") + name] = makeNode(S_IFCHR | 0666);
    }
    std::shared_ptr<Storage> contents(const File &f) {
        auto it = nodes.find(f.path);
        if (it != nodes.end() && it->second->data)
            return it->second->data;
        bool immutable = S_ISREG(f.mode) && !f.path.starts_with("/proc/") && !f.path.starts_with("/sys/") &&
                         f.path != "/system/lib64/ndk/libteec.so";
        if (immutable) {
            if (auto item = cached[f.path].lock())
                return item;
        }
        auto data = immutable && f.readRange ? std::make_shared<Storage>(f)
                                             : std::make_shared<Storage>(f.read(), immutable);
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
        if (!S_ISDIR(dir->second->mode))
            return -20;
        if (nodes.size() >= 65536)
            return -28;
        bool disk = onDisk(path);
        auto &node = nodes[path];
        node = makeNode(mode);
        if (S_ISREG(mode))
            node->data = std::make_shared<Storage>(disk ? dataFree : available, disk);
        if (dir->second->inheritProject) {
            node->project = dir->second->project;
            node->inheritProject = S_ISDIR(mode);
        }
        if (S_ISDIR(mode)) {
            if (configGroup(dir->first)) {
                nodes[path + "/appid"] = makeNode(S_IFREG | 0644, std::make_shared<Storage>(available));
                if (dir->first == "@config/hmdfs")
                    nodes[path + "/debug_type"] = makeNode(S_IFREG | 0644, std::make_shared<Storage>(available));
            }
            auto group = cgroups.find(dir->first);
            if (group != cgroups.end())
                addGroup(path, group->second.root, group->second.controller);
        }
        return 0;
    }
};
