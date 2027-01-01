#pragma once
#include "DisplayABI.hpp"

// The guest supplies a parcel and a guest descriptor. Only the virtual kernel
// resolves them. Decoded frames go into the same buffers as the compositor.
namespace video {
enum Command : unsigned { Configure = 0x5320, Decode, Receive, Flush };
enum Status : int { NoFrame, Picture, EndOfStream, Busy };
struct Request {
    panel::U64 data, size;
    long long pts;
    panel::Image target;
    unsigned hevc, flags, end;
    int status, available, pending;
    unsigned width, height;
};
static_assert(sizeof(Request) == 80);
} // namespace video
