#include <switch.h>
#include <curl/curl.h>
#include <jansson.h>
#include <jpeglib.h>
#include <zlib.h>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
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
static constexpr const char* kCfgDir   = "sdmc:/config/qlaunch-dynbg";
static constexpr const char* kKeyPath  = "sdmc:/config/qlaunch-dynbg/sgdb_key.txt";
static constexpr const char* kLogPath  = "sdmc:/config/qlaunch-dynbg/manager.log";
static constexpr const char* kRepoSlug = "emit2show/qlaunch-dynbg";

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
        }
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

    void fillRect(int x, int y, int w, int h, Color c) {
        if (!m_buf || w <= 0 || h <= 0) return;
        int x0 = std::max(0, x);
        int y0 = std::max(0, y);
        int x1 = std::min(kWinW, x + w);
        int y1 = std::min(kWinH, y + h);
        if (x0 >= x1 || y0 >= y1) return;

        const uint32_t col = PackRGBA(c);
        for (int yy = y0; yy < y1; ++yy) {
            uint32_t* row = m_buf + yy * m_stridePx;
            for (int xx = x0; xx < x1; ++xx) row[xx] = col;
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
                        if (a == 255) {
                            dst[px] = PackRGBA(c);
                        } else {
                            uint32_t bg = dst[px];
                            uint32_t br = bg & 0xFF;
                            uint32_t bgc = (bg >> 8) & 0xFF;
                            uint32_t bb = (bg >> 16) & 0xFF;
                            uint32_t ia = 255 - a;
                            uint32_t nr = (c.r * a + br * ia) / 255;
                            uint32_t ng = (c.g * a + bgc * ia) / 255;
                            uint32_t nb = (c.b * a + bb * ia) / 255;
                            dst[px] = (0xFFu << 24) | (nb << 16) | (ng << 8) | nr;
                        }
                    }
                }
            }
            penX += g.advance;
        }
    }

private:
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

struct HeroCandidate {
    std::string url;
    std::string thumb;
    int width = 0;
    int height = 0;
};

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
// Image decode + 1280x720 cover-fit JPEG + pre-encoded 460 KB DXT1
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

static inline float SdRoundedBox(float px, float py, float cx, float cy, float hw, float hh, float r) {
    float qx = std::fabs(px - cx) - (hw - r);
    float qy = std::fabs(py - cy) - (hh - r);
    float ax = std::max(qx, 0.0f);
    float ay = std::max(qy, 0.0f);
    return std::sqrt(ax * ax + ay * ay) + std::min(std::max(qx, qy), 0.0f) - r;
}

static bool RenderLiquidGlassAndSaveDxt1(const std::vector<uint8_t>& rgb1280x720, const std::string& jpgPath) {
    constexpr int dstW = 1280;
    constexpr int dstH = 720;
    if (rgb1280x720.size() != static_cast<size_t>(dstW) * dstH * 3) return false;

    // 1) Base RGBA image with gentle readability vignette (keeps artwork vibrant)
    std::vector<uint8_t> rgba(static_cast<size_t>(dstW) * dstH * 4);
    for (int y = 0; y < dstH; ++y) {
        const int shade = 240 - (y * 36) / dstH;
        const uint8_t* srcRow = rgb1280x720.data() + static_cast<size_t>(y) * dstW * 3;
        uint8_t* outRow = rgba.data() + static_cast<size_t>(y) * dstW * 4;
        for (int x = 0; x < dstW; ++x) {
            outRow[x * 4 + 0] = static_cast<uint8_t>((srcRow[x * 3 + 0] * shade) >> 8);
            outRow[x * 4 + 1] = static_cast<uint8_t>((srcRow[x * 3 + 1] * shade) >> 8);
            outRow[x * 4 + 2] = static_cast<uint8_t>((srcRow[x * 3 + 2] * shade) >> 8);
            outRow[x * 4 + 3] = 255;
        }
    }

    // 2) 3-pass separable box blur (smooth Gaussian frosted glass backdrop)
    std::vector<uint8_t> blurA = rgb1280x720;
    std::vector<uint8_t> blurB(rgb1280x720.size());
    for (int pass = 0; pass < 3; ++pass) {
        BoxBlurH(blurA, blurB, dstW, dstH, 12);
        BoxBlurV(blurB, blurA, dstW, dstH, 12);
    }

    // 3) Composite Liquid Glass pills matching exact CardsNX-DynBg Home.nxtheme coordinates
    struct GlassPill {
        float cx, cy, hw, hh, r;
    };
    static constexpr GlassPill kPills[] = {
        {   88.0f,  55.0f,  36.0f, 36.0f, 36.0f }, // Top-left profile circle
        { 1097.0f,  54.0f, 141.0f, 24.0f, 24.0f }, // Top-right clock / Wi-Fi / battery
        {  640.0f, 168.0f, 580.0f, 23.0f, 23.0f }, // Game title bar above cards
        {  640.0f, 598.0f, 186.0f, 35.0f, 35.0f }, // Bottom 4-icon glass dock
        {   88.0f, 681.0f,  54.0f, 22.0f, 22.0f }, // Bottom-left Switch icon
        { 1080.0f, 681.0f, 166.0f, 22.0f, 22.0f }, // Bottom-right + Opcoes / A Iniciar
    };

    for (const auto& p : kPills) {
        int x0 = std::max(0, static_cast<int>(p.cx - p.hw - 9.0f));
        int x1 = std::min(dstW - 1, static_cast<int>(p.cx + p.hw + 9.0f));
        int y0 = std::max(0, static_cast<int>(p.cy - p.hh - 9.0f));
        int y1 = std::min(dstH - 1, static_cast<int>(p.cy + p.hh + 9.0f));

        for (int y = y0; y <= y1; ++y) {
            const float fy = static_cast<float>(y) + 0.5f;
            const float vNorm = std::clamp((fy - (p.cy - p.hh)) / (2.0f * p.hh), 0.0f, 1.0f);
            const uint8_t* bRow = blurA.data() + static_cast<size_t>(y) * dstW * 3;
            uint8_t* oRow = rgba.data() + static_cast<size_t>(y) * dstW * 4;

            for (int x = x0; x <= x1; ++x) {
                const float fx = static_cast<float>(x) + 0.5f;
                const float d = SdRoundedBox(fx, fy, p.cx, p.cy, p.hw, p.hh, p.r);
                if (d > 7.5f) continue;

                float r = static_cast<float>(oRow[x * 4 + 0]);
                float g = static_cast<float>(oRow[x * 4 + 1]);
                float b = static_cast<float>(oRow[x * 4 + 2]);

                if (d > 0.6f) {
                    // Soft floating drop shadow outside the glass pill
                    float st = 1.0f - (d - 0.6f) / 6.9f;
                    float sh = 1.0f - 0.30f * st * st;
                    r *= sh;
                    g *= sh;
                    b *= sh;
                } else {
                    // Anti-aliased coverage for smooth rounded edge
                    float cov = std::clamp(0.6f - d, 0.0f, 1.0f);

                    // Frosted glass body: blurred wallpaper + dark translucent tint + top specular sheen
                    float br = static_cast<float>(bRow[x * 3 + 0]);
                    float bg = static_cast<float>(bRow[x * 3 + 1]);
                    float bb = static_cast<float>(bRow[x * 3 + 2]);

                    // Mix 56% blurred backdrop + 44% cool dark glass tint (12, 18, 32)
                    float gr = br * 0.56f + 12.0f * 0.44f;
                    float gg = bg * 0.56f + 18.0f * 0.44f;
                    float gb = bb * 0.56f + 32.0f * 0.44f;

                    // Subtle top-to-bottom glass reflection sheen
                    float sheen = (1.0f - vNorm) * (1.0f - vNorm) * 28.0f;
                    gr = std::min(255.0f, gr + sheen);
                    gg = std::min(255.0f, gg + sheen * 1.06f);
                    gb = std::min(255.0f, gb + sheen * 1.15f);

                    // Bright directional Liquid Glass rim border ([-1.8 .. +0.6])
                    if (d > -1.9f) {
                        float rimFactor = 1.0f - std::fabs(d + 0.55f) / 1.35f;
                        rimFactor = std::clamp(rimFactor, 0.0f, 1.0f);
                        float rimAlpha = rimFactor * (0.48f - 0.22f * vNorm);
                        gr = gr * (1.0f - rimAlpha) + 245.0f * rimAlpha;
                        gg = gg * (1.0f - rimAlpha) + 250.0f * rimAlpha;
                        gb = gb * (1.0f - rimAlpha) + 255.0f * rimAlpha;
                    }

                    r = r * (1.0f - cov) + gr * cov;
                    g = g * (1.0f - cov) + gg * cov;
                    b = b * (1.0f - cov) + gb * cov;
                }

                oRow[x * 4 + 0] = static_cast<uint8_t>(std::clamp(static_cast<int>(r + 0.5f), 0, 255));
                oRow[x * 4 + 1] = static_cast<uint8_t>(std::clamp(static_cast<int>(g + 0.5f), 0, 255));
                oRow[x * 4 + 2] = static_cast<uint8_t>(std::clamp(static_cast<int>(b + 0.5f), 0, 255));
            }
        }
    }

    // 4) Encode 1280x720 DXT1 (460,800 bytes)
    std::vector<uint8_t> dxt1(static_cast<size_t>((dstW / 4) * (dstH / 4) * 8));
    dynbg::img::EncodeDxt1(rgba.data(), dstW, dstH, dxt1.data());

    std::string dxtPath = jpgPath;
    if (dxtPath.size() > 4 && dxtPath.substr(dxtPath.size() - 4) == ".jpg")
        dxtPath = dxtPath.substr(0, dxtPath.size() - 4) + ".dxt1";
    else
        dxtPath += ".dxt1";

    FILE* df = std::fopen(dxtPath.c_str(), "wb");
    if (!df) return false;
    bool ok = std::fwrite(dxt1.data(), 1, dxt1.size(), df) == dxt1.size();
    std::fclose(df);
    return ok;
}

static bool ReapplyGlassFromJpg(const std::string& jpgPath) {
    std::ifstream in(jpgPath, std::ios::binary);
    if (!in) return false;
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (data.empty()) return false;

    int w = 0, h = 0, ch = 0;
    stbi_uc* src = stbi_load_from_memory(
        reinterpret_cast<const stbi_uc*>(data.data()),
        static_cast<int>(data.size()), &w, &h, &ch, 3);
    if (!src || w <= 0 || h <= 0) {
        if (src) stbi_image_free(src);
        return false;
    }

    constexpr int dstW = 1280;
    constexpr int dstH = 720;
    std::vector<uint8_t> rgb(static_cast<size_t>(dstW) * dstH * 3);
    if (w == dstW && h == dstH) {
        std::memcpy(rgb.data(), src, rgb.size());
    } else {
        for (int y = 0; y < dstH; ++y) {
            int sy = (y * h) / dstH;
            for (int x = 0; x < dstW; ++x) {
                int sx = (x * w) / dstW;
                std::memcpy(&rgb[(static_cast<size_t>(y) * dstW + x) * 3],
                            &src[(static_cast<size_t>(sy) * w + sx) * 3], 3);
            }
        }
    }
    stbi_image_free(src);
    return RenderLiquidGlassAndSaveDxt1(rgb, jpgPath);
}

static bool DecodeScaleAndSaveBg(const std::string& imgBytes, const std::string& jpgPath) {
    int srcW = 0, srcH = 0, ch = 0;
    stbi_uc* src = stbi_load_from_memory(
        reinterpret_cast<const stbi_uc*>(imgBytes.data()),
        static_cast<int>(imgBytes.size()),
        &srcW, &srcH, &ch, 3);
    if (!src || srcW <= 0 || srcH <= 0) {
        if (src) stbi_image_free(src);
        return false;
    }

    constexpr int dstW = 1280;
    constexpr int dstH = 720;
    std::vector<uint8_t> dst(static_cast<size_t>(dstW) * dstH * 3);

    const double srcAspect = static_cast<double>(srcW) / static_cast<double>(srcH);
    const double dstAspect = static_cast<double>(dstW) / static_cast<double>(dstH);
    double cropW = static_cast<double>(srcW);
    double cropH = static_cast<double>(srcH);
    double cropX = 0.0, cropY = 0.0;
    if (srcAspect > dstAspect) {
        cropW = cropH * dstAspect;
        cropX = (srcW - cropW) * 0.5;
    } else {
        cropH = cropW / dstAspect;
        cropY = (srcH - cropH) * 0.5;
    }

    const int xStep  = static_cast<int>((cropW / dstW) * 65536.0);
    const int yStep  = static_cast<int>((cropH / dstH) * 65536.0);
    const int xStart = static_cast<int>(cropX * 65536.0);
    const int yStart = static_cast<int>(cropY * 65536.0);

    for (int y = 0; y < dstH; ++y) {
        const int sy = yStart + y * yStep;
        int y0 = std::clamp(sy >> 16, 0, srcH - 1);
        int y1 = std::min(y0 + 1, srcH - 1);
        const int fy = (sy >> 8) & 0xFF;
        const int ify = 256 - fy;

        const uint8_t* r0 = src + static_cast<size_t>(y0) * srcW * 3;
        const uint8_t* r1 = src + static_cast<size_t>(y1) * srcW * 3;
        uint8_t* out = dst.data() + static_cast<size_t>(y) * dstW * 3;

        int sx = xStart;
        for (int x = 0; x < dstW; ++x) {
            int x0 = std::clamp(sx >> 16, 0, srcW - 1);
            int x1 = std::min(x0 + 1, srcW - 1);
            const int fx = (sx >> 8) & 0xFF;
            const int ifx = 256 - fx;

            for (int c = 0; c < 3; ++c) {
                int top = (r0[x0 * 3 + c] * ifx + r0[x1 * 3 + c] * fx) >> 8;
                int bot = (r1[x0 * 3 + c] * ifx + r1[x1 * 3 + c] * fx) >> 8;
                out[x * 3 + c] = static_cast<uint8_t>((top * ify + bot * fy) >> 8);
            }
            sx += xStep;
        }
    }
    stbi_image_free(src);

    EnsureDirs(kCfgDir);

    // 1) Save 1280x720 preview JPEG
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
    jpeg_set_quality(&cinfo, 82, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = dst.data() + static_cast<size_t>(cinfo.next_scanline) * dstW * 3;
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    std::fclose(fp);

    // 2) Pre-encode 1280x720 DXT1 (460,800 bytes) with frosted Liquid Glass UI pills
    return RenderLiquidGlassAndSaveDxt1(dst, jpgPath);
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

static std::vector<GameItem> LoadInstalledGames() {
    std::vector<GameItem> list;
    std::vector<NsApplicationRecord> recs(512);
    s32 count = 0;
    if (R_FAILED(nsListApplicationRecord(recs.data(), static_cast<s32>(recs.size()), 0, &count)))
        return list;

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

static std::vector<HeroCandidate> SearchSgdbHeroes(const std::string& apiKey, const std::string& query, std::string& errOut) {
    std::vector<HeroCandidate> heroes;
    errOut.clear();
    if (apiKey.empty()) {
        errOut = "Define primeiro a tua chave SteamGridDB (botao Y).";
        return heroes;
    }

    std::string resp;
    std::string url = "https://www.steamgriddb.com/api/v2/search/autocomplete/" + UrlEncode(query);
    long code = HttpGet(url, resp, apiKey);
    if (code == 401) {
        errOut = "Chave API SteamGridDB invalida (401).";
        return heroes;
    }
    if (code != 200) {
        errOut = "Erro na pesquisa SteamGridDB (HTTP " + std::to_string(code) + ").";
        return heroes;
    }

    json_error_t jerr{};
    json_t* root = json_loads(resp.c_str(), 0, &jerr);
    if (!root) {
        errOut = "Resposta JSON invalida.";
        return heroes;
    }

    json_t* data = json_object_get(root, "data");
    long long gameId = -1;
    if (json_is_array(data) && json_array_size(data) > 0) {
        json_t* first = json_array_get(data, 0);
        json_t* idVal = json_object_get(first, "id");
        if (json_is_integer(idVal)) gameId = json_integer_value(idVal);
    }
    json_decref(root);

    if (gameId < 0) {
        errOut = "Nenhum jogo encontrado para \"" + query + "\".";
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

    json_t* hRoot = json_loads(hResp.c_str(), 0, &jerr);
    if (!hRoot) return heroes;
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

    if (heroes.empty()) errOut = "Sem fundos (heroes) disponiveis para este jogo.";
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

    return "Atualizado (" + relName + ", " + std::to_string(count) + " ficheiros)! Reinicia a Switch.";
}

// ============================================================================
// Main
// ============================================================================
int main(int, char**) {
    EnsureDirs(kCfgDir);
    if (FILE* f = std::fopen(kLogPath, "w")) {
        std::fprintf(f, "[MGR] Pure libnx FB start build #%d\n", DYNBG_BUILD_NUM);
        std::fclose(f);
    }

    Result rcSock = socketInitializeDefault();
    Result rcNs   = nsInitialize();
    Result rcPl   = plInitialize(PlServiceType_User);
    curl_global_init(CURL_GLOBAL_DEFAULT);

    PlFontData fontData{};
    const void* ttfPtr = nullptr;
    if (R_SUCCEEDED(rcPl) && R_SUCCEEDED(plGetSharedFontByType(&fontData, PlSharedFontType_Standard))) {
        ttfPtr = fontData.address;
    }

    Canvas ui;
    if (!ui.init(ttfPtr)) {
        MgrLog("[MGR] Framebuffer init failed!");
        curl_global_cleanup();
        if (R_SUCCEEDED(rcPl)) plExit();
        if (R_SUCCEEDED(rcNs)) nsExit();
        if (R_SUCCEEDED(rcSock)) socketExit();
        return 1;
    }
    MgrLog("[MGR] Framebuffer + font OK");

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad{};
    padInitializeDefault(&pad);

    std::string apiKey = LoadApiKey();
    std::vector<GameItem> games = R_SUCCEEDED(rcNs) ? LoadInstalledGames() : std::vector<GameItem>{};
    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "[MGR] Loaded %zu games", games.size());
        MgrLog(buf);
    }

    int sel = 0;
    int scroll = 0;
    constexpr int kVisibleRows = 11;

    ImageRGBA previewImg;
    int previewForSel = -1;

    bool pickerOpen = false;
    std::string pickerQuery;
    std::vector<HeroCandidate> pickerHeroes;
    int pickerSel = 0;
    ImageRGBA pickerPreviewImg;

    std::string statusMsg = apiKey.empty()
        ? "Carrega em Y para inserir a tua chave da SteamGridDB."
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

    auto renderFrame = [&]() {
        ui.beginFrame();
        ui.fillRect(0, 0, kWinW, kWinH, kBg);

        // Header bar
        ui.fillRect(0, 0, kWinW, 64, kPanel);
        ui.drawText(28, 18, 28, kText, "qlaunch-dynbg Manager");
        std::string badge = "Build #" + std::to_string(DYNBG_BUILD_NUM)
                          + (apiKey.empty() ? "  |  SGDB: Sem chave (Y)" : "  |  SGDB: OK");
        ui.drawText(kWinW - 390, 23, 18, apiKey.empty() ? kAmber : kGreen, badge);

        if (!pickerOpen) {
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

            ui.drawText(626, 536, 18, kAccent, statusMsg, 610);
            ui.drawText(626, 608, 16, kMuted, "Fundos gravados em sdmc:/config/qlaunch-dynbg/<TITLEID>.dxt1");

            // Footer
            ui.fillRect(0, 660, kWinW, 60, kPanel);
            ui.drawText(20, 681, 17, kText,
                "(A) Fundo  (X) Auto-Fill  (Y) Chave  (-) Apagar  (ZR) Aplicar Glass  (ZL) Atualizar  (+) Sair");
        } else {
            ui.fillRect(24, 80, kWinW - 48, 566, kPanel);
            std::string title = "SteamGridDB Heroes: \"" + pickerQuery + "\" ("
                              + std::to_string(pickerHeroes.empty() ? 0 : pickerSel + 1)
                              + "/" + std::to_string(pickerHeroes.size()) + ")";
            ui.drawText(48, 98, 26, kText, title);

            const int bx = 160, by = 150, bw = 960, bh = 410;
            ui.fillRect(bx, by, bw, bh, kBoxBg);
            if (!pickerPreviewImg.px.empty()) {
                ui.drawImage(pickerPreviewImg, bx, by, bw, bh);
            } else {
                ui.drawText(bx + 330, by + 190, 22, kMuted, "A carregar pre-visualizacao...");
            }
            ui.drawBorder(bx, by, bw, bh, kAccent, 2);

            if (pickerSel >= 0 && pickerSel < static_cast<int>(pickerHeroes.size())) {
                const auto& h = pickerHeroes[pickerSel];
                std::string dim = "Resolucao original: " + std::to_string(h.width) + "x" + std::to_string(h.height)
                                + "  -> otimizado para 1280x720 DXT1 (460 KB)";
                ui.drawText(160, 574, 17, kMuted, dim);
            }
            ui.drawText(160, 604, 18, kAccent, statusMsg, 960);

            ui.fillRect(0, 660, kWinW, 60, kPanel);
            ui.drawText(28, 680, 18, kText,
                "(Esquerda / Direita) Ver opcoes   (A) Aplicar este fundo   (Y) Pesquisar outro nome   (B) Voltar");
        }

        ui.endFrame();
    };

    reloadMainPreview();

    while (appletMainLoop()) {
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad);
        if (down & HidNpadButton_Plus) break;

        if (!pickerOpen) {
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

            if ((down & HidNpadButton_Minus) && !games.empty()) {
                auto& g = games[sel];
                std::remove(BgPathFor(g.tidHex).c_str());
                std::remove((std::string(kCfgDir) + "/" + g.tidHex + ".dxt1").c_str());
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
                    statusMsg = "A aplicar efeito Liquid Glass (" + std::to_string(updated + 1) + "): " + games[i].name;
                    renderFrame();
                    if (ReapplyGlassFromJpg(BgPathFor(games[i].tidHex)))
                        ++updated;
                    else
                        ++failed;
                }
                if (updated == 0 && failed == 0)
                    statusMsg = "Ainda nao tens fundos guardados para aplicar Liquid Glass.";
                else
                    statusMsg = "Liquid Glass aplicado em " + std::to_string(updated) + " fundo(s)!"
                              + (failed > 0 ? " (" + std::to_string(failed) + " sem .jpg)" : "");
            }

            if ((down & HidNpadButton_A) && !games.empty()) {
                pickerQuery = games[sel].name;
                statusMsg = "A procurar fundos na SteamGridDB para \"" + pickerQuery + "\"...";
                renderFrame();
                std::string err;
                pickerHeroes = SearchSgdbHeroes(apiKey, pickerQuery, err);
                if (!pickerHeroes.empty()) {
                    pickerOpen = true;
                    pickerSel = 0;
                    statusMsg = "Escolhe o fundo e carrega A para aplicar.";
                    renderFrame();
                    reloadPickerPreview();
                } else {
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
                        auto list = SearchSgdbHeroes(apiKey, games[i].name, err);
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
                    }
                    reloadMainPreview();
                    statusMsg = "Auto-Fill concluido: " + std::to_string(done) + " transferidos, "
                              + std::to_string(skipped) + " ja tinham, " + std::to_string(failed) + " sem resultado.";
                }
            }
        } else {
            if (down & HidNpadButton_B) {
                pickerOpen = false;
                pickerPreviewImg = {};
                statusMsg = "Voltou a lista de jogos.";
            } else if ((down & (HidNpadButton_Right | HidNpadButton_StickLRight)) && !pickerHeroes.empty()) {
                pickerSel = (pickerSel + 1) % static_cast<int>(pickerHeroes.size());
                statusMsg = "A carregar pre-visualizacao...";
                renderFrame();
                reloadPickerPreview();
                statusMsg = "Escolhe o fundo e carrega A para aplicar.";
            } else if ((down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) && !pickerHeroes.empty()) {
                pickerSel = (pickerSel - 1 + static_cast<int>(pickerHeroes.size())) % static_cast<int>(pickerHeroes.size());
                statusMsg = "A carregar pre-visualizacao...";
                renderFrame();
                reloadPickerPreview();
                statusMsg = "Escolhe o fundo e carrega A para aplicar.";
            } else if (down & HidNpadButton_Y) {
                std::string customQuery;
                if (ShowKeyboard("Pesquisar nome na SteamGridDB", pickerQuery, customQuery, 96) && !customQuery.empty()) {
                    pickerQuery = customQuery;
                    statusMsg = "A pesquisar \"" + pickerQuery + "\"...";
                    renderFrame();
                    std::string err;
                    auto found = SearchSgdbHeroes(apiKey, pickerQuery, err);
                    if (!found.empty()) {
                        pickerHeroes = std::move(found);
                        pickerSel = 0;
                        reloadPickerPreview();
                        statusMsg = "Escolhe o fundo e carrega A para aplicar.";
                    } else {
                        statusMsg = err;
                    }
                }
            } else if ((down & HidNpadButton_A) && pickerSel >= 0 && pickerSel < static_cast<int>(pickerHeroes.size())) {
                statusMsg = "A transferir e otimizar para 1280x720 DXT1...";
                renderFrame();
                std::string raw;
                if (HttpGet(pickerHeroes[pickerSel].url, raw) == 200 &&
                    DecodeScaleAndSaveBg(raw, BgPathFor(games[sel].tidHex))) {
                    games[sel].hasBg = true;
                    pickerOpen = false;
                    pickerPreviewImg = {};
                    reloadMainPreview();
                    statusMsg = "Fundo aplicado em " + games[sel].name + "!";
                } else {
                    statusMsg = "Falha ao transferir/otimizar esta imagem.";
                }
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
