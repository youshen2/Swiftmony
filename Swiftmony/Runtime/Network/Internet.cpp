// Outbound IPv4 transport for the optional Ethernet adapter. Guest addresses,
// flags, error values and descriptor numbers are translated, never forwarded.
#include "Ethernet.hpp"
#include "../Kernel/Process.hpp"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <dispatch/dispatch.h>
#include <utility>

struct Resolver {
    std::atomic<bool> completed{false};
    std::string source;
    File::Bytes question, reply;
    void run();
    std::string syntheticName;
    void add(Ethernet::IP ip);
};

void lookupPublicA(const std::string &name, void (^complete)(int, const std::vector<Ethernet::IP> &));

namespace {
using IP = Ethernet::IP;
using Bytes = File::Bytes;
int linuxError(int value) {
    switch (value) {
    case 0:
        return 0;
    case EAGAIN:
        return 11;
    case EACCES:
    case EPERM:
        return 13;
    case EINVAL:
        return 22;
    case EPIPE:
        return 32;
    case EMSGSIZE:
        return 90;
    case ENOPROTOOPT:
        return 92;
    case EAFNOSUPPORT:
        return 97;
    case EADDRINUSE:
        return 98;
    case EADDRNOTAVAIL:
        return 99;
    case ENETDOWN:
        return 100;
    case ENETUNREACH:
        return 101;
    case ECONNABORTED:
        return 103;
    case ECONNRESET:
        return 104;
    case ENOBUFS:
        return 105;
    case EISCONN:
        return 106;
    case ENOTCONN:
        return 107;
    case ETIMEDOUT:
        return 110;
    case ECONNREFUSED:
        return 111;
    case EHOSTUNREACH:
        return 113;
    case EALREADY:
        return 114;
    case EINPROGRESS:
        return 115;
    default:
        return 5;
    }
}

// Keep the host, its direct links, private ranges, multicast, and other
// special-use IPv4 addresses out of the virtual machine's external routes.
bool publicAddress(IP ip) {
    auto [a, b, c, d] = ip;
    if (!a || a == 10 || a == 127 || a >= 224 || (a == 100 && b >= 64 && b <= 127) ||
        (a == 169 && b == 254) || (a == 172 && b >= 16 && b <= 31) ||
        (a == 192 && (b == 168 || (b == 0 && (c == 0 || c == 2)) || (b == 88 && c == 99) ||
                      (b == 31 && c == 196) || (b == 52 && c == 193) || (b == 175 && c == 48))) ||
        (a == 198 && (b == 18 || b == 19 || (b == 51 && c == 100))) || (a == 203 && b == 0 && c == 113))
        return false;
    struct ifaddrs *interfaces = nullptr;
    if (getifaddrs(&interfaces))
        return false;
    bool allowed = true;
    u32 target;
    memcpy(&target, ip.data(), 4);
    for (auto item = interfaces; item; item = item->ifa_next) {
        if (!item->ifa_addr || item->ifa_addr->sa_family != AF_INET)
            continue;
        auto addr = reinterpret_cast<sockaddr_in *>(item->ifa_addr)->sin_addr.s_addr;
        auto mask =
            item->ifa_netmask ? reinterpret_cast<sockaddr_in *>(item->ifa_netmask)->sin_addr.s_addr : 0;
        if (target == addr || (mask && ((target ^ addr) & mask) == 0)) {
            allowed = false;
            break;
        }
    }
    freeifaddrs(interfaces);
    return allowed;
}

struct Destination {
    u16 port = 0;
    IP ip{};
    bool valid = false;
    explicit Destination(const std::string &raw) {
        if (raw.size() < 16)
            return;
        u16 af;
        memcpy(&af, raw.data(), 2);
        memcpy(&port, raw.data() + 2, 2);
        port = ntohs(port);
        size_t offset = 4;
        if (af == 10 && raw.size() >= 28) {
            static constexpr u8 mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255};
            if (memcmp(raw.data() + 8, mapped, 12))
                return;
            offset = 20;
        } else if (af != 2)
            return;
        memcpy(ip.data(), raw.data() + offset, 4);
        valid = port != 0;
    }
};
std::string addressOf(int family, IP ip, u16 port) {
    std::string data(family == 10 ? 28 : 16, '\0');
    data[0] = char(family);
    data[2] = char(port >> 8);
    data[3] = char(port);
    if (family == 10 && ip != IP{})
        data[18] = data[19] = char(255);
    memcpy(data.data() + (family == 10 ? 20 : 4), ip.data(), 4);
    return data;
}
std::string readAddress(Process &p, u64 address, u64 n) {
    if (!address || n < 2 || n > 128)
        return {};
    std::string data(n, '\0');
    if (!p.transfer(address, data.data(), n, false, Read))
        throw std::out_of_range("sockaddr");
    return data;
}
void waitForIO(Process &p) {
    auto wake = p.now() + 5000000;
    if (!p.wakeTime || wake < p.wakeTime)
        p.wakeTime = wake;
}
int64_t pending(Process &p, bool nonblock, u64 timeout) {
    if (nonblock)
        return -11;
    waitForIO(p);
    return p.suspend(Process::Wait::IO, timeout);
}
void queue(Ethernet &net, Endpoint &s, std::string name, Bytes response) {
    // Account at ingress so MSG_PEEK and partial reads never count twice.
    net.rx.add(response.size());
    Packet packet;
    packet.source = std::move(name);
    packet.data = std::move(response);
    s.queued += packet.data.size();
    s.messages.push_back(std::move(packet));
}
} // namespace

InternetSocket::~InternetSocket() {
    if (fd >= 0)
        close(fd);
}
void InternetSocket::writeAddress(Process &p, const std::string &addr, uint64_t buf, uint64_t length) {
    if (!buf || !length)
        return;
    u32 size = (u32)addr.size();
    p.put(buf, addr.data(), std::min(size, p.get<u32>(length)));
    p.put(length, &size, 4);
}

int InternetSocket::openTransport(Endpoint &s, const std::string &address) {
    Destination target(address);
    if (!target.valid)
        return -101;
    if (s.type == 2 && target.port == 53 && target.ip == Ethernet::resolver) {
        remote = address;
        return 0;
    }
    if (!publicAddress(target.ip))
        return -101;
    if (fd < 0) {
        fd = socket(AF_INET, s.type == 1 ? SOCK_STREAM : SOCK_DGRAM, 0);
        if (fd < 0)
            return -linuxError(errno);
        int on = 1;
        if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 || setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on)) {
            close(fd);
            fd = -1;
            return -5;
        }
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    sockaddr_in addr{};
    addr.sin_len = sizeof addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(target.port);
    memcpy(&addr.sin_addr, target.ip.data(), 4);
    int rc = connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr);
    int status = rc < 0 ? linuxError(errno) : 0;
    if (!status || status == 115)
        remote = address;
    return -status;
}

int InternetSocket::ready(Process &p, Endpoint &s) {
    for (auto it = resolving.begin(); it != resolving.end();) {
        auto &request = *it;
        if (!request->completed.load()) {
            waitForIO(p);
            ++it;
            continue;
        }
        queue(*p.kernel->ethernet, s, std::move(request->source), std::move(request->reply));
        it = resolving.erase(it);
    }
    int ready = s.messages.empty() ? 0 : 1;
    if (error)
        ready |= 8;
    if (s.readClosed)
        ready |= 1 | 0x2000;
    if (fd < 0)
        return ready | (s.type == 1 ? 16 : 4);
    waitForIO(p);
    pollfd item{fd, POLLIN | POLLOUT, 0};
    if (poll(&item, 1, 0) > 0) {
        if (item.revents & POLLIN)
            ready |= 1;
        if (item.revents & POLLOUT)
            ready |= 4;
        if (item.revents & POLLERR)
            ready |= 8;
        if (item.revents & POLLHUP)
            ready |= 1 | 16 | 0x2000;
        if (connecting && (ready & (4 | 8 | 16))) {
            int result = 0;
            socklen_t size = sizeof result;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &result, &size))
                result = errno;
            error = linuxError(result);
            connecting = false;
            s.connected = !error;
            if (error)
                ready |= 8;
        }
    }
    return ready;
}

int64_t InternetSocket::operation(Process &p, Descriptor &d) {
    auto x = p.cpu.x;
    auto &s = *d.socket;
    auto &net = *p.kernel->ethernet;
    switch (x[8]) {
    case 200: {
        auto address = readAddress(p, x[1], x[2]);
        if (address.size() < 2 || (u8)address[0] != family)
            return -22;
        if (family == 17 && address.size() >= 4) {
            u16 code;
            memcpy(&code, address.data() + 2, 2);
            if (code)
                protocol = code;
        }
        local = std::move(address);
        return 0;
    }
    case 203: {
        if (family == 17 || !net.up)
            return -101;
        if (p.timeout())
            return -110;
        if (p.deadline || connecting) {
            ready(p, s);
            if (connecting)
                return d.flags & 0x800 ? -114 : p.suspend(Process::Wait::IO);
            return -std::exchange(error, 0);
        }
        auto address = readAddress(p, x[1], x[2]);
        if (s.connected && s.type == 1)
            return -106;
        if (local.empty())
            local = addressOf(family, Ethernet::ip, net.nextPort++);
        int result = openTransport(s, address);
        s.connected = result == 0;
        connecting = result == -115;
        if (!connecting || (d.flags & 0x800))
            return result;
        waitForIO(p);
        return p.suspend(Process::Wait::IO, s.sendTimeout ? s.sendTimeout : 30000000000ull);
    }
    case 204:
    case 205:
        if (x[8] == 205 && !s.connected)
            return -107;
        writeAddress(p, x[8] == 205 ? remote : !local.empty() ? local : addressOf(family, {}, 0), x[1], x[2]);
        return 0;
    case 208:
        if (x[1] == 1) {
            if (x[2] == 36)
                mark = p.get<int>(x[3]);
            if (x[2] == 20 || x[2] == 21) {
                auto time = p.get<std::array<u64, 2>>(x[3]);
                (x[2] == 20 ? s.receiveTimeout : s.sendTimeout) = time[0] * 1000000000 + time[1] * 1000;
            }
        }
        return 0;
    case 209: {
        int value = 0;
        if (x[1] == 1)
            switch (x[2]) {
            case 3:
                value = s.type;
                break;
            case 4:
                ready(p, s);
                value = std::exchange(error, 0);
                break;
            case 7:
            case 8:
                value = 256 << 10;
                break;
            case 36:
                value = mark;
                break;
            case 38:
                value = protocol;
                break;
            case 39:
                value = family;
                break;
            default:
                return -92;
            }
        u32 n = std::min<u32>(4, p.get<u32>(x[4]));
        p.put(x[3], &value, n);
        p.put(x[4], &n, 4);
        return 0;
    }
    case 210:
        if (x[1] > 2)
            return -22;
        if (fd >= 0)
            shutdown(fd, (int)x[1]);
        s.readClosed |= x[1] != 1;
        s.writeClosed |= x[1] != 0;
        return 0;
    default:
        return -95;
    }
}

void Resolver::add(IP ip) {
    if (!publicAddress(ip) || reply[7] >= 8)
        return;
    reply.insert(reply.end(), {0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4});
    reply.insert(reply.end(), ip.begin(), ip.end());
    ++reply[7];
}

// Use a fully qualified name, independent of the host's search domains.
void Resolver::run() {
    reply = question;
    auto &b = reply;
    auto fail = [&](u8 code) {
        b.resize(12);
        b[2] = 0x81;
        b[3] = 0x80 | code;
        std::fill(b.begin() + 4, b.end(), 0);
    };
    if (b.size() < 17 || b[4] || b[5] != 1 || (b[2] & 0xf8))
        return fail(1);
    std::string host;
    size_t i = 12;
    while (i < b.size() && b[i]) {
        int length = b[i++];
        if (length > 63 || i + length > b.size() || host.size() + length > 253)
            return fail(1);
        if (!host.empty())
            host += '.';
        for (int j = 0; j < length; ++j) {
            u8 c = b[i++];
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
            if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '-')
                return fail(1);
            host += char(c);
        }
    }
    if (i + 5 > b.size() || b[i + 3] || b[i + 4] != 1)
        return fail(1);
    if (host.find('.') == host.npos || host.ends_with(".local") || host.ends_with(".localhost") ||
        host.ends_with(".lan") || host.ends_with(".internal") || host.ends_with(".arpa"))
        return fail(3);
    bool ipv4 = b[i + 1] == 0 && b[i + 2] == 1;
    b.resize(i + 5);
    b[2] = 0x81;
    b[3] = 0x80;
    std::fill(b.begin() + 6, b.begin() + 12, 0);
    if (!ipv4)
        return;
    addrinfo hint{}, *answers = nullptr;
    hint.ai_family = AF_INET;
    hint.ai_socktype = SOCK_STREAM;
    host += '.';
    int status = getaddrinfo(host.c_str(), nullptr, &hint, &answers);
    if (status) {
        b[3] |= status == EAI_NONAME ? 3 : 2;
        return;
    }
    bool synthetic = true;
    for (auto a = answers; a && b[7] < 8; a = a->ai_next) {
        IP ip{};
        memcpy(ip.data(), &reinterpret_cast<sockaddr_in *>(a->ai_addr)->sin_addr, 4);
        synthetic &= ip[0] == 198 && (ip[1] == 18 || ip[1] == 19);
        add(ip);
    }
    freeaddrinfo(answers);
    if (synthetic)
        syntheticName = host.substr(0, host.size() - 1);
}

int64_t InternetSocket::transmit(Process &p, Endpoint &s, const Bytes &data, uint64_t name, uint32_t length,
                                 bool nonblock) {
    auto &net = *p.kernel->ethernet;
    if (s.writeClosed)
        return -32;
    if (s.queued >= (4 << 20) || s.messages.size() >= 1024)
        return -11;
    if (family == 17)
        return net.packet(s, data);
    auto address = name && length ? readAddress(p, name, length) : remote;
    Destination dest(address);
    if (s.type == 2) {
        if (!dest.valid)
            return -89;
        if (dest.port == 67 && (dest.ip == Ethernet::gateway || dest.ip == IP{255, 255, 255, 255})) {
            auto response = net.dhcp(data, 0);
            if (!response.empty())
                queue(net, s, addressOf(family, Ethernet::gateway, 67), std::move(response));
            return data.size();
        }
        if (!net.up)
            return -101;
        // musl can fan the same question out to both DHCP DNS and a public
        // fallback on one socket. Let the gateway complete the outstanding
        // query once. Independent datagrams still use their original route.
        if (dest.port == 53 && dest.ip != Ethernet::resolver && !resolving.empty() &&
            publicAddress(dest.ip) && std::any_of(resolving.begin(), resolving.end(), [&](const auto &query) {
                return query->question == data;
            }))
            return data.size();
        if (dest.port == 53 && dest.ip == Ethernet::resolver) {
            if (data.size() > 4096 || resolving.size() >= 8)
                return -11;
            auto query = std::make_shared<Resolver>();
            query->source = address;
            query->question = data;
            resolving.push_back(query);
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
              query->run();
              if (!query->syntheticName.empty()) {
                  lookupPublicA(query->syntheticName, ^(int code, const std::vector<IP> &records) {
                    query->reply[3] |= code & 15;
                    for (auto ip : records)
                        query->add(ip);
                    query->completed = true;
                  });
                  return;
              }
              query->completed = true;
            });
            return data.size();
        }
        if (address != remote || fd < 0) {
            int rc = openTransport(s, address);
            if (rc)
                return rc;
        }
    }
    if (fd < 0)
        return -107;
    auto written = send(fd, data.data(), data.size(), 0);
    if (written < 0 && errno == EAGAIN)
        return pending(p, nonblock, s.sendTimeout);
    return written < 0 ? -linuxError(errno) : written;
}

int64_t InternetSocket::receive(Process &p, Endpoint &s, size_t count, bool nonblock) {
    ready(p, s);
    if (!s.messages.empty() || s.readClosed)
        return 0;
    if (error)
        return -std::exchange(error, 0);
    if (fd < 0)
        return pending(p, nonblock, s.receiveTimeout);
    Bytes data(s.type == 1 ? std::min<size_t>(count, 256 << 10) : 65536);
    auto bytes = recv(fd, data.data(), data.size(), 0);
    if (bytes < 0 && errno == EAGAIN)
        return pending(p, nonblock, s.receiveTimeout);
    if (bytes < 0)
        return -linuxError(errno);
    if (bytes == 0 && s.type == 1) {
        s.readClosed = true;
        return 0;
    }
    data.resize(bytes);
    queue(*p.kernel->ethernet, s, remote, std::move(data));
    return 0;
}
