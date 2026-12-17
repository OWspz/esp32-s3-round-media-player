#!/usr/bin/env python3
# =============================================================================
# video2gif.py — 影片 / GIF / 圖片 → 圓形 GIF / MJPEG AVI（給 Waveshare ESP32-S3-Touch-LCD-1.85 圓形螢幕）
#
#   1. 從畫面中央裁出正方形（可用 --zoom / --offset-x / --offset-y 調整取景）
#      或用 --wide 把兩側也擠進來（全景模式，見 wide_geometry / write_wide_maps）
#   2. 縮放到 360×360（= 螢幕解析度，裝置端不必再縮放，解碼最快）
#   3. 圓形以外填純黑（圓形螢幕本來就看不到，純黑讓檔案更小、解碼更快）
#   4a. GIF：兩段式調色盤（palettegen + paletteuse），只記錄每幀有變化的區域
#   4b. AVI：MJPEG 全彩（--format avi），裝置從 SD 卡邊讀邊播，長度不受限制
#       有聲音時一起轉成 PCM 16-bit 單聲道（預設 32kHz），裝置以聲音為時鐘同步畫面
#       也可把 GIF 或靜態圖片與音樂整合成有聲 AVI 影片（一起拖曳或使用 --audio）
#
# 用法：
#   python video2gif.py 影片.mp4                       # GIF，預設 25fps、全長
#   python video2gif.py 影片.mp4 --format avi          # MJPEG 影片（適合長片）
#   python video2gif.py 動畫.gif 音樂.mp3 --format avi  # GIF + 音樂合成 MJPEG 影片
#   python video2gif.py 圖片.jpg --format avi -a 音樂.mp3 # 圖片 + 音樂合成 MJPEG 影片
#   python video2gif.py 影片.mp4 -s 12 -t 8             # 從第 12 秒開始取 8 秒
#   python video2gif.py 影片.mp4 --fps 20 --zoom 1.3    # 放大 1.3 倍取景
#   python video2gif.py 影片.mp4 --fisheye 120          # 魚眼效果（中間凸出、邊緣壓縮）
#   python video2gif.py 影片.mp4 --wide 100             # 全景：把兩側被裁掉的畫面也擠進圓裡
#   python video2gif.py a.mp4 b.mov c.webm              # 一次轉多個
#   也可以直接把影片（或 GIF / 圖片 + 音樂）拖到批次檔上
#
# 需要 ffmpeg：系統 PATH 裡的 ffmpeg，或 `pip install imageio-ffmpeg`
# =============================================================================
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

# ── 裝置限制（依 ESP32 端程式實測）────────────────────────────────────────────
SCREEN = 360               # 螢幕解析度
DEVICE_MAX_MB = 6.0        # 整個 GIF 會載入 PSRAM（8MB，扣掉幀緩衝等），超過可能載入失敗
DEVICE_SLIDE_S = 10.0      # 循環 / 隨機模式下每個 GIF 播 10 秒就換下一個
DEVICE_FPS_HINT = 33       # 360×360 解碼約 20–35ms/幀，超過約 30fps 可能跟不上
AVI_MAX_FRAME_KB = 256     # 裝置端單幀 JPEG 上限（超過會被跳過）
AVI_MAX_MBPS = 1.5         # 建議資料量上限（SD 1-bit 讀取 + 解碼的保守估計）
STATIC_DEFAULT_S = 10.0    # 靜態圖片沒有音樂也沒指定長度時的預設秒數

AUDIO_EXTS = {
    ".mp3", ".wav", ".flac", ".m4a", ".aac", ".ogg",
    ".opus", ".wma", ".aiff", ".aif", ".ac3", ".amr",
}
IMAGE_EXTS = {
    ".jpg", ".jpeg", ".png", ".bmp", ".webp", ".tif", ".tiff", ".jfif",
}


def is_image_file(path):
    return os.path.splitext(path)[1].lower() in IMAGE_EXTS


def is_gif_file(path):
    return os.path.splitext(path)[1].lower() == ".gif"


def is_audio_file(ffmpeg, path):
    """判斷是否為純音訊檔（副檔名優先，避免把含專輯封面的 MP3 誤判成影片）"""
    ext = os.path.splitext(path)[1].lower()
    if ext in AUDIO_EXTS:
        return True
    if ext in IMAGE_EXTS or ext == ".gif":
        return False
    r = subprocess.run([ffmpeg, "-hide_banner", "-i", path], capture_output=True,
                       text=True, encoding="utf-8", errors="replace")
    has_aud = False
    has_vid = False
    for line in r.stderr.splitlines():
        if "Audio:" in line:
            has_aud = True
        if "Video:" in line and "attached pic" not in line.lower():
            has_vid = True
    return has_aud and not has_vid


def _clean_path(text):
    t = text.strip().lstrip("\ufeff").strip()
    if len(t) >= 2 and t[0] == t[-1] and t[0] in ('"', "'"):
        t = t[1:-1].strip()
    return t


def find_ffmpeg():
    p = shutil.which("ffmpeg")
    if p:
        return p
    try:
        import imageio_ffmpeg
        return imageio_ffmpeg.get_ffmpeg_exe()
    except Exception:
        return None


# ── 圓形遮罩 PNG（圓內透明、圓外純黑；邊緣 4×4 超取樣抗鋸齒）──────────────────
def write_mask_png(path, size):
    c = r = size / 2.0
    aa = 4
    raw = bytearray()
    for y in range(size):
        raw.append(0)                      # PNG 掃描線 filter = None
        for x in range(size):
            dx, dy = x + 0.5 - c, y + 0.5 - c
            d = (dx * dx + dy * dy) ** 0.5
            if d <= r - 1.0:
                a = 0                      # 完全在圓內 → 透明（顯示影片）
            elif d >= r + 1.0:
                a = 255                    # 完全在圓外 → 黑
            else:
                inside = 0
                for sy in range(aa):
                    for sx in range(aa):
                        px = x + (sx + 0.5) / aa - c
                        py = y + (sy + 0.5) / aa - c
                        if px * px + py * py <= r * r:
                            inside += 1
                a = 255 - inside * 255 // (aa * aa)
            raw += bytes((0, 0, 0, a))

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data
                + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(bytes(raw), 9)))
        f.write(chunk(b"IEND", b""))


# ── 讀 GIF 統計：幀數、總時長、畫布尺寸 ──────────────────────────────────────
def gif_stats(path):
    with open(path, "rb") as f:
        d = f.read()
    if d[:3] != b"GIF":
        return None
    w, h, flags = struct.unpack("<HHB", d[6:11])
    pos = 13
    if flags & 0x80:
        pos += 3 * (2 << (flags & 7))
    frames, total_cs, delay = 0, 0, 0

    def skip_sub(p):
        while d[p]:
            p += d[p] + 1
        return p + 1

    while pos < len(d):
        b = d[pos]
        if b == 0x21:                                    # extension
            if d[pos + 1] == 0xF9:                       # graphic control
                delay = struct.unpack("<H", d[pos + 4:pos + 6])[0]
            pos = skip_sub(pos + 2)
        elif b == 0x2C:                                  # image descriptor
            fl = d[pos + 9]
            pos += 10
            if fl & 0x80:
                pos += 3 * (2 << (fl & 7))
            pos = skip_sub(pos + 1)                      # LZW min code size + data
            frames += 1
            total_cs += delay
            delay = 0
        elif b == 0x3B:                                  # trailer
            break
        else:
            break
    return {"w": w, "h": h, "frames": frames, "seconds": total_cs / 100.0}


# ── 讀 AVI 統計：幀數、幀率（avih）──────────────────────────────────────────
def avi_stats(path):
    with open(path, "rb") as f:
        d = f.read(4096)
    i = d.find(b"avih")
    if d[:4] != b"RIFF" or i < 0:
        return None
    us, = struct.unpack("<I", d[i + 8:i + 12])
    frames, = struct.unpack("<I", d[i + 24:i + 28])
    fps = 1e6 / us if us else 0
    return {"frames": frames, "fps": fps, "seconds": frames / fps if fps else 0}


def has_audio(ffmpeg, src):
    r = subprocess.run([ffmpeg, "-hide_banner", "-i", src], capture_output=True,
                       text=True, encoding="utf-8", errors="replace")
    return "Audio:" in r.stderr


def atempo_chain(speed):
    # atempo 單一濾鏡只接受 0.5–100，超出範圍就串接
    parts, sp = [], speed
    while sp < 0.5:
        parts.append("atempo=0.5"); sp /= 0.5
    while sp > 100:
        parts.append("atempo=100"); sp /= 100
    if abs(sp - 1.0) > 1e-6:
        parts.append(f"atempo={sp:g}")
    return parts


# =============================================================================
# 全景（廣角）模式：把原本會被裁掉的兩側畫面「擠」進圓形
#   一般模式只取畫面中央的正方形，16:9 影片左右各有約 22% 被裁掉。
#   全景模式改成取更寬的範圍，再做非線性的水平壓縮：
#     ・畫面中央幾乎維持原本比例（只瘦一點點，WIDE_CENTER）
#     ・越靠近左右邊緣壓縮越多（像超廣角鏡頭）
#     ・實際比較過幾種曲線：中央完全不變形時，兩側會被壓成細條；中央讓出 20% 比較平衡
#     ・--wrap：上下靠近圓弧的地方可見寬度比較短，可以讓每一列再往內收，
#       兩側內容在整個圓裡都看得到（數值越大越像貼在球面上）
#   直式影片（高比寬長）則是對上下方向做同樣的事。
#   做法：算出「輸出每個像素要取來源哪個位置」的對照表（xmap / ymap），交給 ffmpeg 的
#   remap 濾鏡。remap 不做內插，所以先用 2 倍解析度對照、再縮小到 360，避免鋸齒。
# =============================================================================
WIDE_SS = 2          # 對照表的超取樣倍率
WIDE_CURVE = float(os.environ.get("WIDE_CURVE", 2.0))    # 壓縮曲線的次方：越大 = 邊緣壓得越擠
WIDE_CENTER = float(os.environ.get("WIDE_CENTER", 1.2))  # 中央的壓縮倍率：1 = 中央完全不變形；越大中央越瘦、邊緣越不擠
WIDE_MIN_CHORD = 0.45                                    # 圓弧貼合的下限（避免上下兩端擠成尖點）


def probe_size(ffmpeg, src):
    """回傳影片的 (寬, 高)；讀不到時回傳 None"""
    import re
    r = subprocess.run([ffmpeg, "-hide_banner", "-i", src], capture_output=True,
                       text=True, encoding="utf-8", errors="replace")
    for line in r.stderr.splitlines():
        if "Video:" in line:
            m = re.search(r"[ ,](\d{2,5})x(\d{2,5})[ ,\[]", line + " ")
            if m:
                return int(m.group(1)), int(m.group(2))
    return None


def probe_duration(ffmpeg, src):
    """回傳影片長度（秒）；讀不到時回傳 None"""
    import re
    r = subprocess.run([ffmpeg, "-hide_banner", "-i", src], capture_output=True,
                       text=True, encoding="utf-8", errors="replace")
    m = re.search(r"Duration:\s*(\d+):(\d+):(\d+(?:\.\d+)?)", r.stderr)
    return int(m.group(1)) * 3600 + int(m.group(2)) * 60 + float(m.group(3)) if m else None


def _write_pgm16(path, w, h, values):
    """16-bit 灰階 PGM（ffmpeg remap 的對照表格式）"""
    import array
    arr = array.array("H", values)
    if sys.byteorder == "little":
        arr.byteswap()                      # PGM 是大端序
    with open(path, "wb") as f:
        f.write(b"P5\n%d %d\n65535\n" % (w, h))
        f.write(arr.tobytes())


def base_percent(iw, ih):
    """一般模式（只取中央正方形）顯示了影片長邊的百分之幾：16:9 → 56、4:3 → 75"""
    return 100.0 * min(iw, ih) / max(iw, ih)


def wide_geometry(iw, ih, a):
    """算出全景模式的裁切範圍與中間尺寸。回傳 dict（或 None = 不需要全景）
       a.wide = 要顯示影片寬度（直式影片為高度）的百分之幾；
       一般模式本來就顯示 base_percent()，所以要比它大才有作用，100 = 整個寬度。"""
    base_pct = base_percent(iw, ih)
    if base_pct > 98 or a.wide <= base_pct + 0.5:
        return None
    p = min(1.0, (a.wide - base_pct) / (100.0 - base_pct))   # 0..1：兩側多出來的部分要拿進來多少
    base = min(iw, ih) / a.zoom                      # 一般模式的正方形邊長
    ax = 1 + p * (max(iw / ih, 1) - 1)               # 水平方向取幾倍寬
    ay = 1 + p * (max(ih / iw, 1) - 1)               # 垂直方向取幾倍高（直式影片）
    cw = min(iw, base * ax)
    ch = min(ih, base * ay)
    ax, ay = cw / base, ch / base
    if ax < 1.02 and ay < 1.02:
        return None                                  # 來源本來就接近正方形
    n = a.size * WIDE_SS
    even = lambda v: max(2, int(round(v / 2)) * 2)
    return dict(
        cw=even(cw), ch=even(ch),
        cx=int(round((iw - even(cw)) / 2 * (1 + a.offset_x))),
        cy=int(round((ih - even(ch)) / 2 * (1 + a.offset_y))),
        ax=ax, ay=ay, n=n, ws=even(n * ax), hs=even(n * ay))


def write_wide_maps(g, wrap, xpath, ypath):
    """產生 remap 用的 xmap / ymap（n×n，取樣自 ws×hs 的中間畫面）"""
    import math
    n, ws, hs, ax, ay = g["n"], g["ws"], g["hs"], g["ax"], g["ay"]
    s, k = wrap / 100.0, WIDE_CURVE

    def squeeze(t, ext):
        # t：-1..1（輸出位置）→ 來源位置 -ext..ext；中央斜率 1（不變形），邊緣壓縮
        t = max(-1.0, min(1.0, t))
        m = min(WIDE_CENTER, ext)                    # 中央斜率（不能超過整體平均）
        return m * t + (ext - m) * math.copysign(abs(t) ** k, t)

    coords = [(i + 0.5) / n * 2 - 1 for i in range(n)]
    chord = [math.sqrt(max(0.0, 1 - c * c)) for c in coords]   # 該列/該行在圓內的半長
    xs, ys = [], []
    for j in range(n):
        v = coords[j]
        du = 1 - s * (1 - max(chord[j], WIDE_MIN_CHORD)) if ax > 1.0001 else 1.0
        for i in range(n):
            u = coords[i]
            if ax > 1.0001:
                x = squeeze(u / du if du > 1e-6 else math.copysign(1, u), ax) / ax
            else:
                x = u
            if ay > 1.0001:
                dv = 1 - s * (1 - max(chord[i], WIDE_MIN_CHORD))
                y = squeeze(v / dv if dv > 1e-6 else math.copysign(1, v), ay) / ay
            else:
                y = v
            xs.append(min(ws - 1, max(0, int((x * 0.5 + 0.5) * ws))))
            ys.append(min(hs - 1, max(0, int((y * 0.5 + 0.5) * hs))))
    _write_pgm16(xpath, n, n, xs)
    _write_pgm16(ypath, n, n, ys)


def build_filter(a):
    S = a.size
    g = getattr(a, "_wide", None)
    if g:
        # 全景：取較寬的範圍 → 縮到中間尺寸 → 用對照表擠成正方形（2 倍解析度）
        crop = (f"crop={g['cw']}:{g['ch']}:{g['cx']}:{g['cy']},"
                f"scale={g['ws']}:{g['hs']}:flags=lanczos,setsar=1,format=rgb24[src];"
                f"[2:v]format=gray16le[xm];[3:v]format=gray16le[ym];"
                f"[src][xm][ym]remap")
    else:
        crop = (f"crop=w='min(iw,ih)/{a.zoom}':h='min(iw,ih)/{a.zoom}'"
                f":x='(iw-ow)/2*(1+({a.offset_x}))':y='(ih-oh)/2*(1+({a.offset_y}))'")
    if a.fisheye > 0:
        # 魚眼：把一般畫面（視角 F 度）重新投影成等距魚眼（同樣 F 度）
        #   中心會被放大（150° 時約 2.8 倍），所以先保留高解析度（最多 1080）再投影到 S×S
        F = a.fisheye
        size = (f"scale='min(iw,1080)':'min(ih,1080)':flags=lanczos,setsar=1,"
                f"v360=input=flat:output=fisheye:ih_fov={F}:iv_fov={F}:h_fov={F}:v_fov={F}"
                f":w={S}:h={S}:interp=lanczos")
    else:
        size = f"scale={S}:{S}:flags=lanczos,setsar=1"
    head = (f"[0:v]setpts=PTS/{a.speed},fps={a.fps},{crop},"
            f"{size},format=rgba,premultiply=inplace=1[v];")
    if a.format == "avi":
        f = head + "[v][1:v]overlay=0:0:shortest=1,format=yuvj420p[out]"
        if a._audio:
            audio_idx = getattr(a, "_audio_idx", 0)
            chain = atempo_chain(a.speed) + [
                f"aresample={a.audio_rate}",
                "aformat=sample_fmts=s16:channel_layouts=mono"]
            f += f";[{audio_idx}:a:0]" + ",".join(chain) + "[aout]"
        return f
    dither = "bayer:bayer_scale=4" if a.dither == "bayer" else a.dither
    return (
        head +
        f"[v][1:v]overlay=0:0:shortest=1,format=rgb24,split[a][b];"
        f"[a]palettegen=max_colors={a.colors}:stats_mode=full[p];"
        f"[b][p]paletteuse=dither={dither}:diff_mode=rectangle[out]"
    )


def _output_path(src, audio_src, a, job_count, audio_dir_preferred=False):
    ext = "." + a.format
    if a.output and job_count == 1:
        return a.output
    if audio_src:
        base_dir = os.path.dirname(audio_src if audio_dir_preferred else src)
        v_stem = os.path.splitext(os.path.basename(src))[0]
        a_stem = os.path.splitext(os.path.basename(audio_src))[0]
        stem = v_stem if v_stem.lower() == a_stem.lower() else f"{v_stem}_{a_stem}"
        return os.path.join(base_dir, stem + ext)
    out = os.path.splitext(src)[0] + ext
    if os.path.abspath(out) == os.path.abspath(src):
        out = os.path.splitext(src)[0] + "_round" + ext
    return out


def convert(ffmpeg, src, a, mask_png, audio_src=None, job_count=1, audio_dir_preferred=False):
    out = _output_path(src, audio_src, a, job_count, audio_dir_preferred)
    is_img = is_image_file(src)
    is_gif = is_gif_file(src)
    has_ext_audio = bool(audio_src) and a.format == "avi" and not a.no_audio
    label = (f"{os.path.basename(src)} ＋ {os.path.basename(audio_src)}"
             if has_ext_audio else os.path.basename(src))

    if a.start:
        dur_target = audio_src if has_ext_audio else (None if is_img else src)
        if dur_target:
            dur = probe_duration(ffmpeg, dur_target)
            if dur is not None and a.start >= dur:
                kind = "音樂" if has_ext_audio else "影片"
                print(f"\n▶ {label}")
                print(f"  ✗ 起始時間 {a.start:g} 秒超過{kind}長度（{dur:.1f} 秒），略過")
                return False

    eff_duration = a.duration
    static_note = ""
    if is_img and not has_ext_audio and eff_duration <= 0:
        eff_duration = STATIC_DEFAULT_S
        static_note = f"  （靜態圖片沒有音樂也沒有指定長度，預設產生 {eff_duration:g} 秒）"

    cmd = [ffmpeg, "-hide_banner", "-loglevel", "error", "-stats", "-y"]
    if is_img:
        cmd += ["-loop", "1"]
        if not has_ext_audio:
            cmd += ["-t", str(eff_duration)]
        cmd += ["-i", src]
    elif has_ext_audio:
        # GIF 或影片搭配外部音樂時，畫面循環播放直到音樂結束
        cmd += ["-stream_loop", "-1", "-i", src]
    else:
        if a.start:
            cmd += ["-ss", str(a.start)]
        if eff_duration:
            cmd += ["-t", str(eff_duration)]
        cmd += ["-i", src]

    cmd += ["-loop", "1", "-i", mask_png]

    # 全景模式：依這支畫面的長寬比產生對照表
    a._wide = None
    wide_note = ""
    if a.wide > 0:
        sz = probe_size(ffmpeg, src)
        if not sz:
            wide_note = "  （讀不到畫面尺寸，這支改用一般取景：只取中央）"
        else:
            side = "寬度" if sz[0] >= sz[1] else "高度"
            a._wide = wide_geometry(sz[0], sz[1], a)
            if a._wide:
                xmap = os.path.join(os.path.dirname(mask_png), "xmap.pgm")
                ymap = os.path.join(os.path.dirname(mask_png), "ymap.pgm")
                write_wide_maps(a._wide, a.wrap, xmap, ymap)
                cmd += ["-i", xmap, "-i", ymap]
                wide_note = f"  全景：顯示畫面{side}的 {min(a.wide, 100):.0f}%（一般取景是 {base_percent(*sz):.0f}%）"
            elif base_percent(*sz) <= 98:
                wide_note = (f"  （--wide {a.wide:g} 沒有比一般取景的 {base_percent(*sz):.0f}% 大，"
                             "這支用一般取景：只取中央）")
    a._wide_note = wide_note

    if has_ext_audio:
        a._audio = True
        a._audio_idx = 4 if a._wide else 2
        if a.start:
            cmd += ["-ss", str(a.start)]
        if eff_duration:
            cmd += ["-t", str(eff_duration)]
        cmd += ["-i", audio_src]
    else:
        a._audio = (a.format == "avi" and not a.no_audio
                    and not is_img and not is_gif and has_audio(ffmpeg, src))
        a._audio_idx = 0

    cmd += ["-filter_complex", build_filter(a), "-map", "[out]"]
    if a.format == "avi":
        cmd += ["-c:v", "mjpeg", "-q:v", str(a.quality)]
        if a._audio:
            cmd += ["-map", "[aout]", "-c:a", "pcm_s16le", "-shortest"]
        else:
            cmd += ["-an"]
        cmd += ["-f", "avi", out]
    else:
        cmd += ["-loop", "0", out]

    print(f"\n▶ {label}  →  {os.path.basename(out)}")
    if static_note:
        print(static_note)
    if a._wide_note:
        print(a._wide_note)
    r = subprocess.run(cmd)
    if r.returncode != 0 or not os.path.exists(out):
        print("  ✗ 轉檔失敗（請看上面 ffmpeg 的錯誤訊息）")
        return False

    mb = os.path.getsize(out) / 1024 / 1024
    print(f"  ✓ 完成：{out}")
    if a.format == "avi":
        st = avi_stats(out)
        if st and st["frames"]:
            rate = mb / st["seconds"] if st["seconds"] else 0
            avg_kb = mb * 1024 / st["frames"]
            print(f"    {a.size}×{a.size}  {st['frames']} 幀  {st['seconds']:.2f} 秒  "
                  f"{st['fps']:.2f} fps  {mb:.2f} MB（{rate:.2f} MB/秒，平均每幀 {avg_kb:.0f} KB）")
            print(f"    聲音：{'PCM 單聲道 %d Hz' % a.audio_rate if a._audio else '無'}")
            if rate > AVI_MAX_MBPS:
                print(f"  ⚠ 資料量 {rate:.2f} MB/秒偏高，裝置可能跟不上。"
                      "可以提高 --quality 數字（畫質降低、檔案變小）或降低 --fps")
            if avg_kb > AVI_MAX_FRAME_KB * 0.7:
                print(f"  ⚠ 每幀平均 {avg_kb:.0f} KB，接近裝置上限 {AVI_MAX_FRAME_KB} KB，"
                      "過大的幀會被跳過，請提高 --quality 數字")
        return True
    st = gif_stats(out)
    if st:
        fps = st["frames"] / st["seconds"] if st["seconds"] > 0 else 0
        print(f"    {st['w']}×{st['h']}  {st['frames']} 幀  {st['seconds']:.2f} 秒  "
              f"約 {fps:.1f} fps  {mb:.2f} MB")
        if st["seconds"] > DEVICE_SLIDE_S:
            print(f"  ⚠ 超過 {DEVICE_SLIDE_S:.0f} 秒：裝置在循環 / 隨機模式只播前 {DEVICE_SLIDE_S:.0f} 秒就換下一個"
                  "（單一播放模式不受影響）")
    if mb > DEVICE_MAX_MB:
        print(f"  ⚠ 檔案 {mb:.1f} MB 超過約 {DEVICE_MAX_MB:.0f} MB，裝置可能無法載入。"
              "可以縮短長度 (-t)、降低 fps (--fps 15)、或減少顏色 (--colors 64)")
    return True


def _ask_float(prompt, default, lo, hi):
    while True:
        try:
            t = input(prompt).strip().lstrip("﻿").strip()
        except EOFError:                   # 不是互動式執行（輸入被導向且已讀完）→ 用預設值
            print()
            return default
        if not t:
            return default
        try:
            v = float(t)
            if lo <= v <= hi:
                return v
        except ValueError:
            pass
        print(f"  請輸入 {lo:g}–{hi:g} 的數字，或直接按 Enter 用預設值")


def _ask_file(prompt, allow_empty=False, check=None):
    while True:
        try:
            raw = input(prompt)
        except EOFError:
            print()
            return None
        path = _clean_path(raw)
        if not path:
            if allow_empty:
                return None
            print("  請輸入檔案路徑，或把檔案拖進這個視窗再按 Enter")
            continue
        if not os.path.isfile(path):
            print(f"  找不到檔案：{path}")
            continue
        if check:
            err = check(path)
            if err:
                print(f"  {err}")
                continue
        return path


def resolve_jobs(ffmpeg, a, p):
    """將輸入檔整理成 [(visual_path, audio_path_or_None), ...]，並回傳 (jobs, audio_dir_preferred)"""
    if a.format == "gif":
        if a.audio:
            p.error("GIF 格式不支援聲音，請改用 --format avi（或拖到「拖曳影片到這裡（MJPEG影片）.bat」）")
        audio_only = [f for f in a.inputs if is_audio_file(ffmpeg, f)]
        if audio_only:
            print("GIF 動畫不支援聲音。要把 GIF / 圖片和音樂整合成影片，請拖到「拖曳影片到這裡（MJPEG影片）.bat」"
                  "（或加上 --format avi）。")
            return None, False
        return [(f, None) for f in a.inputs], False

    visuals, audios = [], []
    for f in a.inputs:
        if is_audio_file(ffmpeg, f):
            audios.append(f)
        else:
            visuals.append(f)

    if a.audio:
        if a.no_audio:
            p.error("同時指定了 --audio 與 --no-audio")
        if not os.path.isfile(a.audio):
            print(f"找不到音樂檔：{a.audio}")
            return None, False
        if not has_audio(ffmpeg, a.audio):
            print(f"檔案裡沒有音軌：{a.audio}")
            return None, False
        if audios:
            print("已用 --audio 指定音樂檔，請不要同時在輸入檔裡再放其他音樂檔。")
            return None, False
        if not visuals:
            if a.ask:
                v = _ask_file("畫面檔（把 GIF / 圖片 / 影片拖進這個視窗再按 Enter）：",
                              allow_empty=False,
                              check=lambda x: "這是純音樂檔，請選 GIF、圖片或影片" if is_audio_file(ffmpeg, x) else None)
                if not v:
                    return None, False
                visuals = [v]
            else:
                print("沒有收到畫面檔（GIF、圖片或影片）。")
                return None, False
        return [(v, a.audio) for v in visuals], False

    if not audios:
        return [(v, None) for v in visuals], False

    if a.no_audio:
        p.error("同時提供了音樂檔與 --no-audio")

    if not visuals:
        if a.ask:
            print(f"收到 {len(audios)} 個音樂檔，還需要一個畫面檔（GIF、圖片或影片）。")
            v = _ask_file("畫面檔（把 GIF / 圖片拖進這個視窗再按 Enter）：",
                          allow_empty=False,
                          check=lambda x: "這是純音樂檔，請選 GIF、圖片或影片" if is_audio_file(ffmpeg, x) else None)
            if not v:
                return None, False
            return [(v, au) for au in audios], True
        print("只收到音樂檔，請同時提供 GIF、圖片或影片檔"
              "（在檔案總管裡把 GIF/圖片 和音樂一起選取後拖到批次檔上）。")
        return None, False

    if len(audios) == 1:
        return [(v, audios[0]) for v in visuals], False
    if len(visuals) == 1:
        return [(visuals[0], au) for au in audios], True

    print(f"一次收到 {len(visuals)} 個畫面檔和 {len(audios)} 個音樂檔，不知道怎麼配對。\n"
          "請用「1 個畫面 + 1 或多個音樂」或「多個畫面 + 1 個音樂」。")
    return None, False


def ask_options(a, ffmpeg, jobs):
    print("── 設定（直接按 Enter = 使用括號裡的預設值）──")
    first_visual, first_audio = jobs[0]

    # AVI 模式下，若輸入是 GIF / 圖片（或沒有聲音的影片）且尚未指定音樂，讓使用者選擇要不要加配樂
    if (a.format == "avi" and not a.no_audio and not first_audio
            and (is_image_file(first_visual) or is_gif_file(first_visual)
                 or not has_audio(ffmpeg, first_visual))):
        au = _ask_file("配樂檔（把音樂檔拖進這個視窗再按 Enter；直接按 Enter = 不要聲音）：",
                       allow_empty=True,
                       check=lambda x: None if has_audio(ffmpeg, x) else "這個檔案裡沒有音軌，請選音樂檔")
        if au:
            jobs[:] = [(v, au) for v, _ in jobs]
            first_audio = au

    has_ext_audio = bool(first_audio) and a.format == "avi" and not a.no_audio
    if has_ext_audio:
        if len(jobs) == 1:
            print(f"合成：{os.path.basename(first_visual)} ＋ {os.path.basename(first_audio)}")
        else:
            print(f"共 {len(jobs)} 組畫面＋音樂合成")

    # 全景：先看第一個畫面的尺寸，用「顯示寬度的百分之幾」來問
    sz = probe_size(ffmpeg, first_visual) if os.path.isfile(first_visual) else None
    if sz and base_percent(*sz) <= 98:
        side = "寬度" if sz[0] >= sz[1] else "高度"
        base = base_percent(*sz)
        cur = max(a.wide, base)
        print(f"這個畫面是 {sz[0]}×{sz[1]}。圓形螢幕只取中間的正方形時，只看得到畫面{side}的 {base:.0f}%。")
        a.wide = _ask_float(f"要顯示{side}的百分之幾？{base:.0f} = 只取中間（原本的做法），"
                            f"100 = 整個{side}都擠進圓裡（{cur:.0f}）：", cur, 0, 100)
        if a.wide <= base + 0.5:
            a.wide = 0                     # 維持原本的做法（不用全景）
        elif len(jobs) > 1:
            print("  （有多個檔案時，每支都用這個百分比，依各自的長寬比換算）")
    a.fisheye  = _ask_float(f"魚眼角度 0=不用，建議 80–150（{a.fisheye:g}）：", a.fisheye, 0, 170)
    if has_ext_audio:
        a.start    = _ask_float(f"音樂從第幾秒開始（{a.start:g}）：", a.start, 0, 1e9)
        a.duration = _ask_float(f"取幾秒，0 = 到音樂結尾（{a.duration:g}）：", a.duration, 0, 1e9)
    elif is_image_file(first_visual):
        default_dur = a.duration if a.duration > 0 else STATIC_DEFAULT_S
        a.duration = _ask_float(f"靜態圖片要產生幾秒（{default_dur:g}）：", default_dur, 0.1, 1e9)
    else:
        a.start    = _ask_float(f"從第幾秒開始（{a.start:g}）：", a.start, 0, 1e9)
        a.duration = _ask_float(f"取幾秒，0 = 到結尾（{a.duration:g}）：", a.duration, 0, 1e9)
    a.zoom     = _ask_float(f"取景放大，1 = 不放大（{a.zoom:g}）：", a.zoom, 1, 10)


def main():
    # 輸出被導向檔案或管線時，主控台編碼（例如 cp950）可能印不出「▶ ✓」等符號 → 改成印不出就用 ? 代替
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(errors="replace")
        except Exception:
            pass
    p = argparse.ArgumentParser(
        description="影片 / GIF / 圖片 → 360×360 圓形 GIF / MJPEG AVI（ESP32-S3-Touch-LCD-1.85）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    p.add_argument("inputs", nargs="*", help="影片、GIF 或圖片檔（AVI 模式也可連同音樂檔一起拖進來）")
    p.add_argument("-f", "--format", default="gif", choices=["gif", "avi"],
                   help="gif = 動畫（短片，可放內建 Flash）；avi = MJPEG 全彩影片（長片，放 SD 卡）")
    p.add_argument("-o", "--output", help="輸出檔名（只有一個輸出時有效；預設與原檔同名）")
    p.add_argument("-a", "--audio",
                   help="只對 AVI：外掛音樂檔，可把 GIF、圖片或影片與音樂整合成有聲影片")
    p.add_argument("-q", "--quality", type=int, default=5,
                   help="AVI 的 JPEG 品質 2–31（數字越小畫質越好、檔案越大）")
    p.add_argument("--no-audio", action="store_true", help="AVI 不要聲音")
    p.add_argument("--audio-rate", type=int, default=32000,
                   help="AVI 聲音取樣率 Hz（8000–48000；32000 對小喇叭已足夠）")
    p.add_argument("-s", "--start", type=float, default=0, help="從第幾秒開始")
    p.add_argument("-t", "--duration", type=float, default=0, help="取幾秒（0 = 到結尾）")
    p.add_argument("--fps", type=float, default=25,
                   help="幀率；GIF 以 1/100 秒為單位，20 / 25 / 33 / 50 最準")
    p.add_argument("--speed", type=float, default=1.0, help="播放速度倍率（2 = 兩倍速）")
    p.add_argument("--zoom", type=float, default=1.0, help="取景放大（>1 裁得更緊）")
    p.add_argument("--fisheye", type=float, default=0,
                   help="魚眼效果的鏡頭視角（度）：0 = 不用；80 輕微、120 明顯、160 很誇張（上限 170）")
    p.add_argument("--wide", type=float, default=0,
                   help="全景：要顯示影片寬度的百分之幾（直式影片是高度）。"
                        "不指定時只取中央的正方形，16:9 影片等於只顯示寬度的 56%%（4:3 是 75%%）；"
                        "100 = 整個寬度都擠進圓裡（中央幾乎不變形、兩側壓縮）；"
                        "例如 78 = 介於中間。數字沒有比原本的比例大就等於不用")
    p.add_argument("--wrap", type=float, default=50,
                   help="全景時，圓形上下兩端要不要也多收一些兩側畫面 0–100"
                        "（0 = 不收，越大越像貼在球面上；一般用預設值即可）")
    p.add_argument("--ask", action="store_true", help="執行時逐項詢問設定（拖曳用的 .bat 會加這個）")
    p.add_argument("--offset-x", type=float, default=0.0,
                   help="取景水平位移：-1 = 最左，0 = 置中，1 = 最右")
    p.add_argument("--offset-y", type=float, default=0.0,
                   help="取景垂直位移：-1 = 最上，0 = 置中，1 = 最下")
    p.add_argument("--colors", type=int, default=256, help="顏色數 2–256（越少檔案越小）")
    p.add_argument("--dither", default="bayer",
                   choices=["bayer", "sierra2_4a", "floyd_steinberg", "none"],
                   help="抖色方式（bayer 檔案較小、動畫不閃爍）")
    p.add_argument("--size", type=int, default=SCREEN, help="輸出邊長（裝置用 360）")
    a = p.parse_args()

    if not a.inputs:
        # 沒有給檔案：多半是直接按兩下批次檔，而不是把檔案拖上去
        print("沒有收到檔案。\n"
              "\n"
              "用法：在檔案總管選好檔案，用滑鼠拖到批次檔的圖示上再放開。\n"
              "  拖曳影片到這裡.bat              → 轉成 GIF 動畫（沒有聲音，適合 10 秒以內的短片）\n"
              "  拖曳影片到這裡（MJPEG影片）.bat → 轉成 AVI 影片（有聲音，長度不限，放 SD 卡播放）\n"
              "                                    也可以把「GIF 或圖片 + 音樂檔」一起選取拖上去合成影片！\n"
              "\n"
              "轉好的檔案會放在原檔案旁邊，副檔名是 .gif 或 .avi。\n"
              "詳細說明見同資料夾的 README.md；全部參數請執行：python video2gif.py --help")
        return 2

    ffmpeg = find_ffmpeg()
    if not ffmpeg:
        print("找不到 ffmpeg。請擇一安裝：\n"
              "  pip install imageio-ffmpeg\n"
              "  winget install Gyan.FFmpeg   （裝完要重開終端機）")
        return 2

    missing = [f for f in a.inputs if not os.path.isfile(f)]
    if missing:
        for f in missing:
            print(f"找不到檔案：{f}")
        return 2

    jobs, audio_dir_preferred = resolve_jobs(ffmpeg, a, p)
    if not jobs:
        return 2

    if a.ask:
        ask_options(a, ffmpeg, jobs)

    if a.zoom < 1.0:
        p.error("--zoom 不能小於 1")
    if not (-1.0 <= a.offset_x <= 1.0 and -1.0 <= a.offset_y <= 1.0):
        p.error("--offset-x / --offset-y 要在 -1 到 1 之間")
    if not (2 <= a.colors <= 256):
        p.error("--colors 要在 2 到 256 之間")
    if not (2 <= a.quality <= 31):
        p.error("--quality 要在 2 到 31 之間")
    if not (8000 <= a.audio_rate <= 48000):
        p.error("--audio-rate 要在 8000 到 48000 之間")
    if not (0 <= a.fisheye <= 170):
        p.error("--fisheye 要在 0 到 170 之間（0 = 不用）")
    if not (0 <= a.wide <= 100 and 0 <= a.wrap <= 100):
        p.error("--wide / --wrap 要在 0 到 100 之間")
    if a.fps <= 0 or a.speed <= 0:
        p.error("--fps / --speed 要大於 0")
    if a.fps > DEVICE_FPS_HINT:
        print(f"⚠ {a.fps:g} fps 偏高：裝置解碼 360×360 需要時間，可能跟不上而變慢")

    with tempfile.TemporaryDirectory() as tmp:
        mask = os.path.join(tmp, "mask.png")
        write_mask_png(mask, a.size)
        ok = sum(
            convert(ffmpeg, v, a, mask, audio_src=au,
                    job_count=len(jobs), audio_dir_preferred=audio_dir_preferred)
            for v, au in jobs
        )

    print(f"\n完成 {ok}/{len(jobs)} 個。複製到裝置：把檔案放到 SD 卡根目錄"
          "（或長按 BOOT 3 秒進入 USB 隨身碟模式傳檔）。")
    return 0 if ok == len(jobs) else 1


if __name__ == "__main__":
    sys.exit(main())
