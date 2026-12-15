#!/usr/bin/env python3
# =============================================================================
# make_list_font.py — 產生播放清單顯示檔名用的點陣字型（fonts/list_font.bin）
#
#   檔名是使用者自己放進 SD 卡的，什麼字都可能有（中文、日文假名、符號），
#   所以韌體裡內建一份點陣字型：英數、標點、全形字、假名、中日韓漢字約一萬六千字。
#   字型來源：Noto Sans TC（SIL Open Font License 1.1，可以自由散布與修改；
#   Windows 11 內建在 C:\Windows\Fonts\NotoSansTC-VF.ttf，也可以從 Google Fonts 下載）。
#
#   檔案格式（little endian）：
#     標頭 16 bytes："LFN1"、字級(u16)、字數 N(u16)、基線到頂端距離(u16)、行高(u16)、保留(u32)
#     字碼表 N × u16（由小到大，二分搜尋用）
#     位置表 N × u32（每個字的資料從檔案哪裡開始）
#     每個字：前進量(u8)、左邊距(i8)、相對基線的上緣(i8)、寬(u8)、高(u8)、
#             點陣 2 bits/像素（0–3 = 濃度，一列接一列，每 byte 由低位元開始放 4 個像素）
#
#   用法：python tools/make_list_font.py [字型檔路徑]
#   需要：Pillow、fontTools。產生後重新編譯韌體（platformio.ini 的 board_build.embed_files 會把它放進韌體）。
# =============================================================================
import os
import struct
import sys
from fontTools.ttLib import TTFont
from PIL import ImageFont

FONT = r"C:\Windows\Fonts\NotoSansTC-VF.ttf"
PX = 18                    # 字級（像素）
WEIGHT = 500               # 粗細（Medium：小螢幕上比 Regular 清楚）
LINE_H = 24                # 行高（韌體排版用）

RANGES = [
    (0x0020, 0x007E),      # 英數、標點
    (0x00A0, 0x00FF),      # 拉丁補充
    (0x2010, 0x205E),      # 一般標點（– — ‘ ’ “ ” … ※ 等）
    (0x2190, 0x21FF),      # 箭頭
    (0x2460, 0x24FF),      # 圈圈數字
    (0x25A0, 0x25FF),      # 幾何圖形
    (0x2600, 0x26FF),      # 雜項符號（★ ☆ ♪ ♡ 等）
    (0x3000, 0x30FF),      # 全形標點、平假名、片假名
    (0x4E00, 0x9FFF),      # 中日韓漢字
    (0xFF01, 0xFF9F),      # 全形英數、半形片假名
]


def main():
    src = sys.argv[1] if len(sys.argv) > 1 else FONT
    cmap = set(TTFont(src).getBestCmap())
    font = ImageFont.truetype(src, PX)
    try:
        font.set_variation_by_axes([WEIGHT])
    except Exception:
        pass                                   # 不是可變字型就用原本的粗細
    asc, _ = font.getmetrics()
    cps = [c for a, b in RANGES for c in range(a, b + 1) if c in cmap]

    datas = []
    for c in cps:
        ch = chr(c)
        if ch == " " or ch == "\u3000":
            im, (ox, oy) = None, (0, 0)
            w = h = 0
        else:
            im, (ox, oy) = font.getmask2(ch, mode="L", anchor="ls")
            w, h = im.size
        adv = int(round(font.getlength(ch)))
        bits = bytearray((w * h + 3) // 4)
        if im is not None:
            for i, v in enumerate(im):
                q = (v + 42) // 85               # 0–255 → 0–3
                bits[i // 4] |= (q & 3) << ((i % 4) * 2)
        datas.append(struct.pack("<BbbBB", min(adv, 255), max(-128, min(127, ox)),
                                 max(-128, min(127, oy)), w, h) + bytes(bits))

    n = len(cps)
    head = struct.pack("<4sHHHHI", b"LFN1", PX, n, asc, LINE_H, 0)
    base = len(head) + n * 2 + n * 4
    offs, pos = [], base
    for d in datas:
        offs.append(pos)
        pos += len(d)
    out = head + struct.pack("<%dH" % n, *cps) + struct.pack("<%dI" % n, *offs) + b"".join(datas)

    here = os.path.dirname(os.path.abspath(__file__))
    dst = os.path.normpath(os.path.join(here, "..", "fonts", "list_font.bin"))
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    with open(dst, "wb") as f:
        f.write(out)
    print("已產生：%s（%d 字，%.2f MB，字級 %d，基線 %d）" % (dst, n, len(out) / 1e6, PX, asc))


if __name__ == "__main__":
    main()
