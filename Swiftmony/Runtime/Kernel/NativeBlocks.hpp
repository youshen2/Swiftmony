#pragma once
#include "Memory.hpp"

class NativeBlocks {
    struct Cache;
    std::unique_ptr<Cache> cache;

  public:
    NativeBlocks();
    ~NativeBlocks();
    bool enabled() const { return cache != nullptr; }
    u32 run(CPU &cpu, PDEnt *decoded, const u8 *code, u64 imagePage, u64 limit, bool interactive);
};
