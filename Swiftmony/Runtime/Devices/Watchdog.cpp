#include "../Kernel/Process.hpp"
#include <utility>

// The guest owns an alarm-only software watchdog. Its timebase, including
// pretimeout notifications, stops whenever the container is paused.
static constexpr u64 second = 1'000'000'000;

void GuestWatchdog::ping(u64 now) {
    if (enabled) {
        deadline = now + timeout * second;
        alert = deadline - pretimeout * second;
        status = 0x8000; // WDIOF_KEEPALIVEPING
    }
}

void GuestWatchdog::check(Process &init) {
    if (owner.expired()) {
        enabled = false;
        alert = deadline = 0;
    } else if (init.now() >= deadline) {
        init.log("[看门狗] 客体系统保活超时。\n");
        alert = deadline = 0;
    } else {
        // A configured pretimeout can precede every normal feed. Report it
        // to the owner through GETSTATUS and reserve the log for expiry.
        status |= 0x0200; // WDIOF_PRETIMEOUT
        alert = deadline;
    }
}

int GuestWatchdog::control(Process &p, u32 request, u64 address) {
    int value = 0;
    switch (request) {
    case 0x80285700: { // WDIOC_GETSUPPORT
        struct {
            u32 options, version;
            char identity[32];
        } info{0x8680, 1, "Swiftmony watchdog"};
        p.put(address, &info, sizeof info);
        return 0;
    }
    case 0x80045701: // WDIOC_GETSTATUS
        value = std::exchange(status, 0);
        break;
    case 0x80045702: // WDIOC_GETBOOTSTATUS
        break;
    case 0x80045704: { // WDIOC_SETOPTIONS
        int flags = p.get<int>(address);
        if (!(flags & 3))
            return -22;
        enabled = flags & 2;
        if (enabled)
            ping(p.now());
        else
            alert = deadline = 0;
        return 0;
    }
    case 0x5705: // OpenHarmony also defines KEEPALIVE without an argument.
    case 0x80045705:
        ping(p.now());
        return 0;
    case 0xc0045706: // WDIOC_SETTIMEOUT
        value = p.get<int>(address);
        if (value <= 0 || value > 65535)
            return -22;
        timeout = value;
        if (pretimeout >= timeout)
            pretimeout = 0;
        ping(p.now());
        [[fallthrough]];
    case 0x80045707:
        value = timeout;
        break;
    case 0xc0045708: // WDIOC_SETPRETIMEOUT
        value = p.get<int>(address);
        if (value < 0 || value >= timeout)
            return -22;
        pretimeout = value;
        if (deadline)
            alert = deadline - pretimeout * second;
        [[fallthrough]];
    case 0x80045709:
        value = pretimeout;
        break;
    case 0x8004570a: // WDIOC_GETTIMELEFT
        if (deadline > p.now())
            value = (int)((deadline - p.now() + second - 1) / second);
        break;
    default:
        return -25;
    }
    p.put(address, &value, sizeof value);
    return 0;
}
