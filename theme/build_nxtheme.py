#!/usr/bin/env python3
"""
Build the complete CardsNX-DynBg NXTheme pack (ZIP v17, 100% legal, zero Nintendo files):
  1. Home.nxtheme         (ResidentMenu.szs + common.json hiding LineFooter.bflyt P_Line)
  2. Lockscreen.nxtheme   (Entrance.szs — clean lockscreen, no News, centered Nintendo Switch logo)
  3. AllApps.nxtheme      (Flaunch.szs — 6-column vertical 2:3 rounded cards grid)
  4. Settings.nxtheme     (Set.szs — clean translucent nav over 50%-blurred dynamic background)
  5. UserPage.nxtheme     (MyPage.szs — matching dark blurred theme)
  6. PlayerSelect.nxtheme (Psl.szs — matching dark blurred theme)
"""
import json
import math
import os
import struct
import sys
import zipfile


def sd_rounded_box(px: float, py: float, cx: float, cy: float, hw: float, hh: float, r: float) -> float:
    qx = abs(px - cx) - (hw - r)
    qy = abs(py - cy) - (hh - r)
    ax = max(qx, 0.0)
    ay = max(qy, 0.0)
    return math.hypot(ax, ay) + min(max(qx, qy), 0.0) - r


def draw_switch_logo_mask(px: float, py: float, cx: float = 640.0, cy: float = 340.0) -> float:
    """Clean procedural vector mask (0..1) for the centered Nintendo Switch Joy-Con icon."""
    # Left Joy-Con (hollow outline with top stick dot) + Right Joy-Con (solid with middle stick dot)
    # Centered at (cx, cy), total icon size ~150x150
    lx = cx - 42.0
    rx = cx + 42.0
    # Left Joy-Con outer rounded rect (width 64, height 144, left corners r=30, right corners r=8)
    in_left_outer = sd_rounded_box(px, py, lx, cy, 32.0, 72.0, 24.0)
    in_left_inner = sd_rounded_box(px, py, lx, cy, 19.0, 59.0, 14.0)
    left_stick = math.hypot(px - lx, py - (cy - 24.0)) - 13.0

    # Right Joy-Con solid rounded rect with cutout stick dot
    in_right_outer = sd_rounded_box(px, py, rx, cy, 32.0, 72.0, 24.0)
    right_stick = math.hypot(px - rx, py - (cy + 16.0)) - 13.0

    # Combine SDFs
    left_ring = max(in_left_outer, -in_left_inner)
    left_shape = min(left_ring, left_stick)
    right_shape = max(in_right_outer, -right_stick)
    d = min(left_shape, right_shape)

    # Anti-aliased coverage
    if d <= -1.5:
        return 1.0
    if d >= 1.5:
        return 0.0
    return (1.5 - d) / 3.0


def make_dxt1_dds(w: int = 1280, h: int = 720, pills=None, with_switch_logo: bool = False, darker: bool = False) -> bytes:
    """Create a clean 1280x720 DXT1 DDS fallback background."""
    linear_size = (w // 4) * (h // 4) * 8
    hdr = bytearray(128)
    hdr[0:4] = b"DDS "
    struct.pack_into("<I", hdr, 4, 124)
    struct.pack_into("<I", hdr, 8, 0x00081007)
    struct.pack_into("<I", hdr, 12, h)
    struct.pack_into("<I", hdr, 16, w)
    struct.pack_into("<I", hdr, 20, linear_size)
    struct.pack_into("<I", hdr, 28, 1)
    struct.pack_into("<I", hdr, 76, 32)
    struct.pack_into("<I", hdr, 80, 0x4)
    hdr[84:88] = b"DXT1"
    struct.pack_into("<I", hdr, 108, 0x1000)

    if pills is None:
        pills = []

    def rgb565(r: int, g: int, b: int) -> int:
        return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3)

    blocks = bytearray(linear_size)
    off = 0
    by_count = h // 4
    bx_count = w // 4

    top_rgb = (18, 24, 38) if not darker else (12, 16, 26)
    bot_rgb = (10, 13, 22) if not darker else (7, 9, 16)

    for by in range(by_count):
        py = by * 4 + 2.0
        t = by / max(1, by_count - 1)
        br = int(top_rgb[0] * (1.0 - t) + bot_rgb[0] * t)
        bg = int(top_rgb[1] * (1.0 - t) + bot_rgb[1] * t)
        bb = int(top_rgb[2] * (1.0 - t) + bot_rgb[2] * t)
        for bx in range(bx_count):
            px = bx * 4 + 2.0
            r, g, b = br, bg, bb
            for cx, cy, hw, hh, rad in pills:
                d = sd_rounded_box(px, py, cx, cy, hw, hh, rad)
                if d <= 6.0:
                    k = 1.0 if d <= 0.0 else max(0.0, 1.0 - d / 6.0)
                    mul = 1.0 - 0.42 * k
                    r = int(r * mul)
                    g = int(g * mul)
                    b = int(b * mul)
                    break
            if with_switch_logo:
                m = draw_switch_logo_mask(px, py, 640.0, 340.0)
                if m > 0.0:
                    r = int(r * (1.0 - m) + 245 * m)
                    g = int(g * (1.0 - m) + 248 * m)
                    b = int(b * (1.0 - m) + 255 * m)

            c0 = rgb565(min(255, r + 2), min(255, g + 2), min(255, b + 3))
            c1 = rgb565(r, g, b)
            if c0 < c1:
                c0, c1 = c1, c0
            struct.pack_into("<HHI", blocks, off, c0, c1, 0x55555555)
            off += 8

    return bytes(hdr) + bytes(blocks)


def make_info_json(theme_name: str, layout_info: str, target: str) -> bytes:
    info = {
        "Version": 17,
        "Author": "emit2show",
        "ThemeName": theme_name,
        "LayoutInfo": layout_info,
        "Target": target,
    }
    return json.dumps(info, indent=2).encode("utf-8")


# ============================================================================
# 1. HOME MENU (ResidentMenu.szs + common.json)
# ============================================================================
def make_home_layout_json() -> bytes:
    hidden = {
        "Visible": False,
        "Position": {"X": 0.0, "Y": -2000.0, "Z": 0.0},
        "Scale": {"X": 0.0, "Y": 0.0},
    }

    # Tightly-spaced 12 game card slots: 216px card width + 16px gap = 232px pitch
    card_pitch = 232.0
    start_x = -464.0
    icon_slot_patches = []
    for i in range(12):
        icon_slot_patches.append({
            "PaneName": f"N_Icon_{i:02d}",
            "Position": {"X": start_x + i * card_pitch, "Y": 0.0, "Z": 0.0},
            "Size": {"X": card_pitch, "Y": 324.0},
        })

    # Compact "All Software" (4 squares) button right above card #5 at the right end of the title bar (screen ~1188, 274)
    icon_slot_patches.append({
        "PaneName": "N_Icon_12",
        "Position": {"X": 548.0, "Y": 200.0, "Z": 0.0},
        "Size": {"X": 64.0, "Y": 64.0},
    })

    round_20 = [{"PropName": "S_RoundRadius", "PropValues": ["20"], "type": 2}]

    layout = {
        "PatchName": "CardsNX Clean Dark Layout",
        "AuthorName": "emit2show",
        "TargetName": "ResidentMenu.szs",
        "ID": "cardsnx_dynbg_v4",
        "HideOnlineBtn": True,
        "TargetFirmware": 2000,
        "Files": [
            {
                "FileName": "blyt/RdtBase.bflyt",
                "Patches": [
                    # Lowered game card row (screen_y center = 474, cards span 312..636) -> wide-open wallpaper at top!
                    {"PaneName": "N_ScrollArea",   "Position": {"X": 0.0, "Y": -114.0, "Z": 0.0}, "Size": {"X": 1320.0, "Y": 520.0}},
                    {"PaneName": "N_ScrollWindow", "Position": {"X": 0.0, "Y": -114.0, "Z": 0.0}, "Size": {"X": 1180.0, "Y": 520.0}},
                    {"PaneName": "N_GameRoot",     "Position": {"X": 0.0, "Y": -114.0, "Z": 0.0}},
                    *icon_slot_patches,

                    # Compact All Apps 4-square button at top-right above cards
                    {"PaneName": "L_BtnFlc", "Position": {"X": 0.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.34, "Y": 0.34}},

                    # Lock the game title balloon cleanly to the LEFT side!
                    {"PaneName": "N_Balloon", "Position": {"X": -304.0, "Y": 0.0, "Z": 0.0}, "Size": {"X": 544.0, "Y": 720.0}},

                    # Top-left unified icon bar: Profile (x=88) + Album (x=156) + Controllers (x=224) + Settings (x=292)
                    # Sleep button (L_BtnPow) removed as requested!
                    {"PaneName": "N_System",   "Position": {"X": 0.0, "Y": 306.0, "Z": 0.0}},
                    {"PaneName": "L_BtnLR",    **hidden},
                    {"PaneName": "L_BtnNoti",  **hidden},
                    {"PaneName": "L_BtnShop",  **hidden},
                    {"PaneName": "L_BtnSplay", **hidden},
                    {"PaneName": "L_BtnVgc",   **hidden},
                    {"PaneName": "L_BtnPow",   **hidden},

                    {"PaneName": "L_BtnPvr",  "Position": {"X": -482.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.72, "Y": 0.72}},
                    {"PaneName": "L_BtnCtrl", "Position": {"X": -412.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.72, "Y": 0.72}},
                    {"PaneName": "L_BtnSet",  "Position": {"X": -342.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.72, "Y": 0.72}},

                    # Top-left profile aligned vertically with Album/Ctrl/Set (screen_y = 54) + top-right HUD
                    {"PaneName": "N_MyPage", "Position": {"X": -305.0, "Y": 306.0, "Z": 0.0}},
                    {"PaneName": "L_Hud",    "Position": {"X":  584.0, "Y": 306.0, "Z": 0.0}},
                ],
            },
            {
                "FileName": "blyt/RdtBtnIconGame.bflyt",
                "Patches": [
                    {
                        "PaneName": "P_IconGame",
                        "Size": {"X": 216.0, "Y": 324.0},
                        "UsdPatches": [
                            {"PropName": "S_RoundRadius", "PropValues": ["20"], "type": 2},
                            {"PropName": "S_DropShadowDistance", "PropValues": ["6"], "type": 2},
                            {"PropName": "S_DropShadowSize", "PropValues": ["10"], "type": 2},
                        ],
                    },
                    {"PaneName": "P_BtnBase",      "Size": {"X": 216.0, "Y": 324.0}, "UsdPatches": round_20},
                    {"PaneName": "P_Blank",        "Size": {"X": 216.0, "Y": 324.0}, "UsdPatches": round_20},
                    {"PaneName": "P_BtnDecideKey", "Size": {"X": 216.0, "Y": 324.0}, "UsdPatches": round_20},
                    {"PaneName": "P_BtnTouch",     "Size": {"X": 216.0, "Y": 324.0}, "UsdPatches": round_20},
                    {"PaneName": "P_CardBack",     "Size": {"X": 216.0, "Y": 324.0}, "UsdPatches": round_20},
                    {
                        "PaneName": "P_InnerCursor",
                        "Size": {"X": 224.0, "Y": 332.0},
                        "UsdPatches": [
                            {"PropName": "S_RoundRadius", "PropValues": ["22"], "type": 2},
                            {"PropName": "S_BorderSize", "PropValues": ["4"], "type": 2},
                            {"PropName": "S_BorderColor0", "PropValues": ["1", "1", "1", "0.95"], "type": 2},
                        ],
                    },
                    {"PaneName": "N_BtnFocusKey",  "Size": {"X": 224.0, "Y": 332.0}},
                    {"PaneName": "B_Hit",          "Size": {"X": 224.0, "Y": 332.0}},
                    # Game title centered vertically inside the subtle dark bar right above lowered cards (screen_y ~274)
                    {"PaneName": "N_Tip",          "Position": {"X": 0.0, "Y": 194.0, "Z": 0.0}},
                    {"PaneName": "N_Suspend",      "Position": {"X": 0.0, "Y": -130.0, "Z": 0.0}},
                    {"PaneName": "N_DL",           "Position": {"X": 0.0, "Y": -146.0, "Z": 0.0}},
                ],
            },
            {
                "FileName": "blyt/Cursor3.bflyt",
                "Patches": [
                    {
                        "PaneName": "P_Main",
                        "UsdPatches": [
                            {"PropName": "S_RoundRadius", "PropValues": ["22"], "type": 2},
                            {"PropName": "S_BorderSize", "PropValues": ["4"], "type": 2},
                            {"PropName": "S_BorderColorSelect0", "PropValues": ["0"], "type": 1},
                            {"PropName": "S_BorderColor0", "PropValues": ["1", "1", "1", "0.95"], "type": 2},
                        ],
                    },
                    {
                        "PaneName": "P_Grow",
                        "UsdPatches": [
                            {"PropName": "S_RoundRadius", "PropValues": ["22"], "type": 2},
                            {"PropName": "S_BorderSize", "PropValues": ["4"], "type": 2},
                            {"PropName": "S_BorderColorSelect0", "PropValues": ["0"], "type": 1},
                            {"PropName": "S_BorderColor0", "PropValues": ["0.85", "0.94", "1", "0.75"], "type": 2},
                        ],
                    },
                ],
            },
            {
                "FileName": "blyt/RdtBalloon.bflyt",
                "Patches": [
                    {
                        "PaneName": "T_Main",
                        "ColorTL": "FFFFFFFF",
                        "ColorTR": "FFFFFFFF",
                        "ColorBL": "F0F6FFFF",
                        "ColorBR": "F0F6FFFF",
                    },
                ],
            },
            {
                "FileName": "blyt/Line_Root.bflyt",
                "Patches": [
                    {"PaneName": "P_Line", "Visible": False},
                ],
            },
        ],
    }
    return json.dumps(layout, indent=2).encode("utf-8")


def make_common_layout_json() -> bytes:
    """Patch common.szs to completely remove the horizontal bottom footer line!"""
    common = {
        "PatchName": "CardsNX Hide Footer Line",
        "AuthorName": "emit2show",
        "TargetName": "common.szs",
        "ID": "cardsnx_common_v1",
        "TargetFirmware": 2000,
        "Files": [
            {
                "FileName": "blyt/LineFooter.bflyt",
                "Patches": [
                    {"PaneName": "P_Line", "Visible": False},
                ],
            },
            {
                "FileName": "blyt/Line_Root.bflyt",
                "Patches": [
                    {"PaneName": "P_Line", "Visible": False},
                ],
            },
        ],
    }
    return json.dumps(common, indent=2).encode("utf-8")


# ============================================================================
# 2. LOCKSCREEN (Entrance.szs — clean, NO News, centered Nintendo Switch logo)
# ============================================================================
def make_lockscreen_layout_json() -> bytes:
    hidden = {
        "Visible": False,
        "Position": {"X": 0.0, "Y": -2000.0, "Z": 0.0},
        "Scale": {"X": 0.0, "Y": 0.0},
    }
    layout = {
        "PatchName": "CardsNX Clean Lockscreen",
        "AuthorName": "emit2show",
        "TargetName": "Entrance.szs",
        "ID": "cardsnx_lock_v1",
        "TargetFirmware": 2000,
        "Files": [
            {
                "FileName": "blyt/EntMain.bflyt",
                "Patches": [
                    # Hide split gray backgrounds so our 20%-blurred dynamic wallpaper fills 100% of screen!
                    {"PaneName": "P_BgL",        "Visible": False},
                    {"PaneName": "P_BgR",        "Visible": False},
                    {"PaneName": "P_LocBgRMask", "Visible": False},
                    {"PaneName": "P_LockBgR",    "Visible": False},

                    # Hide ALL Nintendo News panels on the left!
                    {"PaneName": "N_CntL", **hidden},
                    {"PaneName": "N_News", **hidden},

                    # Center the lock / resume UI and keep HUD in top-right
                    {"PaneName": "N_CntR",            "Position": {"X": 0.0, "Y": 0.0, "Z": 0.0}},
                    {"PaneName": "N_AlarmCtrlCntHud", "Position": {"X": 0.0, "Y": 0.0, "Z": 0.0}},
                    {"PaneName": "N_Lock",            "Position": {"X": 0.0, "Y": 0.0, "Z": 0.0}},
                    {"PaneName": "L_Lock",            "Position": {"X": 0.0, "Y": -272.0, "Z": 0.0}},
                    {"PaneName": "L_Hud",             "Position": {"X": 584.0, "Y": 304.0, "Z": 0.0}},
                ],
            },
            {
                "FileName": "blyt/Line_Root.bflyt",
                "Patches": [
                    {"PaneName": "P_Line", "Visible": False},
                ],
            },
        ],
    }
    return json.dumps(layout, indent=2).encode("utf-8")


# ============================================================================
# 3. ALL APPS (Flaunch.szs — 6-column vertical 2:3 rounded CardsNX grid!)
# ============================================================================
def make_allapps_layout_json() -> bytes:
    round_18 = [{"PropName": "S_RoundRadius", "PropValues": ["18"], "type": 2}]

    # 8 row slots spaced by 274px so 172x258 vertical 2:3 cards have clean 16px vertical gap
    row_patches = []
    for r in range(8):
        row_patches.append({
            "PaneName": f"L_BtnIconGame_{r:02d}",
            "Position": {"X": 0.0, "Y": -(260.0 + r * 274.0), "Z": 0.0},
            "Size": {"X": 1120.0, "Y": 274.0},
        })

    # 6 columns spaced by 186px (172px card + 14px gap)
    col_patches = []
    for c in range(6):
        col_patches.append({
            "PaneName": f"N_BtnIconGame_{c:02d}",
            "Position": {"X": -465.0 + c * 186.0, "Y": 0.0, "Z": 0.0},
            "Size": {"X": 172.0, "Y": 258.0},
        })

    layout = {
        "PatchName": "CardsNX Rounded 2:3 Grid (All Apps)",
        "AuthorName": "emit2show",
        "TargetName": "Flaunch.szs",
        "ID": "cardsnx_apps_v1",
        "TargetFirmware": 2000,
        "Files": [
            {
                "FileName": "blyt/FlcCntMain.bflyt",
                "Patches": [
                    *row_patches,
                    {"PaneName": "N_Btm", "Position": {"X": 0.0, "Y": -(260.0 + 8 * 274.0 + 40.0), "Z": 0.0}},
                ],
            },
            {
                "FileName": "blyt/FlcBtnIconGameBlock.bflyt",
                "Patches": [
                    {"PaneName": "N_00", "Size": {"X": 10.0, "Y": 274.0}},
                    *col_patches,
                ],
            },
            {
                "FileName": "blyt/FlcBtnIconGame.bflyt",
                "Patches": [
                    {
                        "PaneName": "P_IconGame",
                        "Size": {"X": 172.0, "Y": 258.0},
                        "UsdPatches": [
                            {"PropName": "S_RoundRadius", "PropValues": ["18"], "type": 2},
                            {"PropName": "S_DropShadowDistance", "PropValues": ["5"], "type": 2},
                            {"PropName": "S_DropShadowSize", "PropValues": ["8"], "type": 2},
                        ],
                    },
                    {"PaneName": "P_BtnBase",      "Size": {"X": 172.0, "Y": 258.0}, "UsdPatches": round_18},
                    {"PaneName": "P_Blank",        "Size": {"X": 172.0, "Y": 258.0}, "UsdPatches": round_18},
                    {"PaneName": "P_BtnDecideKey", "Size": {"X": 172.0, "Y": 258.0}, "UsdPatches": round_18},
                    {"PaneName": "P_BtnTouch",     "Size": {"X": 172.0, "Y": 258.0}, "UsdPatches": round_18},
                    {
                        "PaneName": "P_InnerCursor",
                        "Size": {"X": 178.0, "Y": 264.0},
                        "UsdPatches": [
                            {"PropName": "S_RoundRadius", "PropValues": ["20"], "type": 2},
                            {"PropName": "S_BorderSize", "PropValues": ["4"], "type": 2},
                            {"PropName": "S_BorderColor0", "PropValues": ["1", "1", "1", "0.95"], "type": 2},
                        ],
                    },
                    {"PaneName": "N_BtnFocusKey",  "Size": {"X": 178.0, "Y": 264.0}, "UsdPatches": [{"PropName": "S_RoundRadius", "PropValues": ["20"], "type": 2}]},
                    {"PaneName": "B_Hit",          "Size": {"X": 178.0, "Y": 264.0}},
                    {"PaneName": "N_Tip",          "Position": {"X": 0.0, "Y": 144.0, "Z": 0.0}},
                    {"PaneName": "N_Suspend",      "Position": {"X": 0.0, "Y": -102.0, "Z": 0.0}},
                    {"PaneName": "N_DL",           "Position": {"X": 0.0, "Y": -116.0, "Z": 0.0}},
                ],
            },
            {
                "FileName": "blyt/Cursor3.bflyt",
                "Patches": [
                    {
                        "PaneName": "P_Main",
                        "UsdPatches": [
                            {"PropName": "S_RoundRadius", "PropValues": ["20"], "type": 2},
                            {"PropName": "S_BorderSize", "PropValues": ["4"], "type": 2},
                            {"PropName": "S_BorderColorSelect0", "PropValues": ["0"], "type": 1},
                            {"PropName": "S_BorderColor0", "PropValues": ["1", "1", "1", "0.95"], "type": 2},
                        ],
                    },
                    {
                        "PaneName": "P_Grow",
                        "UsdPatches": [
                            {"PropName": "S_RoundRadius", "PropValues": ["20"], "type": 2},
                            {"PropName": "S_BorderSize", "PropValues": ["4"], "type": 2},
                            {"PropName": "S_BorderColorSelect0", "PropValues": ["0"], "type": 1},
                            {"PropName": "S_BorderColor0", "PropValues": ["0.85", "0.94", "1", "0.75"], "type": 2},
                        ],
                    },
                ],
            },
            {
                "FileName": "blyt/LineHeader_Root.bflyt",
                "Patches": [
                    {"PaneName": "P_Line", "Visible": False},
                ],
            },
            {
                "FileName": "blyt/Line_Root.bflyt",
                "Patches": [
                    {"PaneName": "P_Line", "Visible": False},
                ],
            },
        ],
    }
    return json.dumps(layout, indent=2).encode("utf-8")


# ============================================================================
# 4. SETTINGS (Set.szs — clean translucent sidebar over 50%-blurred wallpaper)
# ============================================================================
def make_settings_layout_json() -> bytes:
    layout = {
        "PatchName": "CardsNX Clean Settings",
        "AuthorName": "emit2show",
        "TargetName": "Set.szs",
        "ID": "cardsnx_set_v1",
        "TargetFirmware": 2000,
        "Files": [
            {
                "FileName": "blyt/BgNav_Root.bflyt",
                "Patches": [
                    {
                        "PaneName": "P_NavBg",
                        "ColorTL": "0B0F19B0",
                        "ColorTR": "0B0F19B0",
                        "ColorBL": "0B0F19B0",
                        "ColorBR": "0B0F19B0",
                    },
                ],
            },
            {
                "FileName": "blyt/LineHeader_Root.bflyt",
                "Patches": [
                    {"PaneName": "P_Line", "Visible": False},
                ],
            },
        ],
    }
    return json.dumps(layout, indent=2).encode("utf-8")


def write_nxtheme(out_path: str, info: bytes, image_dds: bytes, layout: bytes = None, common: bytes = None) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("info.json", info)
        if layout is not None:
            zf.writestr("layout.json", layout)
        if common is not None:
            zf.writestr("common.json", common)
        zf.writestr("image.dds", image_dds)
    print(f"Built ZIP v17 {out_path} ({os.path.getsize(out_path)} bytes)")


def main() -> None:
    arg = sys.argv[1] if len(sys.argv) > 1 else "dist/themes/CardsNX-DynBg"
    out_dir = os.path.dirname(arg) if arg.endswith(".nxtheme") else arg
    os.makedirs(out_dir, exist_ok=True)

    home_pills = [
        (193.0,  54.0, 145.0,  34.0, 34.0),  # Top-left unified bar: Profile + Album + Controllers + Settings
        (1097.0, 54.0, 141.0,  24.0, 24.0),  # Top-right clock / Wi-Fi / battery
        (640.0, 274.0, 580.0,  22.0, 22.0),  # Title (left) + compact All Apps button (right) right above cards
        (88.0,  681.0,  54.0,  20.0, 20.0),  # Bottom-left Switch icon
        (1080.0, 681.0, 166.0, 20.0, 20.0),  # Bottom-right + Options / A Start
    ]
    lock_pills = [
        (1097.0, 54.0, 141.0,  24.0, 24.0),
        (640.0, 636.0, 240.0,  26.0, 26.0),
    ]

    # 1. Home.nxtheme
    write_nxtheme(
        os.path.join(out_dir, "Home.nxtheme"),
        make_info_json("CardsNX Clean Dark (Home)", "12 rounded 2:3 cards + left title + top-right All Apps + no footer line", "home"),
        make_dxt1_dds(1280, 720, pills=home_pills),
        layout=make_home_layout_json(),
        common=make_common_layout_json(),
    )

    # 2. Lockscreen.nxtheme
    write_nxtheme(
        os.path.join(out_dir, "Lockscreen.nxtheme"),
        make_info_json("CardsNX Clean Dark (Lockscreen)", "No News + centered Switch logo + dynamic 20% blur last game", "lock"),
        make_dxt1_dds(1280, 720, pills=lock_pills, with_switch_logo=True),
        layout=make_lockscreen_layout_json(),
    )

    # 3. AllApps.nxtheme
    write_nxtheme(
        os.path.join(out_dir, "AllApps.nxtheme"),
        make_info_json("CardsNX Clean Dark (All Apps)", "6-column vertical 2:3 rounded cards grid + dynamic background", "apps"),
        make_dxt1_dds(1280, 720, darker=True),
        layout=make_allapps_layout_json(),
    )

    # 4. Settings.nxtheme
    write_nxtheme(
        os.path.join(out_dir, "Settings.nxtheme"),
        make_info_json("CardsNX Clean Dark (Settings)", "Translucent sidebar + dynamic 50% blur background", "set"),
        make_dxt1_dds(1280, 720, darker=True),
        layout=make_settings_layout_json(),
    )

    # 5. UserPage.nxtheme
    write_nxtheme(
        os.path.join(out_dir, "UserPage.nxtheme"),
        make_info_json("CardsNX Clean Dark (User Page)", "Matching dark sleek background", "user"),
        make_dxt1_dds(1280, 720, darker=True),
    )

    # 6. PlayerSelect.nxtheme
    write_nxtheme(
        os.path.join(out_dir, "PlayerSelect.nxtheme"),
        make_info_json("CardsNX Clean Dark (Player Select)", "Matching dark sleek background", "psl"),
        make_dxt1_dds(1280, 720, darker=True),
    )


if __name__ == "__main__":
    main()
