// SPDX-License-Identifier: AGPL-3.0-only
#include "Display.hpp"
#include "../Kernel/Process.hpp"
#include "../../../Drivers/AudioABI.hpp"
#include <AudioToolbox/AudioQueue.h>

void sm_device_audio(SMDevice *device, bool enabled) { device->audio = enabled; }

// Each guest render descriptor owns a bounded queue. Only host-owned storage is
// touched by the output callback. The emulator thread never waits on Core Audio.
struct AudioOutput {
    static constexpr unsigned capacity = 64 << 10;
    struct Slot {
        AudioQueueBufferRef buffer = nullptr;
        std::atomic_bool busy = false;
        unsigned frames = 0;
    };
    std::array<Slot, 6> slots;
    std::atomic_uint queued = 0;
    AudioStreamBasicDescription format{};
    AudioQueueRef queue = nullptr;
    bool started = false;

    ~AudioOutput() {
        if (queue)
            AudioQueueDispose(queue, true);
    }
    static void played(void *context, AudioQueueRef, AudioQueueBufferRef buffer) {
        auto &slot = *static_cast<Slot *>(buffer->mUserData);
        static_cast<AudioOutput *>(context)->queued -= slot.frames;
        slot.busy = false;
    }
    bool matches(const pcm::Block &block) const {
        return format.mSampleRate == block.rate && format.mChannelsPerFrame == block.channels &&
               format.mBitsPerChannel == 8 * pcm::sampleBytes(block.format) &&
               bool(format.mFormatFlags & kAudioFormatFlagIsFloat) == (block.format == pcm::float32);
    }
    OSStatus open(const pcm::Block &block) {
        format.mSampleRate = block.rate;
        format.mFormatID = kAudioFormatLinearPCM;
        format.mFormatFlags =
            kAudioFormatFlagIsPacked |
            (block.format == pcm::float32 ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger);
        format.mChannelsPerFrame = block.channels;
        format.mFramesPerPacket = 1;
        format.mBitsPerChannel = 8 * pcm::sampleBytes(block.format);
        format.mBytesPerPacket = format.mBytesPerFrame = block.channels * pcm::sampleBytes(block.format);
        if (auto err = AudioQueueNewOutput(&format, played, this, nullptr, nullptr, 0, &queue))
            return err;
        for (auto &slot : slots) {
            if (auto err = AudioQueueAllocateBuffer(queue, capacity, &slot.buffer))
                return err;
            slot.buffer->mUserData = &slot;
        }
        return noErr;
    }
    s64 send(Process &p, const pcm::Block &block) {
        auto slot = std::find_if(slots.begin(), slots.end(), [](auto &s) { return !s.busy; });
        if (slot == slots.end()) {
            p.wakeTime = p.now() + 1000000;
            return p.suspend(Process::Wait::IO);
        }
        auto buffer = slot->buffer;
        if (!p.transfer(block.samples, buffer->mAudioData, block.size, false, Read))
            return -14;
        buffer->mAudioDataByteSize = block.size;
        slot->frames = block.size / format.mBytesPerFrame;
        slot->busy = true;
        queued += slot->frames;
        if (AudioQueueSetParameter(queue, kAudioQueueParam_Volume, block.volume) ||
            AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr)) {
            queued -= slot->frames;
            slot->busy = false;
            return -5;
        }
        if (!started)
            started = !AudioQueueStart(queue, nullptr);
        return started ? 0 : -5;
    }
};

s64 Process::audioCall(Descriptor &d, u32 command, u64 address) {
    auto &out = d.audio;
    if (command == pcm::queued)
        return out ? out->queued.load() : 0;
    if (command == pcm::flush) {
        out.reset();
        return 0;
    }
    if (command == pcm::pause || command == pcm::resume) {
        if (!out)
            return 0;
        auto err = command == pcm::pause ? AudioQueuePause(out->queue) : AudioQueueStart(out->queue, nullptr);
        return err ? -5 : 0;
    }
    if (command != pcm::play)
        return -25;
    auto block = get<pcm::Block>(address);
    unsigned bytes = pcm::sampleBytes(block.format);
    if (!bytes || block.channels < 1 || block.channels > 2 || block.rate < 8000 || block.rate > 192000 ||
        !block.size || block.size > AudioOutput::capacity || block.size % (block.channels * bytes) ||
        !(block.volume >= 0 && block.volume <= 1))
        return -22;
    if (!kernel->device->audio)
        return 0;
    if (!out || !out->matches(block)) {
        out = std::make_shared<AudioOutput>();
        auto err = out->open(block);
        if (err) {
            out.reset();
            log("[音频] AudioQueue 创建失败 " + std::to_string(err) + "\n");
            return -5;
        }
        log("[音频] " + std::to_string(block.rate) + " Hz · " + std::to_string(block.channels) +
            " 声道 · AudioQueue\n");
    }
    auto result = out->send(*this, block);
    if (result == -5)
        out.reset();
    return result;
}
