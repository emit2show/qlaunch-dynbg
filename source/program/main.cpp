#include "lib.hpp"
#include "sd_ipc.hpp"
#include <atomic>
#include <cstdint>

namespace {

// Verified offsets for qlaunch 23.0.0-4.176 (Build ID 4fb7d6f3b4bd12bd3b1ad37c75c3c2f89173171f)
constexpr ptrdiff_t kOffRtldModuleTypeCheck   = 0x0000088C; // CMP W8, #3 (X2=meminfo.addr, W8=meminfo.type)
constexpr ptrdiff_t kOffBindIconAfterGetAppId = 0x005E6CFC; // MOV X0, X21 (X19=tile, *(u64*)X1=appId)
constexpr ptrdiff_t kOffFocusChange           = 0x005E7660; // LDR W1, [X20, #0x9FC] (X0=ResidentMenu, X20=X0+0x7000)
constexpr ptrdiff_t kOffRdtBgAfterBuild       = 0x00628874; // MOV X0, X20 (*(void**)X21=Layout*)
constexpr ptrdiff_t kOffFindPaneByName        = 0x00BE4B70; // nn::ui2d::Pane::FindPaneByName(rootPane, name)
constexpr ptrdiff_t kOffPictureGetMaterial    = 0x001CDC70; // nn::ui2d::Picture::GetMaterial(pic)

struct TileEntry {
    uintptr_t tile;
    u64 appId;
};

constexpr int kMaxTiles = 32;
TileEntry g_tiles[kMaxTiles]{};
std::atomic<u64> g_lastFocusedTid{0};
std::atomic<s32> g_lastFocusedSlot{-1};
std::atomic<bool> g_loggedBoot{false};

void RecordTile(uintptr_t tile, u64 appId) {
    if (tile == 0 || appId == 0) return;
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

using FindPaneFn = void* (*)(void* pane, const char* name);
using GetMaterialFn = void* (*)(void* pic);

// Hook 0: Prevent qlaunch's built-in rtld::Init from scanning our exLaunch rtld
// (including its split JIT RX sub-ranges!) or any split RX sub-range of main.
// qlaunch has no external subsdks, so skipping both ranges lets rtld::Init finish
// cleanly without hitting its 0x0954 infinite hang loop or zeroing our .bss!
HOOK_DEFINE_INLINE(HookSkipSelfInQlaunchRtld) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const auto& self   = exl::util::GetSelfModuleInfo().m_Total;
        const auto& target = exl::util::GetModuleInfo(exl::util::ModuleIndex::Main).m_Total;
        const uintptr_t addr = static_cast<uintptr_t>(ctx->X[2]);
        if ((addr >= self.m_Start && addr < self.GetEnd()) ||
            (addr >= target.m_Start && addr < target.GetEnd())) {
            ctx->W[8] = 0; // make CMP W8, #3 fail -> B.NE 0x0844 skips this RX chunk
        }
    }
};

// Hook 1: ResidentMenu binds an ApplicationId to an RdtBtnIconGame tile
HOOK_DEFINE_INLINE(HookBindIcon) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uintptr_t tile = static_cast<uintptr_t>(ctx->X[19]);
        const uintptr_t appIdPtr = static_cast<uintptr_t>(ctx->X[1]);
        if (tile == 0 || appIdPtr == 0) return;
        const u64 appId = *reinterpret_cast<const u64*>(appIdPtr);
        RecordTile(tile, appId);
        if (!g_loggedBoot.exchange(true)) {
            dynbg::sd::LogLine("[BOOT] qlaunch-dynbg Phase 1 active! base=0x%lX",
                               static_cast<unsigned long>(exl::util::modules::GetTargetStart()));
        }
        dynbg::sd::LogLine("[BIND] tile=0x%lX tid=%016lX",
                           static_cast<unsigned long>(tile),
                           static_cast<unsigned long>(appId));
    }
};

// Hook 2: ResidentMenu focus changed across the 12 Home Menu game icons
HOOK_DEFINE_INLINE(HookFocusChange) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uintptr_t menu = static_cast<uintptr_t>(ctx->X[0]);
        const uintptr_t menuPlus7000 = static_cast<uintptr_t>(ctx->X[20]);
        if (menu == 0 || menuPlus7000 == 0) return;

        const s32 slot = *reinterpret_cast<const s32*>(menuPlus7000 + 0x9FC);
        const uintptr_t tileArray = *reinterpret_cast<const uintptr_t*>(menu + 0x7958);
        uintptr_t tile = 0;
        u64 appId = 0;
        if (slot >= 0 && slot < 12 && tileArray != 0) {
            tile = reinterpret_cast<const uintptr_t*>(tileArray)[slot];
            appId = LookupTile(tile);
        }

        if (slot != g_lastFocusedSlot.load() || appId != g_lastFocusedTid.load()) {
            g_lastFocusedSlot.store(slot);
            g_lastFocusedTid.store(appId);
            dynbg::sd::LogLine("[FOCUS] slot=%d tile=0x%lX tid=%016lX",
                               slot,
                               static_cast<unsigned long>(tile),
                               static_cast<unsigned long>(appId));
        }
    }
};

// Hook 3: RdtBg.bflyt built — inspect P_Bg_00 pane, Material and TextureInfo (read-only in Phase 1)
HOOK_DEFINE_INLINE(HookRdtBgBuild) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uintptr_t layoutSlot = static_cast<uintptr_t>(ctx->X[21]);
        if (layoutSlot == 0) return;
        void* layout = *reinterpret_cast<void**>(layoutSlot);
        if (!layout) return;

        void* rootPane = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(layout) + 0x18);
        if (!rootPane) return;

        const uintptr_t base = exl::util::modules::GetTargetStart();
        auto findPane = reinterpret_cast<FindPaneFn>(base + kOffFindPaneByName);
        auto getMat   = reinterpret_cast<GetMaterialFn>(base + kOffPictureGetMaterial);

        void* bgPane = findPane(rootPane, "P_Bg_00");
        void* mat = bgPane ? getMat(bgPane) : nullptr;
        void* texMaps = mat ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(mat) + 0x18) : nullptr;
        void* texInfo = texMaps ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(texMaps) + 0x08) : nullptr;

        dynbg::sd::LogLine("[RDTBG] layout=%p root=%p P_Bg_00=%p mat=%p texInfo=%p",
                           layout, rootPane, bgPane, mat, texInfo);
    }
};

} // namespace

extern "C" void exl_main(void* x0, void* x1) {
    exl::hook::Initialize();

    HookSkipSelfInQlaunchRtld::InstallAtOffset(kOffRtldModuleTypeCheck);
    HookBindIcon::InstallAtOffset(kOffBindIconAfterGetAppId);
    HookFocusChange::InstallAtOffset(kOffFocusChange);
    HookRdtBgBuild::InstallAtOffset(kOffRdtBgAfterBuild);

    // Jump into stock qlaunch main entrypoint
    exl::hook::CallTargetEntrypoint(x0, x1);
}

extern "C" NORETURN void exl_exception_entry() {
    EXL_ABORT("qlaunch-dynbg exception handler triggered");
}
