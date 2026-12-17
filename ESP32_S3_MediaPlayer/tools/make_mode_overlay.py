#!/usr/bin/env python3
# =============================================================================
# make_mode_overlay.py — 產生「播放模式提示」的點陣資料（src/mode_overlay.h）
#
#   提示樣式：深色半透明膠囊，左邊圖示、右邊四個中文字。
#   每個像素 1 byte：bit7 = 在膠囊範圍內；低 4 位 = 白色文字/圖示的濃度 0–15。
#   韌體（main.cpp 的 draw_mode_overlay_rows）會把膠囊範圍內的影片調暗，再疊上白字。
#
#   用法：python tools/make_mode_overlay.py [預覽用的 360×360 底圖.png]
#   需要：Pillow；字型用 Windows 內建的微軟正黑體粗體與 Segoe MDL2 Assets（圖示）
#   要改文字、大小、位置：改下面的常數後重新執行，再重新編譯韌體。
# =============================================================================
import os
import sys
from PIL import Image, ImageDraw, ImageFont

W, H = 236, 72                 # 膠囊大小
SCREEN = 360
CENTER_Y = 262                 # 膠囊中心在畫面上的 y（畫面中下方；圓形在這個高度的寬度約 300）
FONT_TEXT = r"C:\Windows\Fonts\msjhbd.ttc"
FONT_ICON = r"C:\Windows\Fonts\segmdl2.ttf"
TEXT_PX, ICON_PX, GAP = 34, 38, 12

# 順序要和 main.cpp 的 PlayMode 一致：MODE_LOOP, MODE_SINGLE, MODE_RANDOM
MODES = [
    ("\uE8EE", "依序播放"),     # 全部循環
    ("\uE8ED", "單一重複"),     # 重複同一個
    ("\uE8B1", "隨機播放"),     # 隨機
    # 以下兩個是自動旋轉的開 / 關（main.cpp 的 NOTIF_AUTOROT_ON / NOTIF_AUTOROT_OFF）
    ("\uE7AD", "自動旋轉"),     # 畫面跟著重力方向轉正
    ("\uE72E", "固定方向"),     # 畫面鎖在目前的方向
    ("\uE80F", "回到原點"),     # 回到 0 度並固定（main.cpp 的 NOTIF_ZERO）
    ("\uE783", "沒有電子姬"),   # 要切換到ESP32電子姬，但另一區沒有（main.cpp 的 NOTIF_NO_PET）
]


def render(icon, text):
    ft = ImageFont.truetype(FONT_TEXT, TEXT_PX)
    fi = ImageFont.truetype(FONT_ICON, ICON_PX)
    ink = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(ink)
    ib = d.textbbox((0, 0), icon, font=fi)
    tb = d.textbbox((0, 0), text, font=ft)
    iw, ih = ib[2] - ib[0], ib[3] - ib[1]
    tw, th = tb[2] - tb[0], tb[3] - tb[1]
    x = (W - (iw + GAP + tw)) // 2
    d.text((x - ib[0], (H - ih) // 2 - ib[1]), icon, font=fi, fill=255)
    d.text((x + iw + GAP - tb[0], (H - th) // 2 - tb[1]), text, font=ft, fill=255)
    mask = Image.new("L", (W, H), 0)
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, W - 1, H - 1), radius=H // 2, fill=255)
    out = bytearray(W * H)
    ip, mp = ink.load(), mask.load()
    for y in range(H):
        for x in range(W):
            if mp[x, y] >= 128:
                out[y * W + x] = 0x80 | (ip[x, y] >> 4)
    return bytes(out)


def write_header(path, maps):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("// 由 tools/make_mode_overlay.py 產生，請勿手動修改\n")
        f.write("// 播放模式提示：每像素 1 byte，bit7 = 膠囊範圍內，低 4 位 = 白字濃度 0–15\n")
        f.write("#pragma once\n#include <Arduino.h>\n\n")
        f.write("#define MODE_OVL_W %d\n#define MODE_OVL_H %d\n" % (W, H))
        f.write("#define MODE_OVL_X0 %d   // 膠囊左上角在畫面（轉正後）的位置\n" % ((SCREEN - W) // 2))
        f.write("#define MODE_OVL_Y0 %d\n\n" % (CENTER_Y - H // 2))
        f.write("static const uint8_t k_mode_ovl[%d][MODE_OVL_W * MODE_OVL_H] = {\n" % len(maps))
        for (icon, text), m in zip(MODES, maps):
            f.write("  { // %s\n" % text)
            for i in range(0, len(m), 24):
                f.write("    " + ",".join("0x%02x" % b for b in m[i:i + 24]) + ",\n")
            f.write("  },\n")
        f.write("};\n")


def preview(path, maps, bg_path):
    """模擬韌體的畫法：膠囊範圍內影片調暗到 1/4，再疊白字"""
    tiles = []
    for m in maps:
        if bg_path and os.path.exists(bg_path):
            bg = Image.open(bg_path).convert("RGB").resize((SCREEN, SCREEN))
        else:
            bg = Image.new("RGB", (SCREEN, SCREEN), (70, 110, 160))
        px = bg.load()
        x0, y0 = (SCREEN - W) // 2, CENTER_Y - H // 2
        for y in range(H):
            for x in range(W):
                v = m[y * W + x]
                if v & 0x80:
                    a = (v & 15) / 15.0
                    r, g, b = px[x0 + x, y0 + y]
                    r, g, b = r // 4, g // 4, b // 4
                    px[x0 + x, y0 + y] = (int(r + (255 - r) * a), int(g + (255 - g) * a), int(b + (255 - b) * a))
        circ = Image.new("L", (SCREEN, SCREEN), 0)
        ImageDraw.Draw(circ).ellipse((0, 0, SCREEN - 1, SCREEN - 1), fill=255)
        tile = Image.new("RGB", (SCREEN, SCREEN), (0, 0, 0))
        tile.paste(bg, (0, 0), circ)
        tiles.append(tile)
    sheet = Image.new("RGB", (SCREEN * len(tiles), SCREEN), (0, 0, 0))
    for i, t in enumerate(tiles):
        sheet.paste(t, (i * SCREEN, 0))
    sheet.save(path)


if __name__ == "__main__":
    here = os.path.dirname(os.path.abspath(__file__))
    maps = [render(i, t) for i, t in MODES]
    hdr = os.path.join(here, "..", "src", "mode_overlay.h")
    write_header(hdr, maps)
    prev = os.path.join(here, "mode_overlay_preview.png")
    preview(prev, maps, sys.argv[1] if len(sys.argv) > 1 else None)
    print("已產生：", os.path.normpath(hdr))
    print("預覽圖：", prev)
