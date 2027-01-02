#include "Guest.hpp"

namespace {
using Hotplug = void (*)(U32, bool, void *);
using Vsync = void (*)(U32, U64, void *);
struct ExtMode {
    Mode mode;
    U64 group;
};
struct Capability {
    char name[24];
    int type;
    U32 widthMM, heightMM, maxLayers, maxVirtual;
    bool writeback;
    U32 count;
    Vector<U64> properties;
};
struct Alpha {
    bool global, pixel;
    U8 minimum, maximum, opacity;
};
struct Window {
    Layer layer;
    int fence;
    U32 z;
    int composition;
    bool used, client;
};
struct Device {
    int fd;
    Mode mode;
    U32 power, brightness;
    bool initialized, started, enabled, client;
    Vsync callback;
    void *user;
    Window windows[65];
};
Device display;

U64 timestamp() {
    Time time{};
    clock_gettime(1, &time);
    return time.sec * 1000000000ULL + time.nsec;
}
U64 period() { return 1000000000ULL / display.mode.frequency; }
void *clockThread(void *) {
    U32 sequence = 0;
    for (;;) {
        Time interval{0, (long)period()};
        nanosleep(&interval, nullptr);
        auto cb = __atomic_load_n(&display.callback, __ATOMIC_ACQUIRE);
        if (cb && __atomic_load_n(&display.enabled, __ATOMIC_ACQUIRE))
            cb(++sequence, timestamp(), display.user);
    }
}
bool begin() {
    if (display.initialized)
        return true;
    int fd = open("/dev/swiftmony/display", 0x80002);
    if (fd < 0)
        return false;
    if (ioctl(fd, GetMode, &display.mode)) {
        close(fd);
        return false;
    }
    display.fd = fd;
    display.brightness = 255;
    display.windows[0].layer.alpha = 255;
    display.windows[0].layer.image.fd = -1;
    display.windows[0].fence = -1;
    display.initialized = true;
    return true;
}
bool valid(U32 id) { return id && id <= 64 && display.windows[id].used; }
void drop(Window &w) {
    if (w.fence >= 0)
        close(w.fence);
    if (w.layer.image.fd >= 0)
        close(w.layer.image.fd);
    w.fence = w.layer.image.fd = -1;
}
int update(Window &w, const Buffer &b, int fence) {
    int fd = dup(b.image.fd);
    if (fd < 0)
        return Invalid;
    drop(w);
    w.layer.image = b.image;
    w.layer.image.fd = fd;
    w.fence = fence;
    return Success;
}
bool compositable(int format) {
    return format == 3 || format == 11 || format == 12 || format == 13 || format == 19 || format == 20 ||
           format == 34 || isYuv(format);
}
void append(Frame &frame, Window &w) {
    if (w.fence >= 0) {
        struct Poll {
            int fd;
            short mask, received;
        } item{w.fence, 1, 0};
        Time timeout{0, 50000000};
        syscall(73, &item, 1, &timeout, nullptr, 0);
        close(w.fence);
        w.fence = -1;
    }
    auto &layer = frame.layers[frame.count++];
    layer = w.layer;
    if (w.composition == 7)
        layer.image.fd = -1;
    if (layer.source.width <= 0 || layer.source.height <= 0)
        layer.source = {0, 0, layer.image.width, layer.image.height};
    if (layer.destination.width <= 0 || layer.destination.height <= 0)
        layer.destination = {0, 0, display.mode.width, display.mode.height};
}
} // namespace

EXPORT int InitDisplay(U32 dev) { return !dev && begin() ? Success : Failure; }
EXPORT int DeinitDisplay(U32) {
    if (display.initialized) {
        __atomic_store_n(&display.enabled, false, __ATOMIC_RELEASE);
        for (auto &w : display.windows) {
            if (w.used || &w == display.windows)
                drop(w);
            w.used = false;
        }
        close(display.fd);
        display.initialized = false;
    }
    return Success;
}
EXPORT int RegHotPlugCallback(Hotplug cb, void *data) {
    if (!begin())
        return Failure;
    if (cb)
        cb(0, true, data);
    return Success;
}
EXPORT int RegDisplayVBlankCallback(U32 dev, Vsync cb, void *data) {
    if (dev || !begin())
        return Invalid;
    display.user = data;
    __atomic_store_n(&display.callback, cb, __ATOMIC_RELEASE);
    return Success;
}
EXPORT int SetDisplayVsyncEnabled(U32 dev, bool on) {
    if (dev || !begin())
        return Invalid;
    __atomic_store_n(&display.enabled, on, __ATOMIC_RELEASE);
    if (!display.started && on) {
        unsigned long thread;
        if (pthread_create(&thread, nullptr, clockThread, nullptr))
            return Failure;
        display.started = true;
        pthread_detach(thread);
    }
    return Success;
}
EXPORT int GetDisplayVBlankPeriod(U32 dev, U64 &duration) {
    if (dev || !begin())
        return Invalid;
    duration = period();
    return Success;
}
EXPORT int WaitForVBlank(U32 dev, U64 *time) {
    if (dev || !begin())
        return Invalid;
    Time delay{0, (long)period()};
    nanosleep(&delay, nullptr);
    if (time)
        *time = timestamp();
    return Success;
}
EXPORT int GetDisplayCapability(U32 dev, Capability &cap) {
    if (dev || !begin())
        return Invalid;
    memcpy(cap.name, "Swiftmony", 10);
    cap.type = 1;
    cap.widthMM = (U32)display.mode.width * 254 / (10 * panel::density);
    cap.heightMM = (U32)display.mode.height * 254 / (10 * panel::density);
    cap.maxLayers = 64;
    cap.maxVirtual = 0;
    cap.writeback = false;
    cap.count = 0;
    return Success;
}
EXPORT int GetDisplaySupportedModes(U32 dev, Vector<Mode> &modes) {
    if (dev || !begin())
        return Invalid;
    modes.resize(1);
    modes.data[0] = display.mode;
    return Success;
}
EXPORT int GetDisplaySupportedModesExt(U32 dev, Vector<ExtMode> &modes) {
    if (dev || !begin())
        return Invalid;
    modes.resize(1);
    modes.data[0] = {display.mode, 0};
    return Success;
}
EXPORT int GetDisplayMode(U32 dev, U32 &mode) {
    mode = 0;
    return dev ? Invalid : Success;
}
EXPORT int SetDisplayMode(U32 dev, U32 mode) { return dev || mode ? Invalid : Success; }
EXPORT int SetDisplayModeAsync(U32 dev, U32 mode, Vsync done, void *user) {
    if (SetDisplayMode(dev, mode))
        return Invalid;
    if (done)
        done(mode, timestamp(), user);
    return Success;
}
EXPORT int SetDisplayPowerStatus(U32 dev, U32 state) {
    if (dev || !begin())
        return Invalid;
    display.power = state;
    return ioctl(display.fd, SetPower, &state);
}
EXPORT int GetDisplayPowerStatus(U32, U32 &state) {
    state = display.power;
    return Success;
}
EXPORT int GetPanelPowerStatus(U32, U32 &state) {
    state = display.power;
    return Success;
}
EXPORT int SetDisplayBacklight(U32, U32 brightness) {
    display.brightness = brightness;
    return Success;
}
EXPORT int GetDisplayBacklight(U32, U32 &brightness) {
    brightness = display.brightness;
    return Success;
}
EXPORT int GetDisplayConnectionType(U32, U32 &type) {
    type = 0;
    return Success;
}
EXPORT int GetDisplaySupportedColorGamuts(U32, Vector<int> &gamuts) {
    gamuts.resize(1);
    gamuts.data[0] = 4;
    return Success;
}
EXPORT int SetDisplayColorGamut(U32, int mode) { return mode == 4 ? Success : Unsupported; }
EXPORT int GetDisplayClientTargetProperty(U32, int &format, int &space) {
    format = 12;
    space = 0;
    return Success;
}
EXPORT int CreateLayer(U32 dev, const void *, U32 &id) {
    if (dev || !begin())
        return Invalid;
    for (U32 i = 1; i <= 64; ++i) {
        auto &w = display.windows[i];
        if (w.used)
            continue;
        w = {};
        w.used = true;
        w.layer.image.fd = w.fence = -1;
        w.layer.alpha = 255;
        w.layer.blend = 3;
        w.composition = 1;
        id = i;
        return Success;
    }
    return NoMemory;
}
EXPORT int DestroyLayer(U32, U32 id) {
    if (!valid(id))
        return Invalid;
    auto &w = display.windows[id];
    drop(w);
    w.used = false;
    return Success;
}
EXPORT int SetLayerBuffer(U32, U32 id, const Buffer &buffer, int fence) {
    return valid(id) ? update(display.windows[id], buffer, fence) : Invalid;
}
EXPORT int SetDisplayClientBuffer(U32, const Buffer &buffer, int fence) {
    return update(display.windows[0], buffer, fence);
}
EXPORT int SetDisplayClientCrop(U32, const Rect &r) {
    display.windows[0].layer.source = r;
    return Success;
}
#define SETTER(name, type, field, expression)                                                                \
    EXPORT int name(U32, U32 id, type value) {                                                               \
        if (!valid(id))                                                                                      \
            return Invalid;                                                                                  \
        display.windows[id].field = (expression);                                                            \
        return Success;                                                                                      \
    }
SETTER(SetLayerRegion, const Rect &, layer.destination, value)
SETTER(SetLayerCrop, const Rect &, layer.source, value)
SETTER(SetLayerColor, const U32 &, layer.solidColor, value)
SETTER(SetLayerAlpha, const Alpha &, layer.alpha, value.global ? value.opacity : 255)
SETTER(SetLayerTransformMode, int, layer.transform, value)
SETTER(SetLayerBlendType, int, layer.blend, value)
SETTER(SetLayerZorder, U32, z, value)
SETTER(SetLayerCompositionType, int, composition, value)

EXPORT int PrepareDisplayLayers(U32 dev, bool &flush) {
    if (dev || !begin())
        return Invalid;
    bool any = false, client = false;
    for (U32 i = 1; i <= 64; ++i) {
        auto &w = display.windows[i];
        if (!w.used)
            continue;
        any = true;
        client |= w.composition == 0 ||
                  (w.composition != 7 &&
                   (w.layer.image.fd < 0 || !compositable(w.layer.image.format) || w.layer.transform > 3));
    }
    display.client = flush = client || !any;
    for (U32 i = 1; i <= 64; ++i) {
        auto &w = display.windows[i];
        w.client = client && w.used && w.composition != 0;
    }
    return Success;
}
EXPORT int GetDisplayCompChange(U32, Vector<U32> &ids, Vector<int> &types) {
    U32 count = 0;
    for (U32 i = 1; i <= 64; ++i)
        if (display.windows[i].client)
            ++count;
    ids.resize(count);
    types.resize(count);
    count = 0;
    for (U32 i = 1; i <= 64; ++i) {
        if (!display.windows[i].client)
            continue;
        ids.data[count] = i;
        types.data[count++] = 0;
    }
    return Success;
}
EXPORT int Commit(U32 dev, int &fence) {
    if (dev || !begin())
        return Invalid;
    fence = -1;
    Frame frame{};
    if (!display.client) {
        U32 order[64], n = 0;
        for (U32 i = 1; i <= 64; ++i) {
            auto &w = display.windows[i];
            if (!w.used || (w.layer.image.fd < 0 && w.composition != 7))
                continue;
            U32 position = n++;
            while (position && display.windows[order[position - 1]].z > w.z) {
                order[position] = order[position - 1];
                --position;
            }
            order[position] = i;
        }
        for (U32 i = 0; i < n; ++i)
            append(frame, display.windows[order[i]]);
    }
    if (!frame.count && display.windows[0].layer.image.fd >= 0)
        append(frame, display.windows[0]);
    return frame.count ? ioctl(display.fd, Present, &frame) : Success;
}
EXPORT int GetDisplayReleaseFence(U32, Vector<U32> &ids, Vector<int> &fences) {
    // Commit copies the frame before returning. There is no outstanding scanout.
    ids.resize(0);
    fences.resize(0);
    return Success;
}
#define OPTIONAL(name)                                                                                       \
    EXPORT int name(...) { return Unsupported; }
OPTIONAL(GetDisplayProperty)
OPTIONAL(GetHDRCapabilityInfos)
OPTIONAL(GetSupportedLayerPerFrameParameterKey)
OPTIONAL(CreateVirtualDisplay)
OPTIONAL(DestroyVirtualDisplay)
OPTIONAL(SetVirtualDisplayBuffer)
OPTIONAL(FastPresent)
OPTIONAL(GetDisplayIdentificationData)
OPTIONAL(GetDisplayVCPFeature)
OPTIONAL(SetDisplayVCPFeature)
OPTIONAL(GetHardwareCursorStats)
OPTIONAL(EnableHardwareCursorStats)
OPTIONAL(UpdateHardwareCursor)
OPTIONAL(SetTunnelLayerBuffer)
OPTIONAL(SetTunnelLayerId)
OPTIONAL(SetTunnelLayerPosition)
OPTIONAL(SetTunnelLayerProperty)
OPTIONAL(CommitTunnelLayer)
OPTIONAL(SetDisplayOverlayResolution)
OPTIONAL(GetLayerColor)
OPTIONAL(GetLayerAlpha)
OPTIONAL(GetLayerSize)
OPTIONAL(GetLayerColorKey)
OPTIONAL(GetLayerPalette)
OPTIONAL(GetLayerCompression)
OPTIONAL(SetLayerReadback)
OPTIONAL(InvokeLayerCmd)
OPTIONAL(GetDumpInfo)
OPTIONAL(UpdateConfig)
OPTIONAL(SetDisplayProperty)
OPTIONAL(SetLayerPalette)
OPTIONAL(SetLayerColorKey)
OPTIONAL(SetLayerCompression)
OPTIONAL(RegHwcEventCallback)
OPTIONAL(RegSeamlessChangeCallback)
OPTIONAL(RegDisplayVBlankIdleCallback)

using Refresh = void (*)(U32, void *);
EXPORT int RegRefreshCallback(Refresh refresh, void *data) {
    if (refresh && display.initialized)
        refresh(0, data);
    return Success;
}
// A software panel redraws the whole surface, irrespective of damage hints.
EXPORT int SetLayerVisibleRegion(U32, U32 id, ...) { return valid(id) ? Success : Invalid; }
EXPORT int SetLayerDirtyRegion(U32, U32 id, ...) { return valid(id) ? Success : Invalid; }
EXPORT int SetLayerMaskInfo(U32, U32 id, ...) { return valid(id) ? Success : Invalid; }
EXPORT int SetLayerPreMulti(U32, U32 id, bool premultiplied) {
    if (!valid(id))
        return Invalid;
    display.windows[id].layer.blend = premultiplied ? 3 : 2;
    return Success;
}
EXPORT int SetDisplayClientDamage(U32 dev, ...) { return dev ? Invalid : Success; }
EXPORT int SetDisplayConstraint(U32 dev, ...) { return dev ? Invalid : Success; }
EXPORT int SetDisplayActiveRegion(U32 dev, ...) { return dev ? Invalid : Success; }
EXPORT int SetDisplayPerFrameParameter(U32 dev, ...) { return dev ? Invalid : Success; }
EXPORT int SetLayerPerFrameParameter(U32, U32 id, ...) { return valid(id) ? Success : Invalid; }
