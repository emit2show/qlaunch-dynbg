#!/usr/bin/env python3
"""
Build CardsNX-DynBg Home.nxtheme (100% legal, zero Nintendo copyrighted files).
Contains:
  - info.json   (NXTheme manifest, Target="home")
  - layout.json (CardsNX vertical 2:3 cards + 4 centered bottom icons + lowered card row)
  - image.dds   (1280x720 DXT1 dark atmospheric fallback background for P_Bg_00)
"""
import json
import os
import struct
import sys
import zipfile


def make_dxt1_gradient_dds(w: int = 1280, h: int = 720) -> bytes:
    """Create a 128-byte DDS header + DXT1 blocks for a sleek dark slate-blue gradient."""
    # DDS header (128 bytes) for DXT1 (FourCC 'DXT1')
    linear_size = (w // 4) * (h // 4) * 8
    hdr = bytearray(128)
    hdr[0:4] = b"DDS "
    struct.pack_into("<I", hdr, 4, 124)          # dwSize
    struct.pack_into("<I", hdr, 8, 0x00081007)   # CAPS|HEIGHT|WIDTH|PIXELFORMAT|LINEARSIZE
    struct.pack_into("<I", hdr, 12, h)           # dwHeight
    struct.pack_into("<I", hdr, 16, w)           # dwWidth
    struct.pack_into("<I", hdr, 20, linear_size) # dwPitchOrLinearSize
    struct.pack_into("<I", hdr, 28, 1)           # dwMipMapCount
    # DDS_PIXELFORMAT at offset 76 (size 32)
    struct.pack_into("<I", hdr, 76, 32)          # pf.dwSize
    struct.pack_into("<I", hdr, 80, 0x4)         # DDPF_FOURCC
    hdr[84:88] = b"DXT1"                         # dwFourCC
    struct.pack_into("<I", hdr, 108, 0x1000)     # DDSCAPS_TEXTURE

    def rgb565(r: int, g: int, b: int) -> int:
        return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3)

    blocks = bytearray(linear_size)
    off = 0
    by_count = h // 4
    bx_count = w // 4
    for by in range(by_count):
        t = by / max(1, by_count - 1)
        # Sleek deep midnight-blue top (#162038) -> rich dark charcoal bottom (#0B0F18)
        r = int(22 * (1.0 - t) + 11 * t)
        g = int(32 * (1.0 - t) + 15 * t)
        b = int(56 * (1.0 - t) + 24 * t)
        c0 = rgb565(min(255, r + 4), min(255, g + 4), min(255, b + 6))
        c1 = rgb565(r, g, b)
        if c0 < c1:
            c0, c1 = c1, c0
        blk = struct.pack("<HHI", c0, c1, 0x55555555)
        for _ in range(bx_count):
            blocks[off:off + 8] = blk
            off += 8

    return bytes(hdr) + bytes(blocks)


def make_info_json() -> bytes:
    info = {
        "Version": 17,
        "Author": "emit2show",
        "ThemeName": "CardsNX DynBg",
        "LayoutInfo": "CardsNX vertical 2:3 cards + 4 centered bottom icons (Album, Controllers, Settings, Sleep)",
        "Target": "home",
    }
    return json.dumps(info, indent=2).encode("utf-8")


def make_layout_json() -> bytes:
    hidden = {
        "Visible": False,
        "Position": {"X": 0.0, "Y": -2000.0, "Z": 0.0},
        "Scale": {"X": 0.0, "Y": 0.0},
    }

    layout = {
        "PatchName": "CardsNX DynBg Layout",
        "AuthorName": "emit2show",
        "TargetName": "ResidentMenu.szs",
        "ID": "cardsnx_dynbg_v1",
        "HideOnlineBtn": True,
        "TargetFirmware": 2000,
        "Files": [
            {
                "FileName": "blyt/RdtBase.bflyt",
                "Patches": [
                    # Lower game card row slightly so top hero art breathes nicely
                    {"PaneName": "N_ScrollArea",   "Position": {"X": 0.0, "Y": -36.0, "Z": 0.0}},
                    {"PaneName": "N_ScrollWindow", "Position": {"X": 0.0, "Y": -36.0, "Z": 0.0}},
                    {"PaneName": "N_GameRoot",     "Position": {"X": 0.0, "Y": -36.0, "Z": 0.0}},

                    # Center bottom applet dock cleanly and keep only 4 icons
                    {"PaneName": "N_System", "Position": {"X": 0.0, "Y": -268.0, "Z": 0.0}},

                    # Hidden bottom icons (NSO, News, eShop, GameShare, Virtual Game Cards)
                    {"PaneName": "L_BtnLR",    **hidden},
                    {"PaneName": "L_BtnNoti",  **hidden},
                    {"PaneName": "L_BtnShop",  **hidden},
                    {"PaneName": "L_BtnSplay", **hidden},
                    {"PaneName": "L_BtnVgc",   **hidden},

                    # Kept & centered 4 icons: Album, Controllers, Settings, Sleep
                    {"PaneName": "L_BtnPvr",  "Position": {"X": -132.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.86, "Y": 0.86}},
                    {"PaneName": "L_BtnCtrl", "Position": {"X":  -44.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.86, "Y": 0.86}},
                    {"PaneName": "L_BtnSet",  "Position": {"X":   44.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.86, "Y": 0.86}},
                    {"PaneName": "L_BtnPow",  "Position": {"X":  132.0, "Y": 0.0, "Z": 0.0}, "Scale": {"X": 0.86, "Y": 0.86}},

                    # Keep top HUD & profile clean near top edge
                    {"PaneName": "N_MyPage", "Position": {"X": -303.0, "Y": 304.0, "Z": 0.0}},
                    {"PaneName": "L_Hud",    "Position": {"X":  584.0, "Y": 304.0, "Z": 0.0}},
                ],
            },
            {
                "FileName": "blyt/RdtBtnIconGame.bflyt",
                "Patches": [
                    # Vertical 2:3 CardsNX cover proportions (pairs with sys-icon / NX Title Editor)
                    {"PaneName": "P_IconGame",     "Size": {"X": 210.0, "Y": 316.0}},
                    {"PaneName": "P_Blank",        "Size": {"X": 210.0, "Y": 316.0}},
                    {"PaneName": "P_BtnDecideKey", "Size": {"X": 210.0, "Y": 316.0}},
                    {"PaneName": "P_BtnTouch",     "Size": {"X": 210.0, "Y": 316.0}},
                    {"PaneName": "P_CardBack",     "Size": {"X": 210.0, "Y": 316.0}},
                    {"PaneName": "P_InnerCursor",  "Size": {"X": 218.0, "Y": 324.0}},
                    {"PaneName": "N_BtnFocusKey",  "Size": {"X": 218.0, "Y": 324.0}},
                    {"PaneName": "B_Hit",          "Size": {"X": 218.0, "Y": 324.0}},
                    {"PaneName": "N_Tip",          "Position": {"X": 0.0, "Y": 186.0, "Z": 0.0}},
                    {"PaneName": "N_Suspend",      "Position": {"X": 0.0, "Y": -128.0, "Z": 0.0}},
                    {"PaneName": "N_DL",           "Position": {"X": 0.0, "Y": -144.0, "Z": 0.0}},
                ],
            },
        ],
    }
    return json.dumps(layout, indent=2).encode("utf-8")


def main() -> None:
    out_path = sys.argv[1] if len(sys.argv) > 1 else "Home.nxtheme"
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    # NXThemes Installer 3.x (NXThemeVer 17) natively loads standard ZIP .nxtheme files
    with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("info.json", make_info_json())
        zf.writestr("layout.json", make_layout_json())
        zf.writestr("image.dds", make_dxt1_gradient_dds(1280, 720))
    size = os.path.getsize(out_path)
    print(f"Built ZIP v17 {out_path} ({size} bytes)")


if __name__ == "__main__":
    main()
