#include "Guest.hpp"
#include "GraphicsABI.hpp"

using GLbitfield = U32;
using GLboolean = U8;
using GLchar = char;
using GLenum = U32;
using GLfloat = float;
using GLint = int;
using GLint64 = long long;
using GLintptr = long;
using GLsizei = int;
using GLsizeiptr = long;
using GLsync = void *;
using GLubyte = U8;
using GLuint = U32;
using GLuint64 = U64;
using gpu::Op;
extern "C" {
int strcmp(const char *, const char *);
struct Damage {
    void *rect;
    int count;
};
int NativeWindowHandleOpt(void *, int, ...);
int NativeWindowRequestBuffer(void *, void **, int *);
int NativeWindowFlushBuffer(void *, void *, int, Damage);
int NativeWindowCancelBuffer(void *, void *);
Buffer *GetBufferHandleFromNative(void *);
int NativeObjectReference(void *);
int NativeObjectUnreference(void *);
}

namespace {
template <class T> U64 pack(T value) { return (U64)value; }
U64 pack(float value) { return __builtin_bit_cast(U32, value); }
int device = -1;
template <typename R = U64, class... T> R send(Op op, T... values) {
    gpu::Request message{op, 0, {pack(values)...}, 0};
    if (device < 0)
        device = open("/dev/swiftmony/gpu", 0x80002);
    // The ARM64 ioctl syscall takes the request pointer directly. Avoid
    // building the libc varargs save area on every GLES command.
    if (device >= 0 && syscall(29, device, gpu::Dispatch, &message) < 0)
        message.result = 0;
    return (R)message.result;
}

// All guest pointers, including buffer maps, stay in guest memory.
struct Mapping {
    void *data;
    long offset, length;
    unsigned access, target;
};
thread_local Mapping maps[10]{};
Mapping *mapping(GLenum target, bool create = false) {
    Mapping *unused = nullptr;
    for (auto &m : maps) {
        if (m.data && m.target == target)
            return &m;
        if (!m.data)
            unused = &m;
    }
    return create ? unused : nullptr;
}
} // namespace
#define INVOKE(type, op, ...) send<type>(op __VA_OPT__(, ) __VA_ARGS__)
#define EXPAND(...) __VA_ARGS__
#define GPU_SCALAR(type, name, params, args)                                                                 \
    EXPORT type name params { return INVOKE(type, Op::name, EXPAND args); }
#define GPU_POINTER GPU_SCALAR
#define GPU_LOCAL(type, name, params, args)
#include "GLES.inc"
#undef GPU_SCALAR
#undef GPU_POINTER
#undef GPU_LOCAL
#undef EXPAND
#undef INVOKE

EXPORT const GLubyte *glGetString(GLenum which) {
    const char *text = which == 0x1f00   ? "Swiftmony"
                       : which == 0x1f01 ? "Apple GPU"
                       : which == 0x1f02 ? "OpenGL ES 3.0 Swiftmony"
                       : which == 0x8b8c ? "OpenGL ES GLSL ES 3.00"
                       : which == 0x1f03
                           ? "GL_OES_EGL_image GL_OES_EGL_image_external GL_OES_EGL_image_external_essl3"
                           : nullptr;
    return (const GLubyte *)text;
}
EXPORT const GLubyte *glGetStringi(GLenum which, GLuint index) {
    static const char *const extensions[] = {"GL_OES_EGL_image", "GL_OES_EGL_image_external",
                                             "GL_OES_EGL_image_external_essl3"};
    return which == 0x1f03 && index < 3 ? (const GLubyte *)extensions[index] : nullptr;
}
EXPORT void *glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    auto m = mapping(target, true);
    if (!m || m->data || offset < 0 || length <= 0 || length > (64 << 20))
        return nullptr;
    auto ptr = calloc(1, length);
    if (!ptr)
        return nullptr;
    if (!send(Op::ReadBuffer, target, offset, length, access, ptr)) {
        free(ptr);
        return nullptr;
    }
    *m = {ptr, offset, length, access, target};
    return ptr;
}
EXPORT void glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length) {
    auto m = mapping(target);
    if (m && (m->access & 2) && offset >= 0 && length > 0 && offset <= m->length - length)
        send(Op::WriteBuffer, target, m->offset + offset, length, (char *)m->data + offset);
}
EXPORT GLboolean glUnmapBuffer(GLenum target) {
    auto m = mapping(target);
    if (!m)
        return 0;
    if (!(m->access & 0x10))
        glFlushMappedBufferRange(target, 0, m->length);
    free(m->data);
    *m = {};
    return 1;
}

namespace {
using Object = void *;
struct Surface {
    void *native;
    int width, height;
    // The host keeps a separate framebuffer for each context and surface.
    // A successful post copies its pixels and leaves the color buffer intact.
    U32 owner;
    bool posted, queried, damage;
    void reset(U32 context) {
        owner = context;
        posted = queried = damage = false;
    }
};
struct Context {
    U32 id;
    int version;
};
struct State {
    Object display;
    Context *context;
    Surface *draw, *read;
    int error;
};
thread_local State state{};
int displayKey, configKey;
constexpr int none = 0x3038;
int attribute(const int *attrs, int key, int fallback) {
    for (int i = 0; attrs && attrs[i] != none && i < 256; i += 2)
        if (attrs[i] == key)
            return attrs[i + 1];
    return fallback;
}
void sizeOf(Surface *s) {
    if (!s || !s->native)
        return;
    int w = 0, h = 0;
    if (!NativeWindowHandleOpt(s->native, 1, &h, &w) && w > 0 && h > 0) {
        if (s->width != w || s->height != h)
            s->reset(0);
        s->width = w;
        s->height = h;
    }
}
} // namespace
EXPORT Object eglGetDisplay(Object) { return &displayKey; }
EXPORT int eglInitialize(Object display, int *major, int *minor) {
    if (!display)
        return 0;
    if (major)
        *major = 1;
    if (minor)
        *minor = 4;
    return 1;
}
EXPORT int eglTerminate(Object) { return 1; }
EXPORT int eglGetError() {
    auto e = state.error;
    state.error = 0;
    return e ? e : 0x3000;
}
EXPORT int eglChooseConfig(Object, const int *, Object *result, int count, int *size) {
    if (result && count > 0)
        *result = &configKey;
    if (size)
        *size = 1;
    return 1;
}
EXPORT int eglGetConfigs(Object d, Object *result, int count, int *size) {
    return eglChooseConfig(d, nullptr, result, count, size);
}
EXPORT int eglGetConfigAttrib(Object, Object, int key, int *v) {
    if (!v)
        return 0;
    switch (key) {
    case 0x3020:
        *v = 32;
        break;
    case 0x3021:
    case 0x3022:
    case 0x3023:
    case 0x3024:
    case 0x3026:
        *v = 8;
        break;
    case 0x3025:
        *v = 24;
        break;
    case 0x3027:
    case 0x3034:
        *v = none;
        break;
    case 0x3028:
    case 0x302d:
    case 0x303c:
        *v = 1;
        break;
    case 0x3029:
    case 0x302c:
        *v = 8192;
        break;
    case 0x302b:
        *v = 8192 * 8192;
        break;
    case 0x302e:
        *v = 12;
        break;
    case 0x3033:
        *v = 5;
        break;
    case 0x303f:
        *v = 0x308e;
        break;
    case 0x3040:
    case 0x3042:
        *v = 0x44;
        break;
    default:
        *v = 0;
    }
    return 1;
}
EXPORT const char *eglQueryString(Object, int key) {
    switch (key) {
    case 0x3053:
        return "Swiftmony";
    case 0x3054:
        return "1.4 Swiftmony";
    case 0x3055:
        return "EGL_KHR_create_context EGL_KHR_surfaceless_context EGL_KHR_image_base EGL_KHR_fence_sync "
               "EGL_KHR_wait_sync EGL_KHR_partial_update EGL_KHR_swap_buffers_with_damage EGL_EXT_buffer_age";
    case 0x308d:
        return "OpenGL_ES";
    default:
        return nullptr;
    }
}
EXPORT int eglBindAPI(U32 api) { return api == 0x30a0; }
EXPORT U32 eglQueryAPI() { return 0x30a0; }
EXPORT Context *eglCreateContext(Object, Object, Context *share, const int *attrs) {
    U32 id = send<U32>(Op::CreateContext, share ? share->id : 0u);
    if (!id) {
        state.error = 0x3003;
        return nullptr;
    }
    auto context = (Context *)calloc(1, sizeof(Context));
    if (context)
        *context = {id, attribute(attrs, 0x3098, 2)};
    return context;
}
EXPORT int eglDestroyContext(Object, Context *ctx) {
    if (!ctx)
        return 0;
    if (state.context == ctx)
        state.context = nullptr;
    send(Op::ReleaseContext, ctx->id);
    free(ctx);
    return 1;
}
EXPORT Surface *eglCreatePbufferSurface(Object, Object, const int *attrs) {
    auto s = (Surface *)calloc(1, sizeof(Surface));
    if (s) {
        s->width = attribute(attrs, 0x3057, 1);
        s->height = attribute(attrs, 0x3056, 1);
    }
    return s;
}
EXPORT Surface *eglCreateWindowSurface(Object d, Object config, Object window, const int *) {
    if (!window)
        return nullptr;
    auto s = eglCreatePbufferSurface(d, config, nullptr);
    if (!s)
        return nullptr;
    s->native = window;
    NativeObjectReference(window);
    NativeWindowHandleOpt(window, 3, 12);
    sizeOf(s);
    return s;
}
EXPORT int eglDestroySurface(Object, Surface *s) {
    if (!s)
        return 0;
    if (state.draw == s)
        state.draw = nullptr;
    if (state.read == s)
        state.read = nullptr;
    if (s->native)
        NativeObjectUnreference(s->native);
    send(Op::ReleaseSurface, s);
    free(s);
    return 1;
}
EXPORT int eglMakeCurrent(Object display, Surface *draw, Surface *read, Context *ctx) {
    sizeOf(draw);
    if (!send(Op::MakeCurrent, ctx ? ctx->id : 0u, draw, draw ? draw->width : 1, draw ? draw->height : 1)) {
        state.error = 0x3009;
        return 0;
    }
    if (ctx && draw && draw->owner != ctx->id)
        draw->reset(ctx->id);
    state = {ctx ? display : nullptr, ctx, draw, read, 0};
    return 1;
}
EXPORT int eglReleaseThread() { return eglMakeCurrent(nullptr, nullptr, nullptr, nullptr); }
EXPORT Object eglGetCurrentDisplay() { return state.display; }
EXPORT Object eglGetCurrentContext() { return state.context; }
EXPORT Object eglGetCurrentSurface(int which) { return which == 0x3059 ? state.draw : state.read; }
EXPORT int eglQueryContext(Object, Context *c, int key, int *value) {
    if (!value || !c)
        return 0;
    *value = key == 0x3098 ? c->version : key == 0x3097 ? 0x30a0 : key == 0x3086 ? 0x3084 : 1;
    return 1;
}
EXPORT int eglQuerySurface(Object, Surface *s, int key, int *v) {
    if (!v || !s)
        return 0;
    sizeOf(s);
    if (key == 0x313d) { // EGL_BUFFER_AGE_EXT / EGL_BUFFER_AGE_KHR
        if (!state.context || state.draw != s) {
            state.error = 0x300d; // EGL_BAD_SURFACE
            return 0;
        }
        s->queried = true;
        *v = s->posted && s->owner == state.context->id ? 1 : 0;
        return 1;
    }
    *v = key == 0x3057   ? s->width
         : key == 0x3056 ? s->height
         : key == 0x3093 ? 0x3095
         : key == 0x3086 ? 0x3084
                         : 0;
    return 1;
}
EXPORT int eglSwapBuffers(Object, Surface *s) {
    if (!s)
        return 0;
    if (!s->native) {
        glFlush();
        return 1;
    }
    s->posted = false;
    void *buffer = nullptr;
    int fence = -1;
    if (NativeWindowRequestBuffer(s->native, &buffer, &fence) || !buffer) {
        state.error = 0x300b;
        return 0;
    }
    if (fence >= 0)
        close(fence);
    auto handle = GetBufferHandleFromNative(buffer);
    if (!handle || !send(Op::Swap, s, &handle->image)) {
        NativeWindowCancelBuffer(s->native, buffer);
        return 0;
    }
    bool ok = !NativeWindowFlushBuffer(s->native, buffer, -1, {nullptr, 0});
    if (ok) {
        s->posted = state.draw == s && state.context && s->owner == state.context->id;
        s->queried = s->damage = false;
    }
    sizeOf(s);
    return ok;
}
EXPORT int eglSwapBuffersWithDamageKHR(Object d, Surface *s, const int *, int) {
    return eglSwapBuffers(d, s);
}
EXPORT int eglSetDamageRegionKHR(Object, Surface *s, const int *, int) {
    if (!s || !s->native || s != state.draw || !state.context) {
        state.error = 0x3009; // EGL_BAD_MATCH
        return 0;
    }
    if (!s->queried || s->damage) {
        state.error = 0x3002; // EGL_BAD_ACCESS
        return 0;
    }
    // Retaining the full framebuffer preserves every pixel outside the region.
    s->damage = true;
    return 1;
}
EXPORT int eglSurfaceAttrib(Object, Surface *, int, int) { return 1; }
EXPORT int eglSwapInterval(Object, int n) { return n >= 0 && n <= 1; }
EXPORT int eglWaitClient() {
    glFinish();
    return 1;
}
EXPORT int eglWaitGL() { return eglWaitClient(); }
EXPORT int eglWaitNative(int) { return eglWaitClient(); }
EXPORT int eglBindTexImage(Object, Surface *, int) { return 0; }
EXPORT int eglReleaseTexImage(Object, Surface *, int) { return 0; }
EXPORT int eglCopyBuffers(Object, Surface *, Object) { return 0; }
EXPORT Object eglCreatePixmapSurface(Object, Object, Object, const int *) { return nullptr; }
EXPORT Object eglCreatePbufferFromClientBuffer(Object, int, Object, Object, const int *) { return nullptr; }
EXPORT Object eglCreateSyncKHR(Object, int type, const int *) {
    if (type != 0x30f9)
        return nullptr;
    glFinish();
    return calloc(1, 1);
}
EXPORT int eglClientWaitSyncKHR(Object, Object sync, int, U64) { return sync ? 0x30f6 : 0; }
EXPORT int eglWaitSyncKHR(Object, Object sync, int) { return sync != nullptr; }
EXPORT int eglGetSyncAttribKHR(Object, Object sync, int key, int *v) {
    if (!sync || !v)
        return 0;
    *v = key == 0x30f1 ? 0x30f2 : key == 0x30f7 ? 0x30f9 : 0x30f0;
    return 1;
}
EXPORT int eglDestroySyncKHR(Object, Object sync) {
    free(sync);
    return 1;
}
EXPORT Image *eglCreateImageKHR(Object, Context *, U32 target, Object client, const int *) {
    constexpr U32 nativeOHOS = 0x34e1, nativeAndroid = 0x3140;
    if (!client || (target != nativeOHOS && target != nativeAndroid)) {
        state.error = 0x300c;
        return nullptr;
    }
    auto buffer = GetBufferHandleFromNative(client);
    if (!buffer || buffer->image.fd < 0) {
        state.error = 0x300c;
        return nullptr;
    }
    auto image = (Image *)calloc(1, sizeof(Image));
    if (!image) {
        state.error = 0x3003;
        return nullptr;
    }
    *image = buffer->image;
    image->fd = dup(image->fd);
    if (image->fd < 0) {
        free(image);
        state.error = 0x3003;
        return nullptr;
    }
    return image;
}
EXPORT int eglDestroyImageKHR(Object, Image *image) {
    if (!image)
        return 0;
    close(image->fd);
    free(image);
    return 1;
}
EXPORT void glEGLImageTargetTexture2DOES(U32 target, Image *image) {
    if (image)
        send(Op::ImportImage, target, image);
}
EXPORT void *eglGetProcAddress(const char *name) {
    if (!name)
        return nullptr;
    struct Entry {
        const char *name;
        void *address;
    };
#define ENTRY(n) {#n, (void *)&n},
#define GPU_SCALAR(type, n, params, args) ENTRY(n)
#define GPU_LOCAL GPU_SCALAR
#define GPU_POINTER GPU_SCALAR
    static const Entry entries[] = {
#include "GLES.inc"
        ENTRY(glEGLImageTargetTexture2DOES) ENTRY(eglSwapBuffersWithDamageKHR) ENTRY(eglSetDamageRegionKHR)
            ENTRY(eglCreateImageKHR) ENTRY(eglDestroyImageKHR) ENTRY(eglCreateSyncKHR)
                ENTRY(eglDestroySyncKHR) ENTRY(eglClientWaitSyncKHR) ENTRY(eglWaitSyncKHR)
                    ENTRY(eglGetSyncAttribKHR) ENTRY(eglGetDisplay) ENTRY(eglInitialize) ENTRY(eglMakeCurrent)
                        ENTRY(eglSwapBuffers) ENTRY(eglQueryString) ENTRY(eglGetCurrentContext)
                            ENTRY(eglGetCurrentSurface) ENTRY(eglGetError) ENTRY(eglGetProcAddress)};
    for (auto &item : entries)
        if (!strcmp(name, item.name))
            return item.address;
    return nullptr;
}
