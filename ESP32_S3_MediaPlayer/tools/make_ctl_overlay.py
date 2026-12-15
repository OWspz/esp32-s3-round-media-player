#!/usr/bin/env python3
# =============================================================================
# make_ctl_overlay.py — 產生「播放控制」用的點陣資料（src/ctl_overlay.h）
#
#   ・圓形按鈕圖示：播放、暫停、倒退 10 秒、快轉 10 秒
#   ・時間數字：0–9、冒號、斜線、空格（韌體在執行時拼成「目前 / 全長」）
#   每個像素 1 byte：bit7 = 在底色（圓形 / 膠囊）範圍內；低 4 位 = 白色的濃度 0–15。
#   韌體的畫法和播放模式提示一樣：底色範圍內影片調暗，再疊上白色。
#
#   用法：python tools/make_ctl_overlay.py
#   需要：Pillow；字型用 Windows 內建的微軟正黑體粗體
# =============================================================================
import os
from PIL import Image, ImageDraw, ImageFont

FONT = r"C:\Windows\Fonts\msjhbd.ttc"
ICON = 84                      # 圓形按鈕直徑
SS = 4                         # 超取樣倍數（邊緣平滑）
TIME_PX = 20                   # 時間數字大小
TIME_W, TIME_H = 170, 34       # 時間膠囊大小
TIME_CY = 284                  # 時間膠囊中心在畫面上的 y（進度條上方）
CHARS = "0123456789:/ "

# 順序要和 main.cpp 的 CTL_ICON_* 一致
ICONS = ["播放", "暫停", "倒退 10 秒", "快轉 10 秒"]


def tri(d, pts, s):
    d.polygon([(x * s, y * s) for x, y in pts], fill=255)


def render_icon(kind):
    s = SS
    big = ICON * s
    ink = Image.new("L", (big, big), 0)
    d = ImageDraw.Draw(ink)
    c = ICON / 2
    if kind == 0:                                  # 播放：三角形（視覺重心稍微右移）
        tri(d, [(c - 12, c - 18), (c - 12, c + 18), (c + 19, c)], s)
    elif kind == 1:                                # 暫停：兩條直線
        d.rectangle(((c - 15) * s, (c - 17) * s, (c - 5) * s, (c + 17) * s), fill=255)
        d.rectangle(((c + 5) * s, (c - 17) * s, (c + 15) * s, (c + 17) * s), fill=255)
    else:                                          # 倒退 / 快轉：兩個三角形 + 「10」
        f = ImageFont.truetype(FONT, 19 * s)
        y0, y1, ym = c - 22, c + 2, c - 10
        if kind == 2:
            tri(d, [(c, y0), (c, y1), (c - 15, ym)], s)
            tri(d, [(c + 15, y0), (c + 15, y1), (c, ym)], s)
        else:
            tri(d, [(c, y0), (c, y1), (c + 15, ym)], s)
            tri(d, [(c - 15, y0), (c - 15, y1), (c, ym)], s)
        tb = d.textbbox((0, 0), "10", font=f)
        tw, th = tb[2] - tb[0], tb[3] - tb[1]
        d.text(((big - tw) // 2 - tb[0], int((c + 8) * s) - tb[1]), "10", font=f, fill=255)
    ink = ink.resize((ICON, ICON), Image.LANCZOS)
    mask = Image.new("L", (big, big), 0)
    ImageDraw.Draw(mask).ellipse((0, 0, big - 1, big - 1), fill=255)
    mask = mask.resize((ICON, ICON), Image.LANCZOS)
    out = bytearray(ICON * ICON)
    ip, mp = ink.load(), mask.load()
    for y in range(ICON):
        for x in range(ICON):
            if mp[x, y] >= 128:
                out[y * ICON + x] = 0x80 | (ip[x, y] >> 4)
    return bytes(out)


def render_glyphs():
    f = ImageFont.truetype(FONT, TIME_PX)
    asc, desc = f.getmetrics()
    gh = asc + desc
    widths = []
    for ch in CHARS:
        w = int(round(f.getlength(ch)))
        if ch in "0123456789":
            w = max(int(round(f.getlength(c))) for c in "0123456789")   # 數字等寬，跳動時不會左右晃
        widths.append(max(w, 1))
    gw = max(widths)
    maps = []
    for ch, w in zip(CHARS, widths):
        im = Image.new("L", (gw, gh), 0)
        d = ImageDraw.Draw(im)
        tw = f.getlength(ch)
        d.text(((w - tw) / 2, 0), ch, font=f, fill=255)
        px = im.load()
        maps.append(bytes(px[x, y] >> 4 for y in range(gh) for x in range(gw)))
    return gw, gh, widths, maps


def write_header(path, icons, glyphs):
    gw, gh, widths, gmaps = glyphs
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("// 由 tools/make_ctl_overlay.py 產生，請勿手動修改\n")
        f.write("// 播放控制圖示與時間數字：每像素 1 byte，bit7 = 底色範圍內，低 4 位 = 白色濃度 0–15\n")
        f.write("#pragma once\n#include <Arduino.h>\n\n")
        f.write("#define CTL_ICON_D %d        // 圓形按鈕直徑\n" % ICON)
        for i, name in enumerate(["PLAY", "PAUSE", "REW", "FWD"]):
            f.write("#define CTL_ICON_%s %d\n" % (name, i))
        f.write("\n#define TIME_OVL_W %d\n#define TIME_OVL_H %d\n" % (TIME_W, TIME_H))
        f.write("#define TIME_OVL_X0 %d   // 時間膠囊左上角在畫面（轉正後）的位置\n" % ((360 - TIME_W) // 2))
        f.write("#define TIME_OVL_Y0 %d\n" % (TIME_CY - TIME_H // 2))
        f.write("#define TIME_GLYPH_W %d   // 每個字元點陣的寬（實際前進量見 k_time_glyph_adv）\n" % gw)
        f.write("#define TIME_GLYPH_H %d\n" % gh)
        f.write("static const char k_time_chars[] = \"%s\";\n" % CHARS)
        f.write("static const uint8_t k_time_glyph_adv[%d] = { %s };\n\n" % (len(CHARS), ", ".join(map(str, widths))))
        f.write("static const uint8_t k_ctl_icon[%d][CTL_ICON_D * CTL_ICON_D] = {\n" % len(icons))
        for name, m in zip(ICONS, icons):
            f.write("  { // %s\n" % name)
            for i in range(0, len(m), 24):
                f.write("    " + ",".join("0x%02x" % b for b in m[i:i + 24]) + ",\n")
            f.write("  },\n")
        f.write("};\n\n")
        f.write("static const uint8_t k_time_glyph[%d][TIME_GLYPH_W * TIME_GLYPH_H] = {\n" % len(gmaps))
        for ch, m in zip(CHARS, gmaps):
            f.write("  { // '%s'\n" % ch)
            for i in range(0, len(m), 24):
                f.write("    " + ",".join("0x%x" % b for b in m[i:i + 24]) + ",\n")
            f.write("  },\n")
        f.write("};\n")


def preview(path, icons, glyphs):
    """模擬韌體畫面：三個圖示 + 時間膠囊 + 底部進度條"""
    import math
    gw, gh, widths, gmaps = glyphs
    S = 360
    bg = Image.new("RGB", (S, S), (70, 110, 160))
    px = bg.load()

    def blend(x, y, v):
        a = (v & 15) / 15.0
        r, g, b = px[x, y]
        r, g, b = r // 4, g // 4, b // 4
        px[x, y] = (int(r + (255 - r) * a), int(g + (255 - g) * a), int(b + (255 - b) * a))

    for idx, cx in ((2, 95), (0, 180), (3, 265)):
        m = icons[idx]
        for y in range(ICON):
            for x in range(ICON):
                v = m[y * ICON + x]
                if v & 0x80:
                    blend(cx - ICON // 2 + x, 180 - ICON // 2 + y, v)
    text = "1:23:45 / 2:22:03"
    tw = sum(widths[CHARS.index(c)] for c in text)
    x0, y0 = (S - TIME_W) // 2, TIME_CY - TIME_H // 2
    r = TIME_H / 2
    for y in range(TIME_H):
        for x in range(TIME_W):
            dx = max(r - x - 0.5, 0, x + 0.5 - (TIME_W - r))
            dy = y + 0.5 - r
            if dx * dx + dy * dy <= r * r:
                blend(x0 + x, y0 + y, 0x80)
    cx = x0 + (TIME_W - tw) // 2
    gy = y0 + (TIME_H - gh) // 2
    for c in text:
        i = CHARS.index(c)
        for y in range(gh):
            for x in range(gw):
                v = gmaps[i][y * gw + x]
                if v and 0 <= cx + x < x0 + TIME_W:
                    blend(cx + x, gy + y, 0x80 | v)
        cx += widths[i]
    for y in range(S):
        for x in range(S):
            dx, dy = x + 0.5 - 180, y + 0.5 - 180
            rr = math.hypot(dx, dy)
            th = math.degrees(math.atan2(-dy, dx))
            if 150 <= rr <= 165 and -130 <= th <= -50:
                frac = (th + 130) / 80
                if frac <= 0.58:
                    px[x, y] = (255, 255, 255)
                else:
                    blend(x, y, 0x80)
    circ = Image.new("L", (S, S), 0)
    ImageDraw.Draw(circ).ellipse((0, 0, S - 1, S - 1), fill=255)
    out = Image.new("RGB", (S, S), (0, 0, 0))
    out.paste(bg, (0, 0), circ)
    out.save(path)


if __name__ == "__main__":
    here = os.path.dirname(os.path.abspath(__file__))
    icons = [render_icon(k) for k in range(len(ICONS))]
    glyphs = render_glyphs()
    hdr = os.path.join(here, "..", "src", "ctl_overlay.h")
    write_header(hdr, icons, glyphs)
    prev = os.path.join(here, "ctl_overlay_preview.png")
    preview(prev, icons, glyphs)
    print("已產生：", os.path.normpath(hdr))
    print("預覽圖：", prev)
    print("字元格 %dx%d，前進量 %s" % (glyphs[0], glyphs[1], glyphs[2]))
