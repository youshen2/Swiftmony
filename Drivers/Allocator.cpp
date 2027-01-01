#include "Guest.hpp"

namespace {
struct Request {
    U32 width, height;
    U64 usage;
    U32 format, expected;
};
struct Plane {
    U32 offset, pixelStride, rowStride, pad;
};
struct Layout {
    U32 format;
    Vector<Plane> planes;
};

U32 pixelBytes(U32 format) {
    if (format == 0 || format == 38 || format == 40)
        return 1;
    if ((format >= 3 && format <= 10) || (format >= 14 && format <= 18) || format == 21 ||
        (format >= 30 && format <= 33) || format == 41)
        return 2;
    if (format == 13)
        return 3;
    return format == 39 ? 8 : 4;
}

bool measure(const Request &r, Image &image) {
    if (!r.width || !r.height || r.height > 65536 || (r.format != 38 && r.width > 65536))
        return false;
    U64 stride = U64(r.width) * pixelBytes(r.format);
    bool yuv = isYuv(r.format);
    if (yuv)
        stride = r.width * (r.format >= 35 ? 2 : 1);
    if (r.format != 38)
        stride = (stride + 63) & ~63ULL;
    U64 size = stride * r.height;
    if (yuv)
        size = yuvLayout(r.format, (U32)stride, r.height).size;
    if (r.expected > size)
        size = r.expected;
    if (!size || size > 0x7fffffff)
        return false;
    image = {-1, (int)r.width, (int)stride, (int)r.height, (int)size, (int)r.format};
    return true;
}

struct Allocator {
    virtual ~Allocator() = default;
    virtual int allocate(const Request &request, Buffer *&out) const {
        out = nullptr;
        Image image{};
        if (!measure(request, image))
            return Invalid;
        int fd = (int)syscall(279, "display", 1);
        if (fd < 0)
            return NoMemory;
        if (ftruncate(fd, image.size)) {
            close(fd);
            return NoMemory;
        }
        auto *b = static_cast<Buffer *>(calloc(1, sizeof(Buffer)));
        if (!b) {
            close(fd);
            return NoMemory;
        }
        image.fd = fd;
        b->image = image;
        b->usage = request.usage;
        out = b;
        return Success;
    }
    virtual void release(Buffer &b) const {
        unmap(b);
        if (b.image.fd >= 0)
            close(b.image.fd);
        for (U32 i = 0; i < b.descriptors; ++i)
            if (b.reserved[i] >= 0)
                close(b.reserved[i]);
        free(&b);
    }
    virtual void *map(Buffer &b) const {
        if (b.mapping)
            return b.mapping;
        void *ptr = mmap(nullptr, b.image.size, 3, 1, b.image.fd, 0);
        if (ptr == (void *)-1)
            return nullptr;
        b.mapping = ptr;
        return ptr;
    }
    virtual int unmap(Buffer &b) const {
        if (b.mapping && munmap(b.mapping, b.image.size))
            return Failure;
        b.mapping = nullptr;
        return Success;
    }
    // The CPU surface is coherent in all client address spaces.
    virtual int flush(const Buffer &) const { return Success; }
    virtual int invalidate(const Buffer &) const { return Success; }
    virtual int supported(const void *, void *) const { return Unsupported; }
    virtual int registerBuffer(const Buffer &b) { return b.image.fd >= 0 ? Success : Invalid; }
    virtual int set(const Buffer &b, U32 key, const Vector<U8> &data) {
        Metadata meta{key, data.size(), (U64)data.data};
        return ioctl(b.image.fd, PutTag, &meta);
    }
    virtual int get(const Buffer &b, U32 key, Vector<U8> &data) {
        Metadata meta{key, 0, 0};
        if (ioctl(b.image.fd, GetTag, &meta))
            return Unsupported;
        data.resize(meta.size);
        meta.address = (U64)data.data;
        return ioctl(b.image.fd, GetTag, &meta);
    }
    virtual int keys(const Buffer &b, Vector<U32> &keys) {
        Metadata meta{};
        if (ioctl(b.image.fd, TagList, &meta))
            return Failure;
        keys.resize(meta.size / 4);
        meta.address = (U64)keys.data;
        return ioctl(b.image.fd, TagList, &meta);
    }
    virtual int erase(const Buffer &b, U32 key) {
        Metadata meta{key, 0, 0};
        return ioctl(b.image.fd, RemoveTag, &meta);
    }
    virtual int layout(const Buffer &b, Layout &result) const {
        U32 f = b.image.format, stride = b.image.stride;
        result.format = f;
        auto &planes = result.planes;
        if (isYuv(f)) {
            auto layout = yuvLayout(f, stride, b.image.height);
            planes.resize(3);
            planes.data[0] = {0, layout.unit, stride, 0};
            planes.data[1] = {(U32)layout.cbOffset, layout.chromaStep, layout.chromaStride, 0};
            planes.data[2] = {(U32)layout.crOffset, layout.chromaStep, layout.chromaStride, 0};
        } else {
            planes.resize(1);
            planes.data[0] = {0, pixelBytes(f), stride, 0};
        }
        return Success;
    }
    virtual int passthrough(const Request &r) const {
        Image tmp{};
        return measure(r, tmp) ? Success : Unsupported;
    }
    virtual int reallocate(const Request &r, const Buffer &, Buffer *&out) const { return allocate(r, out); }
    virtual int clone(const Buffer &b, Buffer *&out) const {
        if (b.descriptors > 128 || b.integers > 4096)
            return Invalid;
        Size length = sizeof b + (b.descriptors + b.integers) * 4;
        out = static_cast<Buffer *>(calloc(1, length));
        if (!out)
            return NoMemory;
        memcpy(out, &b, length);
        out->mapping = nullptr;
        out->image.fd = dup(b.image.fd);
        for (U32 i = 0; i < b.descriptors; ++i)
            out->reserved[i] = dup(b.reserved[i]);
        if (out->image.fd < 0) {
            release(*out);
            out = nullptr;
            return Failure;
        }
        return Success;
    }
};
} // namespace
EXPORT Allocator *CreateDisplayBufferVdi() { return new Allocator; }
EXPORT void DestroyDisplayBufferVdi(Allocator *allocator) { delete allocator; }
