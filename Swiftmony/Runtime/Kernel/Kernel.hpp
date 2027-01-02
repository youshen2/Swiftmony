#pragma once
#include "EventSource.hpp"
#include "Memory.hpp"
#include "NativeBlocks.hpp"
#include "Processor.hpp"
#include <chrono>
#include <deque>
#include <map>
#include <set>

struct Process;
struct Descriptor;
struct SMDevice;
struct InputStream;
struct Graphics;
struct Ethernet;
struct Binder;
struct Policy;
struct CodeTrust;
struct PermissionStore;
struct FileNotifications;
struct Action {
    u64 handler, flags, restorer, mask;
};
struct ChildStatus {
    int code, uid, pgid;
    u64 cpuTime, maxRSS;
};
// AArch64 siginfo_t prefix. For child events sigval holds si_status.
struct SignalInfo {
    int number, error, code, pad;
    int sender, uid;
    u64 value, userTicks = 0;

    static SignalInfo child(int sig, int pid, int uid, int status, u64 cpuTime = 0) {
        int reason = status & 128 ? 3 : status & 127 ? 2 : 1; // CLD_DUMPED, CLD_KILLED, CLD_EXITED
        u32 result = reason == 1 ? status >> 8 : status & 127;
        return {sig, 0, reason, 0, pid, uid, result, cpuTime / 10000000};
    }
};
using SignalQueue = std::map<int, std::deque<SignalInfo>>;
struct GuestTimer {
    int clock = 1, signal = 14, thread = 0;
    u64 value = 0, expiry = 0, interval = 0;
    int overrun = 0;
    bool relative = false;
};
struct GuestWatchdog {
    std::weak_ptr<Descriptor> owner;
    int timeout = 60, pretimeout = 0, status = 0;
    u64 deadline = 0, alert = 0;
    bool enabled = false;
    void ping(u64 now);
    void check(Process &init);
    int control(Process &p, u32 request, u64 address);
};
struct ResourceLimit {
    u64 current = UINT64_MAX, maximum = UINT64_MAX;
};
struct Group {
    int parent = 0, pgid = 1, sid = 1;
    int exitSignal = 17;
    std::map<int, ChildStatus> children;
    std::shared_ptr<std::array<Action, 65>> actions = std::make_shared<std::array<Action, 65>>();
    u64 pending = 0;
    std::shared_ptr<EventSource> signalActivity = std::make_shared<EventSource>();
    SignalQueue signals;
    std::string name;
    u64 token = 0;
    int oomScore = 0;
    int dumpable = 1;
    u64 cpuTime = 0, childrenTime = 0;
    u64 maxRSS = 0, childrenRSS = 0;
    int processRing = 0;
    std::array<ResourceLimit, 16> limits{};
    int nextTimer = 0;
    std::map<int, GuestTimer> timers;
    std::map<int, int> timerSignals;
    std::shared_ptr<Graphics> graphics;
    bool handlesInputOrDisplay = false, submitsFrames = false;
    unsigned foregroundFutexWaiters = 0, foregroundFutexGeneration = 0;
    u64 clientUntil = 0;
    bool drivesUI() const { return graphics || handlesInputOrDisplay; }
    void resetUI() {
        graphics.reset();
        handlesInputOrDisplay = submitsFrames = false;
        foregroundFutexWaiters = foregroundFutexGeneration = 0;
        clientUntil = 0;
    }
};
struct Futex {
    const void *object = nullptr;
    u64 address = 0;
    auto operator<=>(const Futex &) const = default;
};
struct Lock {
    int pid;
    s64 start, end;
    short type;
};
struct Kernel {
    Kernel();
    ~Kernel();
    std::unique_ptr<PDEnt[]> decoded = std::make_unique<PDEnt[]>(PD_SIZE);
    NativeBlocks nativeBlocks;
    std::shared_ptr<Ethernet> ethernet;
    // These belong to this guest's /data. The independent host archive key
    // never enters the guest's address space.
    std::unique_ptr<struct SystemData> data;
    std::array<u8, 32> mainKey;
    std::array<u8, 64> authKey;
    std::map<int, std::unique_ptr<Process>> tasks;
    // Negative RT priority sorts first. Equal keys keep insertion order,
    // including all ordinary tasks regardless of nice value.
    using FutexQueue = std::multimap<std::pair<Futex, int>, Process *>;
    FutexQueue futexWaiters;
    std::array<std::shared_ptr<Binder>, 3> binders;
    Binder &binder(int index);
    std::map<u64, std::vector<Lock>> locks;
    std::map<u32, std::array<u32, 64>> permissions;
    std::shared_ptr<PermissionStore> spm;
    std::shared_ptr<Policy> policy;
    std::shared_ptr<CodeTrust> codeTrust;
    SMDevice *device = nullptr;
    GuestWatchdog watchdog;
    std::vector<std::weak_ptr<InputStream>> inputs;
    std::vector<std::weak_ptr<FileNotifications>> watchers;
    u32 renameCookie = 0;
    u64 displayPriorityUntil = 0;
    u64 interactionUntil = 0, interactionElapsed = 0, animationUntil = 0, launchUntil = 0;
    // Interpreted animations can still be moving when the launch boost
    // expires. A frame renews their short window, with a hard cap from input.
    bool interacting(u64 tick) const {
        return tick < interactionUntil || tick < launchUntil ||
               (elapsed < interactionElapsed && tick < interactionUntil + 4'000'000'000) ||
               (tick < animationUntil && tick < interactionUntil + 12'000'000'000);
    }
    void deliverInput();
    void keyboardOpened();
    u64 transactions = 0;
    std::set<std::string> packagesOpened;
    u32 verifiedFiles = 0;
    bool parameters = false;
    bool streaming = false;
    // The blocked task owns its descriptor table until it wakes. A null
    // pointer selects a timer/futex deadline instead of a Binder wait token.
    struct WaitHint {
        u64 deadlineOrToken = 0;
        const u64 *closed = nullptr;
    };
    std::vector<WaitHint> waitHints;
    int nextId = 2, nextRing = 1;
    unsigned nextNamespace = 2, nextMount = 1;
    u64 instructions = 0, revision = 1, binderRevision = 0;
    std::shared_ptr<EventSource> exitActivity = std::make_shared<EventSource>();
    std::array<u64, Processor::count> busyTime{};
    size_t logged = 0;
    u64 elapsed = 0;
    const u64 bootRealtime = clock_gettime_nsec_np(CLOCK_REALTIME);
    s64 realtimeOffset = 0;
    Machine *activeCPU = nullptr;
    u64 runningTime() const { return elapsed + (activeCPU ? activeCPU->sliceNanoseconds() : 0); }
    u64 now() const { return runningTime() + 1000000000ull; }
    // Linux CLOCK_REALTIME, CLOCK_REALTIME_COARSE and CLOCK_REALTIME_ALARM.
    // Calendar time follows iOS even while the guest is paused. Scheduling
    // and watchdog deadlines stay on the guest's monotonic timeline.
    static bool wallClock(int id) { return id == 0 || id == 5 || id == 8; }
    u64 clock(int id) const {
        return wallClock(id) ? clock_gettime_nsec_np(CLOCK_REALTIME) + realtimeOffset : now();
    }
    Process *find(int pid);
    static constexpr u64 memoryKiB = 4ull << 20;
    u64 freeKiB() const;
    int signal(int pid, int sig, bool thread = false, const SignalInfo *info = nullptr);
    int wake(Futex key, int max, u32 mask = ~0u);
    void reap();
    void run(std::unique_ptr<Process> root);
};
