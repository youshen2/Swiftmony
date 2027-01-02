#pragma once
#include "../Bridge.h"
#include "Kernel.hpp"
#include "Binder.hpp"
#include "Handles.hpp"
#include "../Filesystem/Mounts.hpp"
#include <set>
#include <sstream>

struct SyscallFilter;
struct VideoWork;
struct Process : Machine {
    Volume volume;
    std::shared_ptr<Scratch> scratch = std::make_shared<Scratch>();
    std::string program, model, serial;
    u64 argvStart = 0, envStart = 0, envEnd = 0;
    SMLog output;
    SMProgress running;
    int status = 0;
    std::shared_ptr<DescriptorTable> table = std::make_shared<DescriptorTable>();
    std::shared_ptr<Storage> contents(Descriptor &file);
    s64 socketCall();
    s64 interfaceStats();
    s64 eventCall();
    s64 notificationCall();
    void notify(const std::string &path, u32 mode, u32 event, u32 cookie = 0);
    s64 markFiles(FileNotifications &stream);
    s64 copyFile();
    int ready(const GuestHandle &handle);
    s64 waitForIO(const Descriptor &file, u64 duration = 0);
    s64 transferSocket(const GuestHandle &handle);

    // Keep the fields inspected on each scheduler pass together.
    Kernel *kernel = nullptr;
    std::shared_ptr<Group> group = std::make_shared<Group>();
    int pid = 1, tid = 1, vforkChild = 0;
    bool exited = false, frozen = false;
    u64 pending = 0, waitRevision = 0;
    enum class Wait { None, IO, Timer, Child, Futex, Signal, Binder, Video };
    Wait wait = Wait::None;
    unsigned roundIndex = 0;
    bool pollsBinder = false;
    Binder::Reader binderReader{};
    std::vector<std::shared_ptr<EventSource>> eventSources;
    u64 waitToken() const {
        // Timer and futex sleepers wake explicitly or on their own deadlines.
        if (wait == Wait::Futex || wait == Wait::Timer)
            return 0;
        // A blocked BINDER_WRITE_READ only observes its Binder queues
        // and descriptor closures. Pollers can also watch unrelated I/O.
        if (wait == Wait::Binder)
            return kernel->binderRevision + table->closed;
        // Fully tracked poll sets cannot become ready on unrelated I/O.
        // Timed wakeups and signals are handled separately by the scheduler.
        if (!eventSources.empty()) {
            u64 token = table->closed;
            for (auto &source : eventSources)
                token += source->revision;
            return token;
        }
        return kernel->revision + (pollsBinder ? kernel->binderRevision : 0);
    }
    u64 deadline = 0, wakeTime = 0, wallDeadline = 0;
    u64 defaultTimerSlack = 50000, timerSlack = defaultTimerSlack;
    u64 now() const { return kernel->now(); }
    bool timeout() const { return deadline && now() >= deadline; }
    // Slack only affects idle sleep. A runnable peer can still wake this
    // thread as soon as the original deadline passes.
    u64 latestWake(u64 expiry) const {
        if (priority || wait == Wait::Signal)
            return expiry;
        return expiry + std::min(timerSlack, UINT64_MAX - expiry);
    }
    s64 suspend(Wait reason, u64 duration = 0) {
        if (!deadline && duration)
            deadline = now() + duration;
        wait = reason;
        return 0;
    }

    Credential credentials() const { return {pid, uid, gid}; }
    int uid = 0, gid = 0, nice = 0;
    int policy = 0, priority = 0;
    bool resetPolicy = false;
    int threadRing = 0, sessionRing = 0;
    s64 schedulingCall();
    int qosLevel = -1, beforeQoS = 0;
    s64 qosCall(u32 command, u64 address);
    int addFile(GuestHandle file, int flags = 0, int first = 0);
    u64 peakRSS() const { return std::max<u64>(group->maxRSS, vm->modified.size() * 4); }
    s64 resourceCall();
    s64 quotaCall();
    void putUsage(u64 destination, u64 duration, u64 rss);
    u64 affinity = Processor::online;
    unsigned processor() const { return Processor::select(tid, affinity); }
    u64 threadToken = 0, firstToken = 0;
    u64 token() const { return threadToken ? threadToken : group->token; }
    std::vector<int> groups;
    std::map<std::string, std::string> membership;
    // Zero outside top-app. Keep an expired deadline until the task leaves.
    u64 topAppUntil = 0;
    std::string groupPath(const std::string &root) const;
    std::string groupList() const;
    std::string readControl(const std::string &path);
    s64 writeControl(const std::string &path, std::string value);
    int removeGroup(const std::string &path);
    u32 secureBits = 0, mask = 022;
    int parentDeath = 0;
    bool noNewPrivileges = false;
    std::shared_ptr<const SyscallFilter> filter;
    int trapData = -1;
    s64 configureFilter(u64 operation, u64 flags, u64 arg);
    s64 filteredCall();
    u64 ambient = 0, boundingSet = (1ull << 41) - 1;
    std::array<u32, 6> capabilities{UINT32_MAX, UINT32_MAX, 0, 511, 511, 0};
    std::string label = "u:r:init:s0", execLabel, socketLabel, fileLabel;
    s64 displayCall(Descriptor &d, u32 request, u64 address);
    unsigned graphicsContext = 0;
    s64 graphicsCall(u32 request, u64 address);
    std::shared_ptr<VideoWork> videoWork;
    void pollVideo();
    s64 videoCall(Descriptor &d, u32 request, u64 address);
    s64 audioCall(Descriptor &d, u32 request, u64 address);
    s64 inputCall(Descriptor &d);
    s64 identityCall();
    s64 tokenCall(u32 request, u64 argument);
    s64 permissionCall(int op, u64 argument);
    s64 xattrCall();
    int createNode(const std::string &path, u32 mode);
    File boardFile(const std::string &path);
    s64 verityCall(Descriptor &d, u32 command, u64 argument);
    bool isKeyStore() const { return uid == 3510 && label == "u:r:huks_service:s0"; }
    bool isUserAuth() const { return uid == 1088 && label == "u:r:useriam:s0"; }
    File procFile(const std::string &path, bool follow);
    s64 writeProc(const std::string &path, std::string value);
    std::vector<File> listProc(const std::string &path);
    std::set<u64> unhandled;
    std::shared_ptr<MountNamespace> mounts = std::make_shared<MountNamespace>();
    std::shared_ptr<Directories> directories = std::make_shared<Directories>();
    unsigned network = 0;
    std::shared_ptr<UTSNamespace> uts = std::make_shared<UTSNamespace>();
    void copyUTS() {
        uts = std::make_shared<UTSNamespace>(*uts);
        uts->id = kernel->nextNamespace++;
    }
    void copyNamespace();
    s64 mountCall();
    u64 clearTid = 0, signalMask = 0;
    SignalQueue signals;
    SignalInfo takeSignal(int number);
    u64 blocked = 0, savedMask = 0;
    struct AltStack {
        u64 base = 0;
        u32 flags = 2, pad = 0;
        u64 size = 0;
        bool active(u64 sp) const { return base && sp >= base && sp - base < size; }
    } signalStack;
    enum class Yield : u8 { None, Clone, Voluntary };
    Yield yieldReason = Yield::None;
    bool suspending = false;
    u64 backgroundUntil = 0, backgroundElapsed = 0;
    unsigned servedFutex = 0;
    Futex futex;
    Kernel::FutexQueue::iterator futexWaiter{};
    u32 futexMask = ~0u;
    int piOwner = 0, inheritedNice = 20;
    Binder::Priority binderPriority;
    u64 piQueued = 0;
    int effectiveNice() const {
        // Keep a bounded time slice even for FIFO/RR so the host remains responsive.
        int rank = priority ? -20 - priority : policy == 5 ? 19 : nice;
        return std::min({rank, inheritedNice, binderPriority.nice});
    }
    bool rendering() const {
        // A top-app client that has used RenderService can be idle between
        // gestures. Its next frame starts before the next Binder transaction.
        return group->drivesUI() || (topAppUntil && group->clientUntil) ||
               now() < std::max(topAppUntil, group->clientUntil);
    }
    // A process can keep a graphics context while its worker pool spins.
    // Preserve the main thread, context owners and input/display services.
    bool graphicsWorker() const {
        if (tid == pid || !group->graphics || graphicsContext || group->handlesInputOrDisplay)
            return false;
        // The UI thread can wait for its own worker pool on a futex or in
        // a sched_yield loop during garbage collection. Let the workers
        // finish in either case. A clone also ends a slice, independently.
        auto leader = kernel->tasks.find(pid);
        return leader == kernel->tasks.end() ||
               (leader->second->wait != Wait::Futex && leader->second->yieldReason != Yield::Voluntary);
    }
    bool foregroundRequest() const {
        if (binderPriority.foreground)
            return true;
        // The app can move to top-app while its main thread is already
        // blocked in a synchronous transaction.
        if (!binderPriority.mainCaller)
            return false;
        auto it = kernel->tasks.find(binderPriority.mainCaller);
        return it != kernel->tasks.end() && !it->second->exited && now() < it->second->topAppUntil;
    }
    bool deferForInput(u64 tick) const {
        // A new foreground wait lets each worker run a full slice to release
        // the lock. A single long wait must not keep every worker boosted.
        return tick < backgroundUntil && kernel->elapsed < backgroundElapsed && kernel->interacting(tick) &&
               !foregroundRequest() && effectiveNice() >= -20 &&
               (!group->foregroundFutexWaiters || servedFutex == group->foregroundFutexGeneration) &&
               (!rendering() || graphicsWorker());
    }
    u64 quantum(bool interactive = false) const {
        // Keep more of a frame's working set hot between blocking calls.
        // Scale every priority equally and keep interpreted slices short.
        int rank = effectiveNice();
        u64 slice = 65536 - 2048 * rank;
        if (interactive && backgroundUntil && graphicsWorker() && rank >= -20)
            return slice;
        return rendering() && !cpu.fpcr && kernel->nativeBlocks.enabled() ? 8 * slice : slice;
    }
    void inheritPriority();
    s64 handOffPriority(Futex key, u64 address, int owner, bool died);
    u64 robustList = 0;
    std::string threadName;
    std::shared_ptr<CPU> interrupted;
    void runSlice(bool interactive = false);
    void dispatch();
    void finishWait(s64 result);
    bool deliverSignal();
    void terminate(int code, bool all);
    Futex keyFor(u64 address, bool local);
    void releaseMutexes();
    s64 futexCall();
    s64 lockCall();
    s64 signalCall();
    s64 cloneTask();
    int openPidFD(int target, int flags);
    s64 timeCall();
    s64 timerCall();
    void fireTimers(u64 &next);
    void timerInfo(int sig, void *info, bool descriptor = false);
    Process(const char *directory, const char *model, const char *serial, SMProgress keepGoing, SMLog output);
    void load(const std::string &path, const std::string &arguments);
    void log(const std::string &s);
    std::string resolve(int base, u64 arg, bool follow = false, std::string *visible = nullptr);
    std::string translate(const std::string &path, bool follow, std::string *visible = nullptr,
                          int depth = 0);
    std::optional<File> findFile(const std::string &path, bool follow = true);
    File openFile(const std::string &path, bool follow = true);
    s64 syscall();
    s64 memoryCall();
    s64 filesCall();
    int resolveOpen(int fd, u64 arg, u64 flags, u64 restrictions, std::string &path, std::string &visible);
    int closeFile(int fd);
    void startImage(const std::string &path, const std::vector<std::string> &argv,
                    const std::vector<std::string> &environment, bool announce);
    s64 processCall();
};
