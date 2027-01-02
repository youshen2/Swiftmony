#pragma once
#include "../Filesystem/Scratch.hpp"
#include "EventSource.hpp"
#include <bitset>
#include <deque>
#include <set>

struct Descriptor;
struct InputStream;
struct VideoDecoder;
struct AudioOutput;
struct InternetSocket;
struct Ethernet;
struct MountNamespace;
struct UTSNamespace;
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
    int netlinkRequest(const File::Bytes &query, Ethernet *ethernet);
    std::shared_ptr<InternetSocket> internet;
    std::weak_ptr<Endpoint> peer;
    std::deque<std::shared_ptr<Endpoint>> pending;
    std::deque<Packet> messages;
    uint64_t queued = 0, receiveTimeout = 0, sendTimeout = 0;
    std::shared_ptr<EventSource> activity = std::make_shared<EventSource>();
    Endpoint(int type, Credential owner) : type(type), owner(owner) {}
    ~Endpoint() {
        if (auto remote = peer.lock())
            ++remote->activity->revision;
    }
};

struct Watch {
    std::weak_ptr<Descriptor> handle;
    uint32_t events, last;
    uint64_t data, observed = 0;
};
struct Events : EventSource {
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
    std::shared_ptr<EventSource> activity = std::make_shared<EventSource>();
    int fanFlags = -1, fileFlags = 0;
    bool report(Process &source, const std::string &path, const std::string &parent, uint32_t mode, uint32_t event);
    void enqueue(int id, uint32_t mask, uint32_t cookie = 0, const std::string &name = {});
};

struct MotionHub : EventSource {
    std::bitset<255> enabled;
};
struct Descriptor {
    File file;
    std::shared_ptr<Scratch::Entry> inode;
    uint64_t number() const { return inode ? inode->id : std::hash<std::string>{}(file.path); }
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
    std::shared_ptr<MotionHub> motion;
    uint32_t activityPort = 0; // Generic Netlink destination for /dev/ar
    std::shared_ptr<VideoDecoder> decoder;
    std::shared_ptr<AudioOutput> audio;
    std::shared_ptr<MountNamespace> mountNamespace;
    std::shared_ptr<UTSNamespace> utsNamespace;
    std::string directory;
    int flockType = 0;
    Descriptor(File file, int flags = 0, std::shared_ptr<Storage> data = nullptr)
        : file(std::move(file)), bytes(std::move(data)), flags(flags & ~0x80000) {}
    bool writable() const { return (flags & 3) && bytes && bytes->available; }
};
struct DescriptorTable {
    std::map<int, GuestHandle> files;
    std::set<int> closeOnExec;
    uint64_t closed = 0;
    static constexpr int limit = 4096;
    GuestHandle get(int fd) const {
        auto it = files.find(fd);
        return it == files.end() ? nullptr : it->second;
    }
    int close(int fd) {
        closeOnExec.erase(fd);
        if (!files.erase(fd))
            return -9;
        ++closed;
        return 0;
    }
};
