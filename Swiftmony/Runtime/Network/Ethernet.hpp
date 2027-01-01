#pragma once
#include "../Kernel/Handles.hpp"

struct Process;
struct Resolver;

// All packet sockets, routes and interface ioctls are local to the guest.
// The only external transport is an outbound InternetSocket created after opt-in.
struct Ethernet {
    using IP = std::array<uint8_t, 4>;
    using MAC = std::array<uint8_t, 6>;
    static constexpr MAC mac{0x02, 0x53, 0x4d, 0x00, 0x02, 0x0f},
        gatewayMac{0x02, 0x53, 0x4d, 0x00, 0x02, 0x02};
    static constexpr IP ip{10, 0, 2, 15}, gateway{10, 0, 2, 2}, resolver{10, 0, 2, 3}, mask{255, 255, 255, 0};
    static constexpr IP subnet{ip[0], ip[1], ip[2], 0};
    static constexpr uint32_t flags = 0x11043; // UP, BROADCAST, RUNNING, MULTICAST, LOWER_UP
    explicit Ethernet(Scratch &scratch);
    bool up = true, assigned = false;
    struct Traffic {
        uint64_t packets = 0, bytes = 0;
        void add(size_t size) {
            ++packets;
            bytes += size;
        }
    };
    Traffic rx, tx;
    std::string attribute(const std::string &path) const;
    static std::string devices(const Ethernet *ethernet);
    static std::string routes(const Ethernet *ethernet);
    uint16_t nextPort = 49152;
    std::vector<std::weak_ptr<Endpoint>> listeners, packetSockets;
    void notify(uint32_t group, uint16_t type, const File::Bytes &body);
    void link(bool active);
    void address(bool active);
    File::Bytes dhcp(const File::Bytes &request, size_t offset);
    int packet(Endpoint &socket, const File::Bytes &data);
};

struct InternetSocket {
    int family, protocol;
    explicit InternetSocket(int family, int protocol) : family(family), protocol(protocol) {}
    ~InternetSocket();
    int fd = -1, error = 0, mark = 0;
    bool connecting = false;
    std::string local, remote;
    std::deque<std::shared_ptr<Resolver>> resolving;
    static void writeAddress(Process &p, const std::string &addr, uint64_t address, uint64_t length);
    static int control(Process &p, Endpoint &s);
    int64_t operation(Process &p, Descriptor &d);
    int ready(Process &p, Endpoint &s);
    int64_t transmit(Process &p, Endpoint &s, const File::Bytes &data, uint64_t name, uint32_t length,
                     bool nonblock);
    int64_t receive(Process &p, Endpoint &s, size_t count, bool nonblock);
    int openTransport(Endpoint &socket, const std::string &address);
};
