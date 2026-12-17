#include "lib.hpp"
#include "sd_ipc.hpp"
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>

namespace {

// Verified offsets for qlaunch 23.0.0-4.176 / 23.0.1 (Build ID 4fb7d6f3b4bd12bd3b1ad37c75c3c2f89173171f)
constexpr ptrdiff_t kOffRtldModuleTypeCheck = 0x0000088C; // CMP W8, #3 (X2=meminfo.addr, W8=meminfo.type)
constexpr ptrdiff_t kOffRdtBaseAfterBuild   = 0x005DB808; // LDR X0, [X19, #0x18] (X19=RdtBase nn::ui2d::Layout*)
constexpr ptrdiff_t kOffBindIconWithItem    = 0x005E6C78; // MOV X0, X19 (X19=RdtBtnIconGame*, *(u64*)X20=appId)
constexpr ptrdiff_t kOffPerFrameIconTick    = 0x005E6CC0; // runs ONLY while Home Menu is actively rendering
constexpr ptrdiff_t kOffSeGameIconScroll    = 0x005F23FC; // CMP W1, #12 (W1=focused icon slot 0..11)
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

// NVNformat constants for DXT1 / BC1 (used by NXThemes 1280x720 wallpapers)
constexpr int kNvnFmtRgbDxt1   = 0x42;
constexpr int kNvnFmtRgbaDxt1  = 0x43;
constexpr int kNvnFmtRgbDxt1S  = 0x47;
constexpr int kNvnFmtRgbaDxt1S = 0x48;

static inline bool IsDxt1Fmt(int fmt) {
    return fmt == kNvnFmtRgbDxt1 || fmt == kNvnFmtRgbaDxt1 ||
           fmt == kNvnFmtRgbDxt1S || fmt == kNvnFmtRgbaDxt1S;
}

// Single minimal buffer (~450 KiB total .bss, ZERO background threads!):
// 1280x720 DXT1 = (1280/4)*(720/4)*8 = 460,800 bytes
constexpr int kDxtW = 1280;
constexpr int kDxtH = 720;
constexpr size_t kDxt1Bytes = static_cast<size_t>((kDxtW / 4) * (kDxtH / 4) * 8);

alignas(64) uint8_t g_uploadBuf[kDxt1Bytes];

void* g_bgTex = nullptr;
int   g_bgW = 0;
int   g_bgH = 0;
int   g_bgFmt = 0;
bool  g_showingCustom = false;

u64 g_wantedTid = 0;
u64 g_loadedTid = 0;
int g_debounceFrames = 0;

struct TileEntry {
    uintptr_t tile;
    u64 appId;
};
constexpr int kMaxTiles = 16;
TileEntry g_tiles[kMaxTiles]{};
uintptr_t g_baseTile = 0;
s32 g_lastFocusedSlot = -1;

static inline uint16_t PackRgb565(int r, int g, int b) {
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3));
}

// Regenerate sleek dark fallback gradient in <0.3 ms (saves 460 KiB of Applet RAM!)
void FillDefaultGradientDxt1(uint8_t* dst) {
    constexpr int bxCount = kDxtW / 4;
    constexpr int byCount = kDxtH / 4;
    size_t off = 0;
    for (int by = 0; by < byCount; ++by) {
        const int r = 22 - (11 * by) / (byCount - 1);
        const int g = 32 - (17 * by) / (byCount - 1);
        const int b = 56 - (32 * by) / (byCount - 1);
        uint16_t c0 = PackRgb565(r + 4, g + 4, b + 6);
        uint16_t c1 = PackRgb565(r, g, b);
        if (c0 < c1) { uint16_t tmp = c0; c0 = c1; c1 = tmp; }
        uint8_t blk[8];
        blk[0] = static_cast<uint8_t>(c0 & 0xFF);
        blk[1] = static_cast<uint8_t>(c0 >> 8);
        blk[2] = static_cast<uint8_t>(c1 & 0xFF);
        blk[3] = static_cast<uint8_t>(c1 >> 8);
        blk[4] = 0x55; blk[5] = 0x55; blk[6] = 0x55; blk[7] = 0x55;
        for (int bx = 0; bx < bxCount; ++bx) {
            std::memcpy(dst + off, blk, 8);
            off += 8;
        }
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

u64 LookupSlot(s32 slot) {
    if (slot < 0 || slot >= 12 || g_baseTile == 0) return 0;
    const uintptr_t expected = g_baseTile + static_cast<uintptr_t>(slot) * 0x9F0u;
    for (int i = 0; i < kMaxTiles; ++i) {
        if (g_tiles[i].tile == expected)
            return g_tiles[i].appId;
    }
    return 0;
}

bool TryLoadGameDxt1(u64 tid) {
    char path[128];
    std::snprintf(path, sizeof(path), "/config/qlaunch-dynbg/%016llX.dxt1",
                  static_cast<unsigned long long>(tid));
    size_t got = 0;
    return dynbg::sd::ReadFile(path, g_uploadBuf, kDxt1Bytes, &got) && got == kDxt1Bytes;
}

void UploadBufferToGpu() {
    if (!g_bgTex || g_bgW != kDxtW || g_bgH != kDxtH) return;
    auto writeTx = ResolveNvn<NvnTexWriteFn>(kGotNvnTextureWriteTexels);
    auto flushTx = ResolveNvn<NvnTexFlushFn>(kGotNvnTextureFlushTexels);
    if (!writeTx) return;
    const NVNcopyRegion reg{0, 0, 0, g_bgW, g_bgH, 1};
    writeTx(g_bgTex, nullptr, &reg, g_uploadBuf);
    if (flushTx) flushTx(g_bgTex, nullptr, &reg);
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

// Hook 1: RdtBase.bflyt built — capture P_Bg_00's NVNtexture*, verify 1280x720 DXT1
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
        void* bgPane = findPane(rootPane, "P_Bg_00");
        if (!bgPane && lBg) bgPane = findPane(lBg, "P_Bg_00");
        void* mat = bgPane ? getMat(bgPane) : nullptr;
        void* texMaps = mat ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(mat) + 0x18) : nullptr;
        void* texInfo = texMaps ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(texMaps) + 0x08) : nullptr;
        if (!texInfo) return;

        void** vtbl = *reinterpret_cast<void***>(texInfo);
        auto getTex = reinterpret_cast<TexInfoGetTexFn>(vtbl[7]);
        void* nvnTex = getTex ? getTex(texInfo) : nullptr;
        if (!nvnTex) return;

        auto getW   = ResolveNvn<NvnTexGetIntFn>(kGotNvnTextureGetWidth);
        auto getH   = ResolveNvn<NvnTexGetIntFn>(kGotNvnTextureGetHeight);
        auto getFmt = ResolveNvn<NvnTexGetIntFn>(kGotNvnTextureGetFormat);

        const int w   = getW   ? getW(nvnTex)   : 0;
        const int h   = getH   ? getH(nvnTex)   : 0;
        const int fmt = getFmt ? getFmt(nvnTex) : 0;

        dynbg::sd::LogLine("[DYNBG] P_Bg_00 nvnTex=%p %dx%d fmt=0x%X (no-thread mode)", nvnTex, w, h, fmt);

        if (w == kDxtW && h == kDxtH && IsDxt1Fmt(fmt)) {
            g_bgW = w;
            g_bgH = h;
            g_bgFmt = fmt;
            g_bgTex = nvnTex;
            g_loadedTid = 0;
            g_showingCustom = false;
            g_debounceFrames = 4;
        } else {
            g_bgTex = nullptr;
            dynbg::sd::LogLine("[DYNBG] Install themes/CardsNX-DynBg/Home.nxtheme (expected 1280x720 DXT1)");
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

        if (g_lastFocusedSlot < 0 && tile == g_baseTile && appId != 0) {
            g_wantedTid = appId;
            g_debounceFrames = 4;
        }
    }
};

// Hook 3: SeGameIconScroll — fires on left/right navigation with focused slot in W1 (0..11)
HOOK_DEFINE_INLINE(HookFocusScroll) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const s32 slot = static_cast<s32>(ctx->W[1]);
        if (slot < 0 || slot >= 12) return;
        if (slot != g_lastFocusedSlot) {
            g_lastFocusedSlot = slot;
            const u64 appId = LookupSlot(slot);
            if (appId != 0 && appId != g_wantedTid) {
                g_wantedTid = appId;
                g_debounceFrames = 6; // ~100 ms debounce while rapidly scrolling
            }
        }
    }
};

// Hook 4: Main UI thread per-frame tick — 100% idle when in games/DBI/swkbd, zero extra threads!
HOOK_DEFINE_INLINE(HookMainThreadUpload) {
    static void Callback(exl::hook::InlineCtx*) {
        if (!g_bgTex || g_wantedTid == 0 || g_wantedTid == g_loadedTid) return;
        if (g_debounceFrames > 0) {
            --g_debounceFrames;
            return;
        }

        const u64 tid = g_wantedTid;
        g_loadedTid = tid;

        if (TryLoadGameDxt1(tid)) {
            g_showingCustom = true;
            UploadBufferToGpu();
        } else if (g_showingCustom) {
            FillDefaultGradientDxt1(g_uploadBuf);
            g_showingCustom = false;
            UploadBufferToGpu();
        }
    }
};

} // namespace

extern "C" void exl_main(void* x0, void* x1) {
    exl::hook::Initialize();

    HookSkipSelfInQlaunchRtld::InstallAtOffset(kOffRtldModuleTypeCheck);
    HookRdtBaseBuild::InstallAtOffset(kOffRdtBaseAfterBuild);
    HookBindIconWithItem::InstallAtOffset(kOffBindIconWithItem);
    HookFocusScroll::InstallAtOffset(kOffSeGameIconScroll);
    HookMainThreadUpload::InstallAtOffset(kOffPerFrameIconTick);

    exl::hook::CallTargetEntrypoint(x0, x1);
}

extern "C" NORETURN void exl_exception_entry() {
    EXL_ABORT("qlaunch-dynbg exception handler triggered");
}
