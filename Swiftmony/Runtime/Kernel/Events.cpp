#include "Process.hpp"
#include "Binder.hpp"
#include "../Devices/Input.hpp"
#include "../Network/Ethernet.hpp"

namespace {
constexpr int In = 1, Out = 4, Error = 8, Hangup = 16, Invalid = 32, ReadHangup = 0x2000;
struct PollFd {
    int fd;
    u16 events, returned;
};
// AArch64 aligns epoll_data to eight bytes.
struct EpollEvent {
    u32 mask, padding;
    u64 data;
};
struct Time {
    s64 sec, nsec;
    u64 nanos() const { return sec * 1000000000ull + nsec; }
    static Time from(u64 value) { return {(s64)(value / 1000000000), (s64)(value % 1000000000)}; }
};
struct Interval {
    Time interval, initial;
};

std::shared_ptr<EventSource> pollSource(const Descriptor &file) {
    if (file.input)
        return file.input->activity;
    if (file.notifications)
        return file.notifications->activity;
    if (file.socket && !file.socket->internet)
        return file.socket->activity;
    if (file.events && (file.file.path == "eventfd" || file.file.path == "timerfd"))
        return file.events;
    return {};
}

// Keep each set's own EPOLL_CTL revision as well as its active leaves.
// Nested sets can share a subtree. Never retain the watched descriptors.
bool trackPoll(Process &p, const Descriptor &file, std::vector<std::shared_ptr<EventSource>> &sources) {
    if (file.observedPid) {
        sources.push_back(p.kernel->exitActivity);
        return true;
    }
    if (file.events && file.file.path == "signalfd") {
        // The mask belongs to the shared file, pending signals to the reader.
        sources.push_back(file.events);
        sources.push_back(p.group->signalActivity);
        return true;
    }
    if (!file.events || file.file.path != "epoll") {
        auto source = pollSource(file);
        if (!source)
            return false;
        sources.push_back(std::move(source));
        return true;
    }
    auto &set = file.events;
    if (std::find(sources.begin(), sources.end(), set) != sources.end())
        return true;
    sources.push_back(set);
    for (auto &[_, watch] : set->watches) {
        if (!watch.events)
            continue;
        if (auto child = watch.handle.lock(); child && !trackPoll(p, *child, sources))
            return false;
    }
    return true;
}

// A counter can be drained and refilled between two epoll_wait calls.
// Nested polls inspect pending edges without consuming the inner event.
u32 watchEvents(Watch &watch, const GuestHandle &file, u32 ready, bool consume) {
    auto found = ready & (watch.events | Error | Hangup);
    if (!(watch.events & 0x80000000))
        return found;
    watch.last &= found;
    if (auto source = pollSource(*file)) {
        if (source->readEdge > watch.observed)
            watch.last &= ~In;
        if (source->writeEdge > watch.observed)
            watch.last &= ~Out;
        if (consume)
            watch.observed = source->revision;
    }
    auto pending = found & ~watch.last;
    if (consume)
        watch.last = found;
    return pending;
}

// libinput hands its own epoll descriptor to the input service. Linux limits
// nested poll sets and rejects a registration that would make a cycle.
bool loopsBack(const GuestHandle &child, const GuestHandle &parent, int depth = 1) {
    if (child == parent || depth >= 5)
        return true;
    for (auto &[_, watch] : child->events->watches)
        if (auto next = watch.handle.lock();
            next && next->file.path == "epoll" && loopsBack(next, parent, depth + 1))
            return true;
    return false;
}
} // namespace

s64 Process::waitForIO(const Descriptor &file, u64 duration) {
    if (!trackPoll(*this, file, eventSources))
        eventSources.clear();
    return suspend(Wait::IO, duration);
}

int Process::ready(const GuestHandle &h) {
    if (!h || (h->flags & 0x200000))
        return Invalid;
    if (h->observedPid) {
        if (kernel->find(h->observedPid))
            return 0;
        return group->children.contains(h->observedPid) ? In : In | Hangup;
    }
    if (h->binderIndex >= 0) {
        pollsBinder = true;
        return kernel->binder(h->binderIndex).readable(*this) ? In : 0;
    }
    if (h->input)
        return h->input->disconnected ? Error | Hangup : h->input->queue.empty() ? 0 : In;
    if (h->notifications)
        return h->notifications->records.empty() ? 0 : In;
    if (h->socket) {
        auto &s = *h->socket;
        if (s.internet)
            return s.internet->ready(*this, s);
        if (s.listening)
            return s.pending.empty() ? 0 : In;
        auto peer = s.peer.lock();
        bool pipe = S_ISFIFO(h->file.mode);
        int ready = !s.messages.empty() || (s.readClosed && !pipe) ? In : 0;
        if (!s.writeClosed && (s.type == 2 || (peer && peer->queued < (4 << 20))))
            ready |= Out;
        if (s.connected && !peer && s.type != 2)
            ready |= pipe ? (s.readClosed ? Error : Hangup) : Hangup | In | ReadHangup;
        else if (peer && peer->writeClosed && !s.readClosed)
            ready |= In | ReadHangup;
        return ready;
    }
    if (h->events) {
        auto &e = *h->events;
        if (h->file.path == "timerfd") {
            if (e.expiry) {
                if (e.expiry <= (e.wallTimer ? kernel->clock(0) : now()))
                    return In;
                auto &wake = e.wallTimer ? wallDeadline : wakeTime;
                if (!wake || wake > e.expiry)
                    wake = e.expiry;
            }
            return 0;
        }
        if (h->file.path == "signalfd")
            return ((pending | group->pending) & e.signalMask) ? In : 0;
        if (h->file.path == "eventfd")
            return (e.count < ~0ull - 1 ? Out : 0) | (e.count ? In : 0);
        if (h->file.path == "epoll") {
            for (auto &[_, watch] : e.watches) {
                if (!watch.events)
                    continue;
                if (auto target = watch.handle.lock()) {
                    if (watchEvents(watch, target, ready(target), false))
                        return In;
                }
            }
        }
        return 0;
    }
    return In | Out;
}

s64 Process::eventCall() {
    auto x = cpu.x;
    int nr = (int)x[8], fd = (int)x[0];
    auto make = [&](const char *path, int flags, auto events) {
        auto d = std::make_shared<Descriptor>(File{path, S_IFREG | 0600, 0, {}}, flags | 2);
        d->events = events;
        return addFile(d, flags);
    };
    if (nr == 20)
        return make("epoll", (int)x[0], std::make_shared<Events>());
    if (nr == 19 || nr == 85) {
        auto e = std::make_shared<Events>();
        if (nr == 19) {
            e->count = (u32)x[0];
            e->semaphore = x[1] & 1;
            return make("eventfd", (int)x[1], e);
        }
        e->clock = (int)x[0];
        if (e->clock != 0 && e->clock != 1 && e->clock != 7 && e->clock != 8 && e->clock != 9)
            return -22;
        return make("timerfd", (int)x[1], e);
    }
    if (nr == 74 && fd == -1) {
        auto e = std::make_shared<Events>();
        e->signalMask = get<u64>(x[1]);
        return make("signalfd", (int)x[3], e);
    }
    if (nr == 73 || nr == 72) {
        bool poll = nr == 73;
        u64 count = poll ? x[1] : x[0], timespec = poll ? x[2] : x[4];
        if (count > (poll ? group->limits[7].current : DescriptorTable::limit))
            return -22;
        u64 duration = timespec ? get<Time>(timespec).nanos() : 0;
        bool expired = timeout() || (timespec && !duration);
        if (!count)
            return expired ? 0 : suspend(Wait::Timer, duration);
        int hits = 0;
        // Keep partial subscriptions local in case a guest buffer faults.
        // Reuse the previous wait's allocation across retries.
        decltype(eventSources) sources;
        sources.swap(eventSources);
        bool tracked = !expired;
        auto check = [&](int fd) {
            auto file = table->get(fd);
            if (tracked && !hits && file)
                tracked = trackPoll(*this, *file, sources);
            return ready(file);
        };
        if (poll) {
            for (size_t i = 0; i < count; ++i) {
                auto addr = x[0] + i * sizeof(PollFd);
                auto p = get<PollFd>(addr);
                p.returned = p.fd < 0 ? 0 : (check(p.fd) & (p.events | Hangup | Error | Invalid));
                put(addr + 6, &p.returned, 2);
                if (p.returned)
                    ++hits;
            }
        } else {
            std::vector<u64> masks[3];
            u64 words = (count + 63) / 64;
            for (int i = 0; i < 3; ++i) {
                masks[i].resize(words);
                if (x[1 + i] && !transfer(x[1 + i], masks[i].data(), words * 8, false, Read))
                    return -14;
            }
            for (int n = 0; n < (int)count; ++n) {
                u64 bit = 1ull << (n % 64);
                for (int i = 0; i < 3; ++i) {
                    auto &word = masks[i][n / 64];
                    if (!(word & bit))
                        continue;
                    int r = check(n);
                    if (r & Invalid)
                        return -9;
                    if (r & (i == 0 ? In | Hangup | Error : i == 1 ? Out | Error : 2))
                        ++hits;
                    else
                        word &= ~bit;
                }
            }
            if (hits || expired)
                for (int i = 0; i < 3; ++i)
                    if (x[1 + i])
                        put(x[1 + i], masks[i].data(), words * 8);
        }
        if (hits || expired)
            return hits;
        if (tracked)
            eventSources.swap(sources);
        return suspend(Wait::IO, duration);
    }
    auto h = table->get(fd);
    if (!h || !h->events)
        return h ? -22 : -9;
    auto &e = *h->events;
    if (nr == 74) {
        if (h->file.path != "signalfd")
            return -22;
        e.signalMask = get<u64>(x[1]);
        ++e.revision;
        return fd;
    }
    if (nr == 86 || nr == 87) {
        if (h->file.path != "timerfd")
            return -22;
        auto value = e.wallTimer ? kernel->clock(0) : now();
        Interval old{Time::from(e.interval), Time::from(e.expiry > value ? e.expiry - value : 0)};
        if (nr == 87)
            put(x[1], &old, sizeof old);
        else {
            if (x[3])
                put(x[3], &old, sizeof old);
            auto t = get<Interval>(x[2]);
            e.interval = t.interval.nanos();
            e.expiry = t.initial.nanos();
            e.wallTimer = (x[1] & 1) && Kernel::wallClock(e.clock);
            if (e.expiry && !(x[1] & 1))
                e.expiry += now();
            e.readable();
        }
        return 0;
    }
    if (nr == 63 || nr == 64) {
        if (x[2] < 8)
            return -22;
        if (nr == 64) {
            if (h->file.path != "eventfd")
                return -22;
            auto increment = get<u64>(x[1]);
            if (increment == ~0ull)
                return -22;
            if (increment >= ~0ull - e.count)
                return (h->flags & 0x800) ? -11 : waitForIO(*h);
            e.count += increment;
            e.readable();
            return 8;
        }
        if (!(ready(h) & In))
            return (h->flags & 0x800) ? -11 : waitForIO(*h);
        u64 value;
        if (h->file.path == "timerfd") {
            auto time = e.wallTimer ? kernel->clock(0) : now();
            value = e.interval ? 1 + (time - e.expiry) / e.interval : 1;
            e.expiry = e.interval ? e.expiry + value * e.interval : 0;
            e.readable();
        } else if (h->file.path == "signalfd") {
            if (x[2] < 128)
                return -22;
            int sig = __builtin_ctzll((pending | group->pending) & e.signalMask) + 1;
            auto received = takeSignal(sig);
            int info[32] = {sig, received.error, received.code, received.sender, received.uid};
            memcpy(info + 12, &received.value, 8);
            info[11] = (int)received.value;
            if (sig == 17 && !group->children.empty()) {
                info[3] = group->children.begin()->first;
                info[4] = group->children.begin()->second.uid;
                info[2] = 1;
                info[10] = group->children.begin()->second.code >> 8;
            }
            timerInfo(sig, info, true);
            put(x[1], info, sizeof info);
            return 128;
        } else {
            value = e.semaphore ? 1 : e.count;
            e.count -= value;
            e.writable();
        }
        put(x[1], &value, 8);
        return 8;
    }
    if (h->file.path != "epoll")
        return -22;
    if (nr == 21) {
        auto watched = table->get((int)x[2]);
        if (!watched)
            return -9;
        if (watched == h || x[1] < 1 || x[1] > 3)
            return -22;
        if (x[1] == 1 && watched->file.path == "epoll" && loopsBack(watched, h))
            return -40;
        auto it = e.watches.find((int)x[2]);
        bool exists = it != e.watches.end() && it->second.handle.lock() == watched;
        if (x[1] == 1 && exists)
            return -17;
        if (x[1] != 1 && !exists)
            return -2;
        if (x[1] == 2)
            e.watches.erase(it);
        else {
            auto arg = get<EpollEvent>(x[3]);
            e.watches[(int)x[2]] = {watched, arg.mask, 0, arg.data};
        }
        ++e.revision;
        return 0;
    }
    if ((int)x[2] <= 0)
        return -22;
    int hits = 0;
    for (auto it = e.watches.begin(); it != e.watches.end() && hits < (int)x[2];) {
        auto &w = it->second;
        auto file = w.handle.lock();
        if (!file) {
            it = e.watches.erase(it);
            continue;
        }
        ++it;
        if (!w.events)
            continue;
        u32 deliver = watchEvents(w, file, ready(file), true);
        if (!deliver)
            continue;
        EpollEvent event{deliver, 0, w.data};
        put(x[1] + hits++ * sizeof event, &event, sizeof event);
        if (w.events & 0x40000000)
            w.events = 0;
    }
    if (hits || timeout())
        return hits;
    u64 duration = 0;
    if (nr == 441) {
        if (x[3] && !(duration = get<Time>(x[3]).nanos()))
            return 0;
    } else {
        int ms = (int)x[3];
        if (!ms)
            return 0;
        if (ms > 0)
            duration = ms * 1000000ull;
    }
    return waitForIO(*h, duration);
}
