#include "../Kernel/Process.hpp"
#include "Display.hpp"
#include "../Kernel/Binder.hpp"
#include "../Network/Ethernet.hpp"
#include "PixelFormat.hpp"

SMDevice *sm_device_create() { return new SMDevice(); }
void sm_device_destroy(SMDevice *device) { delete device; }
void sm_device_network(SMDevice *device, bool enabled) { device->network = enabled; }
SMState sm_device_read(SMDevice *device, uint64_t previous, SMFrame frame) {
    SMState state;
    SMDevice::Buffer pixels;
    {
        std::lock_guard guard(device->lock);
        state = device->state;
        if (state.frames != previous)
            pixels = device->front;
    }
    if (pixels) {
        // Core Graphics can retain the image across subsequent presentations.
        // Hold the backing bytes for exactly the provider's lifetime.
        auto owner = std::make_unique<SMDevice::Buffer>(pixels);
        auto provider = CGDataProviderCreateWithData(
            owner.get(), pixels->data(), pixels->size(),
            [](void *info, const void *, size_t) { delete static_cast<SMDevice::Buffer *>(info); });
        if (provider) {
            owner.release();
            frame(provider, SMDevice::mode.width, SMDevice::mode.height);
            CGDataProviderRelease(provider);
        }
    }
    return state;
}
void sm_device_touch(SMDevice *device, float x, float y, bool down) {
    sm_device_contact(device, 0, x, y, down);
}
void sm_device_contact(SMDevice *device, uint8_t slot, float x, float y, bool down) {
    if (slot >= SMMaxTouches)
        return;
    device->enqueue({SMDevice::Input::Touch, slot, down,
                     (int)(std::clamp(x, 0.f, 1.f) * (SMDevice::mode.width - 1)),
                     (int)(std::clamp(y, 0.f, 1.f) * (SMDevice::mode.height - 1))});
}
void sm_device_key(SMDevice *device, u16 code, bool down) {
    if (code && code < device->pressed.size())
        device->enqueue({SMDevice::Input::Key, code, down});
}
void sm_device_keyboard(SMDevice *device, bool connected) {
    device->enqueue({SMDevice::Input::Connection, 2, connected});
}

void sm_device_mouse(SMDevice *device, bool connected) {
    device->enqueue({SMDevice::Input::Connection, 3, connected});
}
void sm_device_motion(SMDevice *device, int32_t dx, int32_t dy) {
    if (dx || dy)
        device->enqueue({SMDevice::Input::Motion, 0, false, dx, dy});
}
void sm_device_scroll(SMDevice *device, int32_t horizontal, int32_t vertical) {
    if (horizontal || vertical)
        device->enqueue({SMDevice::Input::Scroll, 0, false, horizontal, vertical});
}

void SMDevice::enqueue(Input item) {
    std::lock_guard guard(lock);
    // Keep the initial contact, then fold consecutive moves. Hotplug and key
    // transitions must stay in order even when both happen in a single tick.
    auto same = [&](auto &e) { return e.kind == Input::Touch && e.down && e.code == item.code; };
    if (same(item) && events.size() >= 2 && same(events.back()) && same(events[events.size() - 2]))
        events.back() = item;
    else
        events.push_back(item);
    inputReady = true;
    inputChanged.notify_one();
}

void SMDevice::update(const Kernel &kernel, unsigned groups) {
    auto usedKiB = Kernel::memoryKiB - kernel.freeKiB();
    std::lock_guard guard(lock);
    state.usedKiB = (u32)usedKiB;
    state.instructions = kernel.instructions;
    state.transactions = kernel.transactions;
    state.processes = groups;
    state.threads = (u32)kernel.tasks.size();
    state.packagesOpened = (u32)kernel.packagesOpened.size();
    state.verifiedFiles = kernel.verifiedFiles;
    if (auto &link = kernel.ethernet) {
        state.linkUp = link->up;
        state.addressAssigned = link->assigned;
        std::copy(Ethernet::ip.begin(), Ethernet::ip.end(), state.ipv4);
        state.rxBytes = link->rx.bytes;
        state.txBytes = link->tx.bytes;
    }
    state.jit = kernel.nativeBlocks.enabled();
    state.parameters = kernel.parameters;
    state.manager = kernel.binders[0] && kernel.binders[0]->manager;
}

namespace {
using panel::Color;
int bound(s64 n, int max) { return (int)std::clamp<s64>(n, 0, max); }

// The first layer blends against opaque black. The row loops also support
// guest buffers whose stride includes padding after the last pixel.
void copyRow(u8 *dest, const u8 *source, int width, bool straightAlpha) {
    if (straightAlpha) {
        int x = 0;
#if defined(__aarch64__)
        for (; x + 16 <= width; x += 16) {
            auto rgba = vld4q_u8(source + 4 * x);
            auto alpha = rgba.val[3];
            for (int c = 0; c < 3; ++c) {
                auto channel = rgba.val[c];
                auto lo = vmull_u8(vget_low_u8(channel), vget_low_u8(alpha));
                auto hi = vmull_high_u8(channel, alpha);
                // Round twice by 256 to compute round(channel * alpha / 255).
                auto result = vraddhn_u16(lo, vrshrq_n_u16(lo, 8));
                rgba.val[c] = vraddhn_high_u16(result, hi, vrshrq_n_u16(hi, 8));
            }
            rgba.val[3] = vdupq_n_u8(255);
            vst4q_u8(dest + 4 * x, rgba);
        }
#endif
        for (; x < width; ++x) {
            auto pixel = source + 4 * x;
            for (int c = 0; c < 3; ++c) {
                // Exact rounded division by 255 for an 8-bit channel product.
                u16 v = pixel[c] * pixel[3] + 128;
                dest[4 * x + c] = (v + (v >> 8)) >> 8;
            }
            dest[4 * x + 3] = 255;
        }
    } else {
        for (int x = 0; x < width; ++x) {
            u32 rgba;
            memcpy(&rgba, source + 4 * x, 4);
            rgba |= 0xff000000u;
            memcpy(dest + 4 * x, &rgba, 4);
        }
    }
}
} // namespace

void SMDevice::bootEvent(const std::string &line) {
    bool inserted = line.find("SAMGR: insert SA:") != std::string::npos;
    if (inserted || line.find("SAMGR: rm DeadSA:") != std::string::npos) {
        std::lock_guard guard(lock);
        if (line.find("SA:401_") != std::string::npos)
            state.bundleManager = inserted;
        if (line.find("SA:4606_") != std::string::npos)
            state.windowManager = inserted;
        return;
    }
    // init also logs the names of its watchdogs before the services start.
    // Accept notifications only from the parameter service and event resets.
    constexpr std::string_view set = " key: bootevent.", unset = "UnsetBootEvent bootevent.";
    auto pos = line.find(set, line.find("Handle set param"));
    bool ready = pos != std::string::npos;
    if (!ready)
        pos = line.find(unset);
    if (pos == std::string::npos)
        return;
    auto name = std::string_view(line).substr(pos + (ready ? set.size() : unset.size()));
    name = name.substr(0, name.find_first_of(" \t\r\n"));
    std::lock_guard guard(lock);
    if (name == "appspawn.started")
        state.appSpawn = ready;
    else if (name == "appfwk.ready")
        state.framework = ready;
    else if (name == "bms.main.bundles.ready")
        state.bundles = ready;
    else if (name == "account.ready")
        state.account = ready;
    else if (name == "wms.ready")
        state.windowManager = ready;
    else if (name == "lockscreen.ready")
        state.lockScreen = ready;
    else if (name == "launcher.ready")
        state.launcher = ready;
}

bool SMDevice::present(Process &p, const panel::Frame &frame) {
    constexpr int w = mode.width, h = mode.height;
    if (frame.count == 0 || frame.count > 64)
        return false;
    if (staging.use_count() != 1)
        staging = std::make_shared<File::Bytes>(w * h * 4);
    auto &back = *staging;
    bool initialized = false;
    auto clear = [&] {
        std::fill(back.begin(), back.end(), 0);
        for (size_t i = 3; i < back.size(); i += 4)
            back[i] = 255;
        initialized = true;
    };
    for (u32 i = 0; i < frame.count; ++i) {
        auto &layer = frame.layers[i];
        auto [fd, width, stride, height, size, format] = layer.image;
        auto src = layer.source, dst = layer.destination;
        if (dst.width <= 0 || dst.height <= 0)
            continue;
        auto file = p.table->get(fd);
        panel::Pixels source;
        if (fd >= 0) {
            if (!file || !file->bytes || src.width <= 0 || src.height <= 0 ||
                !source.attach(layer.image, file->bytes->bytes.data(), file->bytes->length))
                return false;
            // RenderService usually supplies a single full-screen layer.
            if ((format == 11 || format == 12) && !layer.transform && layer.alpha == 255 &&
                (!initialized || layer.blend <= 1 || format == 11) &&
                !src.x && !src.y && !dst.x && !dst.y && width == w && height == h &&
                src.width == w && src.height == h && dst.width == w && dst.height == h) {
                bool straightAlpha = format == 12 && layer.blend > 1 && layer.blend != 3;
                for (int y = 0; y < h; ++y)
                    copyRow(back.data() + y * w * 4, source.data + size_t(y) * stride, w, straightAlpha);
                initialized = true;
                continue;
            }
        }
        if (!initialized)
            clear();
        int right = bound(s64(dst.x) + dst.width, w), bottom = bound(s64(dst.y) + dst.height, h);
        auto sample = [](s64 n, int size, int limit) { return n * size / limit; };
        for (int y = bound(dst.y, h); y < bottom; ++y) {
            for (int x = bound(dst.x, w); x < right; ++x) {
                Color color;
                if (source.data) {
                    s64 u = s64(x) - dst.x, v = s64(y) - dst.y;
                    int dx = dst.width, dy = dst.height;
                    if (layer.transform & 1) {
                        std::swap(u, v);
                        std::swap(dx, dy);
                    }
                    if (layer.transform == 2 || layer.transform == 3)
                        u = dx - 1 - u;
                    if (layer.transform == 1 || layer.transform == 2)
                        v = dy - 1 - v;
                    auto sx = sample(u, src.width, dx) + src.x, sy = sample(v, src.height, dy) + src.y;
                    if (sx < 0 || sx >= width || sy < 0 || sy >= height)
                        continue;
                    color = source.at(sx, sy);
                } else
                    memcpy(&color, &layer.solidColor, 4);
                auto pixel = back.data() + (y * w + x) * 4;
                u32 opacity = std::min<u32>(255, layer.alpha);
                u32 alpha = (layer.blend == 0 || layer.blend == 1) ? opacity : opacity * color.a / 255;
                u32 scale = layer.blend == 3 ? opacity : alpha;
                auto channel = [&](u32 c, u32 old) {
                    return (u8)std::min<u32>(255, (c * scale + old * (255 - alpha) + 127) / 255);
                };
                pixel[0] = channel(color.r, pixel[0]);
                pixel[1] = channel(color.g, pixel[1]);
                pixel[2] = channel(color.b, pixel[2]);
            }
        }
    }
    if (!initialized)
        clear();
    bool first, visible = false;
    if (!state.hasContent) {
        for (size_t i = 0; i < back.size(); i += 4) {
            if (back[i] || back[i + 1] || back[i + 2]) {
                visible = true;
                break;
            }
        }
    }
    {
        std::lock_guard guard(lock);
        front.swap(staging);
        first = state.frames++ == 0;
        if (visible)
            state.hasContent = true;
    }
    if (!p.kernel->nativeBlocks.enabled() && p.kernel->interactionUntil)
        p.kernel->animationUntil = clock_gettime_nsec_np(CLOCK_MONOTONIC) + 500'000'000;
    if (first)
        p.log("[显示] 已收到合成器提交的首帧。\n");
    if (visible)
        p.log("[显示] 已收到非黑画面。\n");
    return true;
}

s64 Process::displayCall(Descriptor &d, u32 request, u64 address) {
    using namespace panel;
    auto &screen = *kernel->device;
    if (d.file.path == "/dev/swiftmony/display") {
        if (request == GetMode) {
            put(address, &screen.mode, sizeof screen.mode);
            group->handlesInputOrDisplay = true;
            std::lock_guard guard(screen.lock);
            if (!screen.state.display)
                log("[显示] 合成器已连接 720 × 1560 虚拟屏幕。\n");
            screen.state.display = true;
            return 0;
        }
        if (request == Present) {
            auto frame = get<Frame>(address);
            // Yield only the compositor while the GPU fills the scanout
            // buffer. No pixels or frame counters change until it is ready.
            if (frame.count == 1) {
                auto file = table->get(frame.layers[0].image.fd);
                if (file && file->bytes && !file->bytes->bytes.writeReady()) {
                    wallDeadline = kernel->clock(0) + 200000;
                    return suspend(Wait::IO);
                }
            }
            return screen.present(*this, frame) ? 0 : -22;
        }
        if (request == SetPower) {
            screen.power = get<u32>(address);
            return 0;
        }
        return -25;
    }
    if (!d.bytes || !d.bytes->available || request < PutTag || request > RemoveTag)
        return -25;
    auto &tags = d.bytes->metadata;
    auto data = get<Metadata>(address);
    if (request == RemoveTag) {
        tags.erase(data.key);
        return 0;
    }
    if (request == PutTag) {
        if (data.size > 65536 || (tags.size() >= 256 && !tags.contains(data.key)))
            return -28;
        File::Bytes value(data.size);
        if (!transfer(data.address, value.data(), value.size(), false, Read))
            return -14;
        tags[data.key] = std::move(value);
        return 0;
    }
    auto returnBytes = [&](const void *source, u32 length) {
        if (data.address) {
            if (data.size < length)
                return -34;
            put(data.address, source, length);
        }
        data.size = length;
        put(address, &data, sizeof data);
        return 0;
    };
    if (request == TagList) {
        std::vector<u32> keys;
        for (auto &[key, _] : tags)
            keys.push_back(key);
        return returnBytes(keys.data(), (u32)keys.size() * 4);
    }
    auto it = tags.find(data.key);
    return it == tags.end() ? -61 : returnBytes(it->second.data(), (u32)it->second.size());
}
