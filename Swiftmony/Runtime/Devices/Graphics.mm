// Offscreen rendering only. The app presents the composer's RGBA output through Core Animation.
#include "../Kernel/Process.hpp"
#include "Display.hpp"
#include "PixelFormat.hpp"
#include "../../../Drivers/GraphicsABI.hpp"
#include <bit>
#include <type_traits>
#include <utility>
#include <CommonCrypto/CommonDigest.h>
#include <TargetConditionals.h>
#define GL_SILENCE_DEPRECATION
#define GLES_SILENCE_DEPRECATION
#if TARGET_OS_OSX
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <OpenGL/gl3ext.h>
#elif defined(SWIFTMONY_ANGLE)
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#else
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES3/gl.h>
#endif

namespace {
using gpu::Op;
using panel::Image;
using Word = panel::U64;
constexpr int limit = 64 << 20;
constexpr GLenum externalTarget = 0x8d65, externalBinding = 0x8d67;

struct Surface {
    GLuint fbo = 0, color = 0, stencil = 0;
    int width = 0, height = 0;
    void release() {
        if (!fbo)
            return;
        glDeleteFramebuffers(1, &fbo);
        glDeleteRenderbuffers(1, &color);
        glDeleteRenderbuffers(1, &stencil);
        fbo = 0;
    }
    bool resize(int w, int h) {
        if (w < 1 || h < 1 || w > 8192 || h > 8192)
            return false;
        if (fbo && width == w && height == h)
            return true;
        release();
        GLint old;
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &old);
        glGenFramebuffers(1, &fbo);
        glGenRenderbuffers(1, &color);
        glGenRenderbuffers(1, &stencil);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glBindRenderbuffer(GL_RENDERBUFFER, color);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
        glBindRenderbuffer(GL_RENDERBUFFER, stencil);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, stencil);
        glBindRenderbuffer(GL_RENDERBUFFER, old);
        width = w;
        height = h;
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
};

// EGL images keep their buffer alive independently of the guest's descriptor.
// RenderService caches the GL texture name when reusing a surface buffer.
struct ImportedImage {
    Image image;
    std::shared_ptr<Storage> storage;
    u64 lastUpload = 0;
};
struct ImageGroup {
    std::map<GLuint, ImportedImage> textures;
#if defined(SWIFTMONY_ANGLE)
    std::set<GLuint> binaryHints;
#endif
    u64 frame = 1;
};
#if defined(SWIFTMONY_ANGLE)
// ANGLE supplies 16-byte keys that include backend and program information.
// Use bounded slots and match the whole key before returning an entry.
using BlobSize = khronos_ssize_t;
constexpr BlobSize keySize = 16, maxBlob = 32 << 10;
struct CacheSlot {
    NSURL *url;
    NSData *entry;
};
CacheSlot cacheSlot(const void *key) {
    static NSURL *root = [] {
        auto manager = NSFileManager.defaultManager;
        auto caches = [manager URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
        auto url = [caches URLByAppendingPathComponent:@"Swiftmony-ANGLE" isDirectory:YES];
        return [manager createDirectoryAtURL:url withIntermediateDirectories:YES attributes:nil error:nil] ?
               url : (NSURL *)nil;
    }();
    // Preserve the original location and use two other parts of the key
    // before evicting a program with the same 12-bit prefix.
    u16 choices[3];
    memcpy(choices, key, sizeof choices);
    NSURL *url = nil;
    for (auto slot : choices) {
        auto name = [NSString stringWithFormat:@"%03x", unsigned(slot & 4095)];
        url = [root URLByAppendingPathComponent:name];
        auto entry = url ? [NSData dataWithContentsOfURL:url] : nil;
        if (entry.length < keySize)
            return {url, nil};
        if (!memcmp(key, entry.bytes, keySize))
            return {url, entry};
    }
    return {url, nil};
}

void saveBlob(const void *key, BlobSize length, const void *data, BlobSize size) {
    if (length != keySize || size <= 0 || size > maxBlob)
        return;
    @autoreleasepool {
        auto url = cacheSlot(key).url;
        if (!url)
            return;
        auto entry = [NSMutableData dataWithBytes:key length:keySize];
        [entry appendBytes:data length:(NSUInteger)size];
        [entry writeToURL:url atomically:YES];
    }
}

BlobSize readBlob(const void *key, BlobSize length, void *data, BlobSize capacity) {
    if (length != keySize)
        return 0;
    @autoreleasepool {
        auto entry = cacheSlot(key).entry;
        auto size = (BlobSize)entry.length - keySize;
        if (size <= 0 || size > maxBlob)
            return 0;
        if (capacity >= size && data)
            memcpy(data, (const u8 *)entry.bytes + keySize, (size_t)size);
        return size;
    }
}

// The simulator's GLES implementation uses a software rasterizer. ANGLE
// exposes the same GLES 3 commands on a shared Metal display.
struct MetalDisplay {
    EGLDisplay handle = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    static MetalDisplay &shared() {
        static MetalDisplay gpu;
        return gpu;
    }
    MetalDisplay() {
        constexpr EGLenum platformAngle = 0x3202;
        constexpr EGLAttrib platformType = 0x3203, typeMetal = 0x3489;
        constexpr EGLAttrib backend[] = {platformType, typeMetal, EGL_NONE};
        auto d = eglGetPlatformDisplay(platformAngle, nullptr, backend);
        if (!d || !eglInitialize(d, nullptr, nullptr))
            return;
        handle = d;
        auto extensions = eglQueryString(d, EGL_EXTENSIONS);
        if (extensions && strstr(extensions, "EGL_ANDROID_blob_cache")) {
            using Install = void (*)(EGLDisplay, decltype(&saveBlob), decltype(&readBlob));
            if (auto install = (Install)eglGetProcAddress("eglSetBlobCacheFuncsANDROID"))
                install(d, saveBlob, readBlob);
        }
        constexpr EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
        EGLint count;
        if (!eglChooseConfig(d, attrs, &config, 1, &count) || !count)
            config = nullptr;
    }
    ~MetalDisplay() {
        if (handle)
            eglTerminate(handle);
    }
};
#endif

// Program binaries contain driver-private data. Only reload bytes exported
// by this process, including programs shared across its graphics contexts.
using ProgramDigest = std::array<u8, CC_SHA256_DIGEST_LENGTH>;
using Programs = std::set<std::pair<GLenum, ProgramDigest>>;
ProgramDigest programDigest(const File::Bytes &binary) {
    ProgramDigest digest;
    CC_SHA256(binary.data(), (CC_LONG)binary.size(), digest.data());
    return digest;
}

struct Context {
#if TARGET_OS_OSX
    CGLContextObj native = nullptr;
    GLuint defaultVAO = 0;
    bool create(Context *shared) {
        CGLPixelFormatAttribute attrs[] = {kCGLPFAOpenGLProfile,
                                           (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
                                           (CGLPixelFormatAttribute)0};
        CGLPixelFormatObj format = nullptr;
        GLint count = 0;
        if (CGLChoosePixelFormat(attrs, &format, &count) != kCGLNoError || !format)
            return false;
        auto ret = CGLCreateContext(format, shared ? shared->native : nullptr, &native);
        CGLReleasePixelFormat(format);
        if (ret != kCGLNoError || !activate())
            return false;
        glGenVertexArrays(1, &defaultVAO);
        glBindVertexArray(defaultVAO);
        return true;
    }
    auto activeContext() { return CGLGetCurrentContext(); }
    bool makeCurrent(CGLContextObj context) { return CGLSetCurrentContext(context) == kCGLNoError; }
#elif defined(SWIFTMONY_ANGLE)
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext native = EGL_NO_CONTEXT;
    bool create(Context *shared) {
        auto &gpu = MetalDisplay::shared();
        if (!gpu.config)
            return false;
        display = gpu.handle;
        constexpr EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        native = eglCreateContext(display, gpu.config, shared ? shared->native : EGL_NO_CONTEXT, attrs);
        return activate();
    }
    auto activeContext() { return eglGetCurrentContext(); }
    bool makeCurrent(EGLContext context) {
        return eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
    }
#else
    EAGLContext *native = nil;
    bool create(Context *shared) {
        native = shared ? [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3
                                                sharegroup:shared->native.sharegroup]
                        : [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];
        return activate();
    }
    auto activeContext() { return [EAGLContext currentContext]; }
    bool makeCurrent(EAGLContext *context) { return [EAGLContext setCurrentContext:context]; }
#endif
    bool activate() { return native && (activeContext() == native || makeCurrent(native)); }
    GLuint pack = 0;
    size_t packSize = 0;
    GLsync fence = nullptr;
    std::weak_ptr<Storage> pendingFrame;
    void finishFrame() {
        if (auto storage = pendingFrame.lock())
            storage->bytes.finishWrite();
        // The guest may have closed an unread buffer.
        if (fence && activate())
            glDeleteSync(std::exchange(fence, nullptr));
    }
    bool readPack(u8 *dest, Image image, int w, int h);
    std::map<u64, Surface> surfaces;
    std::shared_ptr<ImageGroup> images;
    struct TextureUnit {
        GLuint regular = 0, external = 0;
        bool sampleExternal = false;
    };
    std::map<GLenum, TextureUnit> textureUnits;
    bool dirtyImages = false;
    u64 current = 0;
    GLuint nextSync = 1;
    std::map<GLuint, GLsync> syncs;
    GLenum error = 0;
    ~Context() {
        finishFrame();
        if (!activate()) {
#if defined(SWIFTMONY_ANGLE)
            if (native)
                eglDestroyContext(display, native);
#endif
            return;
        }
        for (auto &[_, s] : surfaces)
            s.release();
        for (auto &[_, sync] : syncs)
            glDeleteSync(sync);
        if (pack)
            glDeleteBuffers(1, &pack);
#if TARGET_OS_OSX
        CGLSetCurrentContext(nullptr);
        CGLReleaseContext(native);
#elif defined(SWIFTMONY_ANGLE)
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(display, native);
#else
        [EAGLContext setCurrentContext:nil];
#endif
    }
    u64 reject(GLenum value = GL_INVALID_OPERATION) {
        if (!error)
            error = value;
        return 0;
    }
    bool bind(u64 surface, int w, int h) {
        if (!activate())
            return false;
        auto &s = surfaces[surface];
        bool fresh = !s.fbo;
        if (!s.resize(w, h))
            return false;
        current = surface;
        glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
        if (fresh) {
            glViewport(0, 0, w, h);
            glScissor(0, 0, w, h);
        }
        return true;
    }
    u64 execute(Process &p, Op op, const Word *a, Programs &programs);
    bool swap(Process &p, u64 surface, Image image);
    bool import(Process &p, GLenum target, Image image);
    void bindTexture(GLenum target, GLuint id);
    void refreshImages();
};

template <class T> T decode(Word value) {
    if constexpr (std::is_same_v<T, float>)
        return std::bit_cast<float>((u32)value);
    else
        return (T)value;
}
template <class R, class... T> u64 scalar(R (*function)(T...), const Word *values) {
    return [&]<size_t... I>(std::index_sequence<I...>) -> u64 {
        if constexpr (std::is_void_v<R>) {
            function(decode<T>(values[I])...);
            return 0;
        } else
            return function(decode<T>(values[I])...);
    }(std::index_sequence_for<T...>{});
}

GLint integer(GLenum key) {
    GLint value = 0;
    glGetIntegerv(key, &value);
    return value;
}

// Window buffers can have a padded stride. Keep row alignment local to the transfer.
struct PixelState {
    bool pack;
    GLenum buffer;
    GLint pbo, alignment, stride, rows, pixels;
    explicit PixelState(bool packing)
        : pack(packing), buffer(packing ? GL_PIXEL_PACK_BUFFER : GL_PIXEL_UNPACK_BUFFER) {
        pbo = integer(pack ? GL_PIXEL_PACK_BUFFER_BINDING : GL_PIXEL_UNPACK_BUFFER_BINDING);
        alignment = integer(pack ? GL_PACK_ALIGNMENT : GL_UNPACK_ALIGNMENT);
        stride = integer(pack ? GL_PACK_ROW_LENGTH : GL_UNPACK_ROW_LENGTH);
        rows = integer(pack ? GL_PACK_SKIP_ROWS : GL_UNPACK_SKIP_ROWS);
        pixels = integer(pack ? GL_PACK_SKIP_PIXELS : GL_UNPACK_SKIP_PIXELS);
        set(0, 1, 0, 0, 0);
    }
    void set(GLint b, GLint align, GLint width, GLint y, GLint x) {
        glBindBuffer(buffer, b);
        glPixelStorei(pack ? GL_PACK_ALIGNMENT : GL_UNPACK_ALIGNMENT, align);
        glPixelStorei(pack ? GL_PACK_ROW_LENGTH : GL_UNPACK_ROW_LENGTH, width);
        glPixelStorei(pack ? GL_PACK_SKIP_ROWS : GL_UNPACK_SKIP_ROWS, y);
        glPixelStorei(pack ? GL_PACK_SKIP_PIXELS : GL_UNPACK_SKIP_PIXELS, x);
    }
    ~PixelState() { set(pbo, alignment, stride, rows, pixels); }
};
void copyPixels(u8 *dest, Image image, int w, int h, const panel::Color *pixels) {
    int stride = panel::pixelSize(image.format);
    for (int y = 0; y < h; ++y) {
        auto row = dest + size_t(y) * image.stride;
        auto src = pixels + size_t(h - y - 1) * w;
        if (image.format == 11 || image.format == 12)
            memcpy(row, src, w * 4);
        else
            for (int x = 0; x < w; ++x)
                panel::encodePixel(row + x * stride, image.format, src[x]);
    }
}

bool Context::readPack(u8 *dest, Image image, int w, int h) {
    auto previous = activeContext();
    if (!activate())
        return false;
    auto binding = GLuint(integer(GL_PIXEL_PACK_BUFFER_BINDING));
    if (binding != pack)
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pack);
    size_t bytes = size_t(w) * h * sizeof(panel::Color);
    auto pixels = static_cast<const panel::Color *>(
        glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT));
    bool success = false;
    if (pixels) {
        copyPixels(dest, image, w, h, pixels);
        success = glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    }
    if (binding != pack)
        glBindBuffer(GL_PIXEL_PACK_BUFFER, binding);
    if (previous != native && !makeCurrent(previous))
        return false;
    return success;
}

bool Context::swap(Process &p, u64 surface, Image image) {
    auto target = p.table->get(image.fd);
    auto it = surfaces.find(surface);
    if (!target || !target->writable() || (target->bytes->seals & 24) || it == surfaces.end())
        return false;
    auto &storage = *target->bytes;
    auto dest = storage.bytes.data();
    panel::Pixels output;
    if (!dest || !output.attach(image, dest, storage.length) || !output.pixelBytes)
        return false;
    auto &s = it->second;
    int w = std::min(s.width, image.width), h = std::min(s.height, image.height);
    if (!w || !h)
        return false;
    GLint old = integer(GL_READ_FRAMEBUFFER_BINDING);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s.fbo);
    PixelState packing(true);
    finishFrame();
    if (!pack)
        glGenBuffers(1, &pack);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pack);
    size_t bytes = size_t(w) * h * sizeof(panel::Color);
    if (bytes > packSize) {
        glBufferData(GL_PIXEL_PACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
        packSize = bytes;
    }
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, old);
    // Let the guest queue its buffer while the GPU finishes rendering. Mapped
    // aliases may already hold a direct pointer, so always copy those now.
    if (target->file.path == "memfd:display" && storage.mappings.empty()) {
        fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
        pendingFrame = target->bytes;
        storage.bytes.deferWrite([this, dest, image, w, h] {
            pendingFrame.reset();
            if (!readPack(dest, image, w, h))
                reject();
        }, [this] {
            // A context change or failed fence falls back to the blocking map.
            return !fence || activeContext() != native ||
                   glClientWaitSync(fence, 0, 0) != GL_TIMEOUT_EXPIRED;
        });
    } else if (!readPack(dest, image, w, h))
        return false;
    p.group->submitsFrames = true;
    ++images->frame;
    dirtyImages = !images->textures.empty();
    return true;
}

bool upload(const ImportedImage &buffer, bool initial) {
    auto image = buffer.image;
    panel::Pixels source;
    auto pixels = buffer.storage->bytes.data();
    if (!source.attach(image, pixels, buffer.storage->length) || u64(image.width) * image.height > limit / 4)
        return false;
    PixelState unpacking(false);
    std::unique_ptr<panel::Color[]> converted;
    if (image.format == 12 && !(image.stride % 4)) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, image.stride / 4);
    } else {
        converted = std::make_unique_for_overwrite<panel::Color[]>(size_t(image.width) * image.height);
        source.copyRGBA(converted.get());
        pixels = reinterpret_cast<u8 *>(converted.get());
    }
    if (initial)
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, image.width, image.height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     pixels);
    else
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, image.width, image.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    return true;
}

void Context::bindTexture(GLenum target, GLuint id) {
    if (target != externalTarget && target != GL_TEXTURE_2D) {
        glBindTexture(target, id);
        return;
    }
    auto &unit = textureUnits[integer(GL_ACTIVE_TEXTURE)];
    bool ext = target == externalTarget;
    (ext ? unit.external : unit.regular) = id;
    unit.sampleExternal = ext ? id != 0 : !id && unit.external;
    if (unit.sampleExternal)
        dirtyImages = true;
    glBindTexture(GL_TEXTURE_2D, unit.sampleExternal ? unit.external : unit.regular);
}

bool Context::import(Process &p, GLenum target, Image image) {
    auto handle = p.table->get(image.fd);
    if (!handle || !handle->bytes || !handle->bytes->available)
        return false;
    ImportedImage buffer{image, handle->bytes, images->frame};
    if (target == GL_TEXTURE_2D)
        return upload(buffer, true);
    if (target != externalTarget)
        return false;
    auto id = textureUnits[integer(GL_ACTIVE_TEXTURE)].external;
    if (!id || !upload(buffer, true))
        return false;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    images->textures.insert_or_assign(id, std::move(buffer));
    return true;
}

void Context::refreshImages() {
    if (!dirtyImages)
        return;
    dirtyImages = false;
    auto currentUnit = integer(GL_ACTIVE_TEXTURE);
    for (auto &[slot, unit] : textureUnits) {
        if (!unit.sampleExternal)
            continue;
        auto it = images->textures.find(unit.external);
        if (it == images->textures.end() || it->second.lastUpload == images->frame)
            continue;
        glActiveTexture(slot);
        if (upload(it->second, false))
            it->second.lastUpload = images->frame;
    }
    glActiveTexture(currentUnit);
}

// The host receives ordinary RGBA textures, including YUV converted above.
// Keep line numbers stable when translating external-sampler declarations.
void translateExternalSamplers(std::string &source) {
    for (size_t i = 0; (i = source.find("#extension", i)) != source.npos;) {
        auto end = source.find('\n', i);
        if (end == source.npos)
            end = source.size();
        if (std::string_view(source).substr(i, end - i).find("GL_OES_EGL_image_external") != source.npos)
            std::fill(source.begin() + i, source.begin() + end, ' ');
        i = end;
    }
    for (size_t i = 0; (i = source.find("samplerExternalOES", i)) != source.npos;)
        source.replace(i, sizeof("samplerExternalOES") - 1, "sampler2D");
}

// A transfer never hands a guest address to GL as a host pointer. GL buffer offsets
// are used only while the corresponding buffer is bound.
File::Bytes input(Process &p, u64 address, u64 length) {
    if (length > limit)
        throw std::out_of_range("graphics buffer");
    File::Bytes bytes(length);
    if (length && !p.transfer(address, bytes.data(), length, false, Read))
        throw std::out_of_range("graphics input");
    return bytes;
}
#if defined(SWIFTMONY_ANGLE)
// Metal can transfer RGBA8 directly to a pack buffer. Seed the
// transfer with the guest contents so clipped rows keep their old bytes.
static bool readRGBA(GLint x, GLint y, GLsizei w, GLsizei h, File::Bytes &bytes) {
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    if (!buffer)
        return false;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
    glBufferData(GL_PIXEL_PACK_BUFFER, bytes.size(), bytes.data(), GL_STREAM_READ);
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    auto pixels = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes.size(), GL_MAP_READ_BIT);
    bool copied = false;
    if (pixels) {
        memcpy(bytes.data(), pixels, bytes.size());
        copied = glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    }
    // The caller only enters with the guest pack buffer unbound.
    glDeleteBuffers(1, &buffer);
    return copied;
}
#endif
int components(GLenum what) {
    switch (what) {
    case GL_COLOR_CLEAR_VALUE:
    case GL_COLOR_WRITEMASK:
    case GL_VIEWPORT:
    case GL_BLEND_COLOR:
    case GL_SCISSOR_BOX:
    case GL_CURRENT_VERTEX_ATTRIB:
        return 4;
    case GL_MAX_VIEWPORT_DIMS:
    case GL_ALIASED_LINE_WIDTH_RANGE:
    case 0x846d:
    case GL_DEPTH_RANGE:
        return 2;
    case GL_COMPRESSED_TEXTURE_FORMATS:
        return integer(GL_NUM_COMPRESSED_TEXTURE_FORMATS);
    case GL_PROGRAM_BINARY_FORMATS:
        return integer(GL_NUM_PROGRAM_BINARY_FORMATS);
    default:
        return 1;
    }
}
u64 Context::execute(Process &p, Op op, const Word *a, Programs &programs) {
    auto output = [&]<typename T>(int index, const T &value) {
        if (a[index])
            p.put(a[index], &value, sizeof value);
    };
    auto write = [&](int index, const void *base, size_t size) {
        if (a[index] && size)
            p.put(a[index], base, size);
    };
    GLint i = 0;
    GLsizei n = 0;
    auto first = (GLenum)a[0], second = (GLenum)a[1];
#if defined(SWIFTMONY_ANGLE)
    // ANGLE skips its disk cache when the client requests a binary. Keep
    // this hint on the shared program while supporting both retrieval paths.
    if (op == Op::glProgramParameteri && second == GL_PROGRAM_BINARY_RETRIEVABLE_HINT &&
        a[2] <= GL_TRUE && glIsProgram(first)) {
        if (a[2])
            images->binaryHints.insert(first);
        else
            images->binaryHints.erase(first);
        return 0;
    }
    if (op == Op::glDeleteProgram)
        images->binaryHints.erase(first);
    if (op == Op::glGetProgramiv && second == GL_PROGRAM_BINARY_RETRIEVABLE_HINT && glIsProgram(first)) {
        output(2, (GLint)images->binaryHints.contains(first));
        return 0;
    }
#endif
    if (first == externalTarget &&
        (op == Op::glTexParameteri || op == Op::glTexParameterf || op == Op::glTexParameteriv ||
         op == Op::glTexParameterfv || op == Op::glGetTexParameteriv || op == Op::glGetTexParameterfv))
        first = GL_TEXTURE_2D;
#if TARGET_OS_OSX
    // GLES has a default vertex array. The desktop core profile requires an
    // explicitly bound object even for glBindVertexArray(0).
    if (op == Op::glBindVertexArray && !first) {
        glBindVertexArray(defaultVAO);
        return 0;
    }
    if (op == Op::glGetIntegerv && first == GL_VERTEX_ARRAY_BINDING) {
        GLint vao = integer(first);
        output(1, GLuint(vao) == defaultVAO ? 0 : vao);
        return 0;
    }
#endif
    std::array<GLint, 512> values{};
    auto count = std::clamp(components(first), 0, (int)values.size());
    switch (op) {
#define GPU_SCALAR(type, name, params, args)                                                                 \
    case Op::name:                                                                                           \
        return scalar(&name, a);
#define GPU_POINTER(type, name, params, args)
#define GPU_LOCAL GPU_POINTER
#include "../../../Drivers/GLES.inc"
#undef GPU_SCALAR
#undef GPU_POINTER
#undef GPU_LOCAL
    case Op::glGetError:
        if (error)
            return std::exchange(error, 0);
        return glGetError();
    case Op::glGetIntegerv:
        if (first == GL_NUM_EXTENSIONS)
            values[0] = 3;
        else if (first == externalBinding)
            values[0] = textureUnits[integer(GL_ACTIVE_TEXTURE)].external;
        else if (first == GL_TEXTURE_BINDING_2D)
            values[0] = textureUnits[integer(GL_ACTIVE_TEXTURE)].regular;
        else if (first == GL_MAJOR_VERSION)
            values[0] = 3;
        else if (first == GL_MINOR_VERSION)
            values[0] = 0;
        else if (first == GL_READ_FRAMEBUFFER_BINDING || first == GL_DRAW_FRAMEBUFFER_BINDING) {
            auto fbo = integer(first);
            values[0] = (GLuint)fbo == surfaces[current].fbo ? 0 : fbo;
        } else
            glGetIntegerv(first, values.data());
        write(1, values.data(), count * 4);
        break;
    case Op::glGetFloatv: {
        GLfloat data[512]{};
        glGetFloatv(first, data);
        write(1, data, count * 4);
        break;
    }
    case Op::glGetBooleanv: {
        GLboolean data[512]{};
        glGetBooleanv(first, data);
        write(1, data, count);
        break;
    }
    case Op::glGetInteger64v: {
        GLint64 data[512]{};
        glGetInteger64v(first, data);
        write(1, data, count * 8);
        break;
    }
    case Op::glGetIntegeri_v:
        glGetIntegeri_v(first, second, values.data());
        write(2, values.data(), count * 4);
        break;
    case Op::glGetBufferParameteriv:
        glGetBufferParameteriv(first, second, &i);
        output(2, i);
        break;
    case Op::glGetProgramiv:
        glGetProgramiv(first, second, values.data());
        output(2, values[0]);
        break;
    case Op::glGetProgramBinary: {
        if (second > limit)
            return reject(GL_INVALID_VALUE);
        File::Bytes binary(second);
        GLenum format = 0;
        glGetProgramBinary(first, second, &n, &format, binary.data());
        if (n > 0) {
            binary.resize(n);
            programs.emplace(format, programDigest(binary));
            output(2, n);
            output(3, format);
            write(4, binary.data(), binary.size());
        }
        break;
    }
    case Op::glProgramBinary: {
        if (a[3] > limit)
            return reject(GL_INVALID_VALUE);
        auto binary = input(p, a[2], a[3]);
        if (!programs.contains({second, programDigest(binary)}))
            return reject();
        glProgramBinary(first, second, binary.data(), (GLsizei)binary.size());
        break;
    }
    case Op::glGetShaderiv:
        glGetShaderiv(first, second, &i);
        output(2, i);
        break;
    case Op::glGetRenderbufferParameteriv:
        glGetRenderbufferParameteriv(first, second, &i);
        output(2, i);
        break;
    case Op::glGetFramebufferAttachmentParameteriv:
        glGetFramebufferAttachmentParameteriv(first, second, (GLenum)a[2], &i);
        output(3, i);
        break;
    case Op::glGetShaderPrecisionFormat: {
        GLint range[2]{};
        glGetShaderPrecisionFormat(first, second, range, &i);
        write(2, range, 8);
        output(3, i);
        break;
    }
    case Op::glGetShaderInfoLog:
    case Op::glGetProgramInfoLog:
    case Op::glGetShaderSource: {
        if (second > (1 << 20))
            return reject(GL_INVALID_VALUE);
        std::vector<char> data(second + 1);
        if (op == Op::glGetShaderInfoLog)
            glGetShaderInfoLog(first, second, &n, data.data());
        else if (op == Op::glGetProgramInfoLog)
            glGetProgramInfoLog(first, second, &n, data.data());
        else
            glGetShaderSource(first, second, &n, data.data());
        output(2, n);
        write(3, data.data(), std::min<int>(n + 1, second));
        break;
    }
    case Op::glGetUniformLocation:
        return glGetUniformLocation(first, p.stringAt(a[1]).c_str());
    case Op::glGetAttribLocation:
        return glGetAttribLocation(first, p.stringAt(a[1]).c_str());
    case Op::glGetFragDataLocation:
        return glGetFragDataLocation(first, p.stringAt(a[1]).c_str());
    case Op::glGetUniformBlockIndex:
        return glGetUniformBlockIndex(first, p.stringAt(a[1]).c_str());
    case Op::glBindAttribLocation:
        glBindAttribLocation(first, second, p.stringAt(a[2]).c_str());
        break;
    case Op::glGetActiveAttrib:
    case Op::glGetActiveUniform: {
        if (a[2] > (1 << 20))
            return reject(GL_INVALID_VALUE);
        std::vector<char> name(a[2] + 1);
        GLenum type = 0;
        if (op == Op::glGetActiveAttrib)
            glGetActiveAttrib(first, second, (GLsizei)a[2], &n, &i, &type, name.data());
        else
            glGetActiveUniform(first, second, (GLsizei)a[2], &n, &i, &type, name.data());
        output(3, n);
        output(4, i);
        output(5, type);
        write(6, name.data(), std::min<size_t>(n + 1, a[2]));
        break;
    }
    case Op::glBindFramebuffer:
        glBindFramebuffer(first, second ? second : surfaces[current].fbo);
        break;
    case Op::glBindBuffer:
        glBindBuffer(first, second);
        break;
    case Op::glBindTexture:
        bindTexture(first, second);
        break;
    case Op::glFramebufferTexture2D:
        scalar(&glFramebufferTexture2D, a);
        break;
    case Op::glPixelStorei:
        glPixelStorei(first, second);
        break;
    case Op::glReadBuffer:
        glReadBuffer(first == GL_BACK ? GL_COLOR_ATTACHMENT0 : first);
        break;
    case Op::glBlitFramebuffer:
        scalar(&glBlitFramebuffer, a);
        break;
    case Op::glClearDepthf:
        scalar(&glClearDepthf, a);
        break;
    case Op::glDepthRangef:
        scalar(&glDepthRangef, a);
        break;
    case Op::glFinish:
        glFinish();
        break;
    case Op::glFlush:
        glFlush();
        break;
    case Op::glReleaseShaderCompiler:
        glReleaseShaderCompiler();
        break;
    case Op::glShaderSource: {
        if (second > 4096)
            return reject(GL_INVALID_VALUE);
        std::string source;
        for (unsigned j = 0; j < second; ++j) {
            auto addr = p.get<u64>(a[2] + j * 8);
            int size = a[3] ? p.get<int>(a[3] + j * 4) : -1;
            if (size < 0) {
                for (; source.size() < 4 << 20; ++addr) {
                    char c = p.get<char>(addr);
                    if (!c)
                        break;
                    source.push_back(c);
                }
            } else {
                if (source.size() + size > 4 << 20)
                    return reject(GL_INVALID_VALUE);
                auto bytes = input(p, addr, size);
                source.append((char *)bytes.data(), bytes.size());
            }
        }
        translateExternalSamplers(source);
#if TARGET_OS_OSX
        if (source.starts_with("#version 300 es"))
            source.replace(0, 15, "#version 410 core");
#endif
        auto str = source.c_str();
        glShaderSource(first, 1, &str, nullptr);
        break;
    }

#define OBJECT_LIST(kind)                                                                                    \
    case Op::glGen##kind:                                                                                    \
    case Op::glDelete##kind: {                                                                               \
        if (first > 65536)                                                                                   \
            return reject(GL_INVALID_VALUE);                                                                 \
        std::vector<GLuint> ids(first);                                                                      \
        if (op == Op::glGen##kind) {                                                                         \
            glGen##kind(first, ids.data());                                                                  \
            write(1, ids.data(), first * 4);                                                                 \
        } else {                                                                                             \
            if (!p.transfer(a[1], ids.data(), first * 4, false, Read))                                       \
                return reject();                                                                             \
            glDelete##kind(first, ids.data());                                                               \
        }                                                                                                    \
        break;                                                                                               \
    }
        OBJECT_LIST(Buffers)
        OBJECT_LIST(Framebuffers)
        OBJECT_LIST(Renderbuffers)
    case Op::glGenTextures:
    case Op::glDeleteTextures: {
        if (first > 65536)
            return reject(GL_INVALID_VALUE);
        std::vector<GLuint> ids(first);
        if (op == Op::glGenTextures) {
            glGenTextures(first, ids.data());
            write(1, ids.data(), first * 4);
        } else {
            if (!p.transfer(a[1], ids.data(), first * 4, false, Read))
                return reject();
            glDeleteTextures(first, ids.data());
            for (auto id : ids) {
                images->textures.erase(id);
                for (auto &[_, unit] : textureUnits) {
                    if (unit.regular == id)
                        unit.regular = 0;
                    if (unit.external == id) {
                        unit.external = 0;
                        unit.sampleExternal = false;
                    }
                }
            }
        }
        break;
    }
        OBJECT_LIST(VertexArrays)
        OBJECT_LIST(Samplers)
        OBJECT_LIST(Queries)
        OBJECT_LIST(TransformFeedbacks)
#undef OBJECT_LIST
    case Op::glBufferData: {
        if (a[1] > limit)
            return reject(GL_OUT_OF_MEMORY);
        auto bytes = a[2] ? input(p, a[2], a[1]) : File::Bytes{};
        glBufferData(first, a[1], bytes.data(), (GLenum)a[3]);
        break;
    }
    case Op::glBufferSubData:
    case Op::WriteBuffer: {
        auto bytes = input(p, a[3], a[2]);
        glBufferSubData(first, a[1], a[2], bytes.data());
        return 1;
    }
    case Op::ReadBuffer: {
        glGetBufferParameteriv(first, GL_BUFFER_SIZE, &i);
        if (i < 0 || a[1] > u64(i) || a[2] > i - a[1])
            return 0;
        if (a[3] & GL_MAP_READ_BIT) {
            auto pointer = glMapBufferRange(first, a[1], a[2], GL_MAP_READ_BIT);
            if (!pointer)
                return 0;
            auto success = p.transfer(a[4], pointer, a[2], true, Write);
            glUnmapBuffer(first);
            return success;
        }
        return 1;
    }
    case Op::glVertexAttribPointer:
    case Op::glVertexAttribIPointer:
        if (!integer(GL_ARRAY_BUFFER_BINDING))
            return reject();
        if (op == Op::glVertexAttribPointer)
            glVertexAttribPointer(first, second, (GLenum)a[2], (GLboolean)a[3], (GLsizei)a[4], (void *)a[5]);
        else
            glVertexAttribIPointer(first, second, (GLenum)a[2], (GLsizei)a[3], (void *)a[4]);
        break;
    case Op::glDrawArrays:
        refreshImages();
        scalar(&glDrawArrays, a);
        break;
    case Op::glDrawArraysInstanced:
        refreshImages();
        scalar(&glDrawArraysInstanced, a);
        break;
    case Op::glDrawElements:
    case Op::glDrawElementsInstanced:
    case Op::glDrawRangeElements:
        refreshImages();
        if (!integer(GL_ELEMENT_ARRAY_BUFFER_BINDING))
            return reject();
        if (op == Op::glDrawElements)
            glDrawElements(first, second, (GLenum)a[2], (void *)a[3]);
        else if (op == Op::glDrawRangeElements)
            glDrawRangeElements(first, second, (GLuint)a[2], (GLsizei)a[3], (GLenum)a[4], (void *)a[5]);
        else
            glDrawElementsInstanced(first, second, (GLenum)a[2], (void *)a[3], (GLsizei)a[4]);
        break;
    case Op::glDrawBuffers: {
        if (second && first > 16)
            return reject();
        auto data = input(p, a[1], first * 4ull);
        auto buffers = (GLenum *)data.data();
        for (u32 j = 0; j < first; ++j)
            if (buffers[j] == GL_BACK)
                buffers[j] = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(first, buffers);
        break;
    }
    case Op::glReadPixels:
    case Op::glTexImage2D:
    case Op::glTexSubImage2D: {
        bool read = op == Op::glReadPixels, sub = op == Op::glTexSubImage2D;
        auto ptr = a[read ? 6 : 8];
        int w = (int)a[read ? 2 : sub ? 4 : 3], h = (int)a[read ? 3 : sub ? 5 : 4];
        auto format = (GLenum)a[read ? 4 : 6], type = (GLenum)a[read ? 5 : 7];
        if (w < 0 || h < 0 || w > 16384 || h > 16384)
            return reject(GL_INVALID_VALUE);
        bool offset = integer(read ? GL_PIXEL_PACK_BUFFER_BINDING : GL_PIXEL_UNPACK_BUFFER_BINDING);
        File::Bytes bytes;
        void *data = nullptr;
        if (offset)
            data = (void *)ptr;
        else if (ptr) {
            int channels = format == GL_RED || format == GL_RED_INTEGER || format == GL_ALPHA ||
                                   format == 0x1909 || format == GL_DEPTH_COMPONENT
                               ? 1
                           : format == GL_RG || format == GL_RG_INTEGER || format == 0x190a ? 2
                           : format == GL_RGB || format == GL_RGB_INTEGER                   ? 3
                                                                                            : 4;
            int pixel = type == GL_UNSIGNED_BYTE || type == GL_BYTE ? channels
                        : type == GL_HALF_FLOAT || type == GL_SHORT || type == GL_UNSIGNED_SHORT
                            ? channels * 2
                        : type == GL_UNSIGNED_SHORT_5_6_5 || type == GL_UNSIGNED_SHORT_4_4_4_4 ||
                                type == GL_UNSIGNED_SHORT_5_5_5_1
                            ? 2
                        : type == GL_FLOAT || type == GL_INT || type == GL_UNSIGNED_INT ? channels * 4
                        : type == GL_FLOAT_32_UNSIGNED_INT_24_8_REV                     ? 8
                                                                                        : 4;
            auto alignment = integer(read ? GL_PACK_ALIGNMENT : GL_UNPACK_ALIGNMENT);
            auto rows = integer(read ? GL_PACK_SKIP_ROWS : GL_UNPACK_SKIP_ROWS);
            auto skip = integer(read ? GL_PACK_SKIP_PIXELS : GL_UNPACK_SKIP_PIXELS);
            auto row = integer(read ? GL_PACK_ROW_LENGTH : GL_UNPACK_ROW_LENGTH);
            u64 stride = (u64(row ? row : w) * pixel + alignment - 1) & ~u64(alignment - 1);
            if (stride > limit)
                return reject(GL_OUT_OF_MEMORY);
            u64 size = (u64(rows) + std::max(h - 1, 0)) * stride + (u64(skip) + w) * pixel;
            if (size > limit)
                return reject(GL_OUT_OF_MEMORY);
            bytes = input(p, ptr, size);
            data = bytes.data();
        } else if (read || sub)
            return reject();
        if (read) {
#if defined(SWIFTMONY_ANGLE)
            if (!offset && format == GL_RGBA && type == GL_UNSIGNED_BYTE && !bytes.empty() &&
                bytes.size() == u64(w) * h * 4 && readRGBA(first, second, w, h, bytes)) {
                write(6, bytes.data(), bytes.size());
                break;
            }
#endif
            glReadPixels(first, second, w, h, format, type, data);
            if (!offset)
                write(6, bytes.data(), bytes.size());
        } else if (sub)
            glTexSubImage2D(first, second, (int)a[2], (int)a[3], w, h, format, type, data);
        else
            glTexImage2D(first, second, (int)a[2], w, h, (int)a[5], format, type, data);
        break;
    }
    case Op::glTexStorage2D:
        scalar(&glTexStorage2D, a);
        break;
    case Op::glTexStorage3D:
        scalar(&glTexStorage3D, a);
        break;
    case Op::glGetInternalformativ:
        if (a[3] > values.size())
            return reject(GL_INVALID_VALUE);
        glGetInternalformativ(first, second, (GLenum)a[2], (GLsizei)a[3], values.data());
        write(4, values.data(), a[3] * 4);
        break;
    case Op::glTexParameteri:
        glTexParameteri(first, second, (int)a[2]);
        break;
    case Op::glTexParameterf:
        glTexParameterf(first, second, decode<float>(a[2]));
        break;
    case Op::glGetTexParameteriv:
    case Op::glGetTexParameterfv:
    case Op::glTexParameteriv:
    case Op::glTexParameterfv: {
        // Border color and the combined RGBA swizzle have four components.
        size_t bytes = (second == 0x1004 || second == 0x8e46) ? 16 : 4;
        if (op == Op::glGetTexParameteriv) {
            GLint v[4] = {};
            glGetTexParameteriv(first, second, v);
            write(2, v, bytes);
        } else if (op == Op::glGetTexParameterfv) {
            GLfloat v[4] = {};
            glGetTexParameterfv(first, second, v);
            write(2, v, bytes);
        } else {
            auto data = input(p, a[2], bytes);
            if (op == Op::glTexParameteriv)
                glTexParameteriv(first, second, (GLint *)data.data());
            else
                glTexParameterfv(first, second, (GLfloat *)data.data());
        }
        break;
    }
#define UNIFORM(width, suffix, type)                                                                         \
    case Op::glUniform##width##suffix: {                                                                     \
        auto data = input(p, a[2], u64(second) * width * 4);                                                 \
        glUniform##width##suffix(first, second, (const type *)data.data());                                  \
        break;                                                                                               \
    }
#define VECTORS(width)                                                                                       \
    UNIFORM(width, fv, GLfloat)                                                                              \
    UNIFORM(width, iv, GLint)                                                                                \
    UNIFORM(width, uiv, GLuint)                                                                              \
    case Op::glVertexAttrib##width##fv: {                                                                    \
        auto data = input(p, a[1], width * 4);                                                               \
        glVertexAttrib##width##fv(first, (const GLfloat *)data.data());                                      \
        break;                                                                                               \
    }
        VECTORS(1)
        VECTORS(2)
        VECTORS(3)
        VECTORS(4)
#undef VECTORS
#undef UNIFORM
#define MATRIX(size, elements)                                                                               \
    case Op::glUniformMatrix##size##fv: {                                                                    \
        auto data = input(p, a[3], u64(second) * elements * 4);                                              \
        glUniformMatrix##size##fv(first, second, (GLboolean)a[2], (const GLfloat *)data.data());             \
        break;                                                                                               \
    }
        MATRIX(2, 4)
        MATRIX(3, 9)
        MATRIX(4, 16)
        MATRIX(2x3, 6)
        MATRIX(3x2, 6)
        MATRIX(2x4, 8)
        MATRIX(4x2, 8)
        MATRIX(3x4, 12)
        MATRIX(4x3, 12)
#undef MATRIX
    case Op::glClearBufferfv:
    case Op::glClearBufferiv:
    case Op::glClearBufferuiv: {
        auto data = input(p, a[2], first == GL_COLOR ? 16 : 4);
        if (op == Op::glClearBufferfv)
            glClearBufferfv(first, second, (GLfloat *)data.data());
        if (op == Op::glClearBufferiv)
            glClearBufferiv(first, second, (GLint *)data.data());
        if (op == Op::glClearBufferuiv)
            glClearBufferuiv(first, second, (GLuint *)data.data());
        break;
    }
    case Op::glFenceSync: {
        auto sync = glFenceSync(first, second);
        if (!sync)
            return 0;
        auto id = nextSync++;
        syncs[id] = sync;
        return id;
    }
    case Op::glIsSync:
        return syncs.contains(first);
    case Op::glClientWaitSync:
    case Op::glWaitSync:
    case Op::glDeleteSync: {
        if (!syncs.contains(first))
            return reject(GL_INVALID_VALUE);
        auto sync = syncs.at(first);
        if (op == Op::glClientWaitSync)
            return glClientWaitSync(sync, second, a[2]);
        if (op == Op::glWaitSync)
            glWaitSync(sync, second, a[2]);
        else {
            glDeleteSync(sync);
            syncs.erase(first);
        }
        break;
    }
    case Op::glInvalidateFramebuffer:
    case Op::glInvalidateSubFramebuffer:
        break;
    case Op::ImportImage:
        return import(p, first, p.get<Image>(a[1]));
    case Op::Swap:
        return swap(p, a[0], p.get<Image>(a[1]));
    default:
        return reject();
    }
#if TARGET_OS_OSX
    if (op == Op::glDeleteVertexArrays && !integer(GL_VERTEX_ARRAY_BINDING))
        glBindVertexArray(defaultVAO);
#endif
    return 0;
}
} // namespace

void SMDevice::prepareGraphics() {
#if defined(SWIFTMONY_ANGLE)
    // Overlap driver startup with guest boot. Only the display is shared.
    // Context creation and all GL commands stay on the emulation thread.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            MetalDisplay::shared();
        }
    });
#endif
}

struct Graphics {
    u32 next = 1;
    std::map<u32, Context> contexts;
    Programs programs;
    u64 command(Process &p, Op op, const Word *a) {
        if (op == Op::CreateContext) {
            auto shared = contexts.find((u32)a[0]);
            if (a[0] && shared == contexts.end())
                return 0;
            auto id = next++;
            contexts[id].images = a[0] ? shared->second.images : std::make_shared<ImageGroup>();
            if (!contexts[id].create(a[0] ? &shared->second : nullptr)) {
                contexts.erase(id);
                return 0;
            }
            if (id == 1) {
                p.log("[图形] " + p.program + " 已创建 OpenGL 图形上下文。\n");
                auto &device = *p.kernel->device;
                std::lock_guard guard(device.lock);
                device.state.graphics = true;
#if defined(SWIFTMONY_ANGLE)
                device.state.metal = true;
#endif
            }
            return id;
        }
        if (op == Op::ReleaseContext) {
            contexts.erase((u32)a[0]);
            if (p.graphicsContext == a[0])
                p.graphicsContext = 0;
            return 1;
        }
        if (op == Op::ReleaseSurface) {
            for (auto &[_, context] : contexts) {
                if (auto it = context.surfaces.find(a[0]);
                    it != context.surfaces.end() && context.activate()) {
                    it->second.release();
                    context.surfaces.erase(it);
                }
            }
            return 1;
        }
        if (op == Op::MakeCurrent) {
            if (a[0]) {
                auto it = contexts.find((u32)a[0]);
                if (it == contexts.end() || !it->second.bind(a[1], (int)a[2], (int)a[3]))
                    return 0;
            }
            p.graphicsContext = (u32)a[0];
            return 1;
        }
        auto it = contexts.find(p.graphicsContext);
        if (it == contexts.end() || !it->second.activate())
            return 0;
        return it->second.execute(p, op, a, programs);
    }
};
s64 Process::graphicsCall(u32 request, u64 address) {
    if (request != gpu::Dispatch)
        return -25;
    if (!group->graphics) {
        vm->expandTranslations();
        group->graphics = std::make_shared<Graphics>();
    }
    auto cmd = get<gpu::Request>(address);
    cmd.result = group->graphics->command(*this, cmd.op, cmd.args);
    put(address + offsetof(gpu::Request, result), &cmd.result, 8);
    return 0;
}
