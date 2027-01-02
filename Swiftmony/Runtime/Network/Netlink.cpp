#include "Ethernet.hpp"

// Linux routing and generic Netlink messages within the guest.
namespace {
using Bytes = File::Bytes;
struct Header {
    uint32_t length;
    uint16_t type, flags;
    uint32_t sequence, port;
};
struct Link {
    uint8_t family, pad;
    uint16_t type;
    uint32_t index, flags, change;
};
struct Address {
    uint8_t family, prefix, flags, scope;
    uint32_t index;
};
struct Route {
    uint8_t family, prefix, source, tos, table, protocol, scope, type;
    uint32_t flags;
};
template <class T> void append(Bytes &dest, const T &value) {
    const auto *data = reinterpret_cast<const uint8_t *>(&value);
    dest.insert(dest.end(), data, data + sizeof value);
}
template <class T> void attribute(Bytes &dest, uint16_t kind, const T &value) {
    append(dest, uint16_t(4 + sizeof value));
    append(dest, kind);
    append(dest, value);
    dest.resize((dest.size() + 3) & ~size_t(3));
}

// The virtual board exposes only the generic Netlink controller. Its
// GETFAMILY operation accepts either a family ID or a NUL-terminated name.
int controller(const Bytes &query, const Header &request, bool dump) {
    if (request.type != 16)
        return -2;
    if (request.length < 20)
        return -22;
    if (query[16] != 3)
        return -95;
    if (dump)
        return 0;
    int result = -22;
    for (size_t pos = 20; pos + 4 <= request.length;) {
        uint16_t size, type;
        memcpy(&size, query.data() + pos, 2);
        memcpy(&type, query.data() + pos + 2, 2);
        if (size < 4 || pos + size > request.length)
            return -22;
        auto value = query.data() + pos + 4;
        if (type == 1) {
            if (size != 6)
                return -22;
            uint16_t id;
            memcpy(&id, value, 2);
            result = id == 16 ? 0 : -2;
        } else if (type == 2) {
            if (size < 5 || query[pos + size - 1])
                return -22;
            result = size == 11 && !memcmp(value, "nlctrl", 7) ? 0 : -2;
        }
        pos += (size + 3) & ~3;
    }
    return result;
}

void statistics(Bytes &body, Ethernet::Traffic rx, Ethernet::Traffic tx) {
    // Linux rtnl_link_stats and rtnl_link_stats64 have the same field order.
    attribute(body, 7, std::array<uint32_t, 24>{uint32_t(rx.packets), uint32_t(tx.packets),
                                               uint32_t(rx.bytes), uint32_t(tx.bytes)});
    attribute(body, 23, std::array<uint64_t, 24>{rx.packets, tx.packets, rx.bytes, tx.bytes});
}
Bytes linkInfo(const Ethernet &net) {
    Bytes body;
    bool up = net.up;
    append(body, Link{0, 0, 1, 2, up ? Ethernet::flags : 0x1002, 0xffffffff});
    attribute(body, 3, "eth0");
    attribute(body, 4, 1500u);
    attribute(body, 1, Ethernet::mac);
    attribute(body, 2, Ethernet::MAC{255, 255, 255, 255, 255, 255});
    attribute(body, 16, uint8_t(up ? 6 : 2));
    attribute(body, 33, uint8_t(up));
    statistics(body, net.rx, net.tx);
    return body;
}
Bytes ipInfo() {
    Bytes body;
    append(body, Address{2, 24, 0x80, 0, 2});
    attribute(body, 1, Ethernet::ip);
    attribute(body, 2, Ethernet::ip);
    attribute(body, 3, "eth0");
    attribute(body, 4, Ethernet::IP{10, 0, 2, 255});
    return body;
}
} // namespace

void Ethernet::notify(uint32_t group, uint16_t type, const Bytes &body) {
    std::erase_if(listeners, [&](const auto &ref) {
        auto socket = ref.lock();
        if (!socket)
            return true;
        if ((socket->subscriptions & group) && socket->queued < (4 << 20)) {
            Packet packet;
            append(packet.data, Header{uint32_t(16 + body.size()), type, 0, 0, 0});
            packet.data.insert(packet.data.end(), body.begin(), body.end());
            packet.source.assign(reinterpret_cast<const char *>(&group), 4);
            socket->queued += packet.data.size();
            socket->messages.push_back(std::move(packet));
            socket->activity->readable();
        }
        return false;
    });
}

void Ethernet::address(bool active) {
    if (assigned == active)
        return;
    assigned = active;
    notify(0x10, active ? 20 : 21, ipInfo());
}

void Ethernet::link(bool active) {
    bool changed = up != active;
    up = active;
    if (changed || up)
        notify(1, 16, linkInfo(*this));
    if (!active)
        address(false);
}

int Endpoint::netlinkRequest(const Bytes &query, Ethernet *ethernet) {
    Header request;
    if (query.size() < sizeof request)
        return -22;
    memcpy(&request, query.data(), sizeof request);
    if (request.length < sizeof request || request.length > query.size())
        return -22;
    bool dump = (request.flags & 0x300) == 0x300;
    auto reply = [&](uint16_t type, const Bytes &body) {
        Packet packet;
        Header header{uint32_t(sizeof(Header) + body.size()), type, uint16_t(dump ? 2 : 0), request.sequence,
                      port};
        append(packet.data, header);
        packet.data.insert(packet.data.end(), body.begin(), body.end());
        queued += packet.data.size();
        messages.push_back(std::move(packet));
        activity->readable();
    };
    auto status = [&](int code) {
        Bytes body;
        append(body, code);
        append(body, request);
        reply(2, body); // NLMSG_ERROR, including successful ACKs
    };
    uint8_t family = request.length > sizeof request ? query[sizeof request] : 0;
    if (netlink == 16) { // NETLINK_GENERIC
        if (int rc = controller(query, request, dump)) {
            status(rc);
            return (int)query.size();
        }
        Bytes body{1, 2, 0, 0}; // CTRL_CMD_NEWFAMILY, version 2
        attribute(body, 1, uint16_t(16));
        attribute(body, 2, "nlctrl");
        attribute(body, 3, 2u);
        attribute(body, 4, 0u);
        attribute(body, 5, 0u);
        reply(16, body);
    } else if (request.type == 18) { // RTM_GETLINK
        Link filter{};
        if (!dump && request.length >= sizeof request + sizeof filter) {
            memcpy(&filter, query.data() + sizeof request, sizeof filter);
            if (filter.index > (ethernet ? 2 : 1)) {
                status(-19);
                return (int)query.size();
            }
        }
        Bytes body;
        append(body, Link{0, 0, 772, 1, 0x10049, 0});
        attribute(body, 3, "lo");
        attribute(body, 4, 65536u);
        attribute(body, 1, std::array<uint8_t, 6>{});
        attribute(body, 16, uint8_t{0});
        statistics(body, {}, {});
        if (filter.index != 2)
            reply(16, body);
        if (ethernet && filter.index != 1)
            reply(16, linkInfo(*ethernet));
    } else if (request.type == 22 && dump) { // RTM_GETADDR
        auto address = [&](uint8_t af, uint8_t prefix, const auto &ip) {
            if (family && family != af)
                return;
            Bytes body;
            append(body, Address{af, prefix, 0x80, 254, 1});
            attribute(body, 1, ip);
            attribute(body, 2, ip);
            attribute(body, 3, "lo");
            reply(20, body);
        };
        address(2, 8, std::array<uint8_t, 4>{127, 0, 0, 1});
        address(10, 128, std::array<uint8_t, 16>{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
        if (ethernet && ethernet->assigned && (!family || family == 2))
            reply(20, ipInfo());
    } else if (request.type == 26 && dump) { // RTM_GETROUTE
        auto local = [&](uint8_t af, uint8_t prefix, const auto &ip) {
            if (family && family != af)
                return;
            Bytes body;
            append(body, Route{af, prefix, 0, 0, 255, 2, 254, 2, 0});
            attribute(body, 1, ip);
            attribute(body, 4, 1u);
            reply(24, body);
        };
        local(2, 8, std::array<uint8_t, 4>{127, 0, 0, 0});
        local(10, 128, std::array<uint8_t, 16>{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
        if (ethernet && ethernet->up && ethernet->assigned && (!family || family == 2)) {
            Bytes body;
            append(body, Route{2, 0, 0, 0, 254, 3, 0, 1, 0});
            attribute(body, 4, 2u);
            attribute(body, 5, Ethernet::gateway);
            reply(24, body);
            body.clear();
            append(body, Route{2, 24, 0, 0, 254, 2, 253, 1, 0});
            attribute(body, 1, Ethernet::subnet);
            attribute(body, 4, 2u);
            attribute(body, 7, Ethernet::ip);
            reply(24, body);
        }
    } else if (ethernet && !dump && (request.type == 20 || request.type == 21) && request.length >= 24) {
        Address ip{};
        memcpy(&ip, query.data() + 16, sizeof ip);
        if (ip.family == 2 && ip.index == 2)
            ethernet->address(request.type == 20);
    } else if (ethernet && !dump && (request.type == 16 || request.type == 19) && request.length >= 32) {
        Link link{};
        memcpy(&link, query.data() + 16, sizeof link);
        if (link.index == 2 && (link.change & 1))
            ethernet->link(link.flags & 1);
    } else if (ethernet && !dump &&
               (request.type == 24 || request.type == 25 || request.type == 32 || request.type == 33)) {
        // The virtual board has one uplink for every guest routing table.
    } else if (request.type != 30 || !dump) { // RTM_GETNEIGH has no peers
        status(-95);
        return (int)query.size();
    }
    if (dump)
        reply(3, Bytes(4)); // NLMSG_DONE
    else if (request.flags & 4)
        status(0);
    return (int)query.size();
}
