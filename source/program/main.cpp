#include "lib.hpp"
#include "sd_ipc.hpp"
#include <cstdio>
#include <cstdint>
#include <cstring>

namespace {

// Verified offsets for qlaunch 23.0.0-4.176 / 23.0.1 (Build ID 4fb7d6f3b4bd12bd3b1ad37c75c3c2f89173171f)
constexpr ptrdiff_t kOffRtldModuleTypeCheck = 0x0000088C; // CMP W8, #3 (X2=meminfo.addr, W8=meminfo.type)
constexpr ptrdiff_t kOffMemPoolSetFlags     = 0x001433F8; // LDR X9, [X9] right before BLR nvnMemoryPoolBuilderSetFlags(X0, W1)
constexpr ptrdiff_t kOffRdtBaseAfterBuild   = 0x005DB808; // LDR X0, [X19, #0x18] (X19=RdtBase nn::ui2d::Layout*)
constexpr ptrdiff_t kOffEntMainAfterBuild   = 0x0050AC54; // LDR X2, [X19, #0x1A20] (EntMain wrapperPtr right after BL 0xBE3A00)
constexpr ptrdiff_t kOffSetBgAfterBuild     = 0x0060BB5C; // LDR X0, [X19, #0xB50]  (Set BaseBg wrapperPtr right after BL 0xBE3A00)
constexpr ptrdiff_t kOffFramePresent        = 0x003DB6E0; // LDR X8, [X8] right before BLR nvnQueuePresentTexture (60 FPS main thread!)
constexpr ptrdiff_t kOffOnTileFocused       = 0x005E19B0; // STR X8, [X0, #0xA0] (X23=focused RdtBtnIconGame*, X8=focused appId!)
constexpr ptrdiff_t kOffBindIconWithItem    = 0x005E6C78; // MOV X0, X19 (X19=RdtBtnIconGame*, *(u64*)X20=appId)
constexpr ptrdiff_t kOffFindPaneByName      = 0x00BE4B70; // nn::ui2d::Pane::FindPaneByName(rootPane, name)
constexpr ptrdiff_t kOffPictureGetMaterial  = 0x001CDC70; // nn::ui2d::Picture::GetMaterial(pic)

// Verified NVN GOT entries
constexpr ptrdiff_t kGotNvnTextureGetWidth    = 0x0114B418;
constexpr ptrdiff_t kGotNvnTextureGetHeight   = 0x0114B420;
constexpr ptrdiff_t kGotNvnTextureGetFormat   = 0x0114B3D0;
constexpr ptrdiff_t kGotNvnTextureWriteTexels = 0x0114BB38;
constexpr ptrdiff_t kGotNvnTextureFlushTexels = 0x0114BB58;

struct NVNcopyRegion {
    int xoffset;
    int yoffset;
    int zoffset;
    int width;
    int height;
    int depth;
};

using FindPaneFn      = void* (*)(void* pane, const char* name);
using GetMaterialFn   = void* (*)(void* pic);
using TexInfoGetTexFn = void* (*)(void* texInfo);
using NvnTexGetIntFn  = int   (*)(const void* texture);
using NvnTexWriteFn   = void  (*)(const void* texture, const void* textureView, const NVNcopyRegion* region, const void* data);
using NvnTexFlushFn   = void  (*)(const void* texture, const void* textureView, const NVNcopyRegion* region);

template <typename Fn>
static inline Fn ResolveNvn(ptrdiff_t gotOffset) {
    const uintptr_t base = exl::util::modules::GetTargetStart();
    void** slot = *reinterpret_cast<void***>(base + gotOffset);
    if (!slot) return nullptr;
    return reinterpret_cast<Fn>(*slot);
}

// NVNformat values for DXT1 / BC1 (from nvn.h):
//   NVN_FORMAT_RGB_DXT1       = 0x41 (65)  <- used by NXThemes QuickBntx (0x1a01)
//   NVN_FORMAT_RGBA_DXT1      = 0x42 (66)
//   NVN_FORMAT_RGB_DXT1_SRGB  = 0x45 (69)
//   NVN_FORMAT_RGBA_DXT1_SRGB = 0x46 (70)
constexpr int kNvnFmtRgbDxt1   = 0x41;
constexpr int kNvnFmtRgbaDxt1  = 0x42;
constexpr int kNvnFmtRgbDxt1S  = 0x45;
constexpr int kNvnFmtRgbaDxt1S = 0x46;

static inline bool IsDxt1Fmt(int fmt) {
    return fmt == kNvnFmtRgbDxt1 || fmt == kNvnFmtRgbaDxt1 ||
           fmt == kNvnFmtRgbDxt1S || fmt == kNvnFmtRgbaDxt1S;
}

// Ultra-tiny 25 KiB strip buffer (1280x40 DXT1, 18 strips = 720px):
// Total plugin .bss is < 32 KiB (leaves 100% of Applet Pool RAM free for swkbd/applets!)
constexpr int kDxtW = 1280;
constexpr int kDxtH = 720;
constexpr int kStripH = 40; // divides 720 evenly (18 strips) and multiple of 4
constexpr size_t kStripBytes = static_cast<size_t>((kDxtW / 4) * (kStripH / 4) * 8); // 25,600 bytes
constexpr size_t kDxt1TotalBytes = static_cast<size_t>((kDxtW / 4) * (kDxtH / 4) * 8); // 460,800 bytes

alignas(64) uint8_t g_stripBuf[kStripBytes];

void* g_bgTex = nullptr;
void* g_bgPane = nullptr; // exelixBG nn::ui2d::Pane* (m_Alpha at +0x5A!)
int   g_bgW = 0;
int   g_bgH = 0;
int   g_bgFmt = 0;
bool  g_showingCustom = false;

u64 g_loadedTid = 0;
u64 g_lastTid = 0;

// 2.0-second debounce + smooth 60 FPS GPU alpha fade (0 extra RAM, 0 threads!)
static inline u64 ReadSystemTick() {
    u64 v = 0;
    asm volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}
constexpr u64 kDelayTicks = 0ULL; // Instant swap with silky-smooth 60 FPS GPU alpha fade!
enum FadeState : int { kFadeIdle = 0, kFadeOut = 1, kFadeIn = 2 };
u64 g_pendingTid = 0;
u64 g_pendingStartTick = 0;
u64 g_loadingTid = 0;
int g_fadeState = kFadeIdle;
int g_fadeAlpha = 255;

static inline void SetBgPaneAlpha(int a) {
    if (!g_bgPane) return;
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(g_bgPane) + 0x5A) = static_cast<uint8_t>(a);
}

struct TileEntry {
    uintptr_t tile;
    u64 appId;
};
constexpr int kMaxTiles = 16;
TileEntry g_tiles[kMaxTiles]{};
uintptr_t g_baseTile = 0;
uintptr_t g_lastFocusedTile = 0;

static inline uint16_t PackRgb565(int r, int g, int b) {
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3));
}

void UploadDefaultGradientToGpu() {
    if (!g_bgTex || g_bgW != kDxtW || g_bgH != kDxtH) return;
    auto writeTx = ResolveNvn<NvnTexWriteFn>(kGotNvnTextureWriteTexels);
    auto flushTx = ResolveNvn<NvnTexFlushFn>(kGotNvnTextureFlushTexels);
    if (!writeTx) return;

    constexpr int bxCount = kDxtW / 4;
    constexpr int totalBy = kDxtH / 4;
    constexpr int stripBy = kStripH / 4;

    for (int y = 0; y < kDxtH; y += kStripH) {
        size_t off = 0;
        const int baseBy = y / 4;
        for (int sby = 0; sby < stripBy; ++sby) {
            const int by = baseBy + sby;
            const int r = 22 - (11 * by) / (totalBy - 1);
            const int g = 32 - (17 * by) / (totalBy - 1);
            const int b = 56 - (32 * by) / (totalBy - 1);
            uint16_t c0 = PackRgb565(r + 4, g + 4, b + 6);
            uint16_t c1 = PackRgb565(r, g, b);
            if (c0 < c1) { uint16_t tmp = c0; c0 = c1; c1 = tmp; }
            uint8_t blk[8] = {
                static_cast<uint8_t>(c0 & 0xFF), static_cast<uint8_t>(c0 >> 8),
                static_cast<uint8_t>(c1 & 0xFF), static_cast<uint8_t>(c1 >> 8),
                0x55, 0x55, 0x55, 0x55
            };
            for (int bx = 0; bx < bxCount; ++bx) {
                std::memcpy(g_stripBuf + off, blk, 8);
                off += 8;
            }
        }
        const NVNcopyRegion reg{0, y, 0, kDxtW, kStripH, 1};
        writeTx(g_bgTex, nullptr, &reg, g_stripBuf);
    }
    if (flushTx) {
        const NVNcopyRegion full{0, 0, 0, kDxtW, kDxtH, 1};
        flushTx(g_bgTex, nullptr, &full);
    }
}

struct StripUploadCtx {
    void* tex;
    NvnTexWriteFn writeTx;
};

void OnDxt1Strip(size_t offset, const void* data, size_t, void* user) {
    auto* c = static_cast<StripUploadCtx*>(user);
    const int stripIdx = static_cast<int>(offset / kStripBytes);
    const int y = stripIdx * kStripH;
    const NVNcopyRegion reg{0, y, 0, kDxtW, kStripH, 1};
    c->writeTx(c->tex, nullptr, &reg, data);
}

bool TryStreamFileToTex(void* tex, const char* path) {
    if (!tex || !path) return false;
    auto writeTx = ResolveNvn<NvnTexWriteFn>(kGotNvnTextureWriteTexels);
    auto flushTx = ResolveNvn<NvnTexFlushFn>(kGotNvnTextureFlushTexels);
    if (!writeTx) return false;

    StripUploadCtx ctx{tex, writeTx};
    const bool ok = dynbg::sd::StreamFileChunks(path, kDxt1TotalBytes, kStripBytes, g_stripBuf, &OnDxt1Strip, &ctx);
    if (ok && flushTx) {
        const NVNcopyRegion full{0, 0, 0, kDxtW, kDxtH, 1};
        flushTx(tex, nullptr, &full);
    }
    return ok;
}

bool TryStreamGameDxt1ToGpu(u64 tid) {
    if (!g_bgTex || g_bgW != kDxtW || g_bgH != kDxtH) return false;
    char path[128];
    std::snprintf(path, sizeof(path), "/config/qlaunch-dynbg/%016llX.dxt1",
                  static_cast<unsigned long long>(tid));
    return TryStreamFileToTex(g_bgTex, path);
}

void ScheduleBackgroundForTid(u64 tid) {
    if (tid == 0) return;
    g_lastTid = tid;
    if (tid == g_pendingTid) return;
    g_pendingTid = tid;
    g_pendingStartTick = ReadSystemTick();
}

void LoadBackgroundNow(u64 tid) {
    if (!g_bgTex || tid == 0) return;
    g_loadedTid = tid;
    if (TryStreamGameDxt1ToGpu(tid)) {
        g_showingCustom = true;
    } else if (g_showingCustom) {
        UploadDefaultGradientToGpu();
        g_showingCustom = false;
    }
}

void TickDelayedFade() {
    if (!g_bgTex || !g_bgPane) return;

    if (g_fadeState == kFadeOut) {
        g_fadeAlpha -= 36;
        if (g_fadeAlpha <= 0) {
            g_fadeAlpha = 0;
            SetBgPaneAlpha(0);
            LoadBackgroundNow(g_loadingTid);
            g_fadeState = kFadeIn;
        } else {
            SetBgPaneAlpha(g_fadeAlpha);
        }
        return;
    }

    if (g_fadeState == kFadeIn) {
        g_fadeAlpha += 22;
        if (g_fadeAlpha >= 255) {
            g_fadeAlpha = 255;
            SetBgPaneAlpha(255);
            g_fadeState = kFadeIdle;
        } else {
            SetBgPaneAlpha(g_fadeAlpha);
        }
        return;
    }

    // Idle: wait until focused game has been stationary for 2.0 seconds
    if (g_pendingTid != 0 && g_pendingTid != g_loadedTid) {
        const u64 now = ReadSystemTick();
        if (now - g_pendingStartTick >= kDelayTicks) {
            g_loadingTid = g_pendingTid;
            g_fadeState = kFadeOut;
        }
    }
}

void* ExtractWritable1280x720Dxt1(void* bgPane) {
    if (!bgPane) return nullptr;
    const uintptr_t base = exl::util::modules::GetTargetStart();
    auto getMat = reinterpret_cast<GetMaterialFn>(base + kOffPictureGetMaterial);
    void* mat = getMat(bgPane);
    void* texMaps = mat ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(mat) + 0x18) : nullptr;
    void* texInfo = texMaps ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(texMaps) + 0x08) : nullptr;
    if (!texInfo) return nullptr;

    void* resTex = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(texInfo) + 0x10);
    void* gfxTex = resTex ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(resTex) + 0x80) : nullptr;
    void* nvnTex = gfxTex ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(gfxTex) + 0x08) : nullptr;
    if (!nvnTex) return nullptr;

    auto getW   = ResolveNvn<NvnTexGetIntFn>(kGotNvnTextureGetWidth);
    auto getH   = ResolveNvn<NvnTexGetIntFn>(kGotNvnTextureGetHeight);
    auto getFmt = ResolveNvn<NvnTexGetIntFn>(kGotNvnTextureGetFormat);
    const int w   = getW   ? getW(nvnTex)   : 0;
    const int h   = getH   ? getH(nvnTex)   : 0;
    const int fmt = getFmt ? getFmt(nvnTex) : 0;

    void* pool   = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(nvnTex) + 0x10);
    void* cpuMap = pool ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pool) + 0x30) : nullptr;
    if (w == kDxtW && h == kDxtH && IsDxt1Fmt(fmt) && cpuMap != nullptr) {
        return nvnTex;
    }
    return nullptr;
}

void ApplyVariantToWrapper(void* wrapperPtr, const char* paneName, const char* suffix) {
    if (g_lastTid == 0 || reinterpret_cast<uintptr_t>(wrapperPtr) < 0x10000000ull) return;
    void* layoutPtr = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(wrapperPtr) + 0xA0);
    if (reinterpret_cast<uintptr_t>(layoutPtr) < 0x10000000ull) return;
    void* rootPane = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(layoutPtr) + 0x18);
    if (reinterpret_cast<uintptr_t>(rootPane) < 0x10000000ull) return;

    const uintptr_t base = exl::util::modules::GetTargetStart();
    auto findPane = reinterpret_cast<FindPaneFn>(base + kOffFindPaneByName);
    void* bgPane = findPane(rootPane, paneName);
    if (!bgPane) bgPane = findPane(rootPane, "exelixBG");
    if (!bgPane) return;

    void* nvnTex = ExtractWritable1280x720Dxt1(bgPane);
    if (!nvnTex || nvnTex == g_bgTex) return;

    char path[128];
    std::snprintf(path, sizeof(path), "/config/qlaunch-dynbg/%016llX%s.dxt1",
                  static_cast<unsigned long long>(g_lastTid), suffix);
    if (!TryStreamFileToTex(nvnTex, path) && suffix[0] != '\0') {
        std::snprintf(path, sizeof(path), "/config/qlaunch-dynbg/%016llX.dxt1",
                      static_cast<unsigned long long>(g_lastTid));
        TryStreamFileToTex(nvnTex, path);
    }
}

void RecordTile(uintptr_t tile, u64 appId) {
    if (tile == 0 || appId == 0) return;
    if (g_baseTile == 0 || tile < g_baseTile)
        g_baseTile = tile;

    for (int i = 0; i < kMaxTiles; ++i) {
        if (g_tiles[i].tile == tile) {
            g_tiles[i].appId = appId;
            return;
        }
    }
    for (int i = 0; i < kMaxTiles; ++i) {
        if (g_tiles[i].tile == 0) {
            g_tiles[i].tile = tile;
            g_tiles[i].appId = appId;
            return;
        }
    }
}

u64 LookupTile(uintptr_t tile) {
    if (tile == 0) return 0;
    for (int i = 0; i < kMaxTiles; ++i) {
        if (g_tiles[i].tile == tile)
            return g_tiles[i].appId;
    }
    return 0;
}

// Hook 0: Skip our exLaunch rtld (and main's RX chunks) inside qlaunch's built-in rtld::Init
HOOK_DEFINE_INLINE(HookSkipSelfInQlaunchRtld) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const auto& self   = exl::util::GetSelfModuleInfo().m_Total;
        const auto& target = exl::util::GetModuleInfo(exl::util::ModuleIndex::Main).m_Total;
        const uintptr_t addr = static_cast<uintptr_t>(ctx->X[2]);
        if ((addr >= self.m_Start && addr < self.GetEnd()) ||
            (addr >= target.m_Start && addr < target.GetEnd())) {
            ctx->W[8] = 0;
        }
    }
};

// Hook 0b: Allow CPU writes to non-compressible static BNTX texture pools (CPU_NO_ACCESS -> CPU_UNCACHED)
// NVNmemoryPoolFlags: CPU_NO_ACCESS=0x01, CPU_UNCACHED=0x02, GPU_UNCACHED=0x10, GPU_CACHED=0x20
// Never touch COMPRESSIBLE (0x80), SHADER_CODE (0x40), PHYSICAL (0x100), VIRTUAL (0x200).
HOOK_DEFINE_INLINE(HookMemoryPoolFlags) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const u32 flags = ctx->W[1];
        if (flags == 0x21u || flags == 0x11u) {
            ctx->W[1] = (flags & ~0x01u) | 0x02u;
        }
    }
};

// Hook 1: RdtBase.bflyt built — capture NXThemes' "exelixBG" (or fallback "P_Bg_00") 1280x720 DXT1 NVNtexture*
HOOK_DEFINE_INLINE(HookRdtBaseBuild) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uintptr_t layout = static_cast<uintptr_t>(ctx->X[19]);
        if (layout == 0) return;
        void* rootPane = *reinterpret_cast<void**>(layout + 0x18);
        if (!rootPane) return;

        const uintptr_t base = exl::util::modules::GetTargetStart();
        auto findPane = reinterpret_cast<FindPaneFn>(base + kOffFindPaneByName);
        auto getMat   = reinterpret_cast<GetMaterialFn>(base + kOffPictureGetMaterial);

        void* lBg = findPane(rootPane, "L_BgNml");
        // NXThemes Installer injects the 1280x720 DXT1 wallpaper into a Picture pane named "exelixBG" inside L_BgNml (BgNml.bflyt)!
        const char* foundName = "exelixBG";
        void* bgPane = findPane(rootPane, "exelixBG");
        if (!bgPane && lBg) bgPane = findPane(lBg, "exelixBG");
        if (!bgPane) {
            foundName = "P_Bg_00";
            bgPane = findPane(rootPane, "P_Bg_00");
            if (!bgPane && lBg) bgPane = findPane(lBg, "P_Bg_00");
        }
        void* mat = bgPane ? getMat(bgPane) : nullptr;
        void* texMaps = mat ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(mat) + 0x18) : nullptr;
        void* texInfo = texMaps ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(texMaps) + 0x08) : nullptr;
        if (!texInfo) {
            dynbg::sd::LogLine("[DYNBG] pane=%s bgPane=%p mat=%p texInfo=null", foundName, bgPane, mat);
            return;
        }

        // Verified directly from qlaunch 23.0.1 disassembly:
        //   0xB4B910: resTex = *(void**)(texInfo + 0x10)   (nn::gfx::ResTextureData*)
        //   0xB4B918: gfxTex = *(void**)(resTex  + 0x80)   (nn::gfx::Texture* ; +0x88 was TextureView!)
        //   0x144924: nvnTex = *(void**)(gfxTex  + 0x08)   (NVNtexture*)
        void* resTex = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(texInfo) + 0x10);
        void* gfxTex = resTex ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(resTex) + 0x80) : nullptr;
        void* nvnTex = gfxTex ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(gfxTex) + 0x08) : nullptr;
        if (!nvnTex) {
            dynbg::sd::LogLine("[DYNBG] pane=%s resTex=%p gfxTex=%p nvnTex=null", foundName, resTex, gfxTex);
            return;
        }

        auto getW   = ResolveNvn<NvnTexGetIntFn>(kGotNvnTextureGetWidth);
        auto getH   = ResolveNvn<NvnTexGetIntFn>(kGotNvnTextureGetHeight);
        auto getFmt = ResolveNvn<NvnTexGetIntFn>(kGotNvnTextureGetFormat);

        const int w   = getW   ? getW(nvnTex)   : 0;
        const int h   = getH   ? getH(nvnTex)   : 0;
        const int fmt = getFmt ? getFmt(nvnTex) : 0;

        // Verify the backing NVNmemoryPool has a valid CPU mapping (pool = tex+0x10, cpuMap = pool+0x30)
        void* pool   = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(nvnTex) + 0x10);
        u32   pflags = pool ? *reinterpret_cast<u32*>(reinterpret_cast<uintptr_t>(pool) + 0x00) : 0;
        void* cpuMap = pool ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pool) + 0x30) : nullptr;

        const bool ok = (w == kDxtW && h == kDxtH && IsDxt1Fmt(fmt) && cpuMap != nullptr);
        dynbg::sd::LogLine("[DYNBG] pane=%s nvnTex=%p %dx%d fmt=0x%X pool=%p pflags=0x%X map=%p ok=%d",
                           foundName, nvnTex, w, h, fmt, pool, pflags, cpuMap, ok ? 1 : 0);

        if (ok) {
            g_bgW = w;
            g_bgH = h;
            g_bgFmt = fmt;
            g_bgTex = nvnTex;
            g_bgPane = bgPane;
            g_loadedTid = 0;
            g_pendingTid = 0;
            g_fadeState = kFadeIdle;
            g_fadeAlpha = 255;
            SetBgPaneAlpha(255);
            g_showingCustom = false;
            const uintptr_t initTile = (g_lastFocusedTile != 0) ? g_lastFocusedTile : g_baseTile;
            const u64 initTid = LookupTile(initTile);
            if (initTid != 0) ScheduleBackgroundForTid(initTid);
        } else {
            g_bgTex = nullptr;
            g_bgPane = nullptr;
        }
    }
};

// Hook 2: Game tile bound to an AppItem
HOOK_DEFINE_INLINE(HookBindIconWithItem) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uintptr_t tile = static_cast<uintptr_t>(ctx->X[19]);
        const uintptr_t item = static_cast<uintptr_t>(ctx->X[20]);
        if (tile == 0 || item == 0) return;

        const u64 appId = *reinterpret_cast<const u64*>(item);
        RecordTile(tile, appId);

        const uintptr_t activeTile = (g_lastFocusedTile != 0) ? g_lastFocusedTile : g_baseTile;
        if (tile == activeTile && appId != 0) {
            ScheduleBackgroundForTid(appId);
        }
    }
};

// Hook 3: RdtGameList::OnTileFocused (0x005E19B0: STR X8, [X0, #0xA0])
// Nintendo's own code already matched X23 = focused RdtBtnIconGame* and loaded X8 = *(u64*)(X23 + 0x878) = appId!
HOOK_DEFINE_INLINE(HookOnTileFocused) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uintptr_t tile = static_cast<uintptr_t>(ctx->X[23]);
        const u64 appId = static_cast<u64>(ctx->X[8]);
        if (tile != 0) g_lastFocusedTile = tile;
        if (appId != 0) {
            ScheduleBackgroundForTid(appId);
        }
    }
};

// Hook 3b: Per-frame 60 FPS Present tick (0x003DB6E0) — runs 2s debounce & smooth fade-out/in!
HOOK_DEFINE_INLINE(HookFramePresent) {
    static void Callback(exl::hook::InlineCtx*) {
        TickDelayedFade();
    }
};

// Hook 4: EntMain.bflyt built (Lockscreen) — NXThemes pane is "exelixLK", 20% blur + Switch logo!
HOOK_DEFINE_INLINE(HookEntMainBuild) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uintptr_t obj = static_cast<uintptr_t>(ctx->X[19]);
        if (obj < 0x10000000ull) return;
        void* wrapper = *reinterpret_cast<void**>(obj + 0x1A20);
        ApplyVariantToWrapper(wrapper, "exelixLK", "_lock");
    }
};

// Hook 5: Set BaseBg.bflyt built (Settings) — NXThemes pane is "exelixSET", 50% blur!
HOOK_DEFINE_INLINE(HookSetBgBuild) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uintptr_t obj = static_cast<uintptr_t>(ctx->X[19]);
        if (obj < 0x10000000ull) return;
        void* wrapper = *reinterpret_cast<void**>(obj + 0xB50);
        ApplyVariantToWrapper(wrapper, "exelixSET", "_blur");
    }
};

} // namespace

extern "C" void exl_main(void* x0, void* x1) {
    exl::hook::Initialize();

    HookSkipSelfInQlaunchRtld::InstallAtOffset(kOffRtldModuleTypeCheck);
    HookMemoryPoolFlags::InstallAtOffset(kOffMemPoolSetFlags);
    HookRdtBaseBuild::InstallAtOffset(kOffRdtBaseAfterBuild);
    HookEntMainBuild::InstallAtOffset(kOffEntMainAfterBuild);
    HookSetBgBuild::InstallAtOffset(kOffSetBgAfterBuild);
    HookBindIconWithItem::InstallAtOffset(kOffBindIconWithItem);
    HookOnTileFocused::InstallAtOffset(kOffOnTileFocused);
    HookFramePresent::InstallAtOffset(kOffFramePresent);

    exl::hook::CallTargetEntrypoint(x0, x1);
}

extern "C" NORETURN void exl_exception_entry() {
    EXL_ABORT("qlaunch-dynbg exception handler triggered");
}
