#pragma once

#include <cstdint>
#include <cstring>

namespace dynbg::img {

// Center-crop ("cover") + bilinear scale from src(srcW x srcH RGBA8) into dst(dstW x dstH RGBA8),
// with a subtle bottom readability vignette so Switch icons and text stay crisp.
static inline void ScaleCoverRgba(const uint8_t* src, int srcW, int srcH,
                                  uint8_t* dst, int dstW, int dstH) {
    if (!src || !dst || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return;

    // Cover-fit crop rectangle in source pixel coordinates (fixed point 16.16)
    const double srcAspect = static_cast<double>(srcW) / static_cast<double>(srcH);
    const double dstAspect = static_cast<double>(dstW) / static_cast<double>(dstH);
    double cropW = static_cast<double>(srcW);
    double cropH = static_cast<double>(srcH);
    double cropX = 0.0;
    double cropY = 0.0;
    if (srcAspect > dstAspect) {
        cropW = cropH * dstAspect;
        cropX = (srcW - cropW) * 0.5;
    } else {
        cropH = cropW / dstAspect;
        cropY = (srcH - cropH) * 0.5;
    }

    const int xStep = static_cast<int>((cropW / dstW) * 65536.0);
    const int yStep = static_cast<int>((cropH / dstH) * 65536.0);
    const int xStart = static_cast<int>(cropX * 65536.0);
    const int yStart = static_cast<int>(cropY * 65536.0);

    for (int y = 0; y < dstH; ++y) {
        const int sy = yStart + y * yStep;
        int y0 = sy >> 16;
        if (y0 < 0) y0 = 0;
        if (y0 >= srcH) y0 = srcH - 1;
        int y1 = (y0 + 1 < srcH) ? (y0 + 1) : y0;
        const int fy = (sy >> 8) & 0xFF;
        const int ify = 256 - fy;

        // Subtle atmospheric darken (0.85 at top -> 0.55 at bottom) for legibility
        const int shade = 218 - (y * 78) / dstH;

        const uint8_t* row0 = src + static_cast<size_t>(y0) * srcW * 4;
        const uint8_t* row1 = src + static_cast<size_t>(y1) * srcW * 4;
        uint8_t* out = dst + static_cast<size_t>(y) * dstW * 4;

        int sx = xStart;
        for (int x = 0; x < dstW; ++x) {
            int x0 = sx >> 16;
            if (x0 < 0) x0 = 0;
            if (x0 >= srcW) x0 = srcW - 1;
            int x1 = (x0 + 1 < srcW) ? (x0 + 1) : x0;
            const int fx = (sx >> 8) & 0xFF;
            const int ifx = 256 - fx;

            const uint8_t* p00 = row0 + x0 * 4;
            const uint8_t* p10 = row0 + x1 * 4;
            const uint8_t* p01 = row1 + x0 * 4;
            const uint8_t* p11 = row1 + x1 * 4;

            for (int c = 0; c < 3; ++c) {
                const int top = (p00[c] * ifx + p10[c] * fx) >> 8;
                const int bot = (p01[c] * ifx + p11[c] * fx) >> 8;
                const int val = (top * ify + bot * fy) >> 8;
                out[c] = static_cast<uint8_t>((val * shade) >> 8);
            }
            out[3] = 255;
            out += 4;
            sx += xStep;
        }
    }
}

static inline uint16_t PackRgb565(int r, int g, int b) {
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3));
}

// Fast, crisp 4x4 opaque BC1 (DXT1) encoder — 1280x720 -> 460,800 bytes in ~15 ms on Switch CPU.
static inline void EncodeDxt1(const uint8_t* rgba, int w, int h, uint8_t* out) {
    const int bxCount = w >> 2;
    const int byCount = h >> 2;
    uint8_t* dst = out;

    for (int by = 0; by < byCount; ++by) {
        for (int bx = 0; bx < bxCount; ++bx) {
            int minR = 255, minG = 255, minB = 255;
            int maxR = 0,   maxG = 0,   maxB = 0;

            uint8_t blk[16][3];
            for (int py = 0; py < 4; ++py) {
                const uint8_t* row = rgba + (static_cast<size_t>(by * 4 + py) * w + bx * 4) * 4;
                for (int px = 0; px < 4; ++px) {
                    const int idx = py * 4 + px;
                    const int r = row[px * 4 + 0];
                    const int g = row[px * 4 + 1];
                    const int b = row[px * 4 + 2];
                    blk[idx][0] = static_cast<uint8_t>(r);
                    blk[idx][1] = static_cast<uint8_t>(g);
                    blk[idx][2] = static_cast<uint8_t>(b);
                    if (r < minR) minR = r;
                    if (g < minG) minG = g;
                    if (b < minB) minB = b;
                    if (r > maxR) maxR = r;
                    if (g > maxG) maxG = g;
                    if (b > maxB) maxB = b;
                }
            }

            // Inset bounding box by 1/16 to reduce endpoint quantization error
            const int inR = (maxR - minR) >> 4;
            const int inG = (maxG - minG) >> 4;
            const int inB = (maxB - minB) >> 4;
            minR += inR; minG += inG; minB += inB;
            maxR -= inR; maxG -= inG; maxB -= inB;

            uint16_t c0 = PackRgb565(maxR, maxG, maxB);
            uint16_t c1 = PackRgb565(minR, minG, minB);
            if (c0 < c1) {
                const uint16_t tmp = c0; c0 = c1; c1 = tmp;
            }

            // Reconstruct the 4 palette colors (4-color opaque mode when c0 > c1)
            int pal[4][3];
            pal[0][0] = ((c0 >> 11) & 31) * 255 / 31;
            pal[0][1] = ((c0 >> 5)  & 63) * 255 / 63;
            pal[0][2] = ( c0        & 31) * 255 / 31;
            pal[1][0] = ((c1 >> 11) & 31) * 255 / 31;
            pal[1][1] = ((c1 >> 5)  & 63) * 255 / 63;
            pal[1][2] = ( c1        & 31) * 255 / 31;

            if (c0 > c1) {
                for (int c = 0; c < 3; ++c) {
                    pal[2][c] = (2 * pal[0][c] + pal[1][c] + 1) / 3;
                    pal[3][c] = (pal[0][c] + 2 * pal[1][c] + 1) / 3;
                }
            } else {
                for (int c = 0; c < 3; ++c) {
                    pal[2][c] = (pal[0][c] + pal[1][c]) >> 1;
                    pal[3][c] = 0;
                }
            }

            const int numPal = (c0 > c1) ? 4 : 3;
            uint32_t bits = 0;
            for (int i = 0; i < 16; ++i) {
                int bestIdx = 0;
                int bestErr = 0x7FFFFFFF;
                for (int p = 0; p < numPal; ++p) {
                    const int dr = blk[i][0] - pal[p][0];
                    const int dg = blk[i][1] - pal[p][1];
                    const int db = blk[i][2] - pal[p][2];
                    const int err = dr * dr + dg * dg + db * db;
                    if (err < bestErr) {
                        bestErr = err;
                        bestIdx = p;
                    }
                }
                bits |= (static_cast<uint32_t>(bestIdx) << (i * 2));
            }

            dst[0] = static_cast<uint8_t>(c0 & 0xFF);
            dst[1] = static_cast<uint8_t>(c0 >> 8);
            dst[2] = static_cast<uint8_t>(c1 & 0xFF);
            dst[3] = static_cast<uint8_t>(c1 >> 8);
            dst[4] = static_cast<uint8_t>(bits & 0xFF);
            dst[5] = static_cast<uint8_t>((bits >> 8) & 0xFF);
            dst[6] = static_cast<uint8_t>((bits >> 16) & 0xFF);
            dst[7] = static_cast<uint8_t>((bits >> 24) & 0xFF);
            dst += 8;
        }
    }
}

} // namespace dynbg::img
