// SPDX-License-Identifier: AGPL-3.0-only
// OpenMAX IL decoder adapted from NarYuki/Droidmony drivers/video/omx.cc.
// The codec runs on the host, and all commands and callbacks run in the guest.
#include "Guest.hpp"
#include "VideoABI.hpp"
using u8 = U8;
using u32 = U32;
using u64 = U64;
using i64 = long long;
using pthread_t = unsigned long;
// OHOS AArch64 musl synchronization layouts.
struct pthread_mutex_t {
    long value[5];
};
struct pthread_cond_t {
    long value[6];
};
extern "C" {
void *memset(void *, int, Size);
char *strcpy(char *, const char *);
int strcmp(const char *, const char *);
Size strlen(const char *);
int pthread_mutex_lock(pthread_mutex_t *);
int pthread_mutex_unlock(pthread_mutex_t *);
int pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
int pthread_cond_broadcast(pthread_cond_t *);
int pthread_join(pthread_t, void **);
int pthread_setname_np(pthread_t, const char *);
pthread_t pthread_self();
}
namespace {
enum : u32 {
    OK = 0,
    BadName = 0x80001003,
    BadParam = 0x80001005,
    NotImpl = 0x80001006,
    NoRes = 0x80001000,
    BadIndex = 0x8000101A,
    NoMore = 0x8000100E,
    BadState = 0x80001018
};
enum { Loaded = 1, Idle = 2, Executing = 3, Pause = 4 };
enum { cState, cFlush, cDisable, cEnable };
enum { evDone, evError, evMark, evPort };
enum { fEOS = 1, fCORRUPT = 8, fSYNC = 0x20, fCONFIG = 0x80 };
struct Hdr {
    u32 size, ver;
    u8 *buf;
    u32 alloc, filled, off;
    void *app, *plat, *inpriv, *outpriv, *mark, *markdata;
    u32 tick;
    i64 ts;
    u32 flags, outport, inport;
};
static_assert(sizeof(Hdr) == 112);
struct PortDef {
    u32 size, ver, port, dir, count, mincount, bufsize, enabled, populated, domain;
    const char *mime;
    void *native;
    u32 w, h;
    int stride;
    u32 slice, bitrate, rate, conceal, coding, color;
    void *win;
    u32 contiguous, align;
};
static_assert(sizeof(PortDef) == 112);
struct Comp;
struct Calls {
    u32 (*event)(Comp *, void *, u32, u32, u32, void *);
    u32 (*emptied)(Comp *, void *, Hdr *);
    u32 (*filled)(Comp *, void *, Hdr *);
};
struct Table {
    u32 size, ver;
    void *priv, *app;
    u32 (*version)(Comp *, char *, u32 *, u32 *, void *);
    u32 (*command)(Comp *, u32, u32, void *);
    u32 (*getp)(Comp *, u32, void *);
    u32 (*setp)(Comp *, u32, const void *);
    u32 (*getc)(Comp *, u32, void *);
    u32 (*setc)(Comp *, u32, const void *);
    u32 (*ext)(Comp *, const char *, u32 *);
    u32 (*state)(Comp *, u32 *);
    u32 (*tunnel)(Comp *, u32, void *, u32, void *);
    u32 (*use)(Comp *, Hdr **, u32, void *, u32, u8 *);
    u32 (*alloc)(Comp *, Hdr **, u32, void *, u32);
    u32 (*free_)(Comp *, u32, Hdr *);
    u32 (*empty)(Comp *, Hdr *);
    u32 (*fill)(Comp *, Hdr *);
    u32 (*calls)(Comp *, Calls *, void *);
    u32 (*deinit)(Comp *);
    u32 (*egl)(Comp *, Hdr **, u32, void *, void *);
    u32 (*role)(Comp *, u8 *, u32);
};
struct Kind {
    const char *name, *role;
    int codec, coding;
};
static const Kind kinds[] = {
    {"OMX.hisi.video.decoder.hevc", "video_decoder.hevc", 1, 0},
    {"OMX.hisi.video.decoder.avc", "video_decoder.avc", 0, 7},
};
template <class T, int N> struct Ring {
    T v[N];
    u32 h = 0, t = 0;
    bool empty() const { return h == t; }
    bool put(T x) {
        if (h - t == N)
            return false;
        v[h++ % N] = x;
        return true;
    }
    T get() { return v[t++ % N]; }
};

struct Cmd {
    u32 c, p;
};
struct Comp : Table {
    const Kind *k;
    pthread_mutex_t m = {};
    pthread_cond_t cv{};
    pthread_t th;
    bool stop = false;
    Calls cb{};
    int st = Loaded, want = Loaded;
    PortDef port[2];
    u32 have[2] = {0, 0};
    bool changing = false, eos_in = false, eos_out = false, broken = false;
    Ring<Cmd, 64> cmds;
    Ring<Hdr *, 64> in, out;
    int ready = 0;
    u32 crop[2] = {0, 0};

    int device = -1;
    ~Comp() {
        if (device >= 0)
            close(device);
    }
    bool invoke(video::Command cmd, video::Request &req) {
        return ioctl(device, cmd, &req) == 0 && req.status >= 0;
    }
    void event(u32 e, u32 a, u32 b) {
        if (cb.event)
            cb.event(this, app, e, a, b, nullptr);
    }
    void done(int p, Hdr *h) {
        if (p)
            cb.filled(this, app, h);
        else
            cb.emptied(this, app, h);
    }
    void giveback(int p) {
        for (;;) {
            pthread_mutex_lock(&m);
            auto &q = p ? out : in;
            Hdr *h = q.empty() ? nullptr : q.get();
            pthread_mutex_unlock(&m);
            if (!h)
                return;
            if (p) {
                h->filled = 0;
                h->flags = 0;
            }
            done(p, h);
        }
    }
    void wait() { pthread_cond_wait(&cv, &m); }
    bool full(int p) { return !port[p].enabled || have[p] >= port[p].count; }

    void flush_host() {
        video::Request req{};
        invoke(video::Flush, req);
        ready = 0;
        eos_in = eos_out = false;
    }
    void command(Cmd c) {
        switch (c.c) {
        case cState: {
            int s = (int)c.p;
            if (s == Idle && st == Loaded) {
                pthread_mutex_lock(&m);
                while (!stop && !(full(0) && full(1)))
                    wait();
                pthread_mutex_unlock(&m);
            } else if (s == Idle) {
                flush_host();
                giveback(0);
                giveback(1);
            } else if (s == Loaded) {
                pthread_mutex_lock(&m);
                while (!stop && (have[0] || have[1]))
                    wait();
                pthread_mutex_unlock(&m);
            }
            pthread_mutex_lock(&m);
            st = s;
            pthread_mutex_unlock(&m);
            event(evDone, cState, c.p);
            break;
        }
        case cFlush: {
            flush_host();
            for (u32 p = 0; p < 2; p++)
                if (c.p == p || c.p == ~0u)
                    giveback((int)p);
            for (u32 p = 0; p < 2; p++)
                if (c.p == p || c.p == ~0u)
                    event(evDone, cFlush, p);
            if (c.p == ~0u)
                event(evDone, cFlush, ~0u);
            break;
        }
        case cDisable:
            for (u32 p = 0; p < 2; p++)
                if (c.p == p || c.p == ~0u) {
                    port[p].enabled = 0;
                    giveback((int)p);
                    pthread_mutex_lock(&m);
                    while (!stop && have[p])
                        wait();
                    pthread_mutex_unlock(&m);
                    event(evDone, cDisable, p);
                }
            break;
        case cEnable:
            for (u32 p = 0; p < 2; p++)
                if (c.p == p || c.p == ~0u) {
                    port[p].enabled = 1;
                    pthread_mutex_lock(&m);
                    while (!stop && st != Loaded && !full((int)p))
                        wait();
                    pthread_mutex_unlock(&m);
                    if (p)
                        changing = false;
                    event(evDone, cEnable, p);
                }
            break;
        }
    }
    void shape(const video::Request &a) {
        if (!a.width || !a.height)
            return;
        crop[0] = a.width;
        crop[1] = a.height;
        if ((a.width != port[1].w || a.height != port[1].h) && !changing) {
            set_size(1, a.width, a.height);
            changing = true;
            event(evPort, 1, 0);
        }
    }
    void set_size(int p, u32 w, u32 h) {
        PortDef &d = port[p];
        d.w = w;
        d.h = h;
        if (p) {
            d.stride = (int)w;
            d.slice = h;
            d.bufsize = w * h * 3 / 2;
        } else {
            u32 z = w * h * 3 / 4;
            if (z < (1u << 20))
                z = 1u << 20;
            z = (z + 4095) & ~4095u;
            if (d.bufsize < z)
                d.bufsize = z;
        }
    }

    void work() {
        pthread_setname_np(pthread_self(), "swiftmony-video");
        pthread_mutex_lock(&m);
        while (!stop) {
            if (!cmds.empty()) {
                auto next = cmds.get();
                pthread_mutex_unlock(&m);
                command(next);
                pthread_mutex_lock(&m);
                continue;
            }
            if (st != Executing || broken) {
                wait();
                continue;
            }
            if (!out.empty() && !changing && port[1].enabled && !eos_out && (ready > 0 || eos_in)) {
                auto *h = out.get();
                pthread_mutex_unlock(&m);
                auto *image = reinterpret_cast<Image *>(h->buf);
                video::Request req{};
                req.end = eos_in;
                if (image)
                    req.target = *image;
                if (!image || !invoke(video::Receive, req) || req.status == video::NoFrame) {
                    h->filled = 0;
                    h->flags = fCORRUPT;
                    done(1, h);
                    broken = true;
                    event(evError, NoRes, 0);
                } else {
                    ready = req.available;
                    eos_out = req.status == video::EndOfStream;
                    h->ts = req.pts;
                    h->off = 0;
                    h->filled = eos_out ? 0 : image->size;
                    h->flags = eos_out ? fEOS : 0;
                    done(1, h);
                }
                pthread_mutex_lock(&m);
                continue;
            }
            if (!in.empty() && !eos_in && ready < 6 && !changing) {
                auto *h = in.get();
                pthread_mutex_unlock(&m);
                video::Request req{};
                req.pts = h->ts;
                req.flags = h->flags;
                req.size = h->filled;
                req.data = reinterpret_cast<u64>(h->buf) + h->off;
                bool ok = !req.size || invoke(video::Decode, req);
                if (req.size)
                    ready = req.available;
                eos_in = h->flags & fEOS;
                h->filled = 0;
                done(0, h);
                if (!ok) {
                    broken = true;
                    event(evError, NoRes, 0);
                } else
                    shape(req);
                pthread_mutex_lock(&m);
                continue;
            }
            wait();
        }
        pthread_mutex_unlock(&m);
    }
    void wake() { pthread_cond_broadcast(&cv); }
};
static bool ours(Comp *c) { return c && c->k; }
static u32 c_version(Comp *c, char *n, u32 *a, u32 *b, void *) {
    strcpy(n, c->k->name);
    *a = *b = 0x00000101;
    return OK;
}
static u32 c_command(Comp *c, u32 cmd, u32 p, void *) {
    if (!ours(c) || cmd > cEnable)
        return BadParam;
    pthread_mutex_lock(&c->m);
    bool ok = c->cmds.put({cmd, p});
    c->wake();
    pthread_mutex_unlock(&c->m);
    return ok ? OK : NoRes;
}
static u32 c_get(Comp *c, u32 i, void *v) {
    u32 *u = (u32 *)v;
    if (!ours(c) || !v)
        return BadParam;
    switch (i) {
    case 0x02000001: {
        u32 p = u[2];
        if (p > 1 || u[0] < sizeof(PortDef))
            return BadParam;
        memcpy(v, &c->port[p], sizeof(PortDef));
        return OK;
    }
    case 0x6fa00001:
        u[3] = u[2] == 0 ? 2 : 4;
        return OK; // input: shared memory, output: screen buffers
    case 0x6fa00003:
        *(u64 *)(u + 4) = 0;
        return OK;
    case 0x0700000f:
        u[3] = u[4] = 0;
        u[5] = c->crop[0] ? c->crop[0] : c->port[1].w;
        u[6] = c->crop[1] ? c->crop[1] : c->port[1].h;
        return OK;
    }
    return BadIndex;
}
static u32 c_set(Comp *c, u32 i, const void *v) {
    auto *u = (const u32 *)v;
    if (!ours(c) || !v)
        return BadParam;
    switch (i) {
    case 0x02000001: {
        auto *d = (const PortDef *)v;
        if (d->port > 1 || d->size < sizeof(PortDef))
            return BadParam;
        PortDef &o = c->port[d->port];
        if (d->bufsize && d->port == 0)
            o.bufsize = d->bufsize > 64u << 20 ? 64u << 20 : d->bufsize;
        if (d->count >= o.mincount && d->count <= 32)
            o.count = d->count;
        o.rate = d->rate;
        if (d->w && d->h && d->w <= 16384 && d->h <= 16384) {
            c->set_size((int)d->port, d->w, d->h);
            if (!d->port)
                c->set_size(1, d->w, d->h);
        }
        return OK;
    }
    case 0x6fa00002:
        return u[3] == (u[2] ? 4u : 2u) ? OK : BadParam;
    case 0x6fa00004: {
        u32 f = u[3] ? u[3] : u[4];
        if (u[2] == 1) {
            if (f != 24 && f != 25 && f != 35 && f != 36)
                return BadParam;
            c->port[1].color = f;
        }
        return OK;
    }
    case 0x6fa0000a:
        return OK;
    case 0x6fa00010:
        return OK;
    } // low latency: the stream itself says how many pictures have to wait, nothing else is held back

    return BadIndex;
}
static u32 c_ext(Comp *, const char *, u32 *) { return BadIndex; }
static u32 c_state(Comp *c, u32 *s) {
    *s = (u32)c->st;
    return OK;
}
static u32 c_buf(Comp *c, Hdr **o, u32 p, void *app, u32 n, u8 *b) {
    if (!ours(c) || p > 1 || !o)
        return BadParam;
    auto *h = (Hdr *)calloc(1, sizeof(Hdr));
    if (!h)
        return NoRes;
    h->size = sizeof(Hdr);
    h->ver = c->ver;
    h->buf = b;
    h->alloc = n;
    h->app = app;
    h->inport = 0;
    h->outport = 1;
    *o = h;
    pthread_mutex_lock(&c->m);
    c->have[p]++;
    c->port[p].populated = c->have[p] >= c->port[p].count;
    c->wake();
    pthread_mutex_unlock(&c->m);
    return OK;
}
static u32 c_alloc(Comp *c, Hdr **o, u32 p, void *app, u32 n) {
    if (p || n > 64u << 20)
        return BadParam;
    u8 *b = (u8 *)calloc(1, n);
    u32 r = b ? c_buf(c, o, p, app, n, b) : (u32)NoRes;
    if (r)
        free(b);
    else
        (*o)->plat = b;
    return r;
}
static u32 c_free(Comp *c, u32 p, Hdr *h) {
    if (!ours(c) || p > 1 || !h)
        return BadParam;
    free(h->plat);
    free(h);
    pthread_mutex_lock(&c->m);
    if (c->have[p])
        c->have[p]--;
    c->port[p].populated = 0;
    c->wake();
    pthread_mutex_unlock(&c->m);
    return OK;
}
static u32 c_queue(Comp *c, Hdr *h, int p) {
    if (!ours(c) || !h)
        return BadParam;
    if (!p && (h->off > h->alloc || h->filled > h->alloc - h->off))
        return BadParam;
    pthread_mutex_lock(&c->m);
    bool ok = (p ? c->out : c->in).put(h);
    c->wake();
    pthread_mutex_unlock(&c->m);
    return ok ? OK : NoRes;
}
static u32 c_empty(Comp *c, Hdr *h) { return c_queue(c, h, 0); }
static u32 c_fill(Comp *c, Hdr *h) { return c_queue(c, h, 1); }
static u32 c_calls(Comp *c, Calls *k, void *app) {
    c->cb = *k;
    c->app = app;
    return OK;
}
static u32 c_deinit(Comp *) { return OK; }
static u32 c_none(Comp *, u32, void *, u32, void *) { return NotImpl; }
static u32 c_egl(Comp *, Hdr **, u32, void *, void *) { return NotImpl; }
static u32 c_role(Comp *c, u8 *r, u32 i) {
    if (i)
        return NoMore;
    strcpy((char *)r, c->k->role);
    return OK;
}

} // namespace
EXPORT u32 OMX_Init() { return OK; }
EXPORT u32 OMX_Deinit() { return OK; }
EXPORT u32 OMX_ComponentNameEnum(char *n, u32 len, u32 i) {
    if (i >= sizeof kinds / sizeof *kinds)
        return NoMore;
    if (strlen(kinds[i].name) >= len)
        return BadParam;
    strcpy(n, kinds[i].name);
    return OK;
}
EXPORT u32 OMX_GetRolesOfComponent(const char *n, u32 *num, u8 **roles) {
    for (auto &k : kinds)
        if (!strcmp(n, k.name)) {
            if (roles && *num)
                strcpy((char *)roles[0], k.role);
            *num = 1;
            return OK;
        }
    *num = 0;
    return BadName;
}
EXPORT u32 OMX_GetComponentsOfRole(const char *r, u32 *num, u8 **names) {
    for (auto &k : kinds)
        if (!strcmp(r, k.role)) {
            if (names && *num)
                strcpy((char *)names[0], k.name);
            *num = 1;
            return OK;
        }
    *num = 0;
    return OK;
}
EXPORT u32 OMX_SetupTunnel(void *, u32, void *, u32) { return NotImpl; }
EXPORT u32 OMX_GetContentPipe(void **, const char *) { return NotImpl; }
EXPORT u32 OMX_GetHandle(void **out, char *name, void *app, Calls *cb) {
    if (!out || !cb || !name)
        return BadParam;
    const Kind *k = nullptr;
    for (auto &x : kinds)
        if (!strcmp(name, x.name))
            k = &x;
    if (!k) {
        return BadName;
    }
    auto *c = new Comp;
    memset((void *)(Table *)c, 0, sizeof(Table));
    c->k = k;
    c->size = sizeof(Table);
    c->ver = 0x00000101;
    c->app = app;
    c->cb = *cb;
    c->version = c_version;
    c->Table::command = c_command;
    c->getp = c->getc = c_get;
    c->setp = c->setc = c_set;
    c->ext = c_ext;
    c->state = c_state;
    c->tunnel = c_none;
    c->use = c_buf;
    c->alloc = c_alloc;
    c->free_ = c_free;
    c->empty = c_empty;
    c->fill = c_fill;
    c->calls = c_calls;
    c->deinit = c_deinit;
    c->egl = c_egl;
    c->role = c_role;

    for (int p = 0; p < 2; p++) {
        PortDef &d = c->port[p];
        memset((void *)&d, 0, sizeof d);
        d.size = sizeof d;
        d.ver = c->ver;
        d.port = p;
        d.dir = p;
        d.count = p ? 8 : 6;
        d.mincount = p ? 4 : 2;
        d.enabled = 1;
        d.domain = 1;
        d.coding = !p ? k->coding : 0;
        d.color = !p ? 0 : 24;
        c->set_size(p, 1920, 1080);
    }

    c->device = open("/dev/swiftmony/video", 0x80002);
    video::Request req{};
    req.hevc = k->codec;
    if (c->device < 0 || !c->invoke(video::Configure, req) ||
        pthread_create(
            &c->th, nullptr,
            [](void *p) -> void * {
                static_cast<Comp *>(p)->work();
                return nullptr;
            },
            c)) {
        delete c;
        return NoRes;
    }
    *out = static_cast<Table *>(c);
    return OK;
}
EXPORT u32 OMX_FreeHandle(void *h) {
    auto *c = (Comp *)(Table *)h;
    if (!ours(c))
        return BadParam;
    pthread_mutex_lock(&c->m);
    c->stop = true;
    c->wake();
    pthread_mutex_unlock(&c->m);
    pthread_join(c->th, 0);
    c->k = nullptr;
    delete c;
    return OK;
}
