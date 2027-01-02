#pragma once
#include "../../../Drivers/DisplayABI.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace panel {
// Color buffers shared by the guest allocator, the compositor and EGL.
struct Color {
    uint8_t r, g, b, a;
};

inline int pixelSize(int format) {
    switch (format) {
    case 3:
        return 2; // RGB565
    case 13:
        return 3; // RGB888
    case 11:
    case 12:
    case 19:
    case 20:
    case 34:
        return 4;
    default:
        return 0;
    }
}

inline Color decodePixel(const uint8_t *data, int format) {
    if (format == 3) {
        uint16_t value;
        memcpy(&value, data, 2);
        return {uint8_t((value >> 11) * 255 / 31), uint8_t(((value >> 5) & 63) * 255 / 63),
                uint8_t((value & 31) * 255 / 31), 255};
    }
    if (format == 34) {
        uint32_t value;
        memcpy(&value, data, 4);
        return {uint8_t(value >> 2), uint8_t(value >> 12), uint8_t(value >> 22), uint8_t((value >> 30) * 85)};
    }
    if (format == 19 || format == 20)
        return {data[2], data[1], data[0], uint8_t(format == 19 ? 255 : data[3])};
    return {data[0], data[1], data[2], uint8_t(format == 12 ? data[3] : 255)};
}

// Camera and video buffers use a shared luma plane and subsampled chroma.
// For P010 the eight most significant bits are in the high byte of each sample.
struct Pixels {
    Image image{};
    const uint8_t *data = nullptr;
    int pixelBytes = 0;
    YuvLayout yuv{};

    bool attach(Image source, const uint8_t *bytes, uint64_t length) {
        if (source.width <= 0 || source.height <= 0 || source.stride <= 0)
            return false;
        image = source;
        data = bytes;
        pixelBytes = pixelSize(image.format);
        if (pixelBytes)
            return uint64_t(image.width) * pixelBytes <= uint64_t(image.stride) &&
                   uint64_t(image.stride) * image.height <= length;
        if (!isYuv(image.format))
            return false;
        yuv = yuvLayout(image.format, image.stride, image.height);
        return image.stride % (2 * yuv.unit) == 0 &&
               ((uint64_t(image.width) + 1) & ~1ULL) * yuv.unit <= uint64_t(image.stride) &&
               yuv.size <= length;
    }

    struct Matrix {
        int16_t rv, gu, gv, bu;
    };
    Matrix matrix() const {
        // Limited-range BT.709 for HD content, BT.601 for SD.
        if (image.height >= 720 || image.width >= 1280)
            return {459, -55, -136, 541};
        return {409, -100, -208, 516};
    }

    Color at(uint64_t x, uint64_t y) const {
        if (pixelBytes)
            return decodePixel(data + y * image.stride + x * pixelBytes, image.format);
        auto plane = data + yuv.unit - 1;
        uint64_t offset = (y / yuv.rowDivider) * yuv.chromaStride + (x / 2) * yuv.chromaStep;
        int luma = 298 * (plane[y * image.stride + x * yuv.unit] - 16);
        int u = plane[yuv.cbOffset + offset] - 128, v = plane[yuv.crOffset + offset] - 128;
        auto channel = [&](int value) { return uint8_t(std::clamp((luma + value + 128) >> 8, 0, 255)); };
        auto m = matrix();
        return {channel(m.rv * v), channel(m.gu * u + m.gv * v), channel(m.bu * u), 255};
    }

#if defined(__aarch64__)
    // 8-bit semi-planar YUV. Each chroma pair covers two adjacent pixels.
    // Load the even and odd luma samples separately to share that pair.
    int copyYuvRow(Color *out, int y) const {
        auto luma = data + size_t(y) * image.stride;
        auto chroma = data + std::min(yuv.cbOffset, yuv.crOffset) + size_t(y / yuv.rowDivider) * yuv.chromaStride;
        auto m = matrix();
        auto center = [](uint8x8_t x, uint8_t bias) {
            return vreinterpretq_s16_u16(vsubl_u8(x, vdup_n_u8(bias)));
        };
        struct Channels {
            int32x4_t lo, hi;
        };
        auto scale = [](int16x8_t x, int16_t factor) {
            return Channels{vmull_n_s16(vget_low_s16(x), factor), vmull_high_n_s16(x, factor)};
        };
        auto narrow = [](Channels l, Channels c) {
            auto lo = vqrshrun_n_s32(vaddq_s32(l.lo, c.lo), 8);
            auto hi = vqrshrun_n_s32(vaddq_s32(l.hi, c.hi), 8);
            return vqmovn_u16(vcombine_u16(lo, hi));
        };
        int x = 0;
        for (; x + 16 <= image.width; x += 16) {
            auto uv = vld2_u8(chroma + x);
            if (yuv.crOffset < yuv.cbOffset)
                std::swap(uv.val[0], uv.val[1]);
            auto u = center(uv.val[0], 128), v = center(uv.val[1], 128);
            auto yy = vld2_u8(luma + x);
            auto even = scale(center(yy.val[0], 16), 298), odd = scale(center(yy.val[1], 16), 298);
            auto channel = [&](Channels offset) {
                auto pixels = vzip_u8(narrow(even, offset), narrow(odd, offset));
                return vcombine_u8(pixels.val[0], pixels.val[1]);
            };
            auto green = scale(u, m.gu);
            green.lo = vmlal_n_s16(green.lo, vget_low_s16(v), m.gv);
            green.hi = vmlal_high_n_s16(green.hi, v, m.gv);
            uint8x16x4_t rgba = {{channel(scale(v, m.rv)), channel(green),
                                  channel(scale(u, m.bu)), vdupq_n_u8(255)}};
            vst4q_u8(reinterpret_cast<uint8_t *>(out + x), rgba);
        }
        return x;
    }
#endif

    void copyRGBA(Color *out) const {
        for (int y = 0; y < image.height; ++y, out += image.width) {
            int x = 0;
#if defined(__aarch64__)
            if (image.format >= 22 && image.format <= 25)
                x = copyYuvRow(out, y);
            else if (pixelBytes == 4 && image.format != 34) {
                auto row = data + size_t(y) * image.stride;
                for (; x + 16 <= image.width; x += 16) {
                    auto rgba = vld4q_u8(row + x * 4);
                    if (image.format == 19 || image.format == 20)
                        std::swap(rgba.val[0], rgba.val[2]);
                    if (image.format == 11 || image.format == 19)
                        rgba.val[3] = vdupq_n_u8(255);
                    vst4q_u8(reinterpret_cast<uint8_t *>(out + x), rgba);
                }
            }
#endif
            for (; x < image.width; ++x)
                out[x] = at(x, y);
        }
    }
};

inline void encodePixel(uint8_t *dest, int format, Color c) {
    if (format == 3) {
        uint16_t value = (c.r >> 3) << 11 | (c.g >> 2) << 5 | (c.b >> 3);
        memcpy(dest, &value, 2);
    } else if (format == 34) {
        auto ten = [](uint32_t channel) { return channel << 2 | channel >> 6; };
        uint32_t value = ten(c.r) | ten(c.g) << 10 | ten(c.b) << 20 | (uint32_t(c.a) >> 6) << 30;
        memcpy(dest, &value, 4);
    } else if (format == 19 || format == 20) {
        Color bgra{c.b, c.g, c.r, uint8_t(format == 19 ? 255 : c.a)};
        memcpy(dest, &bgra, 4);
    } else {
        memcpy(dest, &c, format == 13 ? 3 : 4);
    }
}
} // namespace panel
