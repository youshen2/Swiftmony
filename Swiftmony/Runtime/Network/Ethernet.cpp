// SPDX-License-Identifier: AGPL-3.0-only
// Virtual Ethernet adapted from Droidmony/runtime/net.cc. DHCP and ARP stay in
// the guest, even for SOCK_RAW. They never open a host packet socket.
#include "Ethernet.hpp"
#include "../Kernel/Process.hpp"
#include <iomanip>
#include <sys/ioctl.h>

using Bytes = File::Bytes;
Ethernet::Ethernet(Scratch &scratch) {
    for (auto dir : {"/sys/class/net", "/sys/devices/virtual/net"})
        scratch.nodes[dir] = scratch.makeNode(S_IFDIR | 0755);
    for (bool wan : {false, true}) {
        std::string name = wan ? "eth0" : "lo";
        auto path = "/sys/devices/virtual/net/" + name;
        scratch.nodes[path] = scratch.makeNode(S_IFDIR | 0755);
        scratch.putText("/sys/class/net/" + name, "../../devices/virtual/net/" + name, S_IFLNK | 0777);
        scratch.putText(path + "/subsystem", "../../../../class/net", S_IFLNK | 0777);
        scratch.putText(path + "/address", wan ? "02:53:4d:00:02:0f\n" : "00:00:00:00:00:00\n");
        scratch.putText(path + "/type", wan ? "1\n" : "772\n");
        scratch.putText(path + "/mtu", wan ? "1500\n" : "65536\n");
        scratch.putText(path + "/ifindex", wan ? "2\n" : "1\n");
        scratch.putText(path + "/uevent", "INTERFACE=" + name + "\nIFINDEX=" + (wan ? "2\n" : "1\n"));
        scratch.nodes[path + "/statistics"] = scratch.makeNode(S_IFDIR | 0555);
        for (auto field : {"flags", "operstate", "carrier", "statistics/rx_packets", "statistics/rx_bytes",
                           "statistics/tx_packets", "statistics/tx_bytes"}) {
            auto &node = scratch.nodes[path + "/" + field];
            node = scratch.makeNode(S_IFREG | 0444);
            node->control = true;
        }
    }
}

std::string Ethernet::attribute(const std::string &path) const {
    bool lo = path.find("/lo/") != path.npos;
    if (path.ends_with("/flags"))
        return lo ? "0x9\n" : up ? "0x1003\n" : "0x1002\n";
    if (path.ends_with("/operstate"))
        return lo ? "unknown\n" : up ? "up\n" : "down\n";
    if (path.ends_with("/carrier"))
        return lo || up ? "1\n" : "0\n";
    if (lo)
        return "0\n";
    const auto &counter = path.find("/rx_") != path.npos ? rx : tx;
    return std::to_string(path.ends_with("_bytes") ? counter.bytes : counter.packets) + "\n";
}

std::string Ethernet::devices(const Ethernet *ethernet) {
    std::ostringstream out;
    out << "Inter-|   Receive                                                |  Transmit\n"
           " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n";
    auto row = [&](const char *name, Traffic rx, Traffic tx) {
        out << std::setw(6) << name << ": " << rx.bytes << ' ' << rx.packets << " 0 0 0 0 0 0 "
            << tx.bytes << ' ' << tx.packets << " 0 0 0 0 0 0\n";
    };
    row("lo", {}, {});
    if (ethernet)
        row("eth0", ethernet->rx, ethernet->tx);
    return out.str();
}

std::string Ethernet::routes(const Ethernet *ethernet) {
    std::ostringstream out;
    out << "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n";
    if (ethernet && ethernet->up && ethernet->assigned) {
        // /proc/net/route prints the IPv4 bytes as native little-endian words.
        auto address = [&](IP ip) {
            for (auto it = ip.rbegin(); it != ip.rend(); ++it)
                out << std::hex << std::uppercase << std::setfill('0') << std::setw(2) << unsigned(*it);
        };
        out << "eth0\t00000000\t";
        address(gateway);
        out << "\t0003\t0\t0\t0\t00000000\t0\t0\t0\neth0\t";
        address(subnet);
        out << "\t00000000\t0001\t0\t0\t0\t";
        address(mask);
        out << "\t0\t0\t0\n";
    }
    return out.str();
}

namespace {
struct IfReq {
    char name[16];
    union {
        int value;
        u16 flags;
        u8 data[24];
    };
};
static_assert(sizeof(IfReq) == 40);
void addressOf(IfReq &r, Ethernet::IP ip) {
    r.value = 2;
    memcpy(r.data + 4, ip.data(), 4);
}
constexpr Ethernet::IP loopback{127, 0, 0, 1};
} // namespace

// netsys reads the same per-interface counters through a pinned map. This
// descriptor only identifies a guest statistics view, as in Droidmony net.cc.
s64 Process::interfaceStats() {
    constexpr int lookup = 1, nextKey = 4, openMap = 7;
    int command = (int)cpu.x[0];
    u64 arg = cpu.x[1], size = cpu.x[2];
    constexpr auto name = "anon_inode:iface_stats_map";
    if (command == openMap) {
        if (size < 16)
            return -22;
        auto path = resolve(-100, get<u64>(arg), true);
        if (!path.starts_with("@bpf/") || !path.ends_with("/iface_stats_map"))
            return -2;
        File map{name, S_IFREG | 0400, 0, [] { return File::Bytes{}; }};
        return addFile(std::make_shared<Descriptor>(std::move(map)), 0x80000);
    }
    if (command != lookup && command != nextKey)
        return -38;
    struct Query {
        int fd, pad;
        u64 key, result;
    };
    if (size < sizeof(Query))
        return -22;
    auto query = get<Query>(arg);
    auto handle = table->get(query.fd);
    if (!handle || handle->file.path != name)
        return -9;
    auto index = query.key ? get<u32>(query.key) : 0;
    auto link = network ? nullptr : kernel->ethernet.get();
    u32 last = link ? 2 : 1;
    if (command == nextKey) {
        if (index == last)
            return -2;
        u32 next = index < last ? index + 1 : 1;
        put(query.result, &next, sizeof next);
    } else {
        if (!query.key)
            return -14;
        if (!index || index > last)
            return -2;
        std::array<u64, 4> counters{};
        if (index == 2)
            counters = {link->rx.packets, link->rx.bytes, link->tx.packets, link->tx.bytes};
        put(query.result, counters.data(), sizeof counters);
    }
    return 0;
}

int InternetSocket::control(Process &p, Endpoint &s) {
    auto cmd = u32(p.cpu.x[1]);
    auto arg = p.cpu.x[2];
    auto &net = *p.kernel->ethernet;
    if (cmd == 0x541b) {
        u32 queued = s.messages.empty() ? 0 : u32(s.messages.front().data.size() - s.messages.front().offset);
        if (s.internet && s.internet->fd >= 0 && (s.type == 1 || !queued)) {
            int pending = 0;
            if (!ioctl(s.internet->fd, FIONREAD, &pending) && pending > 0)
                queued += pending;
        }
        p.put(arg, &queued, 4);
        return 0;
    }
    if (cmd == 0x5421) {
        auto &flags = p.table->files.at((int)p.cpu.x[0])->flags;
        flags = (flags & ~0x800) | (p.get<int>(arg) ? 0x800 : 0);
        return 0;
    }
    if (cmd == 0x8912) {
        struct Config {
            int size, pad;
            u64 data;
        };
        auto c = p.get<Config>(arg);
        IfReq list[2] = {{"lo", {}}, {"eth0", {}}};
        addressOf(list[0], loopback);
        addressOf(list[1], Ethernet::ip);
        int n = 1 + int(net.assigned);
        if (c.data) {
            n = std::clamp(c.size / int(sizeof(IfReq)), 0, n);
            p.put(c.data, list, n * sizeof(IfReq));
        }
        c.size = n * sizeof(IfReq);
        p.put(arg, &c, sizeof c);
        return 0;
    }
    if (cmd < 0x8910 || cmd > 0x89ff)
        return -25;
    auto req = p.get<IfReq>(arg);
    if (cmd == 0x8910) {
        if (req.value != 1 && req.value != 2)
            return -19;
        strcpy(req.name, req.value == 1 ? "lo" : "eth0");
        p.put(arg, &req, sizeof req);
        return 0;
    }
    bool wan = strncmp(req.name, "eth0", 16) == 0;
    if (!wan && strncmp(req.name, "lo", 16))
        return -19;
    switch (cmd) {
    case 0x8913:
        req.flags = wan ? (net.up ? 0x1043 : 0x1002) : 0x49;
        break;
    case 0x8914:
        if (wan)
            net.link(req.flags & 1);
        return 0;
    case 0x8915:
        if (wan && !net.assigned)
            return -99;
        addressOf(req, wan ? Ethernet::ip : loopback);
        break;
    case 0x8916:
        if (wan)
            net.address(req.data[4] != 0);
        return 0;
    case 0x8919:
        addressOf(req, wan ? Ethernet::IP{10, 0, 2, 255} : Ethernet::IP{});
        break;
    case 0x891b:
        addressOf(req, wan ? Ethernet::mask : Ethernet::IP{255, 0, 0, 0});
        break;
    case 0x891c:
    case 0x8922:
        return 0;
    case 0x8921:
        req.value = wan ? 1500 : 65536;
        break;
    case 0x8927: {
        req.flags = wan ? 1 : 772;
        auto hw = wan ? Ethernet::mac : Ethernet::MAC{};
        memcpy(req.data + 2, hw.data(), 6);
        break;
    }
    case 0x8933:
        req.value = wan ? 2 : 1;
        break;
    default:
        return -25;
    }
    p.put(arg, &req, sizeof req);
    return 0;
}

Bytes Ethernet::dhcp(const Bytes &request, size_t offset) {
    if (request.size() < offset + 240 || request[offset] != 1)
        return {};
    auto q = request.data() + offset;
    int type = 0;
    for (size_t i = 240; i < request.size() - offset;) {
        auto tag = q[i++];
        if (!tag)
            continue;
        if (tag == 255 || i == request.size() - offset)
            break;
        size_t n = q[i++];
        if (i + n > request.size() - offset)
            break;
        if (tag == 53 && n == 1)
            type = q[i];
        i += n;
    }
    if (type != 1 && type != 3)
        return {};
    Bytes result(300);
    auto r = result.data();
    memcpy(r, q, 12);
    r[0] = 2;
    memcpy(r + 16, ip.data(), 4);
    memcpy(r + 20, gateway.data(), 4);
    memcpy(r + 28, q + 28, 16);
    memcpy(r + 236, q + 236, 4);
    auto w = r + 240;
    auto option = [&](u8 id, auto value) {
        *w++ = id;
        *w++ = sizeof value;
        memcpy(w, &value, sizeof value);
        w += sizeof value;
    };
    option(53, u8(type == 1 ? 2 : 5));
    option(54, gateway);
    option(51, __builtin_bswap32(86400));
    option(1, mask);
    option(3, gateway);
    option(6, resolver);
    *w = 255;
    return result;
}

int Ethernet::packet(Endpoint &socket, const Bytes &data) {
    size_t offset = socket.type == 3 ? 14 : 0;
    if (data.size() < offset + 28)
        return int(data.size());
    auto b = data.data() + offset;
    Bytes result;
    u16 proto = 0;
    if (b[0] == 0x45 && b[9] == 17 && !b[22] && b[23] == 67) {
        auto lease = dhcp(data, offset + 28);
        if (lease.empty())
            return int(data.size());
        proto = 0x0800;
        result.resize(28);
        result.insert(result.end(), lease.begin(), lease.end());
        u16 size = u16(result.size());
        result[0] = 0x45;
        result[2] = size >> 8;
        result[3] = u8(size);
        result[8] = 64;
        result[9] = 17;
        memcpy(result.data() + 12, gateway.data(), 4);
        memcpy(result.data() + 16, ip.data(), 4);
        u32 checksum = 0;
        for (int i = 0; i < 20; i += 2)
            checksum += u32(result[i]) << 8 | result[i + 1];
        while (checksum >> 16)
            checksum = (checksum & 65535) + (checksum >> 16);
        result[10] = u8(~checksum >> 8);
        result[11] = u8(~checksum);
        result[21] = 67;
        result[23] = 68;
        result[24] = (size - 20) >> 8;
        result[25] = u8(size - 20);
    } else if (b[1] == 1 && b[7] == 1 &&
               (!memcmp(b + 24, gateway.data(), 4) || !memcmp(b + 24, resolver.data(), 4))) {
        proto = 0x0806;
        result.assign(b, b + 28);
        result[7] = 2;
        memcpy(result.data() + 8, gatewayMac.data(), 6);
        memcpy(result.data() + 14, b + 24, 4);
        memcpy(result.data() + 18, b + 8, 10);
    } else
        return int(data.size());
    // Count each reply once, even when several packet sockets see it.
    rx.add(result.size() + offset);
    struct LinkAddress {
        u16 family, protocol;
        int index;
        u16 type;
        u8 direction, length;
        MAC sender;
        u16 pad;
    };
    LinkAddress from{17, __builtin_bswap16(proto), 2, 1, 0, 6, gatewayMac, 0};
    // A DHCP client may close the sending socket immediately and listen on a
    // separate socket bound to ETH_P_IP. Dispatch by protocol and interface.
    std::erase_if(packetSockets, [&](const auto &ref) {
        auto peer = ref.lock();
        if (!peer)
            return true;
        auto &channel = *peer->internet;
        if ((channel.protocol != from.protocol && channel.protocol != 0x300) || peer->messages.size() >= 1024)
            return false;
        if (channel.local.size() >= 8) {
            int index;
            memcpy(&index, channel.local.data() + 4, 4);
            if (index && index != 2)
                return false;
        }
        Packet response;
        response.source.assign(reinterpret_cast<const char *>(&from), sizeof from);
        if (peer->type == 3) {
            response.data.resize(14);
            memcpy(response.data.data(), mac.data(), 6);
            memcpy(response.data.data() + 6, gatewayMac.data(), 6);
            memcpy(response.data.data() + 12, &from.protocol, 2);
        }
        response.data.insert(response.data.end(), result.begin(), result.end());
        peer->queued += response.data.size();
        peer->messages.push_back(std::move(response));
        return false;
    });
    return int(data.size());
}
