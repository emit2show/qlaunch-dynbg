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
constexpr ptrdiff_t kOffPerFrameIconTick    = 0x005E6CC0; // runs on main UI thread every frame
constexpr ptrdiff_t kOffSeGameIconScroll    = 0x005F23FC; // CMP W1, #12 (W1=focused icon slot 0..11)
constexpr ptrdiff_t kOffFindPaneByName      = 0x00BE4B70; // nn::ui2d::Pane::FindPaneByName(rootPane, name)
constexpr ptrdiff_t kOffPictureGetMaterial  = 0x001CDC70; // nn::ui2d::Picture::GetMaterial(pic)

// Verified NVN GOT entries
constexpr ptrdiff_t kGotNvnTextureGetWidth    = 0x0114B418;
constexpr ptrdiff_t kGotNvnTextureGetHeight   = 0x0114B420;
constexpr ptrdiff_t kGotNvnTextureGetFormat   = 0x0114B3D0;
constexpr ptrdiff_t kGotNvnTextureWriteTexels = 0x0114BB38;
constexpr ptrdiff_t kGotNvnTextureReadTexels  = 0x0114BB48;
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
using NvnTexReadFn    = void  (*)(const void* texture, const void* textureView, const NVNcopyRegion* region, void* data);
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

// Ultra-lightweight static .bss (< 1 MiB total!):
// 1280x720 DXT1 = (1280/4)*(720/4)*8 = 460,800 bytes (~450 KiB)
constexpr int kDxtW = 1280;
constexpr int kDxtH = 720;
constexpr size_t kDxt1Bytes = static_cast<size_t>((kDxtW / 4) * (kDxtH / 4) * 8);

alignas(64) uint8_t g_uploadBuf[kDxt1Bytes];
alignas(64) uint8_t g_origBgBuf[kDxt1Bytes];
alignas(0x1000) uint8_t g_workerStack[0x8000]; // 32 KiB stack

void* g_bgTex = nullptr;
int   g_bgW = 0;
int   g_bgH = 0;
int   g_bgFmt = 0;
bool  g_hasOrigBg = false;
bool  g_workerStarted = false;

std::atomic<u64>  g_wantedTid{0};
std::atomic<bool> g_uploadPending{false};

struct TileEntry {
    uintptr_t tile;
    u64 appId;
};
constexpr int kMaxTiles = 16;
TileEntry g_tiles[kMaxTiles]{};
uintptr_t g_baseTile = 0;
std::atomic<s32> g_lastFocusedSlot{-1};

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

void WorkerThreadMain(void*) {
    u64 currentTid = 0;
    bool showingCustom = false;

    for (;;) {
        svcSleepThread(16'000'000ULL); // 16 ms poll

        if (!g_bgTex || g_bgW != kDxtW || g_bgH != kDxtH) continue;
        if (g_uploadPending.load(std::memory_order_acquire)) continue;

        const u64 wanted = g_wantedTid.load(std::memory_order_acquire);
        if (wanted == 0 || wanted == currentTid) continue;

        currentTid = wanted;
        if (TryLoadGameDxt1(wanted)) {
            showingCustom = true;
            g_uploadPending.store(true, std::memory_order_release);
        } else if (showingCustom && g_hasOrigBg) {
            std::memcpy(g_uploadBuf, g_origBgBuf, kDxt1Bytes);
            showingCustom = false;
            g_uploadPending.store(true, std::memory_order_release);
        }
    }
}

void StartWorkerOnce() {
    if (g_workerStarted) return;
    g_workerStarted = true;
    Handle th = INVALID_HANDLE;
    Result rc = svcCreateThread(
        &th,
        reinterpret_cast<void*>(&WorkerThreadMain),
        nullptr,
        g_workerStack + sizeof(g_workerStack),
        48,
        3
    );
    if (R_SUCCEEDED(rc)) {
        svcStartThread(th);
        svcCloseHandle(th);
    } else {
        dynbg::sd::LogLine("[ERR] svcCreateThread rc=0x%X", rc);
    }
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

// Hook 1: RdtBase.bflyt built — capture P_Bg_00's NVNtexture*, verify 1280x720 DXT1, backup default wallpaper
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
        auto readTx = ResolveNvn<NvnTexReadFn>(kGotNvnTextureReadTexels);

        const int w   = getW   ? getW(nvnTex)   : 0;
        const int h   = getH   ? getH(nvnTex)   : 0;
        const int fmt = getFmt ? getFmt(nvnTex) : 0;

        dynbg::sd::LogLine("[DYNBG] P_Bg_00 nvnTex=%p %dx%d fmt=0x%X", nvnTex, w, h, fmt);

        if (w == kDxtW && h == kDxtH && IsDxt1Fmt(fmt)) {
            g_bgW = w;
            g_bgH = h;
            g_bgFmt = fmt;
            if (readTx) {
                const NVNcopyRegion reg{0, 0, 0, w, h, 1};
                readTx(nvnTex, nullptr, &reg, g_origBgBuf);
                g_hasOrigBg = true;
            }
            g_bgTex = nvnTex;
            StartWorkerOnce();
        } else {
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

        if (g_lastFocusedSlot.load(std::memory_order_relaxed) < 0 && tile == g_baseTile && appId != 0) {
            g_wantedTid.store(appId, std::memory_order_release);
        }
    }
};

// Hook 3: SeGameIconScroll — fires on left/right navigation with focused slot in W1 (0..11)
HOOK_DEFINE_INLINE(HookFocusScroll) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const s32 slot = static_cast<s32>(ctx->W[1]);
        if (slot < 0 || slot >= 12) return;
        if (slot != g_lastFocusedSlot.exchange(slot)) {
            const u64 appId = LookupSlot(slot);
            if (appId != 0) {
                g_wantedTid.store(appId, std::memory_order_release);
            }
        }
    }
};

// Hook 4: Main UI thread per-frame upload (1 atomic load when idle = zero lag!)
HOOK_DEFINE_INLINE(HookMainThreadUpload) {
    static void Callback(exl::hook::InlineCtx*) {
        if (!g_uploadPending.load(std::memory_order_acquire)) return;
        if (g_bgTex && g_bgW == kDxtW && g_bgH == kDxtH) {
            auto writeTx = ResolveNvn<NvnTexWriteFn>(kGotNvnTextureWriteTexels);
            auto flushTx = ResolveNvn<NvnTexFlushFn>(kGotNvnTextureFlushTexels);
            if (writeTx) {
                const NVNcopyRegion reg{0, 0, 0, g_bgW, g_bgH, 1};
                writeTx(g_bgTex, nullptr, &reg, g_uploadBuf);
                if (flushTx) flushTx(g_bgTex, nullptr, &reg);
            }
        }
        g_uploadPending.store(false, std::memory_order_release);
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
