// Linux AF_UNIX and AF_NETLINK endpoints in an isolated guest namespace.
#include "../Kernel/Process.hpp"
#include "Ethernet.hpp"

namespace {
constexpr int Nonblock = 0x800, Cloexec = 0x80000;
constexpr u64 maxPacket = 4 << 20;
struct Vector {
    u64 address, length;
};
struct Message {
    u64 name;
    u32 nameLength, padding;
    u64 vectors, count, control, controlLength;
    u32 flags, reserved;
};
struct Control {
    u64 size;
    int level, type;
};
struct NetlinkAddress {
    u16 family, pad;
    u32 port, groups;
};
void netlinkName(Process &p, u64 address, u64 length, u32 port, u32 groups) {
    if (!address || !length)
        return;
    NetlinkAddress data{16, 0, port, groups};
    u32 size = sizeof data;
    p.put(address, &data, std::min(size, p.get<u32>(length)));
    p.put(length, &size, 4);
}
std::string socketName(Process &p, u64 address, u64 length) {
    if (length <= 2 || length > 110 || p.get<u16>(address) != 1)
        return {};
    std::string name(length - 2, '\0');
    if (!p.transfer(address + 2, name.data(), name.size(), false, Read))
        throw std::out_of_range("sockaddr_un");
    if (name.front()) {
        name.resize(strlen(name.c_str()));
        if (!name.empty() && name.front() != '/')
            name = (p.directories->cwd == "/" ? "" : p.directories->cwd) + "/" + name;
        name = p.translate(name, true);
    } else if (p.network) {
        name.insert(1, std::to_string(p.network) + ":");
    }
    return name;
}
void writeName(Process &p, const std::string &name, u64 address, u64 length) {
    if (!address || !length)
        return;
    std::string data("\1\0", 2);
    data += name;
    if (!name.empty() && name.front() && name.size() < 108)
        data.push_back(0);
    u32 n = (u32)data.size();
    p.put(address, data.data(), std::min(p.get<u32>(length), n));
    p.put(length, &n, sizeof n);
}
void connectPair(const std::shared_ptr<Endpoint> &a, const std::shared_ptr<Endpoint> &b) {
    a->peer = b;
    b->peer = a;
    a->peerLabel = b->label;
    b->peerLabel = a->label;
    a->peerOwner = b->owner;
    b->peerOwner = a->owner;
    a->connected = b->connected = true;
    a->activity->writable();
}
} // namespace

// Linux kobject notifications contain NUL-separated name/value fields. A
// sysfs write requests a new notification without modifying those fields.
void Scratch::emitUevent(const std::string &path, const std::string &action, Endpoint *destination) {
    auto device = parent(path).substr(4);
    auto properties = nodes.at(path)->data->read();
    std::replace(properties.begin(), properties.end(), u8{'\n'}, u8{0});
    Packet message;
    auto field = [&](const std::string &value) {
        message.data.insert(message.data.end(), value.begin(), value.end());
        message.data.push_back(0);
    };
    field(action + "@" + device);
    field("ACTION=" + action);
    field("DEVPATH=" + device);
    field(device.starts_with("/devices/virtual/input/") ? "SUBSYSTEM=input" : "SUBSYSTEM=power_supply");
    message.data.insert(message.data.end(), properties.begin(), properties.end());
    field("SEQNUM=" + std::to_string(++ueventSequence));
    std::erase_if(ueventListeners, [](auto &w) { return w.expired(); });
    for (auto &w : ueventListeners) {
        auto s = w.lock();
        if ((!destination || destination == s.get()) && (s->subscriptions & 1) && s->queued < maxPacket) {
            s->queued += message.data.size();
            s->messages.push_back(message);
            s->activity->readable();
        }
    }
}

s64 Process::socketCall() {
    auto x = cpu.x;
    int nr = (int)x[8], fd = (int)x[0];
    auto insert = [&](std::shared_ptr<Endpoint> socket, int flags, bool pipe = false) {
        auto h = std::make_shared<Descriptor>(
            pipe ? File{"pipe:", S_IFIFO | 0600, 0, {}} : File{"socket:", S_IFSOCK | 0777, 0, {}}, flags);
        h->socket = std::move(socket);
        return addFile(h, flags);
    };
    if (nr == 198 || nr == 199 || nr == 59) {
        bool pipe = nr == 59;
        if (nr == 198 && !network && kernel->ethernet && (x[0] == 2 || x[0] == 10 || x[0] == 17)) {
            int type = x[1] & 15;
            if (type != 2 && type != (x[0] == 17 ? 3 : 1))
                return -94;
            auto endpoint = std::make_shared<Endpoint>(type, credentials());
            endpoint->internet = std::make_shared<InternetSocket>((int)x[0], (int)x[2]);
            if (x[0] == 17)
                kernel->ethernet->packetSockets.push_back(endpoint);
            return insert(endpoint, (x[1] & (Nonblock | Cloexec)) | 2);
        }
        if (nr == 198 && x[0] == 16) {
            if (x[2] != 15 && x[2] != 0 && x[2] != 16)
                return -93;
            int kind = x[1] & 15;
            if (kind != 2 && kind != 3)
                return -94;
            auto endpoint = std::make_shared<Endpoint>(2, credentials());
            endpoint->netlink = (int)x[2];
            endpoint->netlinkType = kind;
            if (endpoint->netlink == 0 && !network && kernel->ethernet)
                kernel->ethernet->listeners.push_back(endpoint);
            if (endpoint->netlink == 15)
                scratch->ueventListeners.push_back(endpoint);
            return insert(endpoint, (x[1] & (Nonblock | Cloexec)) | 2);
        }
        if (!pipe && x[0] != 1)
            return -97;
        int type = pipe ? 1 : x[1] & 15;
        int flags = x[1] & (Nonblock | Cloexec);
        if (type != 1 && type != 2 && type != 5)
            return -94;
        auto a = std::make_shared<Endpoint>(type, credentials());
        a->label = socketLabel.empty() ? label : socketLabel;
        int first = insert(a, flags | (pipe ? 0 : 2), pipe);
        if (nr == 198 || first < 0)
            return first;
        auto b = std::make_shared<Endpoint>(type, credentials());
        b->label = a->label;
        connectPair(a, b);
        if (pipe)
            a->writeClosed = b->readClosed = true;
        int second = insert(b, flags | (pipe ? 1 : 2), pipe);
        if (second < 0) {
            table->close(first);
            return second;
        }
        int pair[] = {first, second};
        put(pipe ? x[0] : x[3], pair, sizeof pair);
        return 0;
    }
    auto h = table->get(fd);
    if (!h)
        return -9;
    if (!h->socket)
        return -88;
    auto &s = *h->socket;
    if (s.internet && nr >= 200 && nr <= 210 && nr != 206 && nr != 207)
        return s.internet->operation(*this, *h);
    switch (nr) {
    case 200: {
        if (s.netlink >= 0) {
            auto a = get<NetlinkAddress>(x[1]);
            if (x[2] < sizeof a || a.family != 16)
                return -22;
            s.port = a.port ? a.port : (u32)pid;
            s.subscriptions = a.groups;
            if (s.netlink == 15 && (a.groups & 1)) {
                scratch->emitUevent("/sys/devices/virtual/power_supply/battery/uevent", "add", &s);
                scratch->emitUevent("/sys/devices/virtual/power_supply/usb/uevent", "add", &s);
            }
            return 0;
        }
        auto name = socketName(*this, x[1], x[2]);
        if (name.empty() || !s.name.empty())
            return -22;
        if (name.front()) {
            int rc = createNode(name, S_IFSOCK | 0777);
            if (rc)
                return rc == -17 ? -98 : rc;
        } else if (!scratch->sockets[name].expired())
            return -98;
        s.name = name;
        scratch->sockets[name] = h->socket;
        return 0;
    }
    case 201:
        if (s.type == 2 || s.name.empty())
            return -95;
        s.listening = true;
        ++s.activity->revision;
        if (pid == 1 && s.name == "/dev/unix/socket/paramservice")
            kernel->parameters = true;
        s.backlog = std::min(1024u, (unsigned)x[1]) + 1;
        return 0;
    case 203: {
        if (s.netlink >= 0) {
            auto a = get<NetlinkAddress>(x[1]);
            if (x[2] < sizeof a || a.family != 16)
                return -22;
            if (a.port || a.groups)
                return -111;
            if (!s.port)
                s.port = (u32)pid;
            s.connected = true;
            return 0;
        }
        auto name = socketName(*this, x[1], x[2]);
        auto it = scratch->sockets.find(name);
        if (it == scratch->sockets.end())
            return -2;
        auto server = it->second.lock();
        if (!server || server->type != s.type)
            return -111;
        if (s.type == 2) {
            s.connected = true;
            s.peer = server;
            ++s.activity->revision;
            return 0;
        }
        if (!server->listening)
            return -111;
        if (server->pending.size() >= server->backlog)
            return h->flags & Nonblock ? -11 : suspend(Wait::IO);
        auto client = std::make_shared<Endpoint>(s.type, server->owner);
        client->name = name;
        client->label = server->label;
        client->passCredentials = server->passCredentials;
        s.owner = credentials();
        s.label = label;
        connectPair(h->socket, client);
        server->pending.push_back(std::move(client));
        server->activity->readable();
        return 0;
    }
    case 202:
    case 242: {
        if (!s.listening)
            return -22;
        if (s.pending.empty())
            return (h->flags & Nonblock) || timeout() ? -11 : waitForIO(*h, s.receiveTimeout);
        auto socket = s.pending.front();
        auto peer = socket->peer.lock();
        writeName(*this, peer ? peer->name : "", x[1], x[2]);
        int rc = insert(socket, 2 | (nr == 242 ? (x[3] & (Nonblock | Cloexec)) : 0));
        if (rc >= 0)
            s.pending.pop_front();
        return rc;
    }
    case 204:
    case 205: {
        if (s.netlink >= 0) {
            netlinkName(*this, x[1], x[2], nr == 204 ? s.port : 0, nr == 204 ? s.subscriptions : 0);
            return 0;
        }
        auto socket = nr == 204 ? h->socket : s.peer.lock();
        if (!socket)
            return -107;
        writeName(*this, socket->name, x[1], x[2]);
        return 0;
    }
    case 208:
        if (s.netlink >= 0 && x[1] == 270 && (x[2] == 1 || x[2] == 2)) {
            auto group = get<u32>(x[3]);
            if (!group || group > 32)
                return -22;
            auto bit = 1u << (group - 1);
            if (x[2] == 1)
                s.subscriptions |= bit;
            else
                s.subscriptions &= ~bit;
            return 0;
        }
        if (x[1] != 1)
            return -92;
        if (x[2] == 16)
            s.passCredentials = get<int>(x[3]);
        if (x[2] == 20 || x[2] == 21) {
            auto value = get<Vector>(x[3]);
            (x[2] == 20 ? s.receiveTimeout : s.sendTimeout) =
                value.address * 1000000000 + value.length * 1000;
        }
        return 0;
    case 209: {
        if (x[1] != 1)
            return -92;
        auto option = [&](const void *ptr, u32 n) {
            n = std::min(n, get<u32>(x[4]));
            put(x[3], ptr, n);
            put(x[4], &n, 4);
            return 0;
        };
        if (x[2] == 17) {
            Credential value = s.connected ? s.peerOwner : Credential{0, -1, -1};
            return option(&value, sizeof value);
        }
        if (x[2] == 31) {
            if (s.peerLabel.empty())
                return -92;
            u32 length = (u32)s.peerLabel.size() + 1;
            if (get<u32>(x[4]) < length) {
                put(x[4], &length, 4);
                return -34;
            }
            return option(s.peerLabel.c_str(), length);
        }
        int value = 0;
        switch (x[2]) {
        case 3:
            value = s.netlink >= 0 ? s.netlinkType : s.type;
            break;
        case 4:
            break;
        case 7:
        case 8:
            value = maxPacket;
            break;
        case 16:
            value = s.passCredentials;
            break;
        case 30:
            value = s.listening;
            break;
        case 38:
            value = std::max(0, s.netlink);
            break;
        case 39:
            value = s.netlink >= 0 ? 16 : 1;
            break;
        default:
            return -92;
        }
        return option(&value, 4);
    }
    case 210:
        if (x[1] > 2)
            return -22;
        s.readClosed |= x[1] != 1;
        s.writeClosed |= x[1] != 0;
        ++s.activity->revision;
        if (auto remote = s.peer.lock())
            ++remote->activity->revision;
        return 0;
    case 243:
    case 269: {
        if (!x[2] || x[2] > 1024)
            return -22;
        struct Saved {
            u64 *x, ptr, count, nr;
            ~Saved() {
                x[1] = ptr;
                x[2] = count;
                x[8] = nr;
            }
        } saved{x, x[1], x[2], x[8]};
        x[8] = nr == 243 ? 212 : 211;
        for (u64 j = 0; j < saved.count; ++j) {
            x[1] = saved.ptr + j * 64;
            x[2] = x[3] | (j ? 0x40 : 0);
            auto rc = transferSocket(h);
            if (nr == 243 && x[4] && !j && rc == -11 && timeout()) {
                timespec remaining{};
                put(x[4], &remaining, sizeof remaining);
                return 0;
            }
            if (wait != Wait::None) {
                if (nr == 243 && x[4] && !deadline) {
                    auto ts = get<timespec>(x[4]);
                    deadline = now() + ts.tv_sec * 1000000000ull + ts.tv_nsec;
                }
                return 0;
            }
            if (rc < 0)
                return j ? (s64)j : rc;
            put(x[1] + sizeof(Message), &rc, 4);
        }
        return saved.count;
    }
    default:
        return transferSocket(h);
    }
}

s64 Process::transferSocket(const GuestHandle &h) {
    auto x = cpu.x;
    int nr = (int)x[8];
    bool send = nr == 64 || nr == 66 || nr == 206 || nr == 211;
    bool message = nr == 211 || nr == 212;
    int flags = message ? (int)x[2] : (nr == 206 || nr == 207) ? (int)x[3] : 0;
    auto &s = *h->socket;
    auto peer = s.peer.lock();
    bool nonblock = (flags & 0x40) || (h->flags & Nonblock) || timeout();
    if (S_ISFIFO(h->file.mode) && (send ? s.writeClosed : s.readClosed))
        return -9;
    Message msg{};
    if (message)
        msg = get<Message>(x[1]);
    else if (nr == 65 || nr == 66) {
        msg.vectors = x[1];
        msg.count = x[2];
    } else if (nr == 206 || nr == 207) {
        msg.name = x[4];
        if (send)
            msg.nameLength = (u32)x[5];
    }
    if (msg.count > 1024)
        return -22;
    std::vector<Vector> buffers;
    if (msg.vectors || message || nr == 65 || nr == 66) {
        buffers.resize(msg.count);
        if (!transfer(msg.vectors, buffers.data(), buffers.size() * sizeof(Vector), false, Read))
            return -14;
    } else
        buffers.push_back({x[1], x[2]});
    size_t total = 0;
    for (auto &v : buffers) {
        v.length = std::min<u64>(v.length, maxPacket - total);
        total += v.length;
    }
    if (!total && s.type == 1)
        return 0;
    if (s.internet) {
        if (send) {
            File::Bytes bytes(total);
            size_t done = 0;
            for (auto v : buffers) {
                if (v.length && !transfer(v.address, bytes.data() + done, v.length, false, Read))
                    return -14;
                done += v.length;
            }
            auto sent = s.internet->transmit(*this, s, bytes, msg.name, msg.nameLength, nonblock);
            if (sent >= 0 && wait == Wait::None)
                kernel->ethernet->tx.add(sent);
            return sent;
        }
        if (s.messages.empty()) {
            auto result = s.internet->receive(*this, s, total, nonblock);
            if (s.messages.empty())
                return result;
        }
    }
    if (send) {
        if (s.netlink == 15)
            return -1;
        if (s.netlink >= 0) {
            if (msg.name && msg.nameLength) {
                auto dest = get<NetlinkAddress>(msg.name);
                if (dest.family != 16 || msg.nameLength < sizeof dest)
                    return -22;
                if (dest.port || dest.groups)
                    return -111;
            }
            if (!s.port)
                s.port = (u32)pid;
            peer = h->socket;
        } else if (msg.name && msg.nameLength && s.type == 2) {
            auto name = socketName(*this, msg.name, msg.nameLength);
            auto it = scratch->sockets.find(name);
            if (it == scratch->sockets.end())
                return -2;
            peer = it->second.lock();
        }
        if (!peer)
            return s.connected ? -32 : -89;
        if (s.writeClosed || peer->readClosed)
            return -32;
        if (total + peer->queued > maxPacket || peer->messages.size() >= 1024)
            return nonblock ? -11 : suspend(Wait::IO, s.sendTimeout);
        Packet packet;
        packet.source = s.name;
        packet.sender = credentials();
        packet.data.resize(total);
        size_t done = 0;
        for (auto v : buffers) {
            if (v.length && !transfer(v.address, packet.data.data() + done, v.length, false, Read))
                return -14;
            done += v.length;
        }
        if (s.netlink >= 0)
            return s.netlinkRequest(packet.data, network ? nullptr : kernel->ethernet.get());
        for (u64 at = 0; msg.control && at + 16 <= msg.controlLength;) {
            auto header = get<Control>(msg.control + at);
            if (header.size < 16 || header.size > msg.controlLength - at || header.size > 65536)
                return -22;
            if (header.level == 1 && header.type == 1) {
                for (u64 off = 16; off + 4 <= header.size; off += 4) {
                    auto file = table->get(get<int>(msg.control + at + off));
                    if (!file || file->socket == peer)
                        return -9;
                    packet.files.push_back(file);
                }
            }
            at += (header.size + 7) & ~7ull;
        }
        peer->queued += total;
        // A stream send signals data readiness even if it coalesces with
        // unread bytes. A pipe wakes its readers on the empty transition.
        if (peer->messages.empty() || !S_ISFIFO(h->file.mode))
            peer->activity->readable();
        // Pipes and stream sockets carry bytes, not records. A single read
        // can drain a batch of wakeups written by different threads. Keep
        // ancillary data and changes of socket credentials as boundaries.
        if (s.type == 1 && !peer->messages.empty() && packet.files.empty()) {
            auto &last = peer->messages.back();
            if (last.files.empty() && (S_ISFIFO(h->file.mode) || last.sender == packet.sender)) {
                if (last.offset && last.offset >= last.data.size() / 2) {
                    last.data.erase(last.data.begin(), last.data.begin() + last.offset);
                    last.offset = 0;
                }
                last.data.insert(last.data.end(), packet.data.begin(), packet.data.end());
                return total;
            }
        }
        peer->messages.push_back(std::move(packet));
        return total;
    }
    if (s.messages.empty()) {
        if (s.readClosed || (s.type != 2 && (!peer || peer->writeClosed)))
            return 0;
        return nonblock ? -11 : waitForIO(*h, s.receiveTimeout);
    }
    auto &packet = s.messages.front();
    size_t copied = 0;
    size_t length = packet.data.size() - packet.offset;
    for (auto v : buffers) {
        auto n = std::min<size_t>(v.length, length - copied);
        if (n)
            put(v.address, packet.data.data() + packet.offset + copied, n);
        copied += n;
    }
    if (s.netlink >= 0) {
        u32 group = s.netlink == 15 ? 1 : 0;
        if (s.netlink == 0 && packet.source.size() == 4)
            memcpy(&group, packet.source.data(), 4);
        netlinkName(*this, msg.name, message ? x[1] + 8 : x[5], 0, group);
    } else if (s.internet)
        InternetSocket::writeAddress(*this, packet.source, msg.name, message ? x[1] + 8 : x[5]);
    else
        writeName(*this, packet.source, msg.name, message ? x[1] + 8 : x[5]);
    if (message) {
        u64 used = 0;
        u32 result = (s.type != 1 && copied < length) ? 0x20 : 0;
        auto emit = [&](int type, const void *data, size_t size) {
            if (!msg.control || msg.controlLength - used < 16 + size) {
                result |= 8;
                return;
            }
            Control header{16 + size, 1, type};
            put(msg.control + used, &header, 16);
            put(msg.control + used + 16, data, size);
            used = std::min(msg.controlLength, used + ((header.size + 7) & ~7ull));
        };
        if (s.passCredentials)
            emit(2, &packet.sender, sizeof packet.sender);
        if (!packet.files.empty()) {
            std::vector<int> files;
            for (auto &item : packet.files) {
                if (!msg.control || msg.controlLength - used < 20 + files.size() * 4)
                    break;
                int fd = addFile(item, flags & 0x40000000 ? Cloexec : 0);
                if (fd < 0)
                    break;
                files.push_back(fd);
            }
            if (files.size() != packet.files.size())
                result |= 8;
            if (!files.empty())
                emit(1, files.data(), files.size() * 4);
        }
        put(x[1] + 40, &used, 8);
        put(x[1] + 48, &result, 4);
    }
    if (!(flags & 2)) {
        bool full = s.queued == maxPacket;
        if (s.type == 1 && copied < length) {
            packet.offset += copied;
            packet.files.clear();
            s.queued -= copied;
        } else {
            s.queued -= length;
            s.messages.pop_front();
        }
        if (full && s.queued < maxPacket && peer)
            peer->activity->writable();
    }
    return (flags & 0x20) && s.type != 1 ? length : copied;
}
