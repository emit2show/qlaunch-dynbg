#include <switch.h>
#include <curl/curl.h>
#include <jansson.h>
#include <jpeglib.h>
#include <zlib.h>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include "stb_image.h"

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#pragma GCC diagnostic pop

#include "dxt1.hpp"

#ifndef DYNBG_BUILD_NUM
#define DYNBG_BUILD_NUM 1
#endif

static constexpr int kWinW = 1280;
static constexpr int kWinH = 720;
static constexpr const char* kCfgDir     = "sdmc:/config/qlaunch-dynbg";
static constexpr const char* kImportDir  = "sdmc:/config/qlaunch-dynbg/Import";
static constexpr const char* kLockLogo   = "sdmc:/config/qlaunch-dynbg/lock_logo.png";
static constexpr const char* kCfgPath    = "sdmc:/config/qlaunch-dynbg/settings.txt";
static constexpr const char* kKeyPath   = "sdmc:/config/qlaunch-dynbg/sgdb_key.txt";
static constexpr const char* kLogPath   = "sdmc:/config/qlaunch-dynbg/manager.log";
static constexpr const char* kRepoSlug  = "emit2show/qlaunch-dynbg";

// ============================================================================
// POSIX filesystem helpers (no std::filesystem, zero exception/abort risk)
// ============================================================================
static void EnsureDirs(const std::string& path) {
    std::string cur;
    cur.reserve(path.size());
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 1 && cur.back() == '/') {
            if (cur == "sdmc:/") continue;
            mkdir(cur.c_str(), 0777);
        }
    }
    if (!cur.empty() && cur != "sdmc:/") mkdir(cur.c_str(), 0777);
}

static bool FileExists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

static std::string ParentDir(const std::string& path) {
    size_t p = path.find_last_of('/');
    return (p == std::string::npos) ? std::string{} : path.substr(0, p);
}

static bool HasImageExt(const std::string& name) {
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == "jpg" || ext == "jpeg" || ext == "png";
}

static std::vector<std::string> ListImportImages() {
    std::vector<std::string> files;
    EnsureDirs(kImportDir);
    DIR* dir = opendir(kImportDir);
    if (!dir) return files;
    while (struct dirent* ent = readdir(dir)) {
        if (ent->d_name[0] == '\0' || ent->d_name[0] == '.') continue;
        std::string name = ent->d_name;
        if (HasImageExt(name)) files.push_back(name);
    }
    closedir(dir);
    std::sort(files.begin(), files.end(), [](const std::string& a, const std::string& b) {
        std::string la = a, lb = b;
        for (char& c : la) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (char& c : lb) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return la < lb;
    });
    return files;
}

static void MgrLog(const char* msg) {
    FILE* f = std::fopen(kLogPath, "a");
    if (f) {
        std::fputs(msg, f);
        std::fputc('\n', f);
        std::fclose(f);
    }
}

// ============================================================================
// Pure libnx Framebuffer + stb_truetype 2D Canvas (zero SDL2 / Mesa / EGL)
// ============================================================================
struct Color {
    uint8_t r, g, b, a;
};

static inline uint32_t PackRGBA(Color c) {
    return (static_cast<uint32_t>(c.a) << 24) |
           (static_cast<uint32_t>(c.b) << 16) |
           (static_cast<uint32_t>(c.g) << 8)  |
           static_cast<uint32_t>(c.r);
}

static inline uint32_t BlendPx(uint32_t dst, Color c, uint8_t alpha) {
    if (alpha == 0) return dst;
    if (alpha == 255) return PackRGBA(Color{c.r, c.g, c.b, 255});
    uint32_t br = dst & 0xFF;
    uint32_t bg = (dst >> 8) & 0xFF;
    uint32_t bb = (dst >> 16) & 0xFF;
    uint32_t ia = 255 - alpha;
    uint32_t nr = (c.r * alpha + br * ia) / 255;
    uint32_t ng = (c.g * alpha + bg * ia) / 255;
    uint32_t nb = (c.b * alpha + bb * ia) / 255;
    return (0xFFu << 24) | (nb << 16) | (ng << 8) | nr;
}

static inline float SdRoundedBox(float px, float py, float cx, float cy, float hw, float hh, float r) {
    float qx = std::fabs(px - cx) - (hw - r);
    float qy = std::fabs(py - cy) - (hh - r);
    float ax = std::max(qx, 0.0f);
    float ay = std::max(qy, 0.0f);
    return std::sqrt(ax * ax + ay * ay) + std::min(std::max(qx, qy), 0.0f) - r;
}

struct ImageRGBA {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> px; // RGBA8888
};

struct CachedGlyph {
    int w = 0, h = 0;
    int xoff = 0, yoff = 0;
    int advance = 0;
    std::vector<uint8_t> bmp;
};

static const stbtt_fontinfo* g_sharedFont = nullptr;

class Canvas {
public:
    bool init(const void* ttfData) {
        m_nwin = nwindowGetDefault();
        if (!m_nwin) return false;
        if (R_FAILED(framebufferCreate(&m_fb, m_nwin, kWinW, kWinH, PIXEL_FORMAT_RGBA_8888, 2)))
            return false;
        if (R_FAILED(framebufferMakeLinear(&m_fb))) {
            framebufferClose(&m_fb);
            return false;
        }
        m_fbOk = true;
        if (ttfData) {
            m_fontOk = stbtt_InitFont(&m_font, static_cast<const unsigned char*>(ttfData), 0) != 0;
            if (m_fontOk) g_sharedFont = &m_font;
        }
        buildSplashBg();
        return true;
    }

    void close() {
        if (m_fbOk) {
            framebufferClose(&m_fb);
            m_fbOk = false;
        }
    }

    void beginFrame() {
        u32 strideBytes = 0;
        m_buf = static_cast<uint32_t*>(framebufferBegin(&m_fb, &strideBytes));
        m_stridePx = static_cast<int>(strideBytes / 4);
    }

    void endFrame() {
        framebufferEnd(&m_fb);
        m_buf = nullptr;
    }

    void drawSplashBg() {
        if (!m_buf || m_splashBg.size() != static_cast<size_t>(kWinW) * kWinH) return;
        for (int y = 0; y < kWinH; ++y) {
            std::memcpy(m_buf + y * m_stridePx,
                        m_splashBg.data() + static_cast<size_t>(y) * kWinW,
                        static_cast<size_t>(kWinW) * 4);
        }
    }

    void blitRgb1280x720(const std::vector<uint8_t>& rgb) {
        if (!m_buf || rgb.size() != static_cast<size_t>(kWinW) * kWinH * 3) return;
        for (int y = 0; y < kWinH; ++y) {
            const uint8_t* src = rgb.data() + static_cast<size_t>(y) * kWinW * 3;
            uint32_t* dst = m_buf + y * m_stridePx;
            for (int x = 0; x < kWinW; ++x) {
                dst[x] = (0xFFu << 24) |
                         (static_cast<uint32_t>(src[x * 3 + 2]) << 16) |
                         (static_cast<uint32_t>(src[x * 3 + 1]) << 8)  |
                         static_cast<uint32_t>(src[x * 3 + 0]);
            }
        }
    }

    void fillRect(int x, int y, int w, int h, Color c) {
        if (!m_buf || w <= 0 || h <= 0) return;
        int x0 = std::max(0, x);
        int y0 = std::max(0, y);
        int x1 = std::min(kWinW, x + w);
        int y1 = std::min(kWinH, y + h);
        if (x0 >= x1 || y0 >= y1) return;

        if (c.a == 255) {
            const uint32_t col = PackRGBA(c);
            for (int yy = y0; yy < y1; ++yy) {
                uint32_t* row = m_buf + yy * m_stridePx;
                for (int xx = x0; xx < x1; ++xx) row[xx] = col;
            }
        } else {
            for (int yy = y0; yy < y1; ++yy) {
                uint32_t* row = m_buf + yy * m_stridePx;
                for (int xx = x0; xx < x1; ++xx) row[xx] = BlendPx(row[xx], c, c.a);
            }
        }
    }

    void fillRoundedRect(int x, int y, int w, int h, float rad, Color fill, Color border = {0,0,0,0}, float borderPx = 0.0f) {
        if (!m_buf || w <= 0 || h <= 0) return;
        const float cx = x + w * 0.5f;
        const float cy = y + h * 0.5f;
        const float hw = w * 0.5f;
        const float hh = h * 0.5f;
        const float r  = std::min(rad, std::min(hw, hh));

        int x0 = std::max(0, x - 2);
        int y0 = std::max(0, y - 2);
        int x1 = std::min(kWinW, x + w + 2);
        int y1 = std::min(kWinH, y + h + 2);

        for (int yy = y0; yy < y1; ++yy) {
            uint32_t* row = m_buf + yy * m_stridePx;
            float fy = static_cast<float>(yy) + 0.5f;
            for (int xx = x0; xx < x1; ++xx) {
                float fx = static_cast<float>(xx) + 0.5f;
                float d = SdRoundedBox(fx, fy, cx, cy, hw, hh, r);
                if (d > 1.0f) continue;
                float cov = std::clamp(0.75f - d, 0.0f, 1.0f);
                if (fill.a > 0) {
                    uint8_t a = static_cast<uint8_t>(fill.a * cov);
                    row[xx] = BlendPx(row[xx], fill, a);
                }
                if (border.a > 0 && borderPx > 0.0f && d > -borderPx - 0.8f) {
                    float rim = std::clamp(1.0f - std::fabs(d + borderPx * 0.5f) / (borderPx * 0.5f + 0.6f), 0.0f, 1.0f);
                    uint8_t ba = static_cast<uint8_t>(border.a * rim);
                    row[xx] = BlendPx(row[xx], border, ba);
                }
            }
        }
    }

    void drawBorder(int x, int y, int w, int h, Color c, int t = 2) {
        fillRect(x, y, w, t, c);
        fillRect(x, y + h - t, w, t, c);
        fillRect(x, y, t, h, c);
        fillRect(x + w - t, y, t, h, c);
    }

    void drawImage(const ImageRGBA& img, int dx, int dy, int dw, int dh) {
        if (!m_buf || img.w <= 0 || img.h <= 0 || img.px.empty() || dw <= 0 || dh <= 0) return;
        const int x0 = std::max(0, dx);
        const int y0 = std::max(0, dy);
        const int x1 = std::min(kWinW, dx + dw);
        const int y1 = std::min(kWinH, dy + dh);

        for (int yy = y0; yy < y1; ++yy) {
            int sy = ((yy - dy) * img.h) / dh;
            if (sy >= img.h) sy = img.h - 1;
            const uint8_t* srcRow = img.px.data() + static_cast<size_t>(sy) * img.w * 4;
            uint32_t* dstRow = m_buf + yy * m_stridePx;
            for (int xx = x0; xx < x1; ++xx) {
                int sx = ((xx - dx) * img.w) / dw;
                if (sx >= img.w) sx = img.w - 1;
                const uint8_t* p = srcRow + sx * 4;
                dstRow[xx] = (0xFFu << 24) |
                             (static_cast<uint32_t>(p[2]) << 16) |
                             (static_cast<uint32_t>(p[1]) << 8)  |
                             static_cast<uint32_t>(p[0]);
            }
        }
    }

    // Draw image preserving aspect ratio (centered inside dx,dy,dw,dh)
    void drawImageContain(const ImageRGBA& img, int dx, int dy, int dw, int dh) {
        if (!m_buf || img.w <= 0 || img.h <= 0 || img.px.empty() || dw <= 0 || dh <= 0) return;
        double srcAsp = static_cast<double>(img.w) / img.h;
        double dstAsp = static_cast<double>(dw) / dh;
        int rw = dw, rh = dh;
        if (srcAsp > dstAsp) {
            rh = std::max(1, static_cast<int>(dw / srcAsp));
        } else {
            rw = std::max(1, static_cast<int>(dh * srcAsp));
        }
        int rx = dx + (dw - rw) / 2;
        int ry = dy + (dh - rh) / 2;
        drawImage(img, rx, ry, rw, rh);
    }

    int measureTextWidth(int sizePx, const std::string& text) {
        if (!m_fontOk || text.empty()) return 0;
        const float scale = stbtt_ScaleForPixelHeight(&m_font, static_cast<float>(sizePx));
        int w = 0;
        size_t i = 0;
        while (i < text.size()) {
            uint32_t cp = decodeUtf8(text, i);
            if (cp == '\n') break;
            const CachedGlyph& g = getGlyph(sizePx, cp, scale);
            w += g.advance;
        }
        return w;
    }

    void drawText(int x, int y, int sizePx, Color c, const std::string& text, int maxW = 0) {
        if (!m_buf || !m_fontOk || text.empty()) return;
        const float scale = stbtt_ScaleForPixelHeight(&m_font, static_cast<float>(sizePx));
        int ascent = 0, descent = 0, lineGap = 0;
        stbtt_GetFontVMetrics(&m_font, &ascent, &descent, &lineGap);
        const int baselineOff = static_cast<int>(ascent * scale);
        const int lineStep    = static_cast<int>((ascent - descent + lineGap) * scale) + 4;

        int penX = x;
        int penY = y + baselineOff;

        size_t i = 0;
        while (i < text.size()) {
            uint32_t cp = decodeUtf8(text, i);
            if (cp == '\n') {
                penX = x;
                penY += lineStep;
                continue;
            }
            const CachedGlyph& g = getGlyph(sizePx, cp, scale);
            if (maxW > 0 && penX + g.advance > x + maxW && penX > x) {
                penX = x;
                penY += lineStep;
            }
            if (g.w > 0 && g.h > 0) {
                const int gx0 = penX + g.xoff;
                const int gy0 = penY + g.yoff;
                for (int row = 0; row < g.h; ++row) {
                    int py = gy0 + row;
                    if (py < 0 || py >= kWinH) continue;
                    uint32_t* dst = m_buf + py * m_stridePx;
                    const uint8_t* src = g.bmp.data() + row * g.w;
                    for (int col = 0; col < g.w; ++col) {
                        uint8_t a = src[col];
                        if (a == 0) continue;
                        int px = gx0 + col;
                        if (px < 0 || px >= kWinW) continue;
                        dst[px] = BlendPx(dst[px], c, a);
                    }
                }
            }
            penX += g.advance;
        }
    }

    void drawTextCentered(int cx, int y, int sizePx, Color c, const std::string& text) {
        int tw = measureTextWidth(sizePx, text);
        drawText(cx - tw / 2, y, sizePx, c, text);
    }

private:
    void buildSplashBg() {
        m_splashBg.resize(static_cast<size_t>(kWinW) * kWinH);
        for (int y = 0; y < kWinH; ++y) {
            const float ny = static_cast<float>(y) / static_cast<float>(kWinH);
            for (int x = 0; x < kWinW; ++x) {
                const float nx = static_cast<float>(x) / static_cast<float>(kWinW);
                // Deep midnight blue -> dark teal gradient
                float r = 9.0f + 10.0f * (1.0f - ny);
                float g = 15.0f + 22.0f * (1.0f - ny) + 12.0f * nx * (1.0f - ny);
                float b = 28.0f + 38.0f * (1.0f - ny) + 22.0f * (1.0f - nx);

                // Soft glowing cyan orb (top-left)
                float dx1 = (nx - 0.22f) * 1.77f;
                float dy1 = (ny - 0.25f);
                float g1 = std::exp(-(dx1 * dx1 + dy1 * dy1) * 3.8f);
                r += g1 * 18.0f;
                g += g1 * 88.0f;
                b += g1 * 128.0f;

                // Soft glowing indigo/violet orb (bottom-right)
                float dx2 = (nx - 0.80f) * 1.77f;
                float dy2 = (ny - 0.78f);
                float g2 = std::exp(-(dx2 * dx2 + dy2 * dy2) * 3.2f);
                r += g2 * 52.0f;
                g += g2 * 40.0f;
                b += g2 * 118.0f;

                Color c{
                    static_cast<uint8_t>(std::clamp(static_cast<int>(r), 0, 255)),
                    static_cast<uint8_t>(std::clamp(static_cast<int>(g), 0, 255)),
                    static_cast<uint8_t>(std::clamp(static_cast<int>(b), 0, 255)),
                    255
                };
                m_splashBg[static_cast<size_t>(y) * kWinW + x] = PackRGBA(c);
            }
        }
    }

    static uint32_t decodeUtf8(const std::string& s, size_t& i) {
        unsigned char c = static_cast<unsigned char>(s[i++]);
        if (c < 0x80) return c;
        if ((c & 0xE0) == 0xC0 && i < s.size()) {
            uint32_t cp = (c & 0x1F) << 6;
            cp |= (static_cast<unsigned char>(s[i++]) & 0x3F);
            return cp;
        }
        if ((c & 0xF0) == 0xE0 && i + 1 < s.size()) {
            uint32_t cp = (c & 0x0F) << 12;
            cp |= (static_cast<unsigned char>(s[i++]) & 0x3F) << 6;
            cp |= (static_cast<unsigned char>(s[i++]) & 0x3F);
            return cp;
        }
        if ((c & 0xF8) == 0xF0 && i + 2 < s.size()) {
            uint32_t cp = (c & 0x07) << 18;
            cp |= (static_cast<unsigned char>(s[i++]) & 0x3F) << 12;
            cp |= (static_cast<unsigned char>(s[i++]) & 0x3F) << 6;
            cp |= (static_cast<unsigned char>(s[i++]) & 0x3F);
            return cp;
        }
        return '?';
    }

    const CachedGlyph& getGlyph(int sizePx, uint32_t cp, float scale) {
        const uint64_t key = (static_cast<uint64_t>(sizePx) << 32) | cp;
        auto it = m_cache.find(key);
        if (it != m_cache.end()) return it->second;

        CachedGlyph g{};
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&m_font, static_cast<int>(cp), &adv, &lsb);
        g.advance = static_cast<int>(adv * scale + 0.5f);

        int w = 0, h = 0, xoff = 0, yoff = 0;
        unsigned char* bmp = stbtt_GetCodepointBitmap(&m_font, scale, scale, static_cast<int>(cp), &w, &h, &xoff, &yoff);
        if (bmp && w > 0 && h > 0) {
            g.w = w;
            g.h = h;
            g.xoff = xoff;
            g.yoff = yoff;
            g.bmp.assign(bmp, bmp + static_cast<size_t>(w) * h);
        }
        if (bmp) stbtt_FreeBitmap(bmp, nullptr);

        auto [ins, _] = m_cache.emplace(key, std::move(g));
        return ins->second;
    }

    NWindow* m_nwin = nullptr;
    Framebuffer m_fb{};
    bool m_fbOk = false;
    uint32_t* m_buf = nullptr;
    int m_stridePx = kWinW;

    stbtt_fontinfo m_font{};
    bool m_fontOk = false;
    std::unordered_map<uint64_t, CachedGlyph> m_cache;
    std::vector<uint32_t> m_splashBg;
};

static std::string TruncateUtf8(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n) + "...";
}

// ============================================================================
// Data structures & HTTP helpers (libcurl + mbedtls)
// ============================================================================
struct GameItem {
    u64 tid = 0;
    std::string tidHex;
    std::string name;
    bool hasBg = false;
};

struct SgdbGameMatch {
    long long id = -1;
    std::string name;
    int releaseYear = 0;
};

struct HeroCandidate {
    std::string url;
    std::string thumb;
    int width = 0;
    int height = 0;
};

enum class FitMode {
    Cover = 0,    // Proportional fill 720p/1280p + drag left/right/up/down
    FitBlur = 1,  // Proportional fit 100% inside 720p (zero crop) + blurred margin fill
    Stretch = 2,  // Stretch entire image to 1280x720
};

struct AdjustParams {
    FitMode mode = FitMode::Cover;
    float zoom = 1.0f; // 1.0 .. 2.5
    float panX = 0.0f; // -1.0 .. +1.0
    float panY = 0.0f; // -1.0 .. +1.0
};

static const char* FitModeLabel(FitMode m) {
    switch (m) {
        case FitMode::Cover:   return "Preencher 720p (Arrastar)";
        case FitMode::FitBlur: return "Caber Tudo 720p (Sem Corte + Blur)";
        case FitMode::Stretch: return "Esticar 1280x720 (Sem Corte)";
    }
    return "Preencher 720p";
}

static size_t CurlWriteStr(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(static_cast<const char*>(ptr), size * nmemb);
    return size * nmemb;
}

static size_t CurlWriteFile(void* ptr, size_t size, size_t nmemb, void* userdata) {
    return std::fwrite(ptr, size, nmemb, static_cast<FILE*>(userdata));
}

static std::string UrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

static long HttpGet(const std::string& url, std::string& body, const std::string& bearer = "") {
    body.clear();
    CURL* curl = curl_easy_init();
    if (!curl) return 0;

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "User-Agent: qlaunch-dynbg-manager/1.0");
    if (!bearer.empty()) {
        std::string auth = "Authorization: Bearer " + bearer;
        headers = curl_slist_append(headers, auth.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteStr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    if (res == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return code;
}

static bool HttpDownloadFile(const std::string& url, const std::string& dstPath) {
    FILE* f = std::fopen(dstPath.c_str(), "wb");
    if (!f) return false;

    CURL* curl = curl_easy_init();
    if (!curl) {
        std::fclose(f);
        return false;
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "User-Agent: qlaunch-dynbg-manager/1.0");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteFile);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    if (res == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    std::fclose(f);
    return res == CURLE_OK && code >= 200 && code < 300;
}

// ============================================================================
// Image decode + Blur + Interactive Framing + Liquid Glass DXT1 encoder
// ============================================================================
static bool DecodeImageMemory(const std::string& bytes, ImageRGBA& out) {
    out = {};
    if (bytes.empty()) return false;
    int w = 0, h = 0, ch = 0;
    stbi_uc* px = stbi_load_from_memory(
        reinterpret_cast<const stbi_uc*>(bytes.data()),
        static_cast<int>(bytes.size()), &w, &h, &ch, 4);
    if (!px || w <= 0 || h <= 0) {
        if (px) stbi_image_free(px);
        return false;
    }
    out.w = w;
    out.h = h;
    out.px.assign(px, px + static_cast<size_t>(w) * h * 4);
    stbi_image_free(px);
    return true;
}

static bool DecodeImageFile(const std::string& path, ImageRGBA& out) {
    out = {};
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return DecodeImageMemory(data, out);
}

static void BoxBlurH(const std::vector<uint8_t>& src, std::vector<uint8_t>& dst, int w, int h, int radius) {
    const int diam = radius * 2 + 1;
    for (int y = 0; y < h; ++y) {
        const uint8_t* srow = src.data() + static_cast<size_t>(y) * w * 3;
        uint8_t* drow = dst.data() + static_cast<size_t>(y) * w * 3;
        int sumR = 0, sumG = 0, sumB = 0;
        for (int i = -radius; i <= radius; ++i) {
            int x = std::clamp(i, 0, w - 1);
            sumR += srow[x * 3 + 0];
            sumG += srow[x * 3 + 1];
            sumB += srow[x * 3 + 2];
        }
        for (int x = 0; x < w; ++x) {
            drow[x * 3 + 0] = static_cast<uint8_t>(sumR / diam);
            drow[x * 3 + 1] = static_cast<uint8_t>(sumG / diam);
            drow[x * 3 + 2] = static_cast<uint8_t>(sumB / diam);
            int xSub = std::clamp(x - radius, 0, w - 1);
            int xAdd = std::clamp(x + radius + 1, 0, w - 1);
            sumR += srow[xAdd * 3 + 0] - srow[xSub * 3 + 0];
            sumG += srow[xAdd * 3 + 1] - srow[xSub * 3 + 1];
            sumB += srow[xAdd * 3 + 2] - srow[xSub * 3 + 2];
        }
    }
}

static void BoxBlurV(const std::vector<uint8_t>& src, std::vector<uint8_t>& dst, int w, int h, int radius) {
    const int diam = radius * 2 + 1;
    const size_t stride = static_cast<size_t>(w) * 3;
    for (int x = 0; x < w; ++x) {
        int sumR = 0, sumG = 0, sumB = 0;
        for (int i = -radius; i <= radius; ++i) {
            int y = std::clamp(i, 0, h - 1);
            const uint8_t* p = src.data() + static_cast<size_t>(y) * stride + x * 3;
            sumR += p[0];
            sumG += p[1];
            sumB += p[2];
        }
        for (int y = 0; y < h; ++y) {
            uint8_t* dp = dst.data() + static_cast<size_t>(y) * stride + x * 3;
            dp[0] = static_cast<uint8_t>(sumR / diam);
            dp[1] = static_cast<uint8_t>(sumG / diam);
            dp[2] = static_cast<uint8_t>(sumB / diam);
            int ySub = std::clamp(y - radius, 0, h - 1);
            int yAdd = std::clamp(y + radius + 1, 0, h - 1);
            const uint8_t* pSub = src.data() + static_cast<size_t>(ySub) * stride + x * 3;
            const uint8_t* pAdd = src.data() + static_cast<size_t>(yAdd) * stride + x * 3;
            sumR += pAdd[0] - pSub[0];
            sumG += pAdd[1] - pSub[1];
            sumB += pAdd[2] - pSub[2];
        }
    }
}

static void BuildBlurredBackdrop(const ImageRGBA& src, std::vector<uint8_t>& outRgb1280x720) {
    constexpr int dstW = kWinW;
    constexpr int dstH = kWinH;
    outRgb1280x720.assign(static_cast<size_t>(dstW) * dstH * 3, 16);
    if (src.w <= 0 || src.h <= 0 || src.px.empty()) return;

    // Cover-scale into 1280x720 then blur heavily and dim slightly
    const double srcAsp = static_cast<double>(src.w) / src.h;
    const double dstAsp = static_cast<double>(dstW) / dstH;
    double cropW = src.w, cropH = src.h, cropX = 0.0, cropY = 0.0;
    if (srcAsp > dstAsp) {
        cropW = cropH * dstAsp;
        cropX = (src.w - cropW) * 0.5;
    } else {
        cropH = cropW / dstAsp;
        cropY = (src.h - cropH) * 0.5;
    }

    for (int y = 0; y < dstH; ++y) {
        int sy = std::clamp(static_cast<int>(cropY + (y * cropH) / dstH), 0, src.h - 1);
        const uint8_t* sr = src.px.data() + static_cast<size_t>(sy) * src.w * 4;
        uint8_t* dr = outRgb1280x720.data() + static_cast<size_t>(y) * dstW * 3;
        for (int x = 0; x < dstW; ++x) {
            int sx = std::clamp(static_cast<int>(cropX + (x * cropW) / dstW), 0, src.w - 1);
            dr[x * 3 + 0] = static_cast<uint8_t>((sr[sx * 4 + 0] * 170) >> 8);
            dr[x * 3 + 1] = static_cast<uint8_t>((sr[sx * 4 + 1] * 170) >> 8);
            dr[x * 3 + 2] = static_cast<uint8_t>((sr[sx * 4 + 2] * 170) >> 8);
        }
    }

    std::vector<uint8_t> tmp(outRgb1280x720.size());
    for (int pass = 0; pass < 3; ++pass) {
        BoxBlurH(outRgb1280x720, tmp, dstW, dstH, 20);
        BoxBlurV(tmp, outRgb1280x720, dstW, dstH, 20);
    }
}

// Renders src (RGBA) into 1280x720 RGB according to AdjustParams.
// If bilinear == false, uses fast nearest-neighbor for instant 60 FPS interactive preview.
static void RenderFramedRgb1280x720(
    const ImageRGBA& src,
    const AdjustParams& ap,
    const std::vector<uint8_t>* fitBlurBg,
    std::vector<uint8_t>& dst,
    bool bilinear) {

    constexpr int dstW = kWinW;
    constexpr int dstH = kWinH;
    dst.resize(static_cast<size_t>(dstW) * dstH * 3);
    if (src.w <= 0 || src.h <= 0 || src.px.empty()) {
        std::memset(dst.data(), 16, dst.size());
        return;
    }

    double viewW = src.w;
    double viewH = src.h;
    double cropX = 0.0;
    double cropY = 0.0;

    if (ap.mode == FitMode::Stretch) {
        viewW = src.w;
        viewH = src.h;
        cropX = 0.0;
        cropY = 0.0;
    } else {
        const double sx = static_cast<double>(dstW) / src.w;
        const double sy = static_cast<double>(dstH) / src.h;
        const double baseScale = (ap.mode == FitMode::Cover) ? std::max(sx, sy) : std::min(sx, sy);
        const double scale = baseScale * std::clamp(static_cast<double>(ap.zoom), 1.0, 2.5);

        viewW = dstW / scale;
        viewH = dstH / scale;

        if (viewW <= src.w) {
            double maxOffX = (src.w - viewW) * 0.5;
            cropX = maxOffX + std::clamp(static_cast<double>(ap.panX), -1.0, 1.0) * maxOffX;
        } else {
            // Centered with margin on left/right (FitBlur mode)
            cropX = -(viewW - src.w) * 0.5;
        }

        if (viewH <= src.h) {
            double maxOffY = (src.h - viewH) * 0.5;
            cropY = maxOffY + std::clamp(static_cast<double>(ap.panY), -1.0, 1.0) * maxOffY;
        } else {
            // Centered with margin on top/bottom (FitBlur mode)
            cropY = -(viewH - src.h) * 0.5;
        }
    }

    const bool hasBlurBg = fitBlurBg && fitBlurBg->size() == dst.size();
    const double stepX = viewW / dstW;
    const double stepY = viewH / dstH;

    for (int y = 0; y < dstH; ++y) {
        const double sy = cropY + (y + 0.5) * stepY - 0.5;
        uint8_t* out = dst.data() + static_cast<size_t>(y) * dstW * 3;
        const uint8_t* bgRow = hasBlurBg ? (fitBlurBg->data() + static_cast<size_t>(y) * dstW * 3) : nullptr;

        if (sy < -0.5 || sy > src.h - 0.5) {
            if (bgRow) std::memcpy(out, bgRow, static_cast<size_t>(dstW) * 3);
            else std::memset(out, 14, static_cast<size_t>(dstW) * 3);
            continue;
        }

        if (!bilinear) {
            int iy = std::clamp(static_cast<int>(sy + 0.5), 0, src.h - 1);
            const uint8_t* sr = src.px.data() + static_cast<size_t>(iy) * src.w * 4;
            double sx = cropX + 0.5 * stepX - 0.5;
            for (int x = 0; x < dstW; ++x) {
                if (sx < -0.5 || sx > src.w - 0.5) {
                    if (bgRow) {
                        out[x * 3 + 0] = bgRow[x * 3 + 0];
                        out[x * 3 + 1] = bgRow[x * 3 + 1];
                        out[x * 3 + 2] = bgRow[x * 3 + 2];
                    } else {
                        out[x * 3 + 0] = 14; out[x * 3 + 1] = 14; out[x * 3 + 2] = 18;
                    }
                } else {
                    int ix = std::clamp(static_cast<int>(sx + 0.5), 0, src.w - 1);
                    out[x * 3 + 0] = sr[ix * 4 + 0];
                    out[x * 3 + 1] = sr[ix * 4 + 1];
                    out[x * 3 + 2] = sr[ix * 4 + 2];
                }
                sx += stepX;
            }
        } else {
            double csy = std::clamp(sy, 0.0, static_cast<double>(src.h - 1));
            int y0 = static_cast<int>(csy);
            int y1 = std::min(y0 + 1, src.h - 1);
            int fy = static_cast<int>((csy - y0) * 256.0);
            int ify = 256 - fy;
            const uint8_t* r0 = src.px.data() + static_cast<size_t>(y0) * src.w * 4;
            const uint8_t* r1 = src.px.data() + static_cast<size_t>(y1) * src.w * 4;

            double sx = cropX + 0.5 * stepX - 0.5;
            for (int x = 0; x < dstW; ++x) {
                if (sx < -0.5 || sx > src.w - 0.5) {
                    if (bgRow) {
                        out[x * 3 + 0] = bgRow[x * 3 + 0];
                        out[x * 3 + 1] = bgRow[x * 3 + 1];
                        out[x * 3 + 2] = bgRow[x * 3 + 2];
                    } else {
                        out[x * 3 + 0] = 14; out[x * 3 + 1] = 14; out[x * 3 + 2] = 18;
                    }
                } else {
                    double csx = std::clamp(sx, 0.0, static_cast<double>(src.w - 1));
                    int x0 = static_cast<int>(csx);
                    int x1 = std::min(x0 + 1, src.w - 1);
                    int fx = static_cast<int>((csx - x0) * 256.0);
                    int ifx = 256 - fx;
                    for (int c = 0; c < 3; ++c) {
                        int top = (r0[x0 * 4 + c] * ifx + r0[x1 * 4 + c] * fx) >> 8;
                        int bot = (r1[x0 * 4 + c] * ifx + r1[x1 * 4 + c] * fx) >> 8;
                        out[x * 3 + c] = static_cast<uint8_t>((top * ify + bot * fy) >> 8);
                    }
                }
                sx += stepX;
            }
        }
    }
}

static inline float SdAsymRoundedBox(float px, float py, float cx, float cy, float hw, float hh, float rLeft, float rRight) {
    float r = (px < cx) ? rLeft : rRight;
    float qx = std::fabs(px - cx) - (hw - r);
    float qy = std::fabs(py - cy) - (hh - r);
    float ax = std::max(qx, 0.0f);
    float ay = std::max(qy, 0.0f);
    return std::sqrt(ax * ax + ay * ay) + std::min(std::max(qx, qy), 0.0f) - r;
}

static void DrawWordmarkTextRgba(std::vector<uint8_t>& rgba, int dstW, int dstH,
                                 int x, int y, int sizePx, int extraTracking, int boldPx, const char* text) {
    if (!g_sharedFont || !text) return;
    const float scale = stbtt_ScaleForPixelHeight(g_sharedFont, static_cast<float>(sizePx));
    int ascent = 0, descent = 0, lineGap = 0;
    stbtt_GetFontVMetrics(g_sharedFont, &ascent, &descent, &lineGap);
    const int baseline = y + static_cast<int>(ascent * scale);
    int penX = x;

    for (const char* p = text; *p; ++p) {
        int cp = static_cast<unsigned char>(*p);
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(g_sharedFont, cp, &adv, &lsb);
        int gw = 0, gh = 0, gxoff = 0, gyoff = 0;
        unsigned char* bmp = stbtt_GetCodepointBitmap(g_sharedFont, scale, scale, cp, &gw, &gh, &gxoff, &gyoff);
        if (bmp && gw > 0 && gh > 0) {
            for (int bx = 0; bx <= boldPx; ++bx) {
                for (int by = 0; by <= (boldPx > 0 ? 1 : 0); ++by) {
                    const int ox = penX + gxoff + bx;
                    const int oy = baseline + gyoff + by;
                    for (int row = 0; row < gh; ++row) {
                        int py = oy + row;
                        if (py < 0 || py >= dstH) continue;
                        uint8_t* dstRow = rgba.data() + static_cast<size_t>(py) * dstW * 4;
                        for (int col = 0; col < gw; ++col) {
                            uint8_t a = bmp[row * gw + col];
                            if (a == 0) continue;
                            int px = ox + col;
                            if (px < 0 || px >= dstW) continue;
                            // Soft shadow first on pass 0
                            if (bx == 0 && by == 0 && py + 3 < dstH && px + 2 < dstW) {
                                uint8_t* sh = rgba.data() + (static_cast<size_t>(py + 3) * dstW + (px + 2)) * 4;
                                float sa = (a / 255.0f) * 0.35f;
                                sh[0] = static_cast<uint8_t>(sh[0] * (1.0f - sa));
                                sh[1] = static_cast<uint8_t>(sh[1] * (1.0f - sa));
                                sh[2] = static_cast<uint8_t>(sh[2] * (1.0f - sa));
                            }
                            float cov = (a / 255.0f) * 0.96f;
                            float inv = 1.0f - cov;
                            dstRow[px * 4 + 0] = static_cast<uint8_t>(dstRow[px * 4 + 0] * inv + 250.0f * cov);
                            dstRow[px * 4 + 1] = static_cast<uint8_t>(dstRow[px * 4 + 1] * inv + 252.0f * cov);
                            dstRow[px * 4 + 2] = static_cast<uint8_t>(dstRow[px * 4 + 2] * inv + 255.0f * cov);
                        }
                    }
                }
            }
        }
        if (bmp) stbtt_FreeBitmap(bmp, nullptr);
        penX += static_cast<int>(adv * scale + 0.5f) + extraTracking;
    }
}

static void DrawCenteredSwitchLogo(std::vector<uint8_t>& rgba, int dstW, int dstH, float /*cx*/, float cy) {
    // If user placed a custom transparent PNG at sdmc:/config/qlaunch-dynbg/lock_logo.png, composite it cleanly!
    ImageRGBA customLogo;
    if (FileExists(kLockLogo) && DecodeImageFile(kLockLogo, customLogo) && customLogo.w > 0 && customLogo.h > 0) {
        const float maxW = 680.0f;
        const float maxH = 210.0f;
        const float sc = std::min(maxW / customLogo.w, maxH / customLogo.h);
        const int tw = std::max(1, static_cast<int>(customLogo.w * sc + 0.5f));
        const int th = std::max(1, static_cast<int>(customLogo.h * sc + 0.5f));
        const int ox = (dstW - tw) / 2;
        const int oy = static_cast<int>(cy) - th / 2;

        for (int y = 0; y < th; ++y) {
            int dy = oy + y;
            if (dy < 0 || dy >= dstH) continue;
            int sy = (y * customLogo.h) / th;
            const uint8_t* sr = customLogo.px.data() + static_cast<size_t>(sy) * customLogo.w * 4;
            uint8_t* dr = rgba.data() + static_cast<size_t>(dy) * dstW * 4;
            for (int x = 0; x < tw; ++x) {
                int dx = ox + x;
                if (dx < 0 || dx >= dstW) continue;
                int sx = (x * customLogo.w) / tw;
                uint8_t a = sr[sx * 4 + 3];
                if (a == 0) continue;
                float af = a / 255.0f;
                // Soft drop shadow behind logo
                if (dy + 4 < dstH && dx + 2 < dstW) {
                    uint8_t* sh = rgba.data() + (static_cast<size_t>(dy + 4) * dstW + (dx + 2)) * 4;
                    float sa = af * 0.35f;
                    sh[0] = static_cast<uint8_t>(sh[0] * (1.0f - sa));
                    sh[1] = static_cast<uint8_t>(sh[1] * (1.0f - sa));
                    sh[2] = static_cast<uint8_t>(sh[2] * (1.0f - sa));
                }
                float inv = 1.0f - af;
                dr[dx * 4 + 0] = static_cast<uint8_t>(dr[dx * 4 + 0] * inv + sr[sx * 4 + 0] * af);
                dr[dx * 4 + 1] = static_cast<uint8_t>(dr[dx * 4 + 1] * inv + sr[sx * 4 + 1] * af);
                dr[dx * 4 + 2] = static_cast<uint8_t>(dr[dx * 4 + 2] * inv + sr[sx * 4 + 2] * af);
            }
        }
        return;
    }

    // Built-in crisp horizontal lockup: [Asymmetric Joy-Con]  NINTENDO / SWITCH
    const float iconCx = g_sharedFont ? 388.0f : 640.0f;
    const float lx = iconCx - 37.0f;
    const float rx = iconCx + 37.0f;
    int x0 = std::max(0, static_cast<int>(iconCx - 90.0f));
    int x1 = std::min(dstW - 1, static_cast<int>(iconCx + 90.0f));
    int y0 = std::max(0, static_cast<int>(cy - 90.0f));
    int y1 = std::min(dstH - 1, static_cast<int>(cy + 90.0f));

    auto logoSdf = [&](float px, float py) -> float {
        float lOut = SdAsymRoundedBox(px, py, lx, cy, 30.0f, 70.0f, 26.0f, 4.0f);
        float lIn  = SdAsymRoundedBox(px, py, lx, cy, 17.0f, 57.0f, 14.0f, 2.0f);
        float lDot = std::hypot(px - lx, py - (cy - 22.0f)) - 12.0f;
        float rOut = SdAsymRoundedBox(px, py, rx, cy, 30.0f, 70.0f, 4.0f, 26.0f);
        float rDot = std::hypot(px - rx, py - (cy + 16.0f)) - 12.0f;
        float lShape = std::min(std::max(lOut, -lIn), lDot);
        float rShape = std::max(rOut, -rDot);
        return std::min(lShape, rShape);
    };

    for (int y = y0; y <= y1; ++y) {
        const float fy = static_cast<float>(y) + 0.5f;
        uint8_t* oRow = rgba.data() + static_cast<size_t>(y) * dstW * 4;
        for (int x = x0; x <= x1; ++x) {
            const float fx = static_cast<float>(x) + 0.5f;
            const float d = logoSdf(fx, fy);
            const float ds = logoSdf(fx, fy - 4.0f);
            if (ds < 14.0f && d > 0.0f) {
                float st = std::clamp(1.0f - std::max(ds, 0.0f) / 14.0f, 0.0f, 1.0f);
                float sh = 1.0f - 0.35f * st * st;
                oRow[x * 4 + 0] = static_cast<uint8_t>(oRow[x * 4 + 0] * sh);
                oRow[x * 4 + 1] = static_cast<uint8_t>(oRow[x * 4 + 1] * sh);
                oRow[x * 4 + 2] = static_cast<uint8_t>(oRow[x * 4 + 2] * sh);
            }
            if (d < 1.5f) {
                float cov = std::clamp((1.5f - d) / 3.0f, 0.0f, 1.0f) * 0.96f;
                float inv = 1.0f - cov;
                oRow[x * 4 + 0] = static_cast<uint8_t>(oRow[x * 4 + 0] * inv + 250.0f * cov);
                oRow[x * 4 + 1] = static_cast<uint8_t>(oRow[x * 4 + 1] * inv + 252.0f * cov);
                oRow[x * 4 + 2] = static_cast<uint8_t>(oRow[x * 4 + 2] * inv + 255.0f * cov);
            }
        }
    }

    if (g_sharedFont) {
        DrawWordmarkTextRgba(rgba, dstW, dstH, 504, static_cast<int>(cy) - 62, 46, 16, 2, "NINTENDO");
        DrawWordmarkTextRgba(rgba, dstW, dstH, 498, static_cast<int>(cy) - 10, 92, 10, 3, "SWITCH");
    }
}

static bool WriteRgbaAsDxt1(const std::vector<uint8_t>& rgba, int dstW, int dstH, const std::string& dxtPath) {
    std::vector<uint8_t> dxt1(static_cast<size_t>((dstW / 4) * (dstH / 4) * 8));
    dynbg::img::EncodeDxt1(rgba.data(), dstW, dstH, dxt1.data());
    FILE* df = std::fopen(dxtPath.c_str(), "wb");
    if (!df) return false;
    bool ok = std::fwrite(dxt1.data(), 1, dxt1.size(), df) == dxt1.size();
    std::fclose(df);
    return ok;
}

struct BlurConfig {
    int homeBlurPct = 0;   // 0..100 (0 = desligado)
    int lockBlurPct = 20;  // 0..100 (0 = desligado)
    int setBlurPct  = 50;  // 0..100 (0 = desligado)
    bool lockLogo   = true;
};

static BlurConfig g_blurCfg{};

static BlurConfig LoadBlurConfig() {
    BlurConfig c{};
    std::ifstream in(kCfgPath);
    if (!in) return c;
    std::string line;
    while (std::getline(in, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        int iv = std::atoi(v.c_str());
        if (k == "home_blur") c.homeBlurPct = std::clamp((iv / 10) * 10, 0, 100);
        else if (k == "lock_blur") c.lockBlurPct = std::clamp((iv / 10) * 10, 0, 100);
        else if (k == "set_blur") c.setBlurPct = std::clamp((iv / 10) * 10, 0, 100);
        else if (k == "lock_logo") c.lockLogo = (iv != 0);
    }
    return c;
}

static void SaveBlurConfig(const BlurConfig& c) {
    EnsureDirs(kCfgDir);
    std::ofstream out(kCfgPath, std::ios::trunc);
    if (!out) return;
    out << "home_blur=" << c.homeBlurPct << "\n";
    out << "lock_blur=" << c.lockBlurPct << "\n";
    out << "set_blur="  << c.setBlurPct  << "\n";
    out << "lock_logo=" << (c.lockLogo ? 1 : 0) << "\n";
}

static std::vector<uint8_t> MakeBlurredRgb(const std::vector<uint8_t>& src, int w, int h, int blurPct) {
    std::vector<uint8_t> a = src;
    if (blurPct <= 0) return a;
    int radius = std::max(1, (blurPct * 30 + 50) / 100);
    std::vector<uint8_t> b(src.size());
    for (int pass = 0; pass < 3; ++pass) {
        BoxBlurH(a, b, w, h, radius);
        BoxBlurV(b, a, w, h, radius);
    }
    return a;
}

static bool RenderAllVariantsAndSaveDxt1(const std::vector<uint8_t>& rgb1280x720, const std::string& jpgPath) {
    constexpr int dstW = kWinW;
    constexpr int dstH = kWinH;
    if (rgb1280x720.size() != static_cast<size_t>(dstW) * dstH * 3) return false;

    std::string basePath = jpgPath;
    if (basePath.size() > 4 && basePath.substr(basePath.size() - 4) == ".jpg")
        basePath = basePath.substr(0, basePath.size() - 4);

    // ------------------------------------------------------------------
    // 1) HOME MENU (<TITLEID>.dxt1) — optional homeBlurPct (default 0%)
    // ------------------------------------------------------------------
    std::vector<uint8_t> homeRgb = MakeBlurredRgb(rgb1280x720, dstW, dstH, g_blurCfg.homeBlurPct);
    std::vector<uint8_t> rgba(static_cast<size_t>(dstW) * dstH * 4);
    for (int y = 0; y < dstH; ++y) {
        const int shade = 236 - (y * 32) / dstH;
        const uint8_t* srcRow = homeRgb.data() + static_cast<size_t>(y) * dstW * 3;
        uint8_t* outRow = rgba.data() + static_cast<size_t>(y) * dstW * 4;
        for (int x = 0; x < dstW; ++x) {
            outRow[x * 4 + 0] = static_cast<uint8_t>((srcRow[x * 3 + 0] * shade) >> 8);
            outRow[x * 4 + 1] = static_cast<uint8_t>((srcRow[x * 3 + 1] * shade) >> 8);
            outRow[x * 4 + 2] = static_cast<uint8_t>((srcRow[x * 3 + 2] * shade) >> 8);
            outRow[x * 4 + 3] = 255;
        }
    }
    if (!WriteRgbaAsDxt1(rgba, dstW, dstH, basePath + ".dxt1")) return false;

    // ------------------------------------------------------------------
    // 2) LOCKSCREEN (<TITLEID>_lock.dxt1) — optional lockBlurPct (0..100%) + optional logo
    // ------------------------------------------------------------------
    std::vector<uint8_t> lockRgb = MakeBlurredRgb(rgb1280x720, dstW, dstH, g_blurCfg.lockBlurPct);
    for (int y = 0; y < dstH; ++y) {
        const uint8_t* srcRow = lockRgb.data() + static_cast<size_t>(y) * dstW * 3;
        uint8_t* outRow = rgba.data() + static_cast<size_t>(y) * dstW * 4;
        for (int x = 0; x < dstW; ++x) {
            outRow[x * 4 + 0] = static_cast<uint8_t>((srcRow[x * 3 + 0] * 196) >> 8);
            outRow[x * 4 + 1] = static_cast<uint8_t>((srcRow[x * 3 + 1] * 196) >> 8);
            outRow[x * 4 + 2] = static_cast<uint8_t>((srcRow[x * 3 + 2] * 196) >> 8);
            outRow[x * 4 + 3] = 255;
        }
    }
    if (g_blurCfg.lockLogo) {
        DrawCenteredSwitchLogo(rgba, dstW, dstH, 640.0f, 340.0f);
    }
    WriteRgbaAsDxt1(rgba, dstW, dstH, basePath + "_lock.dxt1");

    // ------------------------------------------------------------------
    // 3) SETTINGS (<TITLEID>_blur.dxt1) — optional setBlurPct (0..100%)
    // ------------------------------------------------------------------
    std::vector<uint8_t> setRgb = MakeBlurredRgb(rgb1280x720, dstW, dstH, g_blurCfg.setBlurPct);
    for (int y = 0; y < dstH; ++y) {
        const uint8_t* srcRow = setRgb.data() + static_cast<size_t>(y) * dstW * 3;
        uint8_t* outRow = rgba.data() + static_cast<size_t>(y) * dstW * 4;
        for (int x = 0; x < dstW; ++x) {
            outRow[x * 4 + 0] = static_cast<uint8_t>((srcRow[x * 3 + 0] * 148) >> 8);
            outRow[x * 4 + 1] = static_cast<uint8_t>((srcRow[x * 3 + 1] * 148) >> 8);
            outRow[x * 4 + 2] = static_cast<uint8_t>((srcRow[x * 3 + 2] * 148) >> 8);
            outRow[x * 4 + 3] = 255;
        }
    }
    WriteRgbaAsDxt1(rgba, dstW, dstH, basePath + "_blur.dxt1");

    return true;
}

static bool SaveRgb1280x720AsJpgAndDxt1(const std::vector<uint8_t>& rgb, const std::string& jpgPath) {
    constexpr int dstW = kWinW;
    constexpr int dstH = kWinH;
    if (rgb.size() != static_cast<size_t>(dstW) * dstH * 3) return false;

    EnsureDirs(kCfgDir);

    FILE* fp = std::fopen(jpgPath.c_str(), "wb");
    if (!fp) return false;

    jpeg_compress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, fp);

    cinfo.image_width = dstW;
    cinfo.image_height = dstH;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 85, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(rgb.data() + static_cast<size_t>(cinfo.next_scanline) * dstW * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    std::fclose(fp);

    return RenderAllVariantsAndSaveDxt1(rgb, jpgPath);
}

static bool ReapplyFiltersFromJpg(const std::string& jpgPath) {
    ImageRGBA img;
    if (!DecodeImageFile(jpgPath, img)) return false;
    AdjustParams ap;
    ap.mode = FitMode::Stretch;
    std::vector<uint8_t> rgb;
    RenderFramedRgb1280x720(img, ap, nullptr, rgb, true);
    return RenderAllVariantsAndSaveDxt1(rgb, jpgPath);
}

static bool DecodeScaleAndSaveBg(const std::string& imgBytes, const std::string& jpgPath) {
    ImageRGBA img;
    if (!DecodeImageMemory(imgBytes, img)) return false;
    AdjustParams ap;
    ap.mode = FitMode::Cover;
    std::vector<uint8_t> rgb;
    RenderFramedRgb1280x720(img, ap, nullptr, rgb, true);
    return SaveRgb1280x720AsJpgAndDxt1(rgb, jpgPath);
}

// ============================================================================
// Switch utilities (Keyboard, Title list, SteamGridDB, GitHub Auto-Updater)
// ============================================================================
static bool ShowKeyboard(const char* header, const std::string& initial, std::string& out, int maxLen = 128) {
    SwkbdConfig kbd{};
    if (R_FAILED(swkbdCreate(&kbd, 0))) return false;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, header);
    swkbdConfigSetStringLenMax(&kbd, maxLen);
    if (!initial.empty()) swkbdConfigSetInitialText(&kbd, initial.c_str());

    char buf[256]{};
    Result rc = swkbdShow(&kbd, buf, sizeof(buf));
    swkbdClose(&kbd);
    if (R_SUCCEEDED(rc)) {
        out = buf;
        return true;
    }
    return false;
}

static std::string LoadApiKey() {
    std::ifstream in(kKeyPath);
    std::string key;
    if (in) std::getline(in, key);
    while (!key.empty() && (key.back() == '\r' || key.back() == '\n' || key.back() == ' '))
        key.pop_back();
    return key;
}

static void SaveApiKey(const std::string& key) {
    EnsureDirs(kCfgDir);
    std::ofstream out(kKeyPath, std::ios::trunc);
    out << key;
}

static std::string BgPathFor(const std::string& tidHex) {
    return std::string(kCfgDir) + "/" + tidHex + ".jpg";
}

static bool HasBgFor(const std::string& tidHex) {
    return FileExists(std::string(kCfgDir) + "/" + tidHex + ".dxt1") ||
           FileExists(BgPathFor(tidHex));
}

static std::vector<GameItem> LoadInstalledGames(
    const std::function<void(int cur, int total, const std::string& name)>& onProgress) {
    std::vector<GameItem> list;
    std::vector<NsApplicationRecord> recs(512);
    s32 count = 0;
    if (R_FAILED(nsListApplicationRecord(recs.data(), static_cast<s32>(recs.size()), 0, &count)))
        return list;

    if (count <= 0) return list;
    list.reserve(static_cast<size_t>(count));

    auto* ctrl = new NsApplicationControlData{};
    for (s32 i = 0; i < count; ++i) {
        const u64 tid = recs[i].application_id;
        if (tid == 0) continue;

        char hexBuf[24];
        std::snprintf(hexBuf, sizeof(hexBuf), "%016lX", static_cast<unsigned long>(tid));

        std::string name = hexBuf;
        std::memset(ctrl, 0, sizeof(*ctrl));
        u64 actualSize = 0;
        if (R_SUCCEEDED(nsGetApplicationControlData(NsApplicationControlSource_Storage, tid, ctrl, sizeof(*ctrl), &actualSize))) {
            NacpLanguageEntry* lang = nullptr;
            if (R_SUCCEEDED(nacpGetLanguageEntry(&ctrl->nacp, &lang)) && lang && lang->name[0] != '\0') {
                name = lang->name;
            }
        }

        if (onProgress && (i == 0 || i == count - 1 || (i % 3) == 0)) {
            onProgress(i + 1, count, name);
        }

        GameItem g;
        g.tid = tid;
        g.tidHex = hexBuf;
        g.name = name;
        g.hasBg = HasBgFor(g.tidHex);
        list.push_back(std::move(g));
    }
    delete ctrl;
    return list;
}

static std::vector<SgdbGameMatch> SearchSgdbGames(const std::string& apiKey, const std::string& query, std::string& errOut) {
    std::vector<SgdbGameMatch> matches;
    errOut.clear();
    if (apiKey.empty()) {
        errOut = "Define primeiro a tua chave SteamGridDB (botao Y no menu principal).";
        return matches;
    }

    std::string resp;
    std::string url = "https://www.steamgriddb.com/api/v2/search/autocomplete/" + UrlEncode(query);
    long code = HttpGet(url, resp, apiKey);
    if (code == 401) {
        errOut = "Chave API SteamGridDB invalida (HTTP 401).";
        return matches;
    }
    if (code != 200) {
        errOut = "Erro na pesquisa SteamGridDB (HTTP " + std::to_string(code) + ").";
        return matches;
    }

    json_error_t jerr{};
    json_t* root = json_loads(resp.c_str(), 0, &jerr);
    if (!root) {
        errOut = "Resposta JSON invalida da SteamGridDB.";
        return matches;
    }

    json_t* data = json_object_get(root, "data");
    if (json_is_array(data)) {
        size_t n = std::min<size_t>(json_array_size(data), 10);
        for (size_t i = 0; i < n; ++i) {
            json_t* item = json_array_get(data, i);
            json_t* idVal = json_object_get(item, "id");
            json_t* nameVal = json_object_get(item, "name");
            if (!json_is_integer(idVal) || !json_is_string(nameVal)) continue;
            SgdbGameMatch m;
            m.id = json_integer_value(idVal);
            m.name = json_string_value(nameVal);
            json_t* relVal = json_object_get(item, "release_date");
            if (json_is_integer(relVal)) {
                time_t ts = static_cast<time_t>(json_integer_value(relVal));
                if (ts > 0) {
                    struct tm* tmv = std::gmtime(&ts);
                    if (tmv) m.releaseYear = tmv->tm_year + 1900;
                }
            }
            matches.push_back(std::move(m));
        }
    }
    json_decref(root);

    if (matches.empty()) {
        errOut = "Nenhum jogo parecido encontrado para \"" + query + "\". Carrega Y para pesquisar outro nome ou X para importar do SD.";
    }
    return matches;
}

static std::vector<HeroCandidate> FetchSgdbHeroesByGameId(const std::string& apiKey, long long gameId, std::string& errOut) {
    std::vector<HeroCandidate> heroes;
    errOut.clear();
    if (gameId < 0) {
        errOut = "ID de jogo invalido.";
        return heroes;
    }

    std::string hResp;
    std::string hUrl = "https://www.steamgriddb.com/api/v2/heroes/game/" + std::to_string(gameId)
                     + "?types=static&mimes=image/jpeg,image/png";
    long hCode = HttpGet(hUrl, hResp, apiKey);
    if (hCode != 200) {
        errOut = "Erro ao listar fundos (HTTP " + std::to_string(hCode) + ").";
        return heroes;
    }

    json_error_t jerr{};
    json_t* hRoot = json_loads(hResp.c_str(), 0, &jerr);
    if (!hRoot) {
        errOut = "Resposta JSON invalida ao listar fundos.";
        return heroes;
    }
    json_t* hData = json_object_get(hRoot, "data");
    if (json_is_array(hData)) {
        size_t n = std::min<size_t>(json_array_size(hData), 18);
        for (size_t i = 0; i < n; ++i) {
            json_t* it = json_array_get(hData, i);
            json_t* u = json_object_get(it, "url");
            json_t* t = json_object_get(it, "thumb");
            if (!json_is_string(u)) continue;
            HeroCandidate hc;
            hc.url = json_string_value(u);
            hc.thumb = json_is_string(t) ? json_string_value(t) : hc.url;
            json_t* wv = json_object_get(it, "width");
            json_t* hv = json_object_get(it, "height");
            hc.width = json_is_integer(wv) ? static_cast<int>(json_integer_value(wv)) : 0;
            hc.height = json_is_integer(hv) ? static_cast<int>(json_integer_value(hv)) : 0;
            heroes.push_back(std::move(hc));
        }
    }
    json_decref(hRoot);

    if (heroes.empty()) errOut = "Este jogo nao tem fundos (heroes) na SteamGridDB.";
    return heroes;
}

static uint16_t Rd16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
static uint32_t Rd32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24));
}

static bool ExtractZipToSdmc(const std::string& zipPath, int& extractedCount) {
    extractedCount = 0;
    std::ifstream in(zipPath, std::ios::binary);
    if (!in) return false;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    if (data.size() < 22) return false;

    size_t eocd = std::string::npos;
    const size_t minOff = data.size() > 65557 ? data.size() - 65557 : 0;
    for (size_t i = data.size() - 22; ; --i) {
        if (Rd32(&data[i]) == 0x06054B50u) { eocd = i; break; }
        if (i == minOff) break;
    }
    if (eocd == std::string::npos) return false;

    const uint16_t totalEntries = Rd16(&data[eocd + 10]);
    const uint32_t cdOff = Rd32(&data[eocd + 16]);
    size_t pos = cdOff;

    for (uint16_t i = 0; i < totalEntries && pos + 46 <= data.size(); ++i) {
        if (Rd32(&data[pos]) != 0x02014B50u) break;
        const uint16_t method   = Rd16(&data[pos + 10]);
        const uint32_t compSize = Rd32(&data[pos + 20]);
        const uint32_t uncompSz = Rd32(&data[pos + 24]);
        const uint16_t nameLen  = Rd16(&data[pos + 28]);
        const uint16_t extraLen = Rd16(&data[pos + 30]);
        const uint16_t commLen  = Rd16(&data[pos + 32]);
        const uint32_t locOff   = Rd32(&data[pos + 42]);

        if (pos + 46 + nameLen > data.size()) break;
        std::string rel(reinterpret_cast<const char*>(&data[pos + 46]), nameLen);
        pos += 46 + nameLen + extraLen + commLen;

        if (rel.empty() || rel.back() == '/' || rel.find("..") != std::string::npos) continue;
        if (locOff + 30 > data.size() || Rd32(&data[locOff]) != 0x04034B50u) return false;

        const uint16_t locNameLen  = Rd16(&data[locOff + 26]);
        const uint16_t locExtraLen = Rd16(&data[locOff + 28]);
        const size_t payloadOff = static_cast<size_t>(locOff) + 30 + locNameLen + locExtraLen;
        if (payloadOff + compSize > data.size()) return false;

        std::vector<uint8_t> outBytes;
        if (method == 0) {
            outBytes.assign(data.begin() + payloadOff, data.begin() + payloadOff + compSize);
        } else if (method == 8) {
            outBytes.resize(uncompSz);
            z_stream zs{};
            zs.next_in = &data[payloadOff];
            zs.avail_in = compSize;
            zs.next_out = outBytes.data();
            zs.avail_out = uncompSz;
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
            int zrc = inflate(&zs, Z_FINISH);
            inflateEnd(&zs);
            if (zrc != Z_STREAM_END) return false;
        } else {
            continue;
        }

        std::string dst = "sdmc:/" + rel;
        std::string tmp = dst + ".tmp";
        EnsureDirs(ParentDir(dst));
        FILE* out = std::fopen(tmp.c_str(), "wb");
        if (!out) return false;
        if (!outBytes.empty()) std::fwrite(outBytes.data(), 1, outBytes.size(), out);
        std::fclose(out);
        std::remove(dst.c_str());
        if (std::rename(tmp.c_str(), dst.c_str()) == 0) ++extractedCount;
    }
    return extractedCount > 0;
}

static std::string RunGitHubAutoUpdate() {
    std::string resp;
    std::string apiUrl = std::string("https://api.github.com/repos/") + kRepoSlug + "/releases/latest";
    long code = HttpGet(apiUrl, resp);
    if (code != 200)
        return "Erro ao contactar GitHub (HTTP " + std::to_string(code) + ").";

    json_error_t jerr{};
    json_t* root = json_loads(resp.c_str(), 0, &jerr);
    if (!root) return "Erro ao ler release do GitHub.";

    std::string relName = "latest";
    if (json_t* n = json_object_get(root, "name"); json_is_string(n))
        relName = json_string_value(n);

    std::string dlUrl;
    if (json_t* assets = json_object_get(root, "assets"); json_is_array(assets)) {
        for (size_t i = 0; i < json_array_size(assets); ++i) {
            json_t* a = json_array_get(assets, i);
            json_t* an = json_object_get(a, "name");
            json_t* au = json_object_get(a, "browser_download_url");
            if (json_is_string(an) && json_is_string(au) &&
                std::strcmp(json_string_value(an), "qlaunch-dynbg.zip") == 0) {
                dlUrl = json_string_value(au);
                break;
            }
        }
    }
    json_decref(root);

    if (dlUrl.empty()) return "qlaunch-dynbg.zip nao encontrado na release.";

    std::string zipPath = std::string(kCfgDir) + "/update.zip";
    if (!HttpDownloadFile(dlUrl, zipPath))
        return "Falha ao transferir " + relName + ".";

    int count = 0;
    bool ok = ExtractZipToSdmc(zipPath, count);
    std::remove(zipPath.c_str());
    if (!ok) return "Falha ao extrair a atualizacao.";

    return "Atualizado (" + relName + ", " + std::to_string(count) + " ficheiros)! Reabre o Manager ou reinicia.";
}

// ============================================================================
// Main
// ============================================================================
enum class Screen {
    Main,
    GameSearch,
    HeroPicker,
    SdImport,
    Adjust,
    BlurSettings,
};

int main(int, char**) {
    // 1) Initialize font + framebuffer FIRST so there is ZERO black screen!
    Result rcPl = plInitialize(PlServiceType_User);
    PlFontData fontData{};
    const void* ttfPtr = nullptr;
    if (R_SUCCEEDED(rcPl) && R_SUCCEEDED(plGetSharedFontByType(&fontData, PlSharedFontType_Standard))) {
        ttfPtr = fontData.address;
    }

    Canvas ui;
    if (!ui.init(ttfPtr)) {
        if (R_SUCCEEDED(rcPl)) plExit();
        return 1;
    }

    const Color kBg      {14, 18, 27, 255};
    const Color kPanel   {24, 31, 46, 255};
    const Color kRow     {31, 41, 59, 255};
    const Color kRowSel  {38, 56, 84, 255};
    const Color kAccent  {56, 189, 248, 255};
    const Color kGreen   {34, 197, 94, 255};
    const Color kAmber   {251, 191, 36, 255};
    const Color kText    {241, 245, 249, 255};
    const Color kMuted   {148, 163, 184, 255};
    const Color kBoxBg   {10, 14, 22, 255};
    const Color kBorder  {51, 65, 85, 255};

    auto renderSplash = [&](float progress01, const std::string& stepTitle, const std::string& detail) {
        float p = std::clamp(progress01, 0.0f, 1.0f);
        ui.beginFrame();
        ui.drawSplashBg();

        // Centered Liquid Glass card
        const int cw = 720, ch = 300;
        const int cx = (kWinW - cw) / 2;
        const int cy = (kWinH - ch) / 2;
        ui.fillRoundedRect(cx, cy, cw, ch, 28.0f, Color{15, 23, 42, 185}, Color{200, 235, 255, 115}, 2.0f);

        ui.drawTextCentered(kWinW / 2, cy + 40, 38, kText, "qlaunch-dynbg Manager");
        ui.drawTextCentered(kWinW / 2, cy + 88, 18, kAccent,
            "CardsNX Liquid Glass  |  Build #" + std::to_string(DYNBG_BUILD_NUM));

        // Progress bar track + fill
        const int bw = 580, bh = 22;
        const int bx = (kWinW - bw) / 2;
        const int by = cy + 150;
        ui.fillRoundedRect(bx, by, bw, bh, 11.0f, Color{8, 13, 24, 210}, Color{148, 163, 184, 90}, 1.5f);
        int fillW = static_cast<int>(bw * p);
        if (fillW >= 14) {
            ui.fillRoundedRect(bx + 2, by + 2, fillW - 4, bh - 4, 9.0f, kAccent);
        }

        std::string pct = std::to_string(static_cast<int>(p * 100.0f + 0.5f)) + "%";
        ui.drawTextCentered(kWinW / 2, by + 34, 20, kText, stepTitle + " (" + pct + ")");
        if (!detail.empty()) {
            ui.drawTextCentered(kWinW / 2, by + 68, 17, kMuted, TruncateUtf8(detail, 56));
        }
        ui.endFrame();
    };

    // Immediate frame #1 on screen!
    renderSplash(0.08f, "A preparar pastas e configuracoes...", kImportDir);

    EnsureDirs(kCfgDir);
    EnsureDirs(kImportDir);
    if (FILE* f = std::fopen(kLogPath, "w")) {
        std::fprintf(f, "[MGR] Pure libnx FB start build #%d\n", DYNBG_BUILD_NUM);
        std::fclose(f);
    }

    renderSplash(0.18f, "A iniciar servicos de rede e sistema...", "socket / libcurl / ns");
    Result rcSock = socketInitializeDefault();
    Result rcNs   = nsInitialize();
    curl_global_init(CURL_GLOBAL_DEFAULT);

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad{};
    padInitializeDefault(&pad);

    renderSplash(0.26f, "A ler chave SteamGridDB e opcoes...", kKeyPath);
    std::string apiKey = LoadApiKey();
    g_blurCfg = LoadBlurConfig();

    renderSplash(0.30f, "A procurar jogos e ports instalados...", "");
    std::vector<GameItem> games;
    if (R_SUCCEEDED(rcNs)) {
        games = LoadInstalledGames([&](int cur, int total, const std::string& name) {
            float frac = 0.30f + 0.65f * (static_cast<float>(cur) / std::max(1, total));
            renderSplash(frac,
                "A carregar jogos (" + std::to_string(cur) + "/" + std::to_string(total) + ")",
                name);
        });
    }

    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "[MGR] Loaded %zu games", games.size());
        MgrLog(buf);
    }

    renderSplash(0.98f, "A carregar pre-visualizacao...", "");

    // State variables
    Screen screen = Screen::Main;
    Screen adjustReturnScreen = Screen::Main;
    Screen sdReturnScreen = Screen::Main;

    int sel = 0;
    int scroll = 0;
    constexpr int kVisibleRows = 11;

    ImageRGBA previewImg;
    int previewForSel = -1;

    // SteamGridDB 10-game search state
    std::string searchQuery;
    std::vector<SgdbGameMatch> searchMatches;
    int searchSel = 0;

    // SteamGridDB hero picker state
    std::string pickerGameName;
    std::vector<HeroCandidate> pickerHeroes;
    int pickerSel = 0;
    ImageRGBA pickerPreviewImg;

    // SD Card Import state
    std::vector<std::string> importFiles;
    int importSel = 0;
    int importScroll = 0;
    ImageRGBA importPreviewImg;
    int importPreviewForSel = -1;

    // Blur settings screen state
    int blurSel = 0;
    ImageRGBA blurPreviewImg;
    int blurPreviewPct = -1;

    auto rebuildBlurPreview = [&]() {
        int pct = (blurSel == 0) ? g_blurCfg.lockBlurPct :
                  (blurSel == 1) ? g_blurCfg.homeBlurPct :
                  (blurSel == 2) ? g_blurCfg.setBlurPct  : g_blurCfg.lockBlurPct;
        if (pct == blurPreviewPct && !blurPreviewImg.px.empty()) return;
        blurPreviewPct = pct;
        blurPreviewImg = {};
        if (previewImg.w <= 0 || previewImg.h <= 0 || previewImg.px.empty()) return;
        // Downscale preview to 480x270 for instant live blur feedback!
        constexpr int pw = 480, ph = 270;
        std::vector<uint8_t> rgb(static_cast<size_t>(pw) * ph * 3);
        for (int y = 0; y < ph; ++y) {
            int sy = (y * previewImg.h) / ph;
            const uint8_t* sr = previewImg.px.data() + static_cast<size_t>(sy) * previewImg.w * 4;
            uint8_t* dr = rgb.data() + static_cast<size_t>(y) * pw * 3;
            for (int x = 0; x < pw; ++x) {
                int sx = (x * previewImg.w) / pw;
                dr[x * 3 + 0] = sr[sx * 4 + 0];
                dr[x * 3 + 1] = sr[sx * 4 + 1];
                dr[x * 3 + 2] = sr[sx * 4 + 2];
            }
        }
        if (pct > 0) {
            int rad = std::max(1, (pct * 12 + 50) / 100);
            std::vector<uint8_t> tmp(rgb.size());
            for (int pass = 0; pass < 3; ++pass) {
                BoxBlurH(rgb, tmp, pw, ph, rad);
                BoxBlurV(tmp, rgb, pw, ph, rad);
            }
        }
        blurPreviewImg.w = pw;
        blurPreviewImg.h = ph;
        blurPreviewImg.px.resize(static_cast<size_t>(pw) * ph * 4);
        for (size_t i = 0; i < static_cast<size_t>(pw) * ph; ++i) {
            blurPreviewImg.px[i * 4 + 0] = rgb[i * 3 + 0];
            blurPreviewImg.px[i * 4 + 1] = rgb[i * 3 + 1];
            blurPreviewImg.px[i * 4 + 2] = rgb[i * 3 + 2];
            blurPreviewImg.px[i * 4 + 3] = 255;
        }
    };

    // Interactive Preview & Adjust state
    ImageRGBA adjustSrc;
    std::vector<uint8_t> adjustBlurBg;
    std::vector<uint8_t> adjustFrameRgb;
    AdjustParams adjustParams{};
    bool adjustShowGuides = true;
    bool adjustDirty = true;

    std::string statusMsg = apiKey.empty()
        ? "Carrega em Y para inserir a tua chave da SteamGridDB (ou B para importar do SD)."
        : ("Pronto! " + std::to_string(games.size()) + " jogos/ports encontrados. (Build #" + std::to_string(DYNBG_BUILD_NUM) + ")");

    auto reloadMainPreview = [&]() {
        previewImg = {};
        previewForSel = sel;
        if (sel >= 0 && sel < static_cast<int>(games.size()) && games[sel].hasBg) {
            std::string p = BgPathFor(games[sel].tidHex);
            if (!FileExists(p)) p = std::string(kCfgDir) + "/" + games[sel].tidHex + ".png";
            DecodeImageFile(p, previewImg);
        }
    };

    auto reloadPickerPreview = [&]() {
        pickerPreviewImg = {};
        if (pickerSel >= 0 && pickerSel < static_cast<int>(pickerHeroes.size())) {
            std::string imgBytes;
            if (HttpGet(pickerHeroes[pickerSel].thumb, imgBytes) == 200 && !imgBytes.empty()) {
                DecodeImageMemory(imgBytes, pickerPreviewImg);
            }
        }
    };

    auto reloadImportPreview = [&]() {
        importPreviewImg = {};
        importPreviewForSel = importSel;
        if (importSel >= 0 && importSel < static_cast<int>(importFiles.size())) {
            std::string fullPath = std::string(kImportDir) + "/" + importFiles[importSel];
            DecodeImageFile(fullPath, importPreviewImg);
        }
    };

    auto enterSdImport = [&](Screen backTo) {
        sdReturnScreen = backTo;
        importFiles = ListImportImages();
        importSel = 0;
        importScroll = 0;
        importPreviewForSel = -1;
        reloadImportPreview();
        if (importFiles.empty()) {
            statusMsg = "Pasta vazia! Coloca imagens .jpg ou .png em sdmc:/config/qlaunch-dynbg/Import/";
        } else {
            statusMsg = std::to_string(importFiles.size()) + " imagem(ns) encontrada(s) em config/qlaunch-dynbg/Import/";
        }
        screen = Screen::SdImport;
    };

    auto enterAdjustWithImage = [&](ImageRGBA&& src, Screen backTo) {
        adjustSrc = std::move(src);
        adjustReturnScreen = backTo;
        adjustParams = AdjustParams{};
        adjustParams.mode = FitMode::Cover;
        adjustParams.zoom = 1.0f;
        adjustParams.panX = 0.0f;
        adjustParams.panY = 0.0f;
        adjustShowGuides = true;
        adjustBlurBg.clear();
        adjustDirty = true;
        screen = Screen::Adjust;
    };

    auto renderFrame = [&]() {
        ui.beginFrame();

        if (screen == Screen::Adjust) {
            if (adjustParams.mode == FitMode::FitBlur && adjustBlurBg.empty()) {
                BuildBlurredBackdrop(adjustSrc, adjustBlurBg);
            }
            if (adjustDirty || adjustFrameRgb.size() != static_cast<size_t>(kWinW) * kWinH * 3) {
                const auto* bgPtr = (adjustParams.mode == FitMode::FitBlur && !adjustBlurBg.empty()) ? &adjustBlurBg : nullptr;
                RenderFramedRgb1280x720(adjustSrc, adjustParams, bgPtr, adjustFrameRgb, false);
                adjustDirty = false;
            }
            ui.blitRgb1280x720(adjustFrameRgb);

            if (adjustShowGuides) {
                // Subtle outlines of the 5 lowered rounded game cards (y=312..636)
                for (int i = 0; i < 5; ++i) {
                    int cardCx = 176 + i * 232;
                    ui.fillRoundedRect(cardCx - 108, 312, 216, 324, 20.0f,
                        Color{0, 0, 0, 35}, Color{255, 255, 255, 85}, 1.5f);
                }
            }

            // Compact top HUD bar
            ui.fillRoundedRect(16, 12, kWinW - 32, 46, 14.0f, Color{10, 15, 26, 210}, Color{56, 189, 248, 140}, 1.5f);
            char zoomBuf[32];
            std::snprintf(zoomBuf, sizeof(zoomBuf), "%.0f%%", adjustParams.zoom * 100.0f);
            std::string topInfo = "Pre-visualizacao: " + TruncateUtf8(games[sel].name, 22)
                                + " | " + FitModeLabel(adjustParams.mode)
                                + " | Zoom: " + zoomBuf
                                + " | Lock Blur: " + (g_blurCfg.lockBlurPct == 0 ? std::string("OFF") : (std::to_string(g_blurCfg.lockBlurPct) + "%"));
            ui.drawText(30, 25, 16, kText, topInfo);

            // Compact bottom controls pill
            ui.fillRoundedRect(16, kWinH - 54, kWinW - 32, 44, 14.0f, Color{10, 15, 26, 220}, Color{148, 163, 184, 110}, 1.5f);
            ui.drawText(24, kWinH - 42, 15, kText,
                "(Setas) Arrastar  (L/R) Zoom  (ZL/ZR) Lock Blur %  (X) Modo 720p  (Y) Guias  (-) Reset  (A) APLICAR  (B) Voltar");

            ui.endFrame();
            return;
        }

        ui.fillRect(0, 0, kWinW, kWinH, kBg);

        // Header bar
        ui.fillRect(0, 0, kWinW, 64, kPanel);
        ui.drawText(28, 18, 28, kText, "qlaunch-dynbg Manager");
        std::string badge = "Build #" + std::to_string(DYNBG_BUILD_NUM)
                          + (apiKey.empty() ? "  |  SGDB: Sem chave (Y)" : "  |  SGDB: OK");
        ui.drawText(kWinW - 390, 23, 18, apiKey.empty() ? kAmber : kGreen, badge);

        if (screen == Screen::Main) {
            // Left list panel
            ui.fillRect(24, 80, 560, 566, kPanel);
            for (int i = 0; i < kVisibleRows; ++i) {
                int idx = scroll + i;
                if (idx >= static_cast<int>(games.size())) break;
                const auto& g = games[idx];
                int y = 90 + i * 50;
                bool isSel = (idx == sel);
                ui.fillRect(34, y, 540, 44, isSel ? kRowSel : kRow);
                if (isSel) ui.drawBorder(34, y, 540, 44, kAccent, 2);

                ui.drawText(46, y + 11, 22, kText, TruncateUtf8(g.name, 33));
                if (g.hasBg) {
                    ui.fillRect(500, y + 10, 66, 24, kGreen);
                    ui.drawText(506, y + 13, 16, Color{10, 20, 15, 255}, "FUNDO");
                }
            }

            // Right preview panel
            ui.fillRect(604, 80, 652, 566, kPanel);
            if (sel >= 0 && sel < static_cast<int>(games.size())) {
                const auto& g = games[sel];
                ui.drawText(626, 98, 26, kText, TruncateUtf8(g.name, 42));
                ui.drawText(626, 136, 18, kMuted,
                    "TitleID: " + g.tidHex + (g.tidHex.rfind("05", 0) == 0 ? " (Port / Forwarder)" : " (Jogo)"));

                const int bx = 626, by = 174, bw = 608, bh = 342;
                ui.fillRect(bx, by, bw, bh, kBoxBg);
                if (!previewImg.px.empty()) {
                    ui.drawImage(previewImg, bx, by, bw, bh);
                } else {
                    ui.drawText(bx + 175, by + 158, 22, kMuted, "Sem fundo personalizado");
                }
                ui.drawBorder(bx, by, bw, bh, kBorder, 2);
            }

            ui.drawText(626, 532, 18, kAccent, statusMsg, 610);
            std::string blurHint = "Desfoque -> Lock: " + std::to_string(g_blurCfg.lockBlurPct) + "%"
                                 + " | Home: " + std::to_string(g_blurCfg.homeBlurPct) + "%"
                                 + " | Def: " + std::to_string(g_blurCfg.setBlurPct) + "%"
                                 + "  (Seta Dir = Configurar)";
            ui.drawText(626, 608, 15, kMuted, blurHint);

            // Footer
            ui.fillRect(0, 660, kWinW, 60, kPanel);
            ui.drawText(14, 681, 15, kText,
                "(A) SGDB  (B) SD Import  (Dir) Desfoque %  (X) Auto-Fill  (Y) Chave  (-) Apagar  (ZR) Reconstruir  (ZL) Atualizar  (+) Sair");

        } else if (screen == Screen::GameSearch) {
            ui.fillRect(24, 80, kWinW - 48, 566, kPanel);
            ui.drawText(48, 98, 26, kText, "Escolher jogo na SteamGridDB para: " + TruncateUtf8(games[sel].name, 38));
            ui.drawText(48, 134, 18, kMuted,
                "Pesquisa atual: \"" + searchQuery + "\"  (" + std::to_string(searchMatches.size()) + " resultado(s), max 10)");

            if (searchMatches.empty()) {
                ui.fillRoundedRect(140, 210, 1000, 240, 18.0f, kRow, kBorder, 2.0f);
                ui.drawTextCentered(kWinW / 2, 260, 24, kAmber, "Nenhum jogo encontrado na SteamGridDB!");
                ui.drawTextCentered(kWinW / 2, 310, 20, kText, "Carrega (Y) para escrever outro nome e ver 10 jogos parecidos");
                ui.drawTextCentered(kWinW / 2, 350, 20, kAccent, "ou carrega (X) para importar uma imagem da pasta config/qlaunch-dynbg/Import/");
            } else {
                for (size_t i = 0; i < searchMatches.size() && i < 10; ++i) {
                    const auto& m = searchMatches[i];
                    int y = 172 + static_cast<int>(i) * 42;
                    bool isSel = (static_cast<int>(i) == searchSel);
                    ui.fillRect(48, y, kWinW - 96, 36, isSel ? kRowSel : kRow);
                    if (isSel) ui.drawBorder(48, y, kWinW - 96, 36, kAccent, 2);

                    std::string label = std::to_string(i + 1) + ". " + m.name;
                    if (m.releaseYear > 0) label += " (" + std::to_string(m.releaseYear) + ")";
                    ui.drawText(64, y + 7, 20, kText, TruncateUtf8(label, 78));
                }
            }

            ui.drawText(48, 608, 17, kAccent, statusMsg, kWinW - 96);

            ui.fillRect(0, 660, kWinW, 60, kPanel);
            ui.drawText(28, 680, 18, kText,
                "(Cima/Baixo) Selecionar   (A) Ver fundos deste jogo   (Y) Pesquisar outro nome   (X) Importar do SD   (B) Voltar");

        } else if (screen == Screen::HeroPicker) {
            ui.fillRect(24, 80, kWinW - 48, 566, kPanel);
            std::string title = "Fundos SteamGridDB: \"" + TruncateUtf8(pickerGameName, 40) + "\" ("
                              + std::to_string(pickerHeroes.empty() ? 0 : pickerSel + 1)
                              + "/" + std::to_string(pickerHeroes.size()) + ")";
            ui.drawText(48, 98, 25, kText, title);

            const int bx = 160, by = 148, bw = 960, bh = 410;
            ui.fillRect(bx, by, bw, bh, kBoxBg);
            if (!pickerPreviewImg.px.empty()) {
                ui.drawImageContain(pickerPreviewImg, bx, by, bw, bh);
            } else {
                ui.drawText(bx + 330, by + 190, 22, kMuted, "A carregar pre-visualizacao...");
            }
            ui.drawBorder(bx, by, bw, bh, kAccent, 2);

            if (pickerSel >= 0 && pickerSel < static_cast<int>(pickerHeroes.size())) {
                const auto& h = pickerHeroes[pickerSel];
                std::string dim = "Resolucao original: " + std::to_string(h.width) + "x" + std::to_string(h.height)
                                + "  |  Carrega (A) para ajustar/arrastar em 720p antes de aplicar";
                ui.drawText(160, 570, 17, kMuted, dim);
            }
            ui.drawText(160, 602, 18, kAccent, statusMsg, 960);

            ui.fillRect(0, 660, kWinW, 60, kPanel);
            ui.drawText(22, 681, 17, kText,
                "(Esq/Dir) Ver opcoes   (A) Pre-visualizar & Ajustar   (X) Outros jogos parecidos   (Y) Nova pesquisa   (B) Voltar");

        } else if (screen == Screen::SdImport) {
            // Left list of images in Import/
            ui.fillRect(24, 80, 560, 566, kPanel);
            ui.drawText(38, 92, 20, kAccent, "Pasta: config/qlaunch-dynbg/Import/");

            if (importFiles.empty()) {
                ui.drawText(38, 160, 20, kAmber, "Nenhuma imagem encontrada.");
                ui.drawText(38, 200, 17, kMuted, "Copia ficheiros .jpg ou .png para:\nsdmc:/config/qlaunch-dynbg/Import/\n\nDepois carrega (Y) para atualizar.", 520);
            } else {
                constexpr int kImportRows = 10;
                for (int i = 0; i < kImportRows; ++i) {
                    int idx = importScroll + i;
                    if (idx >= static_cast<int>(importFiles.size())) break;
                    int y = 132 + i * 50;
                    bool isSel = (idx == importSel);
                    ui.fillRect(34, y, 540, 44, isSel ? kRowSel : kRow);
                    if (isSel) ui.drawBorder(34, y, 540, 44, kAccent, 2);
                    ui.drawText(46, y + 11, 20, kText, TruncateUtf8(importFiles[idx], 38));
                }
            }

            // Right preview panel
            ui.fillRect(604, 80, 652, 566, kPanel);
            ui.drawText(626, 98, 24, kText, "Aplicar em: " + TruncateUtf8(games[sel].name, 34));
            if (importSel >= 0 && importSel < static_cast<int>(importFiles.size())) {
                std::string meta = importFiles[importSel];
                if (importPreviewImg.w > 0) {
                    meta += "  (" + std::to_string(importPreviewImg.w) + "x" + std::to_string(importPreviewImg.h) + ")";
                }
                ui.drawText(626, 136, 17, kMuted, TruncateUtf8(meta, 56));
            }
            const int bx = 626, by = 174, bw = 608, bh = 342;
            ui.fillRect(bx, by, bw, bh, kBoxBg);
            if (!importPreviewImg.px.empty()) {
                ui.drawImageContain(importPreviewImg, bx, by, bw, bh);
            } else {
                ui.drawText(bx + 190, by + 158, 20, kMuted, "Sem pre-visualizacao");
            }
            ui.drawBorder(bx, by, bw, bh, kBorder, 2);

            ui.drawText(626, 536, 18, kAccent, statusMsg, 610);

            ui.fillRect(0, 660, kWinW, 60, kPanel);
            ui.drawText(28, 680, 18, kText,
                "(Cima/Baixo) Escolher imagem   (A) Pre-visualizar & Ajustar   (Y) Atualizar pasta   (B) Voltar");

        } else if (screen == Screen::BlurSettings) {
            ui.fillRect(24, 80, 560, 566, kPanel);
            ui.drawText(42, 98, 24, kText, "Opcoes de Desfoque (Pre-processado)");
            ui.drawText(42, 132, 16, kMuted, "Aplicado durante o download — 0% de peso extra na Switch!");

            auto fmtPct = [](int v) -> std::string {
                return (v <= 0) ? "Desligado (0%)" : (std::to_string(v) + "%");
            };
            const char* labels[4] = {
                "Desfoque Lockscreen",
                "Desfoque Home Menu",
                "Desfoque Definicoes",
                "Logo Switch no Lockscreen"
            };
            std::string vals[4] = {
                fmtPct(g_blurCfg.lockBlurPct),
                fmtPct(g_blurCfg.homeBlurPct),
                fmtPct(g_blurCfg.setBlurPct),
                g_blurCfg.lockLogo ? "Ligado" : "Desligado"
            };

            for (int i = 0; i < 4; ++i) {
                int y = 180 + i * 74;
                bool isSel = (i == blurSel);
                ui.fillRect(38, y, 532, 58, isSel ? kRowSel : kRow);
                if (isSel) ui.drawBorder(38, y, 532, 58, kAccent, 2);
                ui.drawText(54, y + 17, 20, kText, labels[i]);
                ui.drawText(365, y + 17, 20, isSel ? kAccent : kGreen, "< " + vals[i] + " >");
            }

            ui.drawText(42, 510, 16, kMuted,
                "Dica: 0% deixa o fundo 100% nitido.\nUsa (A) para aplicar logo a todos os fundos ja guardados!", 520);

            // Live blur preview on right panel
            ui.fillRect(604, 80, 652, 566, kPanel);
            ui.drawText(626, 98, 22, kText, "Pre-visualizacao ao vivo do desfoque");
            const int bx = 626, by = 148, bw = 608, bh = 342;
            ui.fillRect(bx, by, bw, bh, kBoxBg);
            if (!blurPreviewImg.px.empty()) {
                ui.drawImage(blurPreviewImg, bx, by, bw, bh);
            } else {
                ui.drawText(bx + 110, by + 158, 18, kMuted, "Seleciona um jogo com fundo para ver preview");
            }
            ui.drawBorder(bx, by, bw, bh, kBorder, 2);
            ui.drawText(626, 518, 18, kAccent, statusMsg, 610);

            ui.fillRect(0, 660, kWinW, 60, kPanel);
            ui.drawText(24, 680, 18, kText,
                "(Cima/Baixo) Opcao   (Esq/Dir) Alterar %   (A) Guardar & Aplicar a Todos   (B) Guardar & Voltar");
        }

        ui.endFrame();
    };

    reloadMainPreview();

    while (appletMainLoop()) {
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad);
        const u64 held = padGetButtons(&pad);
        if (down & HidNpadButton_Plus) break;

        if (screen == Screen::Main) {
            if ((down & (HidNpadButton_Down | HidNpadButton_StickLDown)) && !games.empty()) {
                sel = (sel + 1) % static_cast<int>(games.size());
            } else if ((down & (HidNpadButton_Up | HidNpadButton_StickLUp)) && !games.empty()) {
                sel = (sel - 1 + static_cast<int>(games.size())) % static_cast<int>(games.size());
            } else if ((down & HidNpadButton_R) && !games.empty()) {
                sel = std::min(static_cast<int>(games.size()) - 1, sel + 10);
            } else if ((down & HidNpadButton_L) && !games.empty()) {
                sel = std::max(0, sel - 10);
            }

            if (sel < scroll) scroll = sel;
            if (sel >= scroll + kVisibleRows) scroll = sel - kVisibleRows + 1;
            if (sel != previewForSel) reloadMainPreview();

            if ((down & HidNpadButton_Right) || (down & HidNpadButton_StickLRight)) {
                blurSel = 0;
                blurPreviewPct = -1;
                rebuildBlurPreview();
                statusMsg = "Ajusta a % de desfoque com Esquerda/Direita.";
                screen = Screen::BlurSettings;
            }

            if (down & HidNpadButton_Y) {
                std::string entered;
                if (ShowKeyboard("Chave API SteamGridDB", apiKey, entered, 128)) {
                    while (!entered.empty() && std::isspace(static_cast<unsigned char>(entered.front()))) entered.erase(entered.begin());
                    while (!entered.empty() && std::isspace(static_cast<unsigned char>(entered.back()))) entered.pop_back();
                    apiKey = entered;
                    SaveApiKey(apiKey);
                    statusMsg = "Chave SteamGridDB guardada (" + std::to_string(apiKey.size()) + " chars)!";
                }
            }

            if ((down & HidNpadButton_B) && !games.empty()) {
                enterSdImport(Screen::Main);
            }

            if ((down & HidNpadButton_Minus) && !games.empty()) {
                auto& g = games[sel];
                std::remove(BgPathFor(g.tidHex).c_str());
                std::remove((std::string(kCfgDir) + "/" + g.tidHex + ".dxt1").c_str());
                std::remove((std::string(kCfgDir) + "/" + g.tidHex + "_lock.dxt1").c_str());
                std::remove((std::string(kCfgDir) + "/" + g.tidHex + "_blur.dxt1").c_str());
                std::remove((std::string(kCfgDir) + "/" + g.tidHex + ".png").c_str());
                g.hasBg = false;
                reloadMainPreview();
                statusMsg = "Fundo removido de " + g.name + ".";
            }

            if (down & HidNpadButton_ZL) {
                statusMsg = "A verificar atualizacao no GitHub (" + std::string(kRepoSlug) + ")...";
                renderFrame();
                statusMsg = RunGitHubAutoUpdate();
            }

            if (down & HidNpadButton_ZR) {
                int updated = 0, failed = 0;
                for (size_t i = 0; i < games.size(); ++i) {
                    if (!games[i].hasBg) continue;
                    statusMsg = "A reconstruir (Home " + std::to_string(g_blurCfg.homeBlurPct)
                              + "% / Lock " + std::to_string(g_blurCfg.lockBlurPct)
                              + "% / Def " + std::to_string(g_blurCfg.setBlurPct) + "%): " + games[i].name;
                    renderFrame();
                    if (ReapplyFiltersFromJpg(BgPathFor(games[i].tidHex)))
                        ++updated;
                    else
                        ++failed;
                }
                if (updated == 0 && failed == 0)
                    statusMsg = "Ainda nao tens fundos guardados para atualizar.";
                else
                    statusMsg = "Reconstruidos " + std::to_string(updated) + " jogo(s) (Lock "
                              + std::to_string(g_blurCfg.lockBlurPct) + "% / Home "
                              + std::to_string(g_blurCfg.homeBlurPct) + "%)!"
                              + (failed > 0 ? " (" + std::to_string(failed) + " sem .jpg)" : "");
            }

            if ((down & HidNpadButton_A) && !games.empty()) {
                searchQuery = games[sel].name;
                searchSel = 0;
                statusMsg = "A procurar na SteamGridDB por \"" + searchQuery + "\"...";
                renderFrame();

                std::string err;
                searchMatches = SearchSgdbGames(apiKey, searchQuery, err);
                if (!searchMatches.empty()) {
                    std::string hErr;
                    pickerGameName = searchMatches[0].name;
                    pickerHeroes = FetchSgdbHeroesByGameId(apiKey, searchMatches[0].id, hErr);
                    if (!pickerHeroes.empty()) {
                        screen = Screen::HeroPicker;
                        pickerSel = 0;
                        statusMsg = "Escolhe o fundo e carrega A para pre-visualizar e ajustar.";
                        renderFrame();
                        reloadPickerPreview();
                    } else {
                        // Top match has no heroes -> show all 10 matches so user can pick another!
                        screen = Screen::GameSearch;
                        statusMsg = hErr + " Escolhe outro jogo abaixo ou carrega Y/X.";
                    }
                } else {
                    // Not found -> open GameSearch screen so user can immediately search another name or import from SD!
                    screen = Screen::GameSearch;
                    statusMsg = err;
                }
            }

            if ((down & HidNpadButton_X) && !games.empty()) {
                if (apiKey.empty()) {
                    statusMsg = "Define primeiro a tua chave SteamGridDB (botao Y).";
                } else {
                    int done = 0, skipped = 0, failed = 0;
                    for (size_t i = 0; i < games.size(); ++i) {
                        if (games[i].hasBg) { ++skipped; continue; }
                        statusMsg = "Auto-Fill (" + std::to_string(i + 1) + "/" + std::to_string(games.size()) + "): " + games[i].name;
                        renderFrame();
                        std::string err;
                        auto matches = SearchSgdbGames(apiKey, games[i].name, err);
                        if (!matches.empty()) {
                            auto list = FetchSgdbHeroesByGameId(apiKey, matches[0].id, err);
                            if (!list.empty()) {
                                std::string raw;
                                if (HttpGet(list[0].url, raw) == 200 && DecodeScaleAndSaveBg(raw, BgPathFor(games[i].tidHex))) {
                                    games[i].hasBg = true;
                                    ++done;
                                } else {
                                    ++failed;
                                }
                            } else {
                                ++failed;
                            }
                        } else {
                            ++failed;
                        }
                    }
                    reloadMainPreview();
                    statusMsg = "Auto-Fill concluido: " + std::to_string(done) + " transferidos, "
                              + std::to_string(skipped) + " ja tinham, " + std::to_string(failed) + " sem resultado.";
                }
            }

        } else if (screen == Screen::GameSearch) {
            if (down & HidNpadButton_B) {
                screen = Screen::Main;
                statusMsg = "Voltou a lista de jogos.";
            } else if ((down & (HidNpadButton_Down | HidNpadButton_StickLDown)) && !searchMatches.empty()) {
                searchSel = (searchSel + 1) % static_cast<int>(searchMatches.size());
            } else if ((down & (HidNpadButton_Up | HidNpadButton_StickLUp)) && !searchMatches.empty()) {
                searchSel = (searchSel - 1 + static_cast<int>(searchMatches.size())) % static_cast<int>(searchMatches.size());
            } else if (down & HidNpadButton_X) {
                enterSdImport(Screen::GameSearch);
            } else if (down & HidNpadButton_Y) {
                std::string customQuery;
                if (ShowKeyboard("Pesquisar nome na SteamGridDB", searchQuery, customQuery, 96) && !customQuery.empty()) {
                    searchQuery = customQuery;
                    statusMsg = "A pesquisar \"" + searchQuery + "\" (ate 10 jogos parecidos)...";
                    renderFrame();
                    std::string err;
                    searchMatches = SearchSgdbGames(apiKey, searchQuery, err);
                    searchSel = 0;
                    if (searchMatches.empty()) {
                        statusMsg = err;
                    } else {
                        statusMsg = "Encontrados " + std::to_string(searchMatches.size())
                                  + " jogos parecidos! Escolhe um e carrega A.";
                    }
                }
            } else if ((down & HidNpadButton_A) && searchSel >= 0 && searchSel < static_cast<int>(searchMatches.size())) {
                const auto& m = searchMatches[searchSel];
                statusMsg = "A carregar fundos de \"" + m.name + "\"...";
                renderFrame();
                std::string hErr;
                auto found = FetchSgdbHeroesByGameId(apiKey, m.id, hErr);
                if (!found.empty()) {
                    pickerGameName = m.name;
                    pickerHeroes = std::move(found);
                    pickerSel = 0;
                    screen = Screen::HeroPicker;
                    statusMsg = "Escolhe o fundo e carrega A para pre-visualizar e ajustar.";
                    renderFrame();
                    reloadPickerPreview();
                } else {
                    statusMsg = hErr + " Tenta outro jogo da lista ou carrega X para importar do SD.";
                }
            }

        } else if (screen == Screen::HeroPicker) {
            if (down & HidNpadButton_B) {
                pickerPreviewImg = {};
                screen = Screen::Main;
                statusMsg = "Voltou a lista de jogos.";
            } else if (down & HidNpadButton_X) {
                screen = Screen::GameSearch;
                statusMsg = "Escolhe outro jogo parecido da SteamGridDB ou carrega Y para nova pesquisa.";
            } else if ((down & (HidNpadButton_Right | HidNpadButton_StickLRight)) && !pickerHeroes.empty()) {
                pickerSel = (pickerSel + 1) % static_cast<int>(pickerHeroes.size());
                statusMsg = "A carregar pre-visualizacao...";
                renderFrame();
                reloadPickerPreview();
                statusMsg = "Escolhe o fundo e carrega A para pre-visualizar e ajustar.";
            } else if ((down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) && !pickerHeroes.empty()) {
                pickerSel = (pickerSel - 1 + static_cast<int>(pickerHeroes.size())) % static_cast<int>(pickerHeroes.size());
                statusMsg = "A carregar pre-visualizacao...";
                renderFrame();
                reloadPickerPreview();
                statusMsg = "Escolhe o fundo e carrega A para pre-visualizar e ajustar.";
            } else if (down & HidNpadButton_Y) {
                std::string customQuery;
                if (ShowKeyboard("Pesquisar nome na SteamGridDB", searchQuery, customQuery, 96) && !customQuery.empty()) {
                    searchQuery = customQuery;
                    statusMsg = "A pesquisar \"" + searchQuery + "\" (ate 10 jogos parecidos)...";
                    renderFrame();
                    std::string err;
                    searchMatches = SearchSgdbGames(apiKey, searchQuery, err);
                    searchSel = 0;
                    screen = Screen::GameSearch;
                    if (searchMatches.empty()) {
                        statusMsg = err;
                    } else {
                        statusMsg = "Encontrados " + std::to_string(searchMatches.size())
                                  + " jogos parecidos! Escolhe um e carrega A.";
                    }
                }
            } else if ((down & HidNpadButton_A) && pickerSel >= 0 && pickerSel < static_cast<int>(pickerHeroes.size())) {
                statusMsg = "A transferir imagem em resolucao total para ajuste...";
                renderFrame();
                std::string raw;
                ImageRGBA decoded;
                if (HttpGet(pickerHeroes[pickerSel].url, raw) == 200 && DecodeImageMemory(raw, decoded)) {
                    enterAdjustWithImage(std::move(decoded), Screen::HeroPicker);
                } else {
                    statusMsg = "Falha ao transferir esta imagem.";
                }
            }

        } else if (screen == Screen::SdImport) {
            constexpr int kImportRows = 10;
            if (down & HidNpadButton_B) {
                importPreviewImg = {};
                screen = sdReturnScreen;
            } else if ((down & (HidNpadButton_Down | HidNpadButton_StickLDown)) && !importFiles.empty()) {
                importSel = (importSel + 1) % static_cast<int>(importFiles.size());
            } else if ((down & (HidNpadButton_Up | HidNpadButton_StickLUp)) && !importFiles.empty()) {
                importSel = (importSel - 1 + static_cast<int>(importFiles.size())) % static_cast<int>(importFiles.size());
            } else if (down & HidNpadButton_Y) {
                enterSdImport(sdReturnScreen);
            } else if ((down & HidNpadButton_A) && importSel >= 0 && importSel < static_cast<int>(importFiles.size())) {
                statusMsg = "A abrir imagem para pre-visualizacao e ajuste...";
                renderFrame();
                ImageRGBA decoded;
                std::string fullPath = std::string(kImportDir) + "/" + importFiles[importSel];
                if (DecodeImageFile(fullPath, decoded)) {
                    enterAdjustWithImage(std::move(decoded), Screen::SdImport);
                } else {
                    statusMsg = "Nao foi possivel abrir esta imagem (usa .jpg ou .png valido).";
                }
            }

            if (screen == Screen::SdImport) {
                if (importSel < importScroll) importScroll = importSel;
                if (importSel >= importScroll + kImportRows) importScroll = importSel - kImportRows + 1;
                if (importSel != importPreviewForSel) reloadImportPreview();
            }

        } else if (screen == Screen::Adjust) {
            if (down & HidNpadButton_B) {
                adjustSrc = {};
                adjustBlurBg.clear();
                screen = adjustReturnScreen;
                statusMsg = "Ajuste cancelado.";
            } else if (down & HidNpadButton_X) {
                int next = (static_cast<int>(adjustParams.mode) + 1) % 3;
                adjustParams.mode = static_cast<FitMode>(next);
                adjustParams.panX = 0.0f;
                adjustParams.panY = 0.0f;
                adjustDirty = true;
            } else if (down & HidNpadButton_Y) {
                adjustShowGuides = !adjustShowGuides;
            } else if (down & HidNpadButton_Minus) {
                adjustParams.zoom = 1.0f;
                adjustParams.panX = 0.0f;
                adjustParams.panY = 0.0f;
                adjustDirty = true;
            } else if (down & HidNpadButton_ZR) {
                g_blurCfg.lockBlurPct = std::min(100, g_blurCfg.lockBlurPct + 10);
                SaveBlurConfig(g_blurCfg);
            } else if (down & HidNpadButton_ZL) {
                g_blurCfg.lockBlurPct = std::max(0, g_blurCfg.lockBlurPct - 10);
                SaveBlurConfig(g_blurCfg);
            } else if (down & HidNpadButton_A) {
                // Render high-quality bilinear 1280x720 + user-configured blur % variants!
                ui.beginFrame();
                ui.blitRgb1280x720(adjustFrameRgb);
                ui.fillRoundedRect(300, 310, 680, 100, 20.0f, Color{10, 16, 28, 230}, kAccent, 2.0f);
                ui.drawTextCentered(kWinW / 2, 344, 22, kText,
                    "A guardar 720p (Lock " + std::to_string(g_blurCfg.lockBlurPct) + "% / Home "
                    + std::to_string(g_blurCfg.homeBlurPct) + "%)...");
                ui.endFrame();

                if (adjustParams.mode == FitMode::FitBlur && adjustBlurBg.empty()) {
                    BuildBlurredBackdrop(adjustSrc, adjustBlurBg);
                }
                std::vector<uint8_t> finalRgb;
                const auto* bgPtr = (adjustParams.mode == FitMode::FitBlur && !adjustBlurBg.empty()) ? &adjustBlurBg : nullptr;
                RenderFramedRgb1280x720(adjustSrc, adjustParams, bgPtr, finalRgb, true);

                if (SaveRgb1280x720AsJpgAndDxt1(finalRgb, BgPathFor(games[sel].tidHex))) {
                    games[sel].hasBg = true;
                    adjustSrc = {};
                    adjustBlurBg.clear();
                    pickerPreviewImg = {};
                    importPreviewImg = {};
                    screen = Screen::Main;
                    reloadMainPreview();
                    statusMsg = "Fundo personalizado aplicado em " + games[sel].name + "!";
                } else {
                    statusMsg = "Erro ao gravar o fundo no cartao SD.";
                    screen = adjustReturnScreen;
                }
            } else {
                // Smooth continuous pan & zoom (Analog Stick + D-Pad + L/R)
                HidAnalogStickState stick = padGetStickPos(&pad, 0);
                float dx = 0.0f, dy = 0.0f;
                if (std::abs(stick.x) > 4000) dx += static_cast<float>(stick.x) / 32767.0f;
                if (std::abs(stick.y) > 4000) dy -= static_cast<float>(stick.y) / 32767.0f; // stick Y+ is up

                if (held & HidNpadButton_Left)  dx -= 0.75f;
                if (held & HidNpadButton_Right) dx += 0.75f;
                if (held & HidNpadButton_Up)    dy -= 0.75f;
                if (held & HidNpadButton_Down)  dy += 0.75f;

                if (dx != 0.0f || dy != 0.0f) {
                    const float speed = 0.045f;
                    adjustParams.panX = std::clamp(adjustParams.panX + dx * speed, -1.0f, 1.0f);
                    adjustParams.panY = std::clamp(adjustParams.panY + dy * speed, -1.0f, 1.0f);
                    adjustDirty = true;
                }
                if (held & HidNpadButton_R) {
                    adjustParams.zoom = std::clamp(adjustParams.zoom + 0.025f, 1.0f, 2.5f);
                    adjustDirty = true;
                }
                if (held & HidNpadButton_L) {
                    adjustParams.zoom = std::clamp(adjustParams.zoom - 0.025f, 1.0f, 2.5f);
                    adjustDirty = true;
                }
            }
        } else if (screen == Screen::BlurSettings) {
            if (down & HidNpadButton_B) {
                SaveBlurConfig(g_blurCfg);
                screen = Screen::Main;
                statusMsg = "Opcoes de desfoque guardadas (Lock " + std::to_string(g_blurCfg.lockBlurPct)
                          + "% / Home " + std::to_string(g_blurCfg.homeBlurPct) + "%).";
            } else if (down & (HidNpadButton_Down | HidNpadButton_StickLDown)) {
                blurSel = (blurSel + 1) % 4;
                rebuildBlurPreview();
            } else if (down & (HidNpadButton_Up | HidNpadButton_StickLUp)) {
                blurSel = (blurSel + 3) % 4;
                rebuildBlurPreview();
            } else if (down & (HidNpadButton_Right | HidNpadButton_StickLRight)) {
                if (blurSel == 0) g_blurCfg.lockBlurPct = std::min(100, g_blurCfg.lockBlurPct + 10);
                else if (blurSel == 1) g_blurCfg.homeBlurPct = std::min(100, g_blurCfg.homeBlurPct + 10);
                else if (blurSel == 2) g_blurCfg.setBlurPct = std::min(100, g_blurCfg.setBlurPct + 10);
                else g_blurCfg.lockLogo = !g_blurCfg.lockLogo;
                SaveBlurConfig(g_blurCfg);
                rebuildBlurPreview();
            } else if (down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) {
                if (blurSel == 0) g_blurCfg.lockBlurPct = std::max(0, g_blurCfg.lockBlurPct - 10);
                else if (blurSel == 1) g_blurCfg.homeBlurPct = std::max(0, g_blurCfg.homeBlurPct - 10);
                else if (blurSel == 2) g_blurCfg.setBlurPct = std::max(0, g_blurCfg.setBlurPct - 10);
                else g_blurCfg.lockLogo = !g_blurCfg.lockLogo;
                SaveBlurConfig(g_blurCfg);
                rebuildBlurPreview();
            } else if (down & HidNpadButton_A) {
                SaveBlurConfig(g_blurCfg);
                int updated = 0;
                for (size_t i = 0; i < games.size(); ++i) {
                    if (!games[i].hasBg) continue;
                    statusMsg = "A aplicar desfoque (" + std::to_string(updated + 1) + "): " + games[i].name;
                    renderFrame();
                    if (ReapplyFiltersFromJpg(BgPathFor(games[i].tidHex))) ++updated;
                }
                screen = Screen::Main;
                statusMsg = "Guardado e aplicado a " + std::to_string(updated) + " fundo(s)! (Lock "
                          + std::to_string(g_blurCfg.lockBlurPct) + "% / Home " + std::to_string(g_blurCfg.homeBlurPct) + "%)";
            }
        }

        renderFrame();
    }

    ui.close();
    curl_global_cleanup();
    if (R_SUCCEEDED(rcPl)) plExit();
    if (R_SUCCEEDED(rcNs)) nsExit();
    if (R_SUCCEEDED(rcSock)) socketExit();
    return 0;
}
