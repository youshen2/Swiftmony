#include "Guest.hpp"
#include "Devices/PixelFormat.hpp"
#include "../Drivers/VideoABI.hpp"
#include <chrono>
#include <thread>

static void videoDecode(Guest &g) {
    auto &p = g.p;
    auto fd = p.addFile(std::make_shared<Descriptor>(File{"/dev/swiftmony/video", S_IFCHR, 0, {}}));
    constexpr u64 address = Guest::buffer;
    video::Request request{};
    p.put(address, &request, sizeof request);
    assert(!Guest::call(p, 29, fd, video::Configure, address));
    // An H.264 access unit delimiter carries no picture. Closing the shared
    // descriptor must not cancel a submitted decode or lose its reply.
    u8 nal[] = {0, 0, 0, 1, 9, 0xf0};
    request.data = address + sizeof request;
    request.size = sizeof nal;
    request.status = -1;
    p.put(address, &request, sizeof request);
    p.put(request.data, nal, sizeof nal);
    Guest::call(p, 29, fd, video::Decode, address);
    assert(p.wait == Process::Wait::Video && p.get<video::Request>(address).status == -1);
    assert(!p.table->close(fd));
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (p.wait == Process::Wait::Video && std::chrono::steady_clock::now() < end) {
        std::this_thread::yield();
        p.pollVideo();
    }
    assert(p.wait == Process::Wait::None && p.cpu.x[0] == 0);
    assert(p.get<video::Request>(address).status == video::NoFrame);
}

void displayTests(const char *firmware) {
    // Include row padding, a partial vector, and shared chroma on odd rows.
    u8 bytes[79 * 3];
    for (size_t i = 0; i < sizeof(bytes); ++i)
        bytes[i] = i * 53;
    for (int format : {11, 19, 20, 22, 23, 24, 25}) {
        panel::Pixels source;
        int pitch = panel::isYuv(format) ? 24 : 79;
        assert(source.attach({0, 19, pitch, 3, sizeof(bytes), format}, bytes, sizeof(bytes)));
        panel::Color converted[57];
        source.copyRGBA(converted);
        for (int i = 0; i < 57; ++i) {
            auto expected = source.at(i % 19, i / 19);
            assert(!memcmp(&converted[i], &expected, sizeof(expected)));
        }
    }

    Guest g(firmware);
    videoDecode(g);
    auto &screen = g.device;
    auto &state = screen.state;
    screen.bootEvent("bootfail ServiceLaunch name: bootevent.launcher.ready");
    screen.bootEvent("Handle set param key: bootevent.launcher.ready.extra");
    assert(!state.launcher);
    screen.bootEvent("SAMGR: insert SA:4606_159");
    screen.bootEvent("Handle set param msgId 12 pid 1767 key: bootevent.lockscreen.ready\n");
    assert(state.windowManager && state.lockScreen && !state.launcher);
    screen.bootEvent("Handle set param msgId 16 pid 1767 key: bootevent.launcher.ready");
    assert(state.launcher && !state.hasContent);
    screen.bootEvent("UnsetBootEvent bootevent.launcher.ready");
    screen.bootEvent("SAMGR: rm DeadSA:4606_159");
    assert(!state.launcher && !state.windowManager);

    // The compositor can submit blank frames before the lock screen appears.
    panel::Frame frame{};
    frame.count = 1;
    auto &layer = frame.layers[0];
    layer.image.fd = -1;
    layer.destination = {0, 0, 1, 1};
    layer.alpha = 255;
    assert(screen.present(g.p, frame) && state.frames == 1 && !state.hasContent);
    layer.solidColor = 0xff563412;
    assert(screen.present(g.p, frame) && state.hasContent);
    __block int reads = 0;
    __block CGDataProviderRef saved = nullptr;
    SMFrame receive = ^(CGDataProviderRef pixels, uint32_t width, uint32_t height) {
        assert(width == SMDevice::mode.width && height == SMDevice::mode.height);
        saved = CGDataProviderRetain(pixels);
        ++reads;
    };
    auto current = sm_device_read(&screen, 1, receive);
    layer.image.fd = 999;
    assert(!screen.present(g.p, frame));
    auto unchanged = sm_device_read(&screen, current.frames, receive);
    assert(unchanged.frames == 2 && reads == 1);

    // Keep the image alive through two swaps. Neither buffer may overwrite it.
    layer.image.fd = -1;
    layer.solidColor = 0;
    assert(screen.present(g.p, frame));
    layer.destination.width = 0;
    assert(screen.present(g.p, frame) && screen.front->at(0) == 0);
    auto snapshot = CGDataProviderCopyData(saved);
    auto rgba = CFDataGetBytePtr(snapshot);
    assert(rgba[0] == 0x12 && rgba[1] == 0x34 && rgba[2] == 0x56 && rgba[3] == 255);
    CFRelease(snapshot);
    CGDataProviderRelease(saved);

    // The same straight-alpha surface blends against black when first,
    // and against the preceding layer when used as an overlay.
    constexpr int w = SMDevice::mode.width, h = SMDevice::mode.height, stride = w * 4 + 16;
    auto pixels = std::make_shared<Storage>(stride * h);
    u8 sample[] = {255, 75, 16, 128};
    auto dest = pixels->bytes.data() + stride;
    int copies = 0;
    bool ready = false;
    pixels->bytes.deferWrite([&] {
        memcpy(dest, sample, sizeof sample);
        // Cover every opacity, including the last pixel before the padding.
        for (int a = 0; a < 256; ++a) {
            dest[(w - 256 + a) * 4] = 129;
            dest[(w - 256 + a) * 4 + 3] = a;
        }
        ++copies;
    }, [&] { return ready; });
    auto file = std::make_shared<Descriptor>(File{"/tmp/frame", S_IFREG | 0600, stride * h, {}}, 0, pixels);
    layer.image = {g.p.addFile(file), w, stride, h, stride * h, 12};
    layer.destination = layer.source = {0, 0, w, h};
    layer.blend = 2;
    auto display = g.p.addFile(std::make_shared<Descriptor>(File{"/dev/swiftmony/display", S_IFCHR, 0, {}}));
    g.p.map(Guest::buffer, sizeof frame, Read | Write);
    g.p.put(Guest::buffer, &frame, sizeof frame);
    auto previous = state.frames;
    Guest::call(g.p, 29, display, panel::Present, Guest::buffer);
    assert(g.p.wait == Process::Wait::IO && g.p.wallDeadline && !copies && state.frames == previous);
    ready = true;
    g.p.dispatch();
    assert(g.p.wait == Process::Wait::None && !g.p.cpu.x[0] && copies == 1 && state.frames == previous + 1);
    auto row = screen.front->data() + w * 4;
    assert(row[0] == 128 && row[1] == 38 && row[2] == 8 && row[3] == 255);
    for (int a = 0; a < 256; ++a) {
        auto pixel = row + (w - 256 + a) * 4;
        assert(pixel[0] == (129 * a + 127) / 255 && pixel[3] == 255);
    }
    frame.count = 2;
    frame.layers[1] = layer;
    layer.image.fd = -1;
    layer.destination = {0, 1, 1, 1};
    layer.solidColor = 0xffff0000;
    assert(screen.present(g.p, frame) && screen.front->at(w * 4 + 2) == 135 && copies == 1);
}
