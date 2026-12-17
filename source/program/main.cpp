#include "lib.hpp"
#include "sd_ipc.hpp"
#include <atomic>
#include <cstdint>

namespace {

// Verified offsets for qlaunch 23.0.0-4.176 / 23.0.1 (Build ID 4fb7d6f3b4bd12bd3b1ad37c75c3c2f89173171f)
constexpr ptrdiff_t kOffRtldModuleTypeCheck = 0x0000088C; // CMP W8, #3 (X2=meminfo.addr, W8=meminfo.type)
constexpr ptrdiff_t kOffRdtBaseAfterBuild   = 0x005DB808; // LDR X0, [X19, #0x18] (X19=RdtBase nn::ui2d::Layout*)
constexpr ptrdiff_t kOffBindIconWithItem    = 0x005E6C78; // MOV X0, X19 (X19=RdtBtnIconGame*, *(u64*)X20=appId)
constexpr ptrdiff_t kOffSeGameIconScroll    = 0x005F23FC; // CMP W1, #12 (W1=focused icon slot 0..11)
constexpr ptrdiff_t kOffFindPaneByName      = 0x00BE4B70; // nn::ui2d::Pane::FindPaneByName(rootPane, name)
constexpr ptrdiff_t kOffPictureGetMaterial  = 0x001CDC70; // nn::ui2d::Picture::GetMaterial(pic)

struct TileEntry {
    uintptr_t tile;
    u64 appId;
};

constexpr int kMaxTiles = 16;
TileEntry g_tiles[kMaxTiles]{};
uintptr_t g_baseTile = 0; // slot 0 tile address (lowest tile addr; stride = 0x9F0)
std::atomic<s32> g_lastFocusedSlot{-1};
std::atomic<bool> g_loggedBoot{false};

// Returns true only when this tile's appId is new or changed (avoids per-frame SD spam!)
bool RecordTileIfChanged(uintptr_t tile, u64 appId) {
    if (tile == 0 || appId == 0) return false;
    if (g_baseTile == 0 || tile < g_baseTile)
        g_baseTile = tile;

    for (int i = 0; i < kMaxTiles; ++i) {
        if (g_tiles[i].tile == tile) {
            if (g_tiles[i].appId == appId) return false;
            g_tiles[i].appId = appId;
            return true;
        }
    }
    for (int i = 0; i < kMaxTiles; ++i) {
        if (g_tiles[i].tile == 0) {
            g_tiles[i].tile = tile;
            g_tiles[i].appId = appId;
            return true;
        }
    }
    return false;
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

using FindPaneFn = void* (*)(void* pane, const char* name);
using GetMaterialFn = void* (*)(void* pic);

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

// Hook 1: RdtBase.bflyt built — inspect L_BgNml / P_Bg_00 and dump TextureInfo layout (read-only)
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

        if (!g_loggedBoot.exchange(true)) {
            dynbg::sd::LogLine("[BOOT] qlaunch-dynbg Phase 1b active! base=0x%lX",
                               static_cast<unsigned long>(base));
        }
        dynbg::sd::LogLine("[RDTBASE] layout=0x%lX root=%p L_BgNml=%p P_Bg_00=%p mat=%p texInfo=%p",
                           static_cast<unsigned long>(layout), rootPane, lBg, bgPane, mat, texInfo);

        if (texInfo) {
            const u64* q = reinterpret_cast<const u64*>(texInfo);
            dynbg::sd::LogLine("[TEXINFO] [0]=%016lX [1]=%016lX [2]=%016lX [3]=%016lX",
                               static_cast<unsigned long>(q[0]), static_cast<unsigned long>(q[1]),
                               static_cast<unsigned long>(q[2]), static_cast<unsigned long>(q[3]));
            dynbg::sd::LogLine("[TEXINFO] [4]=%016lX [5]=%016lX [6]=%016lX [7]=%016lX",
                               static_cast<unsigned long>(q[4]), static_cast<unsigned long>(q[5]),
                               static_cast<unsigned long>(q[6]), static_cast<unsigned long>(q[7]));
        }
    }
};

// Hook 2: Game tile bound to an AppItem — log ONLY when (tile, appId) changes (zero lag!)
HOOK_DEFINE_INLINE(HookBindIconWithItem) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uintptr_t tile = static_cast<uintptr_t>(ctx->X[19]);
        const uintptr_t item = static_cast<uintptr_t>(ctx->X[20]);
        if (tile == 0 || item == 0) return;

        const u64 appId = *reinterpret_cast<const u64*>(item);
        if (RecordTileIfChanged(tile, appId)) {
            const s32 slot = (g_baseTile && tile >= g_baseTile)
                ? static_cast<s32>((tile - g_baseTile) / 0x9F0u) : -1;
            dynbg::sd::LogLine("[BIND] slot=%d tile=0x%lX tid=%016lX",
                               slot,
                               static_cast<unsigned long>(tile),
                               static_cast<unsigned long>(appId));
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
            dynbg::sd::LogLine("[FOCUS] slot=%d tid=%016lX",
                               slot, static_cast<unsigned long>(appId));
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

    exl::hook::CallTargetEntrypoint(x0, x1);
}

extern "C" NORETURN void exl_exception_entry() {
    EXL_ABORT("qlaunch-dynbg exception handler triggered");
}
