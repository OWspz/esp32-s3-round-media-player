// =============================================================================
// list_font.h — 播放清單顯示檔名用的點陣字型（內建在韌體裡）
//
//   字型檔 fonts/list_font.bin 由 tools/make_list_font.py 產生（Noto Sans TC，OFL 授權），
//   platformio.ini 的 board_build.embed_files 把它原封不動放進韌體（在 flash 裡，不佔 RAM）。
//   格式見 make_list_font.py。資料不一定對齊 4 bytes，所以一律逐 byte 讀。
//
//   畫法：寫進「提示點陣」（每像素 1 byte，bit7 = 底色範圍，低 4 位 = 白色濃度），
//   和播放模式提示、時間膠囊用同一套疊圖程式。
// =============================================================================
#pragma once
#include <Arduino.h>

extern const uint8_t k_list_font_bin[] asm("_binary_fonts_list_font_bin_start");

struct ListFont {
    const uint8_t *base = nullptr;
    uint16_t px = 0, n = 0, asc = 0, line_h = 0;
    const uint8_t *codes = nullptr;   // n × u16
    const uint8_t *offs  = nullptr;   // n × u32
};
static ListFont g_lfont;

static inline uint16_t lf_rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t lf_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool lfont_init() {
    const uint8_t *b = k_list_font_bin;
    if (memcmp(b, "LFN1", 4) != 0) return false;
    g_lfont.base   = b;
    g_lfont.px     = lf_rd16(b + 4);
    g_lfont.n      = lf_rd16(b + 6);
    g_lfont.asc    = lf_rd16(b + 8);
    g_lfont.line_h = lf_rd16(b + 10);
    g_lfont.codes  = b + 16;
    g_lfont.offs   = b + 16 + (uint32_t)g_lfont.n * 2;
    return true;
}

// 找字；沒有這個字回傳 nullptr
static const uint8_t *lfont_glyph(uint32_t cp) {
    if (!g_lfont.base || cp > 0xFFFF) return nullptr;
    int lo = 0, hi = (int)g_lfont.n - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) >> 1;
        const uint16_t c = lf_rd16(g_lfont.codes + mid * 2);
        if (c == cp) return g_lfont.base + lf_rd32(g_lfont.offs + mid * 4);
        if (c < cp) lo = mid + 1; else hi = mid - 1;
    }
    return nullptr;
}

// 字型沒有的字換成相近的字；真的沒有就用「?」
static const uint8_t *lfont_glyph_or_alt(uint32_t cp) {
    const uint8_t *g = lfont_glyph(cp);
    if (g) return g;
    if (cp == 0x29F8 || cp == 0x2215) return lfont_glyph('/');   // ⧸（下載工具用來代替檔名裡的 /）
    if (cp == 0x29F9) return lfont_glyph('\\');
    return lfont_glyph('?');
}

// 讀一個 UTF-8 字元；字串結束回傳 0
static uint32_t utf8_next(const char *&s) {
    const uint8_t c = (uint8_t)*s;
    if (!c) return 0;
    s++;
    if (c < 0x80) return c;
    int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    uint32_t cp = c & (0x3F >> n);
    while (n-- > 0 && ((uint8_t)*s & 0xC0) == 0x80) cp = (cp << 6) | ((uint8_t)*s++ & 0x3F);
    return cp;
}

static int lfont_adv(uint32_t cp) {
    const uint8_t *g = lfont_glyph_or_alt(cp);
    return g ? g[0] : 0;
}

// 字串寬度（像素）；len < 0 = 整個字串
static int lfont_width(const char *s, int len = -1) {
    int w = 0;
    const char *end = len < 0 ? nullptr : s + len;
    while (*s && (!end || s < end)) w += lfont_adv(utf8_next(s));
    return w;
}

// 畫一個字到提示點陣 map（寬 mw、高 mh）：x = 筆的位置、by = 基線；只畫在底色範圍內
static void lfont_draw_glyph(uint8_t *map, int mw, int mh, int x, int by, const uint8_t *g, int bright = 15) {
    if (!g) return;
    const int ox = (int8_t)g[1], oy = (int8_t)g[2], w = g[3], h = g[4];
    const uint8_t *bits = g + 5;
    for (int yy = 0; yy < h; yy++) {
        const int ty = by + oy + yy;
        if (ty < 0 || ty >= mh) continue;
        for (int xx = 0; xx < w; xx++) {
            const int tx = x + ox + xx;
            if (tx < 0 || tx >= mw) continue;
            const int i = yy * w + xx;
            const uint8_t q = (bits[i >> 2] >> ((i & 3) * 2)) & 3;
            if (!q) continue;
            uint8_t &d = map[ty * mw + tx];
            const uint8_t v = (uint8_t)(q * bright / 3);   // 0–3 → 0–bright
            if ((d & 0x80) && v > (d & 15)) d = 0x80 | v;
        }
    }
}

// 把字串置中畫在 cx；超過 max_w 就截斷並加「…」。回傳實際畫的寬度
//   bright = 白色濃度上限 0–15
static int lfont_draw_centered(uint8_t *map, int mw, int mh, int cx, int by, const char *s, int len, int max_w,
                               int bright = 15) {
    const char *end = s + len;
    int w = lfont_width(s, len);
    const char *stop = end;
    bool cut = false;
    if (w > max_w) {
        const int ell = lfont_adv(0x2026);
        int acc = 0;
        const char *p = s;
        stop = s;
        while (p < end) {
            const char *q = p;
            const int a = lfont_adv(utf8_next(q));
            if (acc + a + ell > max_w) break;
            acc += a; p = q; stop = p;
        }
        w = acc + ell;
        cut = true;
    }
    int x = cx - w / 2;
    for (const char *p = s; p < stop; ) {
        const uint8_t *g = lfont_glyph_or_alt(utf8_next(p));
        lfont_draw_glyph(map, mw, mh, x, by, g, bright);
        if (g) x += g[0];
    }
    if (cut) lfont_draw_glyph(map, mw, mh, x, by, lfont_glyph(0x2026), bright);
    return w;
}
