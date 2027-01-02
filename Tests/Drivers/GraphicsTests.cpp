#include <cassert>
#include <cstdarg>

// Run the freestanding guest driver against a small native window. Isolate
// its device calls from the host and exercise the real EGL entry points.
#define open eglTestOpen
#define syscall eglTestCall
#include "../../Drivers/Graphics.cpp"
#undef open
#undef syscall

static Buffer buffer{};
static int width = 16, height = 32;
static bool failed;
int eglTestOpen(const char *, int, ...) { return 8; }
long eglTestCall(long number, ...) {
    va_list args;
    va_start(args, number);
    auto fd = va_arg(args, int);
    auto cmd = va_arg(args, unsigned);
    auto *q = va_arg(args, gpu::Request *);
    va_end(args);
    assert(number == 29 && fd == 8 && cmd == gpu::Dispatch);
    q->result = 1;
    return 0;
}
int NativeWindowHandleOpt(void *, int key, ...) {
    if (key == 1) {
        va_list args;
        va_start(args, key);
        *va_arg(args, int *) = height;
        *va_arg(args, int *) = width;
        va_end(args);
    }
    return 0;
}
int NativeWindowRequestBuffer(void *, void **b, int *f) {
    *b = &buffer;
    *f = -1;
    return 0;
}
int NativeWindowFlushBuffer(void *, void *, int, Damage) { return failed; }
int NativeWindowCancelBuffer(void *, void *) { return 0; }
Buffer *GetBufferHandleFromNative(void *) { return &buffer; }
int NativeObjectReference(void *) { return 0; }
int NativeObjectUnreference(void *) { return 0; }

int main() {
    auto d = eglGetDisplay(nullptr);
    auto s = eglCreateWindowSurface(d, nullptr, &buffer, nullptr);
    Context a{1, 3}, b{2, 3};
    int age = -1;
    auto getAge = [&]() {
        assert(eglQuerySurface(d, s, 0x313d, &age));
        return age;
    };
    auto damage = [&]() { return eglSetDamageRegionKHR(d, s, nullptr, 0); };
    assert(!eglQuerySurface(d, s, 0x313d, &age) && eglGetError() == 0x300d);
    assert(eglMakeCurrent(d, s, s, &a));
    assert(!damage() && eglGetError() == 0x3002);
    assert(getAge() == 0 && damage());
    assert(!damage() && eglGetError() == 0x3002);
    assert(eglSwapBuffers(d, s));
    assert(!damage() && eglGetError() == 0x3002);
    assert(getAge() == 1 && damage());
    assert(eglSwapBuffersWithDamageKHR(d, s, nullptr, 0));
    assert(eglReleaseThread() && !damage() && eglGetError() == 0x3009);
    assert(eglMakeCurrent(d, s, s, &a) && getAge() == 1);
    assert(eglMakeCurrent(d, s, s, &b) && getAge() == 0);
    assert(eglSwapBuffers(d, s) && getAge() == 1);
    ++width;
    assert(getAge() == 0);
    assert(eglMakeCurrent(d, s, s, &b) && getAge() == 0);
    assert(eglSwapBuffers(d, s) && getAge() == 1);
    failed = true;
    assert(!eglSwapBuffers(d, s) && getAge() == 0);
    assert(eglDestroySurface(d, s));
}
