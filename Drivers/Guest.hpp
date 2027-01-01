// Freestanding declarations for OHOS AArch64. These libraries run as guest code.
// DisplayBuffer and DisplayComposer VDI layouts follow Droidmony/drivers/display.
#pragma once
#include "DisplayABI.hpp"
using namespace panel;
using Size = unsigned long;
using U8 = unsigned char;
#define EXPORT extern "C" __attribute__((visibility("default")))
extern "C" {
int open(const char *, int, ...);
int close(int);
int dup(int);
int ioctl(int, unsigned long, ...);
long syscall(long, ...);
int ftruncate(int, long);
void *calloc(Size, Size);
void free(void *);
void *mmap(void *, Size, int, int, int, long);
int munmap(void *, Size);
void *memcpy(void *, const void *, Size);
int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
int pthread_detach(unsigned long);
struct Time {
    long sec, nsec;
};
int clock_gettime(int, Time *);
int nanosleep(const Time *, Time *);
}
void *operator new(Size);
void operator delete(void *) noexcept;
template <typename Element> struct Vector {
    Element *data, *end, *limit;
    U32 size() const { return (U32)(end - data); }
    void resize(U32 count) {
        if (count > (Size)(limit - data)) {
            auto *next = static_cast<Element *>(::operator new(count * sizeof(Element)));
            if (data)
                ::operator delete(data);
            data = next;
            limit = data + count;
        }
        end = data + count;
    }
};
struct Buffer {
    Image image;
    U64 usage;
    void *mapping;
    U64 physical;
    U32 descriptors, integers;
    int reserved[];
};
static_assert(sizeof(Buffer) == 56);
enum { Success = 0, Failure = -1, Invalid = -3, Unsupported = -5, NoMemory = -6 };
