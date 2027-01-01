#pragma once
#include "../Filesystem/Scratch.hpp"
#include <deque>
#include <set>

struct Descriptor;
struct InputStream;
struct VideoDecoder;
struct AudioOutput;
struct InternetSocket;
struct Ethernet;
struct MountNamespace;
using GuestHandle = std::shared_ptr<Descriptor>;
struct Credential {
    int pid, uid, gid;
    bool operator==(const Credential &) const = default;
};
struct Packet {
    File::Bytes data;
    std::string source;
    Credential sender{};
    std::vector<GuestHandle> files;
    size_t offset = 0;
};
struct Endpoint {
    int type;
    Credential owner;
    std::string name, label, peerLabel;
    Credential peerOwner{};
    bool listening = false, connected = false, passCredentials = false;
    bool readClosed = false, writeClosed = false;
    unsigned backlog = 0;
    int netlink = -1, netlinkType = 0;
    uint32_t port = 0, subscriptions = 0;
    int route(const File::Bytes &query, Ethernet *ethernet);
    std::shared_ptr<InternetSocket> internet;
    std::weak_ptr<Endpoint> peer;
    std::deque<std::shared_ptr<Endpoint>> pending;
    std::deque<Packet> messages;
    uint64_t queued = 0, receiveTimeout = 0, sendTimeout = 0;
    Endpoint(int type, Credential owner) : type(type), owner(owner) {}
};

struct Watch {
    std::weak_ptr<Descriptor> handle;
    uint32_t events, last;
    uint64_t data;
};
struct Events {
    std::map<int, Watch> watches;
    uint64_t count = 0, expiry = 0, interval = 0, signalMask = 0;
    bool semaphore = false, wallTimer = false;
    int clock = 0;
};
struct Process;
struct FileNotifications {
    struct Subscription {
        int id;
        uint32_t mask;
    };
    int next = 1;
    std::map<std::string, Subscription> watches;
    struct Record {
        File::Bytes bytes;
        GuestHandle file;
    };
    std::deque<Record> records;
    int fanFlags = -1, fileFlags = 0;
    bool report(Process &source, const std::string &path, const std::string &parent, uint32_t mode, uint32_t event);
    void enqueue(int id, uint32_t mask, uint32_t cookie = 0, const std::string &name = {});
};

struct Descriptor {
    File file;
    uint64_t offset = 0;
    std::shared_ptr<Storage> bytes;
    int flags = 0;
    int binderIndex = -1;
    int observedPid = 0; // Guest PIDs are unique across the lifetime of a kernel.
    bool control = false;
    bool eventFile = false;
    std::shared_ptr<Endpoint> socket;
    std::shared_ptr<Events> events;
    std::shared_ptr<FileNotifications> notifications;
    std::shared_ptr<InputStream> input;
    std::shared_ptr<VideoDecoder> decoder;
    std::shared_ptr<AudioOutput> audio;
    std::shared_ptr<MountNamespace> mountNamespace;
    std::string directory;
    int flockType = 0;
    Descriptor(File file, int flags = 0, std::shared_ptr<Storage> data = nullptr)
        : file(std::move(file)), bytes(std::move(data)), flags(flags & ~0x80000) {}
    bool writable() const { return (flags & 3) && bytes && bytes->available; }
};
struct DescriptorTable {
    std::map<int, GuestHandle> files;
    std::set<int> closeOnExec;
    static constexpr int limit = 4096;
    int add(GuestHandle handle, int flags = 0, int n = 0) {
        if (n < 0)
            return -22;
        for (auto it = files.lower_bound(n); it != files.end() && it->first == n; ++it)
            ++n;
        if (n >= limit)
            return -24;
        files.emplace(n, std::move(handle));
        if (flags & 0x80000)
            closeOnExec.insert(n);
        return n;
    }
    GuestHandle get(int fd) const {
        auto it = files.find(fd);
        return it == files.end() ? nullptr : it->second;
    }
    int close(int fd) {
        closeOnExec.erase(fd);
        return files.erase(fd) ? 0 : -9;
    }
};
