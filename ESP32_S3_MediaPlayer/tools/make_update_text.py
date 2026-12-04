#!/usr/bin/env python3
# =============================================================================
# make_update_text.py — 產生 SD 卡更新畫面用的文字點陣（src/update_text.h）
#
#   更新韌體時播放功能還沒啟動，韌體裡也沒有中文字型，所以把要顯示的幾行字
#   先在電腦上畫成點陣。每個像素 4 bit（濃度 0–15），兩個像素放一個 byte（高 4 位在左）。
#
#   用法：python tools/make_update_text.py
#   需要：Pillow；字型用 Windows 內建的微軟正黑體粗體
#   要改文字或大小：改下面的常數後重新執行，再重新編譯韌體。
# =============================================================================
import os
from PIL import Image, ImageDraw, ImageFont

W, H = 220, 48                 # 每行字的點陣大小（W 必須是偶數）
FONT = r"C:\Windows\Fonts\msjhbd.ttc"
PX = 38

# 順序要和 src/sd_update.h 的 UPD_TXT_* 一致
TEXTS = ["韌體更新中", "更新完成", "更新失敗"]


def render(text):
    f = ImageFont.truetype(FONT, PX)
    im = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(im)
    b = d.textbbox((0, 0), text, font=f)
    d.text(((W - (b[2] - b[0])) // 2 - b[0], (H - (b[3] - b[1])) // 2 - b[1]), text, font=f, fill=255)
    p = im.load()
    out = bytearray()
    for y in range(H):
        for x in range(0, W, 2):
            out.append(((p[x, y] >> 4) << 4) | (p[x + 1, y] >> 4))
    return bytes(out), im


if __name__ == "__main__":
    here = os.path.dirname(os.path.abspath(__file__))
    hdr = os.path.normpath(os.path.join(here, "..", "src", "update_text.h"))
    sheet = Image.new("L", (W, H * len(TEXTS)), 0)
    with open(hdr, "w", encoding="utf-8", newline="\n") as f:
        f.write("// 由 tools/make_update_text.py 產生，請勿手動修改\n")
        f.write("// SD 卡更新畫面的文字：每像素 4 bit 濃度，兩個像素一個 byte（高 4 位在左）\n")
        f.write("#pragma once\n#include <Arduino.h>\n\n")
        f.write("#define UPD_TXT_W %d\n#define UPD_TXT_H %d\n\n" % (W, H))
        f.write("static const uint8_t k_upd_txt[%d][UPD_TXT_W / 2 * UPD_TXT_H] = {\n" % len(TEXTS))
        for i, t in enumerate(TEXTS):
            data, im = render(t)
            sheet.paste(im, (0, i * H))
            f.write("  { // %s\n" % t)
            for j in range(0, len(data), 24):
                f.write("    " + ",".join("0x%02x" % b for b in data[j:j + 24]) + ",\n")
            f.write("  },\n")
        f.write("};\n")
    prev = os.path.join(here, "update_text_preview.png")
    sheet.save(prev)
    print("已產生：", hdr)
    print("預覽圖：", prev)
