#pragma once
#include "Memory.hpp"
#include <deque>

struct Process;

// A separate context manager, node namespace and transaction queues for each
// of binder, hwbinder and vndbinder. Everything is owned by the guest kernel.
struct Binder {
    struct Transaction {
        u64 target, cookie;
        u32 code, flags, pid, uid;
        u64 dataSize, offsetSize, data, offsets;
    };
    static_assert(sizeof(Transaction) == 64);
    struct Priority {
        int nice = 20;
        bool foreground = false;
        int mainCaller = 0;
    };
    struct Work {
        u32 opcode;
        u64 value = 0, cookie = 0;
        Transaction transaction{};
        u64 security = 0, token = 0, firstToken = 0;
        int sender = 0;
        Priority priority;
    };
    struct Node {
        int owner;
        u64 address, cookie;
        u32 flags;
        int strong = 0, weak = 0;
        bool manager = false, busy = false;
        bool hasStrong = false, hasWeak = false;
        bool pendingStrong = false, pendingWeak = false, releaseQueued = false;
        std::deque<Work> deferred;
    };
    struct Reference {
        std::shared_ptr<Node> node;
        int strong = 0, weak = 0;
        u64 death = 0;
    };
    struct Buffer {
        u64 size;
        std::vector<std::pair<u32, bool>> held;
        std::shared_ptr<Node> serial;
        std::vector<std::pair<std::shared_ptr<Node>, bool>> local;
    };
    struct Call {
        int pid, tid;
        u64 token, firstToken;
        Priority previous;
    };
    struct Thread {
        bool looper = false, sleeping = false;
        int waitingFor = 0;
        std::deque<Work> queue;
        std::vector<Call> incoming;
        Call caller{};
    };
    struct Peer {
        u64 base = 0;
        std::shared_ptr<Storage> mapping;
        std::map<u64, Buffer> buffers;
        std::map<int, Thread> threads;
        std::map<u64, std::shared_ptr<Node>> nodes;
        std::map<u32, Reference> handles;
        // A death recipient is still in use until BC_DEAD_BINDER_DONE.
        // The flag records a clear requested while the callback is running.
        std::map<u64, bool> deliveredDeaths;
        std::deque<Work> queue;
        int maxThreads = 0, started = 0;
        bool requested = false;
        u32 nextHandle = 1;
        u64 allocate(u64 length);
        u32 handle(const std::shared_ptr<Node> &node);
    };
    // The maps own both objects until the waiting thread is reaped. A
    // looper can accept peer work only when it is not awaiting a reply.
    struct Reader {
        Thread *thread;
        const Peer *peer;
        u64 closed;
        bool ready(u64 current) const {
            return closed != current || !thread->queue.empty() || (thread->sleeping && !peer->queue.empty());
        }
    };
    std::shared_ptr<Node> manager;
    std::map<int, Peer> peers;
    s64 map(Process &p, u64 address, u64 length);
    s64 ioctl(Process &p, u32 command, u64 address, bool nonblock);
    bool readable(Process &p);
    void exit(int pid, int tid, bool last);
    void reference(Peer &p, u32 handle, bool strong, int delta, Thread *sender = nullptr);
    void adjust(Node &node, bool strong, int delta, Thread *sender = nullptr);
    void queueRelease(Node &node);
    void release(Peer &p, u64 address);
    u32 transact(Process &p, Thread &thread, Transaction tx, bool reply, u64 extra);
    s64 write(Process &p, Thread &thread, u64 buffer, u64 length, u64 &used);
    s64 read(Process &p, Thread &thread, u64 buffer, u64 length, u64 &used, bool nonblock);
};
