#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include "../../../Drivers/VideoABI.hpp"
#include "../Kernel/Process.hpp"
#include "PixelFormat.hpp"
#include <atomic>
#include <span>

namespace {
using Bytes = File::Bytes;
using Unit = std::span<const u8>;

// Demuxers supply either Annex B start codes or four-byte NAL lengths.
// Check the complete length-prefixed sequence first as a length can look
// exactly like a three-byte start code.
bool splitUnits(Unit data, std::vector<Unit> &units) {
    auto input = data;
    while (input.size() >= 4) {
        u32 length;
        memcpy(&length, input.data(), 4);
        length = __builtin_bswap32(length);
        if (!length || length > input.size() - 4)
            break;
        units.push_back(input.subspan(4, length));
        input = input.subspan(4 + length);
    }
    if (input.empty())
        return !units.empty();
    units.clear();
    size_t start = 0;
    for (size_t i = 2; i < data.size(); ++i) {
        if (data[i] != 1 || data[i - 1] || data[i - 2])
            continue;
        auto end = i - 2;
        while (end > start && !data[end - 1])
            --end;
        if (end > start) {
            if (!start)
                return false;
            units.push_back(data.subspan(start, end - start));
        }
        start = i + 1;
    }
    if (start && start < data.size())
        units.push_back(data.subspan(start));
    return !units.empty();
}
} // namespace

// The worker owns the input copy and the decoder until it publishes a result.
// Only the guest scheduler accesses the requesting thread and its memory.
struct VideoWork {
    video::Request request;
    u64 address;
    bool success = false;
    std::atomic<bool> completed = false;
};

struct VideoDecoder {
    std::shared_ptr<VideoWork> pending;
    const bool hevc;
    std::array<Bytes, 3> sets;
    CMVideoFormatDescriptionRef format = nullptr;
    VTDecompressionSessionRef session = nullptr;
    std::multimap<s64, CVPixelBufferRef> pictures;
    CMVideoDimensions size{};
    bool first = true;
    explicit VideoDecoder(bool hevc) : hevc(hevc) {}
    ~VideoDecoder() { reset(); }
    void reset() {
        for (auto &image : pictures)
            CVPixelBufferRelease(image.second);
        pictures.clear();
        if (session) {
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
            session = nullptr;
        }
        if (format) {
            CFRelease(format);
            format = nullptr;
        }
        size = {};
        first = true;
    }
    bool configure() {
        const u8 *pointers[3];
        size_t lengths[3];
        for (unsigned i = 0; i < (hevc ? 3 : 2); ++i) {
            pointers[i] = sets[i].data();
            lengths[i] = sets[i].size();
            if (!lengths[i])
                return false;
        }
        auto rc = hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(nullptr, 3, pointers, lengths, 4,
                                                                             nullptr, &format)
                       : CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, 2, pointers, lengths, 4,
                                                                             &format);
        if (rc)
            return false;
        size = CMVideoFormatDescriptionGetDimensions(format);
        if (size.width <= 0 || size.height <= 0 || s64(size.width) * size.height > 4096 * 2304)
            return false;
        NSDictionary *options =
            @{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES};
        NSDictionary *properties =
            @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
        return !VTDecompressionSessionCreate(nullptr, format, (__bridge CFDictionaryRef)options,
                                             (__bridge CFDictionaryRef)properties, nullptr, &session);
    }
    const char *backend() const {
        CFTypeRef value = nullptr;
        auto status = VTSessionCopyProperty(
            session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, nullptr, &value);
        if (status || !value)
            return "VideoToolbox";
        bool accelerated = CFEqual(value, kCFBooleanTrue);
        CFRelease(value);
        return accelerated ? "VideoToolbox 硬件解码" : "VideoToolbox 软件解码";
    }
    bool decode(const Bytes &data, s64 pts) {
        std::vector<Unit> units;
        if (!splitUnits(data, units))
            return false;
        Bytes sample;
        bool picture = false;
        for (auto unit : units) {
            unsigned type = hevc ? (unit.front() >> 1) & 63 : unit.front() & 31;
            unsigned index = type - (hevc ? 32 : 7);
            if (index < (hevc ? 3 : 2)) {
                auto &set = sets[index];
                if (!std::equal(set.begin(), set.end(), unit.begin(), unit.end())) {
                    if (format)
                        reset();
                    set.assign(unit.begin(), unit.end());
                }
                continue;
            }
            picture |= hevc ? type < 32 : type >= 1 && type <= 5;
            u32 n = __builtin_bswap32(u32(unit.size()));
            auto header = reinterpret_cast<const u8 *>(&n);
            sample.insert(sample.end(), header, header + 4);
            sample.insert(sample.end(), unit.begin(), unit.end());
        }
        if (!picture)
            return true;
        if (!session && !configure())
            return false;

        // Both async and temporal processing flags are clear. The sample
        // and its backing bytes remain alive until the callback finishes.
        CMBlockBufferRef block = nullptr;
        size_t n = sample.size();
        if (CMBlockBufferCreateWithMemoryBlock(nullptr, sample.data(), n, kCFAllocatorNull, nullptr, 0, n, 0,
                                               &block))
            return false;
        CMSampleBufferRef buffer = nullptr;
        CMSampleTimingInfo time{kCMTimeInvalid, CMTimeMake(pts, 1000000), kCMTimeInvalid};
        OSStatus status = CMSampleBufferCreateReady(nullptr, block, format, 1, 1, &time, 1, &n, &buffer);
        CFRelease(block);
        if (status)
            return false;
        __block OSStatus result = 0;
        auto *frames = &pictures;
        status = VTDecompressionSessionDecodeFrameWithOutputHandler(
            session, buffer, 0, nullptr,
            ^(OSStatus err, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
              result = err;
              if (!err && image)
                  frames->emplace(pts, CVPixelBufferRetain(image));
            });
        CFRelease(buffer);
        return !status && !result;
    }

    bool copyPicture(CVPixelBufferRef frame, const panel::Image &image, Storage &storage) {
        panel::Pixels pixels;
        auto dest = storage.bytes.data();
        int width = int(CVPixelBufferGetWidth(frame)), height = int(CVPixelBufferGetHeight(frame));
        if (!panel::isYuv(image.format) || !pixels.attach(image, dest, storage.length) ||
            width > image.width || height > image.height ||
            CVPixelBufferGetPixelFormatType(frame) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
            CVPixelBufferLockBaseAddress(frame, kCVPixelBufferLock_ReadOnly))
            return false;
        auto &layout = pixels.yuv;
        auto y = static_cast<const u8 *>(CVPixelBufferGetBaseAddressOfPlane(frame, 0));
        auto uv = static_cast<const u8 *>(CVPixelBufferGetBaseAddressOfPlane(frame, 1));
        size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(frame, 0);
        size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(frame, 1);
        for (int row = 0; row < height; ++row) {
            auto line = dest + size_t(row) * image.stride;
            if (layout.unit == 1)
                memcpy(line, y, width);
            else
                for (int x = 0; x < width; ++x) {
                    line[2 * x] = 0;
                    line[2 * x + 1] = y[x];
                }
            y += yStride;
        }
        for (unsigned row = 0; row * layout.rowDivider < unsigned(height); ++row) {
            auto line = dest + size_t(row) * layout.chromaStride;
            auto cb = line + layout.cbOffset, cr = line + layout.crOffset;
            auto src = uv + (row * layout.rowDivider / 2) * uvStride;
            if (image.format == 24)
                memcpy(cb, src, (width + 1) & ~1);
            else
                for (int x = 0; x < width; x += 2) {
                    if (layout.unit == 2)
                        *cb = *cr = 0;
                    cb[layout.unit - 1] = src[x];
                    cr[layout.unit - 1] = src[x + 1];
                    cb += layout.chromaStep;
                    cr += layout.chromaStep;
                }
        }
        CVPixelBufferUnlockBaseAddress(frame, kCVPixelBufferLock_ReadOnly);
        return true;
    }

    // An initial keyframe can be displayed immediately. Keep a short window
    // for B-frames and drain it in presentation order at end of stream.
    int available() const { return std::max(0, int(pictures.size()) - (first ? 0 : 3)); }
    void describe(video::Request &q) const {
        q.width = size.width;
        q.height = size.height;
        q.available = available();
        q.pending = int(pictures.size()) - q.available;
    }
    bool receive(Process &process, video::Request &q) {
        if (pictures.empty()) {
            if (q.end)
                q.status = video::EndOfStream;
            return true;
        }
        auto file = process.table->get(q.target.fd);
        auto frame = pictures.begin();
        if (!file || !file->writable() || !file->file.path.starts_with("memfd:") ||
            (file->bytes->seals & 24) || !file->bytes->verityDigest.empty() ||
            !copyPicture(frame->second, q.target, *file->bytes))
            return false;
        q.pts = frame->first;
        q.status = video::Picture;
        if (first)
            process.log(std::string("[视频] ") + (hevc ? "HEVC " : "H.264 ") + std::to_string(size.width) +
                        " × " + std::to_string(size.height) + " · " + backend() + "\n");
        CVPixelBufferRelease(frame->second);
        pictures.erase(frame);
        first = false;
        return true;
    }
};

void Process::pollVideo() {
    if (!videoWork->completed) {
        wakeTime = now() + 500'000;
        return;
    }
    auto &q = videoWork->request;
    if (!videoWork->success)
        finishWait(-5);
    else
        finishWait(transfer(videoWork->address, &q, sizeof q, true, Write) ? 0 : -14);
}

s64 Process::videoCall(Descriptor &d, u32 command, u64 address) {
    @autoreleasepool {
        auto q = get<video::Request>(address);
        if (command == video::Configure)
            d.decoder = std::make_shared<VideoDecoder>(q.hevc != 0);
        if (!d.decoder)
            return -22;
        auto &decoder = *d.decoder;
        if (decoder.pending && !decoder.pending->completed) {
            wakeTime = now() + 500'000;
            return suspend(Wait::IO);
        }
        q.status = video::NoFrame;
        switch (command) {
        case video::Configure:
            break;
        case video::Decode: {
            if (!q.size || q.size > (16 << 20))
                return -22;
            if (decoder.pictures.size() >= 10)
                return -11;
            auto data = std::make_shared<Bytes>(q.size);
            if (!transfer(q.data, data->data(), data->size(), false, Read))
                return -14;
            auto work = std::make_shared<VideoWork>();
            work->request = q;
            work->address = address;
            auto source = d.decoder;
            videoWork = decoder.pending = work;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                @autoreleasepool {
                    work->success = source->decode(*data, work->request.pts);
                    if (work->success)
                        source->describe(work->request);
                    work->completed = true;
                }
            });
            return suspend(Wait::Video);
        }
        case video::Receive:
            if (!decoder.receive(*this, q))
                return -22;
            break;
        case video::Flush:
            decoder.reset();
            break;
        default:
            return -25;
        }
        decoder.describe(q);
        put(address, &q, sizeof q);
        return 0;
    }
}
