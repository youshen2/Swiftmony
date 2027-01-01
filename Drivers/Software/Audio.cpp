// SPDX-License-Identifier: AGPL-3.0-only
// Primary output VDI adapted from Droidmony/drivers/audio/audio.cc.
// The VDI structures are supplied by the pinned OpenHarmony headers.
#include "../AudioABI.hpp"
#include "audio_vdi/iaudio_manager_vdi.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

namespace {
constexpr int ok = 0, failed = -1, unsupported = -2, invalid = -3;
template <class... T> int accept(T...) { return ok; }
template <class... T> int reject(T...) { return unsupported; }
using Stream = IAudioRenderVdi;
using Attributes = AudioSampleAttributesVdi;

struct Render : Stream {
    Attributes attr;
    pthread_mutex_t lock;
    int fd;
    float volume;
    bool paused, muted;
    uint64_t submitted;
    int64_t deadline;
    AudioChannelModeVdi mode;
    unsigned stride() const { return attr.channelCount * pcm::sampleBytes(attr.format); }
    int queued() const {
        int frames = fd < 0 ? 0 : ioctl(fd, pcm::queued, nullptr);
        return frames > 0 ? frames : 0;
    }
};

struct Guard {
    pthread_mutex_t *lock;
    explicit Guard(Render *r) : lock(&r->lock) { pthread_mutex_lock(lock); }
    ~Guard() { pthread_mutex_unlock(lock); }
};
Render *render(Stream *stream) { return static_cast<Render *>(stream); }

bool supported(const Attributes *a) {
    return a && a->sampleRate >= 8000 && a->sampleRate <= 192000 && a->channelCount >= 1 &&
           a->channelCount <= 2 && !a->isBigEndian && pcm::sampleBytes(a->format) &&
           a->type != AUDIO_VDI_MMAP_NOIRQ && a->type != AUDIO_VDI_MMAP_VOIP && a->type != AUDIO_VDI_OFFLOAD;
}

int start(Stream *s) {
    auto r = render(s);
    Guard guard(r);
    if (r->fd >= 0)
        return ok;
    r->submitted = r->deadline = 0;
    r->paused = false;
    r->fd = open("/dev/swiftmony/audio", O_RDWR | O_CLOEXEC);
    return r->fd < 0 ? failed : ok;
}

int stop(Stream *s) {
    auto r = render(s);
    Guard guard(r);
    if (r->fd >= 0)
        close(r->fd);
    r->fd = -1;
    return ok;
}

int transfer(Stream *s, const int8_t *data, uint32_t size, uint64_t *written) {
    if (!s || !data || !written)
        return invalid;
    auto r = render(s);
    Guard guard(r);
    *written = 0;
    if (r->fd < 0 || r->paused)
        return failed;
    if (!size || size % r->stride())
        return invalid;
    const auto &a = r->attr;
    pcm::Block block{(uintptr_t)data,           size, a.sampleRate, a.channelCount, (unsigned)a.format,
                     r->muted ? 0.f : r->volume};
    if (ioctl(r->fd, pcm::play, &block) < 0)
        return failed;
    auto frames = size / r->stride();
    r->submitted += frames;
    *written = size;

    // Pace the producer on the guest clock, without blocking the host scheduler.
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t ns = now.tv_sec * 1000000000LL + now.tv_nsec;
    if (r->deadline < ns)
        r->deadline = ns;
    r->deadline += int64_t(frames) * 1000000000 / a.sampleRate;
    auto due = r->deadline - 40000000;
    if (due > ns) {
        timespec limit{due / 1000000000, due % 1000000000};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &limit, nullptr);
    }
    return ok;
}

int control(Stream *s, unsigned command) {
    auto r = render(s);
    Guard guard(r);
    if (r->fd < 0 || ioctl(r->fd, command, nullptr) < 0)
        return failed;
    if (command == pcm::pause || command == pcm::resume)
        r->paused = command == pcm::pause;
    r->deadline = 0;
    return ok;
}

int volume(Stream *s, float value) {
    if (!(value >= 0 && value <= 1))
        return invalid;
    render(s)->volume = value;
    return ok;
}

int createRender(IAudioAdapterVdi *, const AudioDeviceDescriptorVdi *, const Attributes *a, Stream **output) {
    if (!output || !supported(a))
        return unsupported;
    auto r = static_cast<Render *>(calloc(1, sizeof(Render)));
    if (!r)
        return failed;
    pthread_mutex_init(&r->lock, nullptr);
    r->fd = -1;
    r->volume = 1;
    r->mode = AUDIO_VDI_CHANNEL_NORMAL;
    r->attr = *a;
    r->Start = start;
    r->Stop = r->TurnStandbyMode = stop;
    r->RenderFrame = transfer;
    r->Pause = [](auto *s) { return control(s, pcm::pause); };
    r->Resume = [](auto *s) { return control(s, pcm::resume); };
    r->Flush = [](auto *s) { return control(s, pcm::flush); };
    r->GetLatency = [](auto *s, uint32_t *ms) {
        auto r = render(s);
        *ms = 1000ull * r->queued() / r->attr.sampleRate;
        return ok;
    };
    r->GetRenderPosition = [](auto *s, uint64_t *frames, AudioTimeStampVdi *time) {
        auto r = render(s);
        Guard guard(r);
        auto queued = uint64_t(r->queued());
        *frames = r->submitted > queued ? r->submitted - queued : 0;
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        *time = {t.tv_sec, t.tv_nsec};
        return ok;
    };
    r->GetFrameSize = r->GetFrameBufferSize = [](auto *s, uint64_t *size) {
        *size = render(s)->attr.sampleRate / 50 * render(s)->stride();
        return ok;
    };
    r->GetFrameCount = [](auto *s, uint64_t *count) {
        *count = render(s)->attr.sampleRate / 50;
        return ok;
    };
    r->SetSampleAttributes = [](auto *s, const Attributes *a) {
        if (!supported(a))
            return unsupported;
        auto r = render(s);
        Guard guard(r);
        if (r->fd >= 0)
            ioctl(r->fd, pcm::flush, nullptr);
        r->attr = *a;
        r->deadline = 0;
        r->submitted = 0;
        return ok;
    };
    r->GetSampleAttributes = [](auto *s, Attributes *a) {
        *a = render(s)->attr;
        return ok;
    };
    r->SetVolume = r->SetGain = volume;
    r->SetVolumeWithRamp = [](auto *s, float value, uint32_t) { return volume(s, value); };
    r->GetVolume = r->GetGain = [](auto *s, float *value) {
        *value = render(s)->volume;
        return ok;
    };
    r->GetGainThreshold = [](auto *, float *lo, float *hi) {
        *lo = 0;
        *hi = 1;
        return ok;
    };
    r->SetMute = [](auto *s, bool mute) {
        render(s)->muted = mute;
        return ok;
    };
    r->GetMute = [](auto *s, bool *mute) {
        *mute = render(s)->muted;
        return ok;
    };
    r->SetRenderSpeed = [](auto *, float speed) { return speed == 1 ? ok : unsupported; };
    r->GetRenderSpeed = [](auto *, float *speed) {
        *speed = 1;
        return ok;
    };
    r->SetChannelMode = [](auto *s, AudioChannelModeVdi mode) {
        render(s)->mode = mode;
        return ok;
    };
    r->GetChannelMode = [](auto *s, AudioChannelModeVdi *mode) {
        *mode = render(s)->mode;
        return ok;
    };
    r->GetCurrentChannelId = [](auto *, uint32_t *id) {
        *id = 0;
        return ok;
    };
    r->IsSupportsPauseAndResume = [](auto *, bool *p, bool *r) {
        *p = *r = true;
        return ok;
    };
    r->CheckSceneCapability = [](auto *, const AudioSceneDescriptorVdi *, bool *value) {
        *value = true;
        return ok;
    };
    r->IsSupportsDrain = [](auto *, bool *value) {
        *value = false;
        return ok;
    };
    r->DrainBuffer = reject;
    r->ReqMmapBuffer = reject;
    r->GetMmapPosition = reject;
    r->SelectScene = accept;
    r->RegCallback = accept;
    r->AddAudioEffect = reject;
    r->RemoveAudioEffect = reject;
    r->SetExtraParams = accept;
    r->GetExtraParams = reject;
    r->AudioDevDump = accept;
    r->SetBufferSize = reject;
    *output = r;
    return ok;
}

int destroy(IAudioAdapterVdi *, Stream *s) {
    if (!s)
        return invalid;
    stop(s);
    auto r = render(s);
    pthread_mutex_destroy(&r->lock);
    free(r);
    return ok;
}

int load(IAudioManagerVdi *, const AudioAdapterDescriptorVdi *desc, IAudioAdapterVdi **output) {
    if (!desc || !desc->adapterName || !output)
        return invalid;
    if (strcmp(desc->adapterName, "primary"))
        return unsupported;
    static IAudioAdapterVdi adapter;
    adapter.InitAllPorts = accept;
    adapter.CreateRender = createRender;
    adapter.DestroyRender = destroy;
    adapter.CreateCapture = reject;
    adapter.DestroyCapture = reject;
    adapter.GetPortCapability = [](auto *, const AudioPortVdi *port, AudioPortCapabilityVdi *caps) {
        if (!port || !caps)
            return invalid;
        *caps = {};
        caps->deviceType = port->dir;
        caps->deviceId = port->portId;
        caps->sampleRateMasks = AUDIO_VDI_SAMPLE_RATE_MASK_48000;
        caps->channelMasks = AUDIO_VDI_CHANNEL_STEREO;
        caps->channelCount = 2;
        return ok;
    };
    adapter.SetPassthroughMode = accept;
    adapter.GetPassthroughMode = [](auto *, const AudioPortVdi *, AudioPortPassthroughModeVdi *m) {
        *m = PORT_VDI_PASSTHROUGH_LPCM;
        return ok;
    };
    adapter.GetDeviceStatus = [](auto *, AudioDeviceStatusVdi *status) {
        status->pnpStatus = 0;
        return ok;
    };
    adapter.UpdateAudioRoute = [](auto *, const AudioRouteVdi *, int32_t *route) {
        if (route)
            *route = 1;
        return ok;
    };
    adapter.ReleaseAudioRoute = accept;
    adapter.SetMicMute = reject;
    adapter.GetMicMute = [](auto *, bool *muted) {
        *muted = true;
        return ok;
    };
    adapter.SetVoiceVolume = accept;
    adapter.SetExtraParams = accept;
    adapter.GetExtraParams = [](auto *, AudioExtParamKeyVdi, const char *, char *s, uint32_t n) {
        if (s && n)
            *s = 0;
        return unsupported;
    };
    adapter.RegExtraParamObserver = accept;
    adapter.CreateCognitionStream = reject;
    adapter.DestroyCognitionStream = reject;
    adapter.NotifyCognitionData = reject;
    adapter.CreateCallTransfer = reject;
    adapter.SetPhoneCallScene = reject;
    adapter.CheckSupport = accept;
    *output = &adapter;
    return ok;
}

int list(IAudioManagerVdi *, AudioAdapterDescriptorVdi *descriptors, uint32_t *count) {
    if (!count || !*count || !descriptors)
        return invalid;
    auto port = static_cast<AudioPortVdi *>(calloc(1, sizeof(AudioPortVdi)));
    if (!port)
        return failed;
    *port = {PORT_VDI_OUT, 0, strdup("AOP")};
    descriptors[0] = {strdup("primary"), port, 1};
    *count = 1;
    return ok;
}
} // namespace

extern "C" __attribute__((visibility("default"))) IAudioManagerVdi *AudioManagerCreateIfInstance() {
    static IAudioManagerVdi manager{list, load, accept, accept};
    return &manager;
}

extern "C" __attribute__((visibility("default"))) int AudioManagerDestroyIfInstance(IAudioManagerVdi *) {
    return ok;
}
