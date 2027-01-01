#pragma once

// Interface between our AArch64 HDF libraries and the in-process display device.
namespace panel {
using U32 = unsigned int;
using U64 = unsigned long long;
constexpr U32 density = 320;
constexpr U32 GetMode = 0x5301, Present = 0x5302, SetPower = 0x5303;
constexpr U32 PutTag = 0x5310, GetTag = 0x5311, TagList = 0x5312, RemoveTag = 0x5313;
struct Mode {
    int width, height;
    U32 frequency;
    int index;
};
struct Rect {
    int x, y, width, height;
};
struct Image {
    int fd, width, stride, height, size, format;
};
// DisplayComposer's YCbCr / YCrCb 4:2:2 and 4:2:0 formats. Keep the HDI
// plane descriptions and the texture/compositor readers on the same layout.
constexpr bool isYuv(U32 format) { return (format >= 22 && format <= 29) || format == 35 || format == 36; }
struct YuvLayout {
    U64 cbOffset, crOffset, size;
    U32 unit, chromaStride, chromaStep, rowDivider;
};
constexpr YuvLayout yuvLayout(U32 format, U32 stride, U32 height) {
    bool planar = format >= 26 && format <= 29;
    U32 unit = format >= 35 ? 2 : 1;
    U32 divider = format == 22 || format == 23 || format == 26 || format == 27 ? 1 : 2;
    bool vu = format == 36 || (format < 35 && (format & 1));
    U64 rows = (U64(height) + 1) & ~1ULL;
    U64 y = rows * stride, chroma = y / divider;
    U64 other = y + (planar ? chroma / 2 : unit);
    return {vu ? other : y,           vu ? y : other, y + chroma, unit, planar ? stride / 2 : stride,
            planar ? unit : 2 * unit, divider};
}
struct Layer {
    Image image;
    Rect source, destination;
    U32 alpha, blend, transform, solidColor;
};
struct Frame {
    U32 count;
    Layer layers[64];
};
struct Metadata {
    U32 key, size;
    U64 address;
};
static_assert(sizeof(Mode) == 16 && sizeof(Layer) == 72 && sizeof(Metadata) == 16);
} // namespace panel
