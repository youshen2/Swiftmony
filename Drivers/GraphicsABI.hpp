#pragma once
#include "DisplayABI.hpp"

namespace gpu {
constexpr unsigned Dispatch = 0x5320;
enum class Op : unsigned {
    CreateContext,
    ReleaseContext,
    MakeCurrent,
    ReleaseSurface,
    Swap,
    ImportImage,
    ReadBuffer,
    WriteBuffer,
#define GPU_SCALAR(type, name, params, args) name,
#define GPU_LOCAL GPU_SCALAR
#define GPU_POINTER GPU_SCALAR
#include "GLES.inc"
#undef GPU_POINTER
#undef GPU_LOCAL
#undef GPU_SCALAR
};
struct Request {
    Op op;
    unsigned padding;
    panel::U64 args[12], result;
};
static_assert(sizeof(Request) == 112);
} // namespace gpu
