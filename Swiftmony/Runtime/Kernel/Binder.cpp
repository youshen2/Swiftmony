// Linux binder UAPI for 64-bit guests and the OHOS caller identity extension.
// See linux/android/binder.h and Droidmony/runtime/binder.cc.
#include "Binder.hpp"
#include "Process.hpp"

namespace {
constexpr u32 result(int n, int payload = 0) {
    return 0x7200u | n | (payload ? (0x80000000u | (u32(payload) << 16)) : 0);
}
constexpr auto Incoming = result(2, 64), TransactionSec = result(2, 72), Reply = result(3, 64),
               DeadReply = result(5), Complete = result(6), IncRefs = result(7, 16), Acquire = result(8, 16),
               Release = result(9, 16), DecRefs = result(10, 16), Noop = result(12), Spawn = result(13),
               Dead = result(15, 8), Cleared = result(16, 8), Failed = result(17);
constexpr u32 Local = 0x73622a85, WeakLocal = 0x77622a85, Remote = 0x73682a85, WeakRemote = 0x77682a85,
              Fd = 0x66642a85, Pointer = 0x70742a85, FdArray = 0x66646185;
struct Object {
    u32 type, flags;
    u64 handle, cookie;
};
struct WriteRead {
    u64 writeSize, writeDone, writeBuffer, readSize, readDone, readBuffer;
};
constexpr u64 rounded(u64 n) { return (n + 7) & ~7ull; }
constexpr u32 RecheckNode = 0; // Internal work item, never emitted to the guest.
} // namespace

Binder &Kernel::binder(int index) {
    auto &driver = binders.at(index);
    if (!driver)
        driver = std::make_shared<Binder>();
    return *driver;
}

s64 Binder::map(Process &p, u64 address, u64 length) {
    auto &peer = peers[p.pid];
    if (peer.mapping || length > 4 << 20)
        return -22;
    peer.mapping = std::make_shared<Storage>((size_t)length);
    peer.base = address;
    p.vm->install(address, {address + length, Read, true, peer.mapping, 0, "/dev/binder"});
    return address;
}

u64 Binder::Peer::allocate(u64 length) {
    u64 next = base;
    length = std::max<u64>(16, (length + 15) & ~15ull);
    for (auto &[at, buffer] : buffers) {
        if (at - next >= length)
            break;
        next = at + buffer.size;
    }
    if (!mapping || next - base + length > mapping->length)
        return 0;
    buffers.emplace(next, Buffer{length, {}, {}, {}});
    return next;
}

u32 Binder::Peer::handle(const std::shared_ptr<Node> &node) {
    for (auto &[id, ref] : handles)
        if (ref.node == node)
            return id;
    auto id = node->manager ? 0 : nextHandle++;
    handles[id] = {node};
    return id;
}

void Binder::reference(Peer &p, u32 handle, bool strong, int delta, Thread *sender) {
    if (!handle && manager && delta > 0)
        p.handle(manager);
    auto it = p.handles.find(handle);
    if (it == p.handles.end())
        return;
    auto &ref = it->second;
    auto &node = *ref.node;
    auto &count = strong ? ref.strong : ref.weak;
    if (delta < 0 && !count)
        return;
    count += delta;
    adjust(node, strong, delta, sender);
    if (!ref.strong && !ref.weak && !ref.death)
        p.handles.erase(it);
}

void Binder::adjust(Node &node, bool strong, int delta, Thread *sender) {
    (strong ? node.strong : node.weak) += delta;
    if (node.manager || !node.owner)
        return;
    if (delta < 0)
        return queueRelease(node);
    auto &queue = sender ? sender->queue : peers.at(node.owner).queue;
    if (!node.hasWeak) {
        node.hasWeak = node.pendingWeak = true;
        queue.push_back({IncRefs, node.address, node.cookie});
    }
    if (strong && !node.hasStrong) {
        node.hasStrong = node.pendingStrong = true;
        queue.push_back({Acquire, node.address, node.cookie});
    }
}

// Keep the local pointer alive until its owner has processed BR_ACQUIRE /
// BR_INCREFS. A new transaction can take a reference before a looper wakes.
void Binder::queueRelease(Node &node) {
    if (node.strong || node.pendingStrong || node.releaseQueued)
        return;
    if (!node.hasStrong && (node.weak || node.pendingWeak || !node.hasWeak))
        return;
    node.releaseQueued = true;
    peers.at(node.owner).queue.push_back({RecheckNode, node.address, node.cookie});
}

void Binder::release(Peer &p, u64 address) {
    auto it = p.buffers.find(address);
    if (it == p.buffers.end())
        return;
    auto &buffer = it->second;
    for (auto [handle, strong] : buffer.held)
        reference(p, handle, strong, -1);
    for (auto &[node, strong] : buffer.local)
        adjust(*node, strong, -1);
    if (auto &n = buffer.serial; n && n->owner) {
        if (n->deferred.empty())
            n->busy = false;
        else {
            p.queue.push_back(n->deferred.front());
            n->deferred.pop_front();
        }
    }
    p.buffers.erase(it);
}

bool Binder::readable(Process &p) {
    auto it = peers.find(p.pid);
    if (it == peers.end())
        return false;
    auto &t = it->second.threads[p.tid];
    return !t.queue.empty() || (!t.waitingFor && !it->second.queue.empty());
}

void Binder::exit(int pid, int tid, bool last) {
    auto it = peers.find(pid);
    if (it == peers.end())
        return;
    auto &proc = it->second;
    proc.threads.erase(tid);
    if (!last)
        return;
    if (manager && manager->owner == pid)
        manager.reset();
    for (auto &[id, other] : peers) {
        if (id == pid)
            continue;
        for (auto &[_, t] : other.threads) {
            if (t.waitingFor == pid) {
                t.waitingFor = 0;
                t.queue.push_back({DeadReply});
            }
        }
        for (auto &[_, r] : other.handles)
            if (r.node->owner == pid && r.death)
                other.queue.push_back({Dead, r.death});
    }
    for (auto &[_, node] : proc.nodes)
        node->owner = 0;
    while (!proc.handles.empty()) {
        auto it = proc.handles.begin();
        auto &r = it->second;
        r.death = 0;
        if (r.strong)
            reference(proc, it->first, true, -r.strong);
        else if (r.weak)
            reference(proc, it->first, false, -r.weak);
        else
            proc.handles.erase(it);
    }
    peers.erase(it);
}

u32 Binder::transact(Process &p, Thread &t, Transaction tx, bool reply, u64 extra) {
    auto &source = peers.at(p.pid);
    bool oneWay = !reply && (tx.flags & 1);
    std::shared_ptr<Node> node;
    int to = 0, recipient = 0;
    if (reply) {
        if (t.incoming.empty())
            return Failed;
        auto caller = t.incoming.back();
        t.incoming.pop_back();
        p.binderPriority = caller.previous;
        to = caller.pid;
        recipient = caller.tid;
        t.caller = t.incoming.empty() ? Call{} : t.incoming.back();
    } else {
        auto handle = (u32)tx.target;
        if (!handle)
            node = manager;
        else if (auto it = source.handles.find(handle); it != source.handles.end())
            node = it->second.node;
        if (!node || !node->owner || (handle && !source.handles.at(handle).strong))
            return DeadReply;
        to = node->owner;
        if (!oneWay)
            for (auto it = t.incoming.rbegin(); it != t.incoming.rend(); ++it)
                if (it->pid == to) {
                    recipient = it->tid;
                    break;
                }
    }
    auto receiver = p.kernel->find(to);
    if (!receiver || !peers.contains(to))
        return DeadReply;
    auto &dest = peers.at(to);
    if (!dest.mapping || (recipient && !dest.threads.contains(recipient)))
        return DeadReply;
    if (tx.dataSize > dest.mapping->length || tx.offsetSize > dest.mapping->length ||
        extra > dest.mapping->length || tx.offsetSize % 8)
        return Failed;
    u64 payload = rounded(tx.dataSize), meta = payload + tx.offsetSize;
    u64 sec = node && (node->flags & 0x1000) ? p.label.size() + 1 : 0;
    auto address = dest.allocate(meta + rounded(extra) + sec);
    if (!address)
        return Failed;
    auto &buffer = dest.buffers.at(address);
    // A queued oneway call can outlive the sender's final handle. Hold its
    // target, and any objects returned to their owner, through BC_FREE_BUFFER.
    auto holdLocal = [&](const std::shared_ptr<Node> &object, bool strong) {
        if (object->manager)
            return;
        adjust(*object, strong, 1, object->owner == p.pid ? &t : nullptr);
        buffer.local.emplace_back(object, strong);
    };
    if (node)
        holdLocal(node, true);
    u8 *bytes = dest.mapping->bytes.data() + (address - dest.base);
    std::vector<int> transferred;
    auto fail = [&] {
        for (int fd : transferred)
            receiver->table->close(fd);
        release(dest, address);
        if (reply) {
            auto &client = dest.threads.at(recipient);
            client.waitingFor = 0;
            client.queue.push_back({Failed});
        }
        return Failed;
    };
    if (!p.transfer(tx.data, bytes, tx.dataSize, false, Read) ||
        !p.transfer(tx.offsets, bytes + payload, tx.offsetSize, false, Read))
        return fail();
    auto copyFd = [&](int fd) {
        auto file = p.table->get(fd);
        if (!file)
            return -1;
        int n = receiver->addFile(file, 0x80000);
        if (n >= 0) {
            if (transferred.empty())
                ++p.kernel->revision;
            transferred.push_back(n);
        }
        return n;
    };
    // Object offsets are guest-controlled, and may only name objects in this parcel.
    u64 pos = meta, minimum = 0;
    std::map<u64, std::pair<u64, u64>> scatter;
    for (u64 i = 0; i < tx.offsetSize / 8; ++i) {
        u64 off;
        memcpy(&off, bytes + payload + 8 * i, 8);
        if (off < minimum || off > tx.dataSize || tx.dataSize - off < sizeof(Object))
            return fail();
        Object obj;
        memcpy(&obj, bytes + off, sizeof obj);
        minimum = off + sizeof obj;
        if (obj.type == Fd) {
            int fd = copyFd((int)obj.handle);
            if (fd < 0)
                return fail();
            obj.handle = fd;
            obj.cookie = 0;
        } else if (obj.type == Pointer || obj.type == FdArray) {
            bool array = obj.type == FdArray;
            minimum = off + (array ? 32 : 40);
            if (minimum > tx.dataSize)
                return fail();
            u64 parent, within;
            memcpy(&parent, bytes + minimum - 16, 8);
            memcpy(&within, bytes + minimum - 8, 8);
            if (array || (obj.flags & 1)) {
                if (!scatter.contains(parent))
                    return fail();
                auto [base, length] = scatter.at(parent);
                if (within > length)
                    return fail();
                auto target = bytes + base + within;
                if (array) {
                    if (obj.handle > (length - within) / 4)
                        return fail();
                    for (u64 k = 0; k < obj.handle; ++k) {
                        int fd;
                        memcpy(&fd, target + k * 4, 4);
                        fd = copyFd(fd);
                        if (fd < 0)
                            return fail();
                        memcpy(target + k * 4, &fd, 4);
                    }
                    continue;
                }
                if (length - within < 8)
                    return fail();
                auto mapped = address + pos;
                memcpy(target, &mapped, 8);
            }
            if (pos > meta + extra || obj.cookie > meta + extra - pos ||
                !p.transfer(obj.handle, bytes + pos, obj.cookie, false, Read))
                return fail();
            scatter[i] = {pos, obj.cookie};
            obj.handle = address + pos;
            pos += rounded(obj.cookie);
        } else {
            bool strong = obj.type == Local || obj.type == Remote;
            std::shared_ptr<Node> target;
            if (obj.type == Local || obj.type == WeakLocal) {
                auto &owned = source.nodes[obj.handle];
                if (!owned)
                    owned = std::make_shared<Node>(Node{p.pid, obj.handle, obj.cookie, obj.flags});
                else if (owned->cookie != obj.cookie)
                    return fail();
                target = owned;
            } else if (obj.type == Remote || obj.type == WeakRemote) {
                auto ref = source.handles.find((u32)obj.handle);
                if (ref != source.handles.end() && (!strong || ref->second.strong))
                    target = ref->second.node;
            }
            if (!target || !target->owner)
                return fail();
            if (target->owner == to) {
                holdLocal(target, strong);
                obj.type = strong ? Local : WeakLocal;
                obj.handle = target->address;
                obj.cookie = target->cookie;
            } else {
                auto handle = dest.handle(target);
                reference(dest, handle, strong, 1, target->owner == p.pid ? &t : nullptr);
                buffer.held.emplace_back(handle, strong);
                obj.type = strong ? Remote : WeakRemote;
                obj.handle = handle;
                obj.cookie = 0;
            }
        }
        memcpy(bytes + off, &obj, sizeof obj);
    }
    tx.data = address;
    tx.offsets = address + payload;
    tx.pid = p.pid;
    tx.uid = p.uid;
    tx.target = node ? node->address : 0;
    tx.cookie = node ? node->cookie : 0;
    Work work{reply ? Reply : sec ? TransactionSec : Incoming};
    // A process can open a graphics context without ever presenting a
    // surface. Queries to those services should not boost the whole client.
    if (!reply && receiver->group->submitsFrames)
        p.group->clientUntil = p.now() + 300000000;
    work.transaction = tx;
    work.sender = p.tid;
    work.token = p.token();
    work.firstToken = p.firstToken;
    if (sec) {
        work.security = address + meta + rounded(extra);
        memcpy(bytes + (work.security - address), p.label.c_str(), sec);
    }
    if (reply) {
        auto &client = dest.threads.at(recipient);
        client.queue.push_back({Complete});
        client.queue.push_back(work);
        client.waitingFor = 0;
    } else if (oneWay) {
        buffer.serial = node;
        if (node->busy)
            node->deferred.push_back(work);
        else {
            node->busy = true;
            dest.queue.push_back(work);
        }
    } else {
        // Only synchronous transactions block their caller. Propagate a
        // foreground dependency through callbacks without granting RT policy.
        int floor = node->flags & 0xff; // FLAT_BINDER_FLAG_PRIORITY_MASK
        work.priority = {std::max(-20, std::min(p.effectiveNice(), floor)),
                         p.rendering() || p.foregroundRequest(), p.tid == p.pid ? p.tid : 0};
        t.waitingFor = to;
        (recipient ? dest.threads.at(recipient).queue : dest.queue).push_back(work);
    }
    if (reply || oneWay)
        t.queue.push_back({Complete});
    ++p.kernel->transactions;
    return 0;
}

s64 Binder::write(Process &p, Thread &t, u64 buffer, u64 length, u64 &used) {
    auto &peer = peers.at(p.pid);
    while (length - used >= 4) {
        u32 command = p.get<u32>(buffer + used);
        u32 size = (command >> 16) & 0x3fff;
        u64 ptr = buffer + used + 4;
        if ((command >> 8 & 255) != 'c' || size > length - used - 4)
            return -22;
        int op = command & 255;
        used += 4 + size;
        u32 handle = size >= 4 ? p.get<u32>(ptr) : 0;
        switch (op) {
        case 0:
        case 1:
        case 17:
        case 18: {
            if (size != (op >= 17 ? 72 : 64))
                return -22;
            bool reply = op == 1 || op == 18;
            auto failure =
                transact(p, t, p.get<Transaction>(ptr), reply, op >= 17 ? p.get<u64>(ptr + 64) : 0);
            if (failure) {
                t.queue.push_back({reply ? Complete : failure});
                return 0;
            }
            break;
        }
        case 3:
            release(peer, p.get<u64>(ptr));
            break;
        case 4:
        case 5:
        case 6:
        case 7:
            reference(peer, handle, op == 5 || op == 6, op < 6 ? 1 : -1);
            break;
        case 8:
        case 9: {
            if (size != 16)
                return -22;
            auto it = peer.nodes.find(p.get<u64>(ptr));
            if (it == peer.nodes.end() || it->second->cookie != p.get<u64>(ptr + 8))
                break;
            auto &node = *it->second;
            (op == 8 ? node.pendingWeak : node.pendingStrong) = false;
            queueRelease(node);
            break;
        }
        case 16: { // BC_DEAD_BINDER_DONE
            if (size != 8)
                return -22;
            auto cookie = p.get<u64>(ptr);
            auto it = peer.deliveredDeaths.find(cookie);
            if (it != peer.deliveredDeaths.end()) {
                if (it->second)
                    (t.looper ? t.queue : peer.queue).push_back({Cleared, cookie});
                peer.deliveredDeaths.erase(it);
            }
            break;
        }
        case 11:
        case 12:
            if (op == 11 && peer.requested) {
                peer.requested = false;
                ++peer.started;
            }
            t.looper = true;
            break;
        case 13:
            t.looper = false;
            break;
        case 14:
        case 15: {
            if (size != 12)
                return -22;
            u64 cookie = p.get<u64>(ptr + 4);
            auto ref = peer.handles.find(handle);
            if (ref == peer.handles.end())
                break;
            auto &r = ref->second;
            if (op == 14) {
                if (r.death)
                    break;
                r.death = cookie;
                if (!r.node->owner)
                    peer.queue.push_back({Dead, cookie});
            } else if (r.death && r.death == cookie) {
                r.death = 0;
                auto delivered = peer.deliveredDeaths.find(cookie);
                if (delivered != peer.deliveredDeaths.end()) {
                    delivered->second = true;
                } else {
                    if (!r.node->owner)
                        std::erase_if(peer.queue,
                                      [&](const Work &w) { return w.opcode == Dead && w.value == cookie; });
                    (t.looper ? t.queue : peer.queue).push_back({Cleared, cookie});
                }
                if (!r.strong && !r.weak)
                    peer.handles.erase(ref);
            }
            break;
        }
        default:
            return -22;
        }
    }
    return 0;
}

s64 Binder::read(Process &p, Thread &t, u64 buffer, u64 length, u64 &used, bool nonblock) {
    auto &peer = peers.at(p.pid);
    bool accept = !t.waitingFor && t.looper && t.incoming.empty() && t.queue.empty();
    if (t.queue.empty() && (!accept || peer.queue.empty())) {
        if (nonblock)
            return -11;
        t.sleeping = accept;
        p.binderReader = {&t, &peer, p.table->closed};
        return p.suspend(Process::Wait::Binder);
    }
    t.sleeping = false;
    auto emit = [&](const auto &value) {
        p.put(buffer + used, &value, sizeof value);
        used += sizeof value;
    };
    if (length - used < 8)
        return -22;
    u64 start = used;
    emit(Noop);
    while (!t.queue.empty() || (accept && !peer.queue.empty())) {
        auto &queue = t.queue.empty() ? peer.queue : t.queue;
        Work work = queue.front();
        if (work.opcode == RecheckNode) {
            if (length - used < 20)
                break;
            queue.pop_front();
            auto &node = *peer.nodes.at(work.value);
            node.releaseQueued = false;
            if (node.strong || node.pendingStrong)
                continue;
            if (node.hasStrong) {
                node.hasStrong = false;
                emit(Release);
                emit(node.address);
                emit(node.cookie);
            }
            if (!node.weak && !node.pendingWeak) {
                if (length - used < 20) {
                    queueRelease(node);
                    break;
                }
                emit(DecRefs);
                emit(node.address);
                emit(node.cookie);
                peer.nodes.erase(work.value);
            }
            continue;
        }
        u32 size = (work.opcode >> 16) & 0x3fff;
        if (length - used < 4 + size)
            break;
        queue.pop_front();
        emit(work.opcode);
        if (work.opcode == Incoming || work.opcode == TransactionSec || work.opcode == Reply) {
            emit(work.transaction);
            if (work.security)
                emit(work.security);
            if (work.opcode != Reply) {
                t.caller = {(int)work.transaction.pid, work.sender, work.token, work.firstToken};
                if (!(work.transaction.flags & 1)) {
                    t.caller.previous = std::exchange(p.binderPriority, work.priority);
                    t.incoming.push_back(t.caller);
                }
                bool idle = std::any_of(peer.threads.begin(), peer.threads.end(),
                                        [](auto &entry) { return entry.second.sleeping; });
                if (t.looper && !peer.requested && !idle && peer.started < peer.maxThreads) {
                    peer.requested = true;
                    p.put(buffer + start, &Spawn, 4);
                }
            }
            break;
        }
        if (size >= 8)
            emit(work.value);
        if (size >= 16)
            emit(work.cookie);
        if (work.opcode == Dead)
            peer.deliveredDeaths.emplace(work.value, false);
        if (work.opcode == Dead || work.opcode == DeadReply || work.opcode == Failed)
            break;
    }
    return 0;
}

s64 Binder::ioctl(Process &p, u32 command, u64 address, bool nonblock) {
    if ((command >> 8 & 255) != 'b')
        return -25;
    auto &peer = peers[p.pid];
    auto &thread = peer.threads[p.tid];
    switch (command & 255) {
    case 1: {
        auto b = p.get<WriteRead>(address);
        if (b.writeDone > b.writeSize || b.readDone > b.readSize || b.writeSize > (8 << 20) ||
            b.readSize > (8 << 20))
            return -22;
        // Count even a blocking write/read. The write may have queued work
        // before the caller goes to sleep waiting for its reply.
        ++p.kernel->binderRevision;
        s64 result = 0;
        if (b.writeDone < b.writeSize)
            result = write(p, thread, b.writeBuffer, b.writeSize, b.writeDone);
        if (!result && b.readDone < b.readSize)
            result = read(p, thread, b.readBuffer, b.readSize, b.readDone, nonblock);
        p.put(address, &b, sizeof b);
        return result;
    }
    case 3:
    case 6:
    case 16:
    case 33:
        return 0;
    case 5:
        peer.maxThreads = p.get<int>(address);
        return 0;
    case 7:
    case 13: {
        if (manager)
            return -16;
        auto o = (command & 255) == 13 ? p.get<Object>(address) : Object{};
        manager = std::make_shared<Node>(Node{p.pid, o.handle, o.cookie, o.flags});
        manager->manager = true;
        peer.nodes[o.handle] = manager;
        p.log("[Binder] " + p.program + " 已注册为上下文管理器，PID " + std::to_string(p.pid) + "\n");
        return 0;
    }
    case 8:
        if (!thread.incoming.empty())
            p.binderPriority = thread.incoming.front().previous;
        peer.threads.erase(p.tid);
        return 0;
    case 9: {
        int version = 8;
        p.put(address, &version, 4);
        return 0;
    }
    case 14:
        return 0;
    case 15: {
        u32 info[2] = {0, 0};
        p.put(address + 4, info, std::min<u32>(8, ((command >> 16) & 0x3fff) >= 12 ? 8 : 4));
        return 0;
    }
    case 30: {
        u64 features = 5;
        p.put(address, &features, 8);
        return 0;
    }
    case 31:
    case 32: {
        u64 context[] = {thread.caller.token, thread.caller.firstToken, 0, 0, (u64)thread.caller.pid};
        p.put(address, context, (command & 255) == 32 ? 40 : 32);
        return 0;
    }
    default:
        return -25;
    }
}
