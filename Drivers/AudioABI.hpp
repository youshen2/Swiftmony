// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

namespace pcm {
enum Command : unsigned { play = 0x5340, queued, pause, resume, flush };
enum Format : unsigned { int16 = 2, int24 = 3, int32 = 4, float32 = 5 };
inline unsigned sampleBytes(unsigned format) {
    return format == float32 ? 4 : format >= int16 && format <= int32 ? format : 0;
}

struct Block {
    unsigned long long samples;
    unsigned size, rate, channels, format;
    float volume;
};
static_assert(sizeof(Block) == 32);
} // namespace pcm
