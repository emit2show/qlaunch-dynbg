#include <switch.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <curl/curl.h>
#include <jansson.h>
#include <jpeglib.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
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
#pragma GCC diagnostic pop
#include "dxt1.hpp"

#ifndef DYNBG_BUILD_NUM
#define DYNBG_BUILD_NUM 1
#endif

namespace fs = std::filesystem;

static constexpr int kWinW = 1280;
static constexpr int kWinH = 720;
static constexpr const char* kCfgDir    = "sdmc:/config/qlaunch-dynbg";
static constexpr const char* kKeyPath   = "sdmc:/config/qlaunch-dynbg/sgdb_key.txt";
static constexpr const char* kLogPath   = "sdmc:/config/qlaunch-dynbg/manager.log";
static constexpr const char* kRepoSlug  = "emit2show/qlaunch-dynbg";

static void MgrLog(const char* msg) {
    FILE* f = std::fopen(kLogPath, "a");
    if (f) {
        std::fputs(msg, f);
        std::fputc('\n', f);
        std::fclose(f);
    }
}

static std::string TruncateUtf8(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n) + "...";
}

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

// ============================================================================
// HTTP helpers (libcurl + mbedtls)
// ============================================================================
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
// Image resize (1280x720 cover-fit) + optimized JPEG save via libjpeg-turbo
// ============================================================================
static bool DecodeScaleAndSaveJpeg720(const std::string& imgBytes, const std::string& outPath) {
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

    std::error_code ec;
    fs::create_directories(kCfgDir, ec);

    FILE* fp = std::fopen(outPath.c_str(), "wb");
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

    // Also pre-encode 1280x720 DXT1 (460,800 bytes) with subtle bottom readability vignette
    // so qlaunch-dynbg loads it in ~3 ms with <1 MiB RAM footprint!
    std::vector<uint8_t> rgba(static_cast<size_t>(dstW) * dstH * 4);
    for (int y = 0; y < dstH; ++y) {
        const int shade = 220 - (y * 76) / dstH;
        const uint8_t* srcRow = dst.data() + static_cast<size_t>(y) * dstW * 3;
        uint8_t* outRow = rgba.data() + static_cast<size_t>(y) * dstW * 4;
        for (int x = 0; x < dstW; ++x) {
            outRow[x * 4 + 0] = static_cast<uint8_t>((srcRow[x * 3 + 0] * shade) >> 8);
            outRow[x * 4 + 1] = static_cast<uint8_t>((srcRow[x * 3 + 1] * shade) >> 8);
            outRow[x * 4 + 2] = static_cast<uint8_t>((srcRow[x * 3 + 2] * shade) >> 8);
            outRow[x * 4 + 3] = 255;
        }
    }
    std::vector<uint8_t> dxt1(static_cast<size_t>((dstW / 4) * (dstH / 4) * 8));
    dynbg::img::EncodeDxt1(rgba.data(), dstW, dstH, dxt1.data());

    std::string dxtPath = outPath;
    if (dxtPath.size() > 4 && dxtPath.substr(dxtPath.size() - 4) == ".jpg")
        dxtPath = dxtPath.substr(0, dxtPath.size() - 4) + ".dxt1";
    else
        dxtPath += ".dxt1";
    if (FILE* df = std::fopen(dxtPath.c_str(), "wb")) {
        std::fwrite(dxt1.data(), 1, dxt1.size(), df);
        std::fclose(df);
    }
    return true;
}

static SDL_Texture* LoadTextureFromMemory(SDL_Renderer* ren, const std::string& bytes) {
    int w = 0, h = 0, ch = 0;
    stbi_uc* px = stbi_load_from_memory(
        reinterpret_cast<const stbi_uc*>(bytes.data()),
        static_cast<int>(bytes.size()), &w, &h, &ch, 4);
    if (!px) return nullptr;

    SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (tex) SDL_UpdateTexture(tex, nullptr, px, w * 4);
    stbi_image_free(px);
    return tex;
}

static SDL_Texture* LoadTextureFromFile(SDL_Renderer* ren, const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return nullptr;
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (data.empty()) return nullptr;
    return LoadTextureFromMemory(ren, data);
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
    std::error_code ec;
    fs::create_directories(kCfgDir, ec);
    std::ofstream out(kKeyPath, std::ios::trunc);
    out << key;
}

static std::string BgPathFor(const std::string& tidHex) {
    return std::string(kCfgDir) + "/" + tidHex + ".jpg";
}

static bool HasBgFor(const std::string& tidHex) {
    std::error_code ec;
    return fs::exists(std::string(kCfgDir) + "/" + tidHex + ".dxt1", ec) ||
           fs::exists(BgPathFor(tidHex), ec);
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

    // Locate End of Central Directory (0x06054B50)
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
        std::error_code ec;
        fs::create_directories(fs::path(dst).parent_path(), ec);
        FILE* out = std::fopen(tmp.c_str(), "wb");
        if (!out) return false;
        if (!outBytes.empty()) std::fwrite(outBytes.data(), 1, outBytes.size(), out);
        std::fclose(out);
        fs::remove(dst, ec);
        fs::rename(tmp, dst, ec);
        if (!ec) ++extractedCount;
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
    std::error_code ec;
    fs::remove(zipPath, ec);
    if (!ok) return "Falha ao extrair a atualizacao.";

    return "Atualizado (" + relName + ", " + std::to_string(count) + " ficheiros)! Reinicia a Switch.";
}

// ============================================================================
// Minimal SDL2 UI Renderer
// ============================================================================
static void FillRect(SDL_Renderer* r, int x, int y, int w, int h, SDL_Color c) {
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    SDL_Rect rc{x, y, w, h};
    SDL_RenderFillRect(r, &rc);
}

static void DrawBorder(SDL_Renderer* r, int x, int y, int w, int h, SDL_Color c, int t = 2) {
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    for (int i = 0; i < t; ++i) {
        SDL_Rect rc{x + i, y + i, w - i * 2, h - i * 2};
        SDL_RenderDrawRect(r, &rc);
    }
}

static void DrawText(SDL_Renderer* r, TTF_Font* font, const std::string& text, int x, int y, SDL_Color c, int maxW = 0) {
    if (!font || text.empty()) return;
    SDL_Surface* surf = maxW > 0
        ? TTF_RenderUTF8_Blended_Wrapped(font, text.c_str(), c, static_cast<Uint32>(maxW))
        : TTF_RenderUTF8_Blended(font, text.c_str(), c);
    if (!surf) return;
    SDL_Texture* tex = SDL_CreateTextureFromSurface(r, surf);
    if (tex) {
        SDL_Rect dst{x, y, surf->w, surf->h};
        SDL_RenderCopy(r, tex, nullptr, &dst);
        SDL_DestroyTexture(tex);
    }
    SDL_FreeSurface(surf);
}

int main(int, char**) {
    std::error_code ec;
    fs::create_directories(kCfgDir, ec);
    if (FILE* f = std::fopen(kLogPath, "w")) {
        std::fprintf(f, "[MGR] start build #%d\n", DYNBG_BUILD_NUM);
        std::fclose(f);
    }

    Result rcSock = socketInitializeDefault();
    Result rcNs   = nsInitialize();
    Result rcPl   = plInitialize(PlServiceType_User);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "[MGR] services sock=0x%X ns=0x%X pl=0x%X", rcSock, rcNs, rcPl);
        MgrLog(buf);
    }

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        MgrLog(SDL_GetError());
        curl_global_cleanup();
        if (R_SUCCEEDED(rcPl)) plExit();
        if (R_SUCCEEDED(rcNs)) nsExit();
        if (R_SUCCEEDED(rcSock)) socketExit();
        return 1;
    }
    MgrLog("[MGR] SDL_Init OK");

    const bool ttfOk = (TTF_Init() == 0);
    MgrLog(ttfOk ? "[MGR] TTF_Init OK" : "[MGR] TTF_Init FAILED");

    SDL_Window* win = SDL_CreateWindow(
        "qlaunch-dynbg",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        kWinW, kWinH,
        SDL_WINDOW_FULLSCREEN);
    if (!win) {
        MgrLog("[MGR] SDL_CreateWindow FAILED");
        MgrLog(SDL_GetError());
        if (ttfOk) TTF_Quit();
        SDL_Quit();
        curl_global_cleanup();
        if (R_SUCCEEDED(rcPl)) plExit();
        if (R_SUCCEEDED(rcNs)) nsExit();
        if (R_SUCCEEDED(rcSock)) socketExit();
        return 1;
    }
    MgrLog("[MGR] SDL_CreateWindow OK");

    // Software renderer avoids Mesa/EGL/Applet-mode GPU crashes on Switch
    SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) {
        MgrLog("[MGR] SDL_RENDERER_SOFTWARE failed, trying default");
        ren = SDL_CreateRenderer(win, -1, 0);
    }
    if (!ren) {
        MgrLog("[MGR] SDL_CreateRenderer FAILED");
        MgrLog(SDL_GetError());
        SDL_DestroyWindow(win);
        if (ttfOk) TTF_Quit();
        SDL_Quit();
        curl_global_cleanup();
        if (R_SUCCEEDED(rcPl)) plExit();
        if (R_SUCCEEDED(rcNs)) nsExit();
        if (R_SUCCEEDED(rcSock)) socketExit();
        return 1;
    }
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    MgrLog("[MGR] SDL_CreateRenderer OK");

    PlFontData fontData{};
    TTF_Font* fontTitle = nullptr;
    TTF_Font* fontBody  = nullptr;
    TTF_Font* fontSmall = nullptr;
    if (ttfOk && R_SUCCEEDED(rcPl) &&
        R_SUCCEEDED(plGetSharedFontByType(&fontData, PlSharedFontType_Standard)) &&
        fontData.address && fontData.size > 0) {
        if (SDL_RWops* rw = SDL_RWFromConstMem(fontData.address, static_cast<int>(fontData.size)))
            fontTitle = TTF_OpenFontRW(rw, 1, 26);
        if (SDL_RWops* rw = SDL_RWFromConstMem(fontData.address, static_cast<int>(fontData.size)))
            fontBody  = TTF_OpenFontRW(rw, 1, 20);
        if (SDL_RWops* rw = SDL_RWFromConstMem(fontData.address, static_cast<int>(fontData.size)))
            fontSmall = TTF_OpenFontRW(rw, 1, 16);
        MgrLog(fontBody ? "[MGR] SharedFont OK" : "[MGR] SharedFont open failed");
    } else {
        MgrLog("[MGR] SharedFont unavailable");
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad{};
    padInitializeDefault(&pad);

    std::string apiKey = LoadApiKey();
    std::vector<GameItem> games = R_SUCCEEDED(rcNs) ? LoadInstalledGames() : std::vector<GameItem>{};
    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "[MGR] Loaded %zu games, entering main loop", games.size());
        MgrLog(buf);
    }
    int sel = 0;
    int scroll = 0;
    constexpr int kVisibleRows = 11;

    SDL_Texture* previewTex = nullptr;
    int previewForSel = -1;

    // Hero picker modal state
    bool pickerOpen = false;
    std::string pickerQuery;
    std::vector<HeroCandidate> pickerHeroes;
    int pickerSel = 0;
    SDL_Texture* pickerPreviewTex = nullptr;
    int pickerPreviewIdx = -1;

    std::string statusMsg = apiKey.empty()
        ? "Premi Y para inserir a tua chave da SteamGridDB."
        : ("Pronto! " + std::to_string(games.size()) + " jogos/ports encontrados. (Build #" + std::to_string(DYNBG_BUILD_NUM) + ")");

    auto reloadMainPreview = [&]() {
        if (previewTex) { SDL_DestroyTexture(previewTex); previewTex = nullptr; }
        previewForSel = sel;
        if (sel >= 0 && sel < static_cast<int>(games.size()) && games[sel].hasBg) {
            std::string p = BgPathFor(games[sel].tidHex);
            if (!fs::exists(p, ec)) p = std::string(kCfgDir) + "/" + games[sel].tidHex + ".png";
            previewTex = LoadTextureFromFile(ren, p);
        }
    };

    auto reloadPickerPreview = [&]() {
        if (pickerPreviewTex) { SDL_DestroyTexture(pickerPreviewTex); pickerPreviewTex = nullptr; }
        pickerPreviewIdx = pickerSel;
        if (pickerSel >= 0 && pickerSel < static_cast<int>(pickerHeroes.size())) {
            std::string imgBytes;
            if (HttpGet(pickerHeroes[pickerSel].thumb, imgBytes) == 200 && !imgBytes.empty()) {
                pickerPreviewTex = LoadTextureFromMemory(ren, imgBytes);
            }
        }
    };

    const SDL_Color kBg       {14, 18, 27, 255};
    const SDL_Color kPanel    {24, 31, 46, 255};
    const SDL_Color kRow      {31, 41, 59, 255};
    const SDL_Color kRowSel   {38, 56, 84, 255};
    const SDL_Color kAccent   {56, 189, 248, 255};
    const SDL_Color kGreen    {34, 197, 94, 255};
    const SDL_Color kText     {241, 245, 249, 255};
    const SDL_Color kMuted    {148, 163, 184, 255};

    auto renderFrame = [&]() {
        FillRect(ren, 0, 0, kWinW, kWinH, kBg);

        // Header bar
        FillRect(ren, 0, 0, kWinW, 64, kPanel);
        DrawText(ren, fontTitle, "qlaunch-dynbg Manager", 28, 16, kText);
        std::string badge = "Build #" + std::to_string(DYNBG_BUILD_NUM)
                          + (apiKey.empty() ? "  |  SGDB: Sem chave (Y)" : "  |  SGDB: OK");
        DrawText(ren, fontSmall, badge, kWinW - 380, 22, apiKey.empty() ? SDL_Color{251, 191, 36, 255} : kGreen);

        if (!pickerOpen) {
            // Left list panel
            FillRect(ren, 24, 80, 560, 566, kPanel);
            for (int i = 0; i < kVisibleRows; ++i) {
                int idx = scroll + i;
                if (idx >= static_cast<int>(games.size())) break;
                const auto& g = games[idx];
                int y = 90 + i * 50;
                bool isSel = (idx == sel);
                FillRect(ren, 34, y, 540, 44, isSel ? kRowSel : kRow);
                if (isSel) DrawBorder(ren, 34, y, 540, 44, kAccent, 2);

                std::string label = TruncateUtf8(g.name, 33);
                DrawText(ren, fontBody, label, 46, y + 10, kText);
                if (g.hasBg) {
                    FillRect(ren, 502, y + 10, 62, 24, kGreen);
                    DrawText(ren, fontSmall, "FUNDO", 507, y + 12, SDL_Color{10, 20, 15, 255});
                }
            }

            // Right preview panel
            FillRect(ren, 604, 80, 652, 566, kPanel);
            if (sel >= 0 && sel < static_cast<int>(games.size())) {
                const auto& g = games[sel];
                DrawText(ren, fontTitle, g.name, 626, 98, kText, 610);
                DrawText(ren, fontSmall, "TitleID: " + g.tidHex + (g.tidHex.rfind("05", 0) == 0 ? " (Port / Forwarder)" : " (Jogo)"), 626, 138, kMuted);

                SDL_Rect prevBox{626, 174, 608, 342}; // 16:9
                FillRect(ren, prevBox.x, prevBox.y, prevBox.w, prevBox.h, SDL_Color{10, 14, 22, 255});
                if (previewTex) {
                    SDL_RenderCopy(ren, previewTex, nullptr, &prevBox);
                } else {
                    DrawText(ren, fontBody, "Sem fundo personalizado", prevBox.x + 170, prevBox.y + 156, kMuted);
                }
                DrawBorder(ren, prevBox.x, prevBox.y, prevBox.w, prevBox.h, SDL_Color{51, 65, 85, 255}, 2);
            }

            DrawText(ren, fontSmall, statusMsg, 626, 536, kAccent, 610);
            DrawText(ren, fontSmall, "Nota: os fundos ficam em sdmc:/config/qlaunch-dynbg/<TITLEID>.jpg (720p leve)", 626, 610, kMuted);

            // Footer
            FillRect(ren, 0, 660, kWinW, 60, kPanel);
            DrawText(ren, fontSmall, "(A) Escolher fundo   (X) Auto-Fill   (Y) Chave SGDB   (-) Remover   (ZL) Atualizar GitHub   (+) Sair", 28, 680, kText);
        } else {
            // Hero Picker view
            FillRect(ren, 24, 80, kWinW - 48, 566, kPanel);
            std::string title = "SteamGridDB Heroes: \"" + pickerQuery + "\" ("
                              + std::to_string(pickerHeroes.empty() ? 0 : pickerSel + 1)
                              + "/" + std::to_string(pickerHeroes.size()) + ")";
            DrawText(ren, fontTitle, title, 48, 98, kText);

            SDL_Rect bigBox{160, 150, 960, 410};
            FillRect(ren, bigBox.x, bigBox.y, bigBox.w, bigBox.h, SDL_Color{10, 14, 22, 255});
            if (pickerPreviewTex) {
                SDL_RenderCopy(ren, pickerPreviewTex, nullptr, &bigBox);
            } else {
                DrawText(ren, fontBody, "A carregar pre-visualizacao...", bigBox.x + 330, bigBox.y + 190, kMuted);
            }
            DrawBorder(ren, bigBox.x, bigBox.y, bigBox.w, bigBox.h, kAccent, 2);

            if (pickerSel >= 0 && pickerSel < static_cast<int>(pickerHeroes.size())) {
                const auto& h = pickerHeroes[pickerSel];
                std::string dim = "Resolucao original: " + std::to_string(h.width) + "x" + std::to_string(h.height)
                                + "  -> sera otimizado para 1280x720 JPEG leve";
                DrawText(ren, fontSmall, dim, 160, 574, kMuted);
            }
            DrawText(ren, fontSmall, statusMsg, 160, 604, kAccent, 960);

            FillRect(ren, 0, 660, kWinW, 60, kPanel);
            DrawText(ren, fontSmall, "(Esquerda / Direita) Ver opcoes   (A) Aplicar este fundo   (Y) Pesquisar outro nome   (B) Voltar", 28, 680, kText);
        }

        SDL_RenderPresent(ren);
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

            // Y: Set SteamGridDB API key
            if (down & HidNpadButton_Y) {
                std::string entered;
                if (ShowKeyboard("Chave API SteamGridDB", apiKey, entered, 128)) {
                    apiKey = entered;
                    SaveApiKey(apiKey);
                    statusMsg = "Chave SteamGridDB guardada com sucesso!";
                }
            }

            // -: Remove current game's background
            if ((down & HidNpadButton_Minus) && !games.empty()) {
                auto& g = games[sel];
                fs::remove(BgPathFor(g.tidHex), ec);
                fs::remove(std::string(kCfgDir) + "/" + g.tidHex + ".dxt1", ec);
                fs::remove(std::string(kCfgDir) + "/" + g.tidHex + ".png", ec);
                g.hasBg = false;
                reloadMainPreview();
                statusMsg = "Fundo removido de " + g.name + ".";
            }

            // ZL: Check & install update from GitHub Releases
            if (down & HidNpadButton_ZL) {
                statusMsg = "A verificar atualizacao no GitHub (" + std::string(kRepoSlug) + ")...";
                renderFrame();
                statusMsg = RunGitHubAutoUpdate();
            }

            // A: Open SteamGridDB hero picker for selected game
            if ((down & HidNpadButton_A) && !games.empty()) {
                pickerQuery = games[sel].name;
                statusMsg = "A procurar fundos na SteamGridDB para \"" + pickerQuery + "\"...";
                renderFrame();
                std::string err;
                pickerHeroes = SearchSgdbHeroes(apiKey, pickerQuery, err);
                if (!pickerHeroes.empty()) {
                    pickerOpen = true;
                    pickerSel = 0;
                    pickerPreviewIdx = -1;
                    statusMsg = "Escolhe o fundo e carrega A para aplicar.";
                    renderFrame();
                    reloadPickerPreview();
                } else {
                    statusMsg = err;
                }
            }

            // X: Auto-Fill all games missing a background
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
                            if (HttpGet(list[0].url, raw) == 200 && DecodeScaleAndSaveJpeg720(raw, BgPathFor(games[i].tidHex))) {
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
            // Hero Picker controls
            if (down & HidNpadButton_B) {
                pickerOpen = false;
                if (pickerPreviewTex) { SDL_DestroyTexture(pickerPreviewTex); pickerPreviewTex = nullptr; }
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
                statusMsg = "A transferir e otimizar para 1280x720 JPEG...";
                renderFrame();
                std::string raw;
                if (HttpGet(pickerHeroes[pickerSel].url, raw) == 200 &&
                    DecodeScaleAndSaveJpeg720(raw, BgPathFor(games[sel].tidHex))) {
                    games[sel].hasBg = true;
                    pickerOpen = false;
                    if (pickerPreviewTex) { SDL_DestroyTexture(pickerPreviewTex); pickerPreviewTex = nullptr; }
                    reloadMainPreview();
                    statusMsg = "Fundo aplicado em " + games[sel].name + "!";
                } else {
                    statusMsg = "Falha ao transferir/otimizar esta imagem.";
                }
            }
        }

        renderFrame();
        SDL_Delay(16);
    }

    if (previewTex) SDL_DestroyTexture(previewTex);
    if (pickerPreviewTex) SDL_DestroyTexture(pickerPreviewTex);
    if (fontTitle) TTF_CloseFont(fontTitle);
    if (fontBody) TTF_CloseFont(fontBody);
    if (fontSmall) TTF_CloseFont(fontSmall);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    if (ttfOk) TTF_Quit();
    SDL_Quit();
    curl_global_cleanup();
    if (R_SUCCEEDED(rcPl)) plExit();
    if (R_SUCCEEDED(rcNs)) nsExit();
    if (R_SUCCEEDED(rcSock)) socketExit();
    return 0;
}
