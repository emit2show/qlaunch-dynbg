#!/usr/bin/env python3
"""
Build CardsNX-DynBg Home.nxtheme (ZIP v17, 100% legal, zero Nintendo copyrighted files).
Features:
  - Tightly-spaced vertical 2:3 game cards (216x324, 16px gap — 5 cards visible like CardsNX!)
  - Native GPU rounded corners (S_RoundRadius=20 on cards, S_RoundRadius=22 on focus cursor)
  - Only 4 centered bottom icons (Album, Controllers, Settings, Sleep) in a Liquid Glass dock
  - Clean white game title text (RdtBalloon) over Liquid Glass title pill
  - Hidden horizontal divider line (Line_Root) for clean floating glass look
  - 1280x720 DXT1 dark Liquid Glass fallback background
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


def make_dxt1_liquid_glass_dds(w: int = 1280, h: int = 720) -> bytes:
    """Create a 1280x720 DXT1 DDS fallback with subtle Liquid Glass pills matching the theme layout."""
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

    # Glass pills matching exact Home Menu coordinates:
    # (cx, cy, half_w, half_h, radius)
    pills = [
        (88.0,   55.0,  36.0,  36.0, 36.0),  # Top-left profile ring
        (1097.0, 54.0, 141.0,  24.0, 24.0),  # Top-right clock/wifi/battery pill
        (640.0, 168.0, 580.0,  23.0, 23.0),  # Game title glass bar
        (640.0, 598.0, 186.0,  35.0, 35.0),  # Bottom 4-icon glass dock
        (88.0,  681.0,  54.0,  22.0, 22.0),  # Bottom-left Switch icon pill
        (1080.0, 681.0, 166.0, 22.0, 22.0),  # Bottom-right +Options / A Start pill
    ]

    def rgb565(r: int, g: int, b: int) -> int:
        return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3)

    blocks = bytearray(linear_size)
    off = 0
    by_count = h // 4
    bx_count = w // 4

    for by in range(by_count):
        py = by * 4 + 2.0
        t = by / max(1, by_count - 1)
        br = int(20 * (1.0 - t) + 10 * t)
        bg = int(30 * (1.0 - t) + 14 * t)
        bb = int(52 * (1.0 - t) + 24 * t)
        for bx in range(bx_count):
            px = bx * 4 + 2.0
            r, g, b = br, bg, bb
            for cx, cy, hw, hh, rad in pills:
                d = sd_rounded_box(px, py, cx, cy, hw, hh, rad)
                if d <= 1.5:
                    if d >= -2.5:
                        # Subtle glass rim highlight
                        r = min(255, r + 38)
                        g = min(255, g + 44)
                        b = min(255, b + 56)
                    else:
                        # Frosted glass interior
                        r = min(255, r + 10)
                        g = min(255, g + 14)
                        b = min(255, b + 22)
                    break
            c0 = rgb565(min(255, r + 3), min(255, g + 3), min(255, b + 4))
            c1 = rgb565(r, g, b)
            if c0 < c1:
                c0, c1 = c1, c0
            struct.pack_into("<HHI", blocks, off, c0, c1, 0x55555555)
            off += 8

    return bytes(hdr) + bytes(blocks)


def make_info_json() -> bytes:
    info = {
        "Version": 17,
        "Author": "emit2show",
        "ThemeName": "CardsNX Liquid Glass",
        "LayoutInfo": "Rounded tightly-spaced 2:3 cards + 4 centered icons + Liquid Glass pills",
        "Target": "home",
    }
    return json.dumps(info, indent=2).encode("utf-8")


def make_layout_json() -> bytes:
    hidden = {
        "Visible": False,
        "Position": {"X": 0.0, "Y": -2000.0, "Z": 0.0},
        "Scale": {"X": 0.0, "Y": 0.0},
    }

    # Tightly-spaced game card slots: 216px card width + 16px gap = 232px pitch
    # Fits 5 full vertical cards + 6th peeking on screen (just like CardsNX!)
    card_pitch = 232.0
    start_x = -464.0
    icon_slot_patches = []
    for i in range(13):
        icon_slot_patches.append({
            "PaneName": f"N_Icon_{i:02d}",
            "Position": {"X": start_x + i * card_pitch, "Y": 0.0, "Z": 0.0},
            "Size": {"X": card_pitch, "Y": 324.0},
        })

    # Native Nintendo GPU rounded-corner shader property (float radius in px)
    round_20 = [{"PropName": "S_RoundRadius", "PropValues": ["20"], "type": 2}]
    round_22 = [{"PropName": "S_RoundRadius", "PropValues": ["22"], "type": 2}]

    layout = {
        "PatchName": "CardsNX Liquid Glass Layout",
        "AuthorName": "emit2show",
        "TargetName": "ResidentMenu.szs",
        "ID": "cardsnx_dynbg_glass_v2",
        "HideOnlineBtn": True,
        "TargetFirmware": 2000,
        "Files": [
            {
                "FileName": "blyt/RdtBase.bflyt",
                "Patches": [
                    # Center game card row cleanly with room for top glass HUD/title and bottom 4-icon glass dock
                    {"PaneName": "N_ScrollArea",   "Position": {"X": 0.0, "Y": -12.0, "Z": 0.0}, "Size": {"X": 1320.0, "Y": 480.0}},
                    {"PaneName": "N_ScrollWindow", "Position": {"X": 0.0, "Y": -12.0, "Z": 0.0}, "Size": {"X": 1180.0, "Y": 480.0}},
                    {"PaneName": "N_GameRoot",     "Position": {"X": 0.0, "Y": -12.0, "Z": 0.0}},
                    *icon_slot_patches,

                    # Centered bottom dock (aligned to Liquid Glass dock pill at y_screen=598)
                    {"PaneName": "N_System", "Position": {"X": 0.0, "Y": -238.0, "Z": 0.0}},

                    # Hidden bottom icons (NSO, News, eShop, GameShare, Virtual Game Cards)
                    {"PaneName": "L_BtnLR",    **hidden},
                    {"PaneName": "L_BtnNoti",  **hidden},
                    {"PaneName": "L_BtnShop",  **hidden},
                    {"PaneName": "L_BtnSplay", **hidden},
                    {"PaneName": "L_BtnVgc",   **hidden},

                    # Kept & centered 4 icons: Album, Controllers, Settings, Sleep
                    {"PaneName": "L_BtnPvr",  "Position": {"X": -129.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.82, "Y": 0.82}},
                    {"PaneName": "L_BtnCtrl", "Position": {"X":  -43.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.82, "Y": 0.82}},
                    {"PaneName": "L_BtnSet",  "Position": {"X":   43.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.82, "Y": 0.82}},
                    {"PaneName": "L_BtnPow",  "Position": {"X":  129.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.82, "Y": 0.82}},

                    # Top profile & HUD aligned to top Liquid Glass pills
                    {"PaneName": "N_MyPage", "Position": {"X": -305.0, "Y": 305.0, "Z": 0.0}},
                    {"PaneName": "L_Hud",    "Position": {"X":  584.0, "Y": 306.0, "Z": 0.0}},
                ],
            },
            {
                "FileName": "blyt/RdtBtnIconGame.bflyt",
                "Patches": [
                    # Vertical 2:3 CardsNX cover proportions with native GPU rounded corners (20px) + soft shadow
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
                    # Game title positioned inside the top Liquid Glass title bar (y_screen ~171)
                    {"PaneName": "N_Tip",          "Position": {"X": 0.0, "Y": 212.0, "Z": 0.0}},
                    {"PaneName": "N_Suspend",      "Position": {"X": 0.0, "Y": -130.0, "Z": 0.0}},
                    {"PaneName": "N_DL",           "Position": {"X": 0.0, "Y": -146.0, "Z": 0.0}},
                ],
            },
            {
                "FileName": "blyt/Cursor3.bflyt",
                "Patches": [
                    # Rounded glowing focus cursor border matching 22px card radius!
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
                            {"PropName": "S_BorderColor0", "PropValues": ["0.75", "0.92", "1", "0.85"], "type": 2},
                        ],
                    },
                ],
            },
            {
                "FileName": "blyt/RdtBalloon.bflyt",
                "Patches": [
                    # Crisp pure white title text over the frosted Liquid Glass bar
                    {
                        "PaneName": "T_Main",
                        "ColorTL": "FFFFFFFF",
                        "ColorTR": "FFFFFFFF",
                        "ColorBL": "E8F2FFFF",
                        "ColorBR": "E8F2FFFF",
                    },
                ],
            },
            {
                "FileName": "blyt/Line_Root.bflyt",
                "Patches": [
                    # Hide harsh horizontal footer line so glass pills float cleanly
                    {"PaneName": "P_Line", "Visible": False},
                ],
            },
        ],
    }
    return json.dumps(layout, indent=2).encode("utf-8")


def main() -> None:
    out_path = sys.argv[1] if len(sys.argv) > 1 else "Home.nxtheme"
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("info.json", make_info_json())
        zf.writestr("layout.json", make_layout_json())
        zf.writestr("image.dds", make_dxt1_liquid_glass_dds(1280, 720))
    size = os.path.getsize(out_path)
    print(f"Built ZIP v17 {out_path} ({size} bytes)")


if __name__ == "__main__":
    main()
