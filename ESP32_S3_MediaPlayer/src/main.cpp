// =============================================================================
//  main.cpp — GIF 動畫 + MJPEG 影片播放器
//  Waveshare ESP32-S3-Touch-LCD-1.85
//  支援 GIF（含動畫，超過 360×360 自動等比縮小置中）與 MJPEG AVI 影片（邊讀邊播）
//
//  儲存：優先使用 SD 卡（/sd）；沒插卡時改用內建 Flash FAT 分區（/ffat）
//        長按 BOOT 3 秒進入 USB 隨身碟模式傳檔（有 SD 卡時傳到 SD 卡）
// =============================================================================
#include <Arduino.h>
#include <Wire.h>
#include <FFat.h>
#include "hal_config.h"
#include "display_driver.h"
#include "sd_card.h"
#include "usb_msc.h"
#include "gyro_driver.h"
#include "avi_stream.h"
#include "audio_out.h"
#include "mode_overlay.h"
#include "touch_input.h"
#include "sd_update.h"
#include <AnimatedGIF.h>
#include <JPEGDEC.h>
#include <new>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <esp_core_dump.h>           // 當機紀錄（見 crash_record_boot）
#include <soc/soc_memory_layout.h>   // esp_ptr_external_ram()

// =============================================================================
// 按鈕：GPIO 0（BOOT / 電池供電控制按鈕），按下 = LOW，內建 pull-up
// GPIO 6：播放模式切換按鈕，短按循環切換 循環→單一→隨機
// =============================================================================
#define BTN_PIN  0
#define BTN2_PIN 6

static bool btn_pressed() {
    if (digitalRead(BTN_PIN) != LOW) return false;
    delay(40);                          // 防抖
    return digitalRead(BTN_PIN) == LOW;
}

// 等待按鈕鬆開，避免連續觸發
static void btn_wait_release() {
    while (digitalRead(BTN_PIN) == LOW) delay(10);
    delay(20);
}

// =============================================================================
// 播放模式
// =============================================================================
enum PlayMode { MODE_LOOP = 0, MODE_SINGLE, MODE_RANDOM };
static PlayMode g_play_mode = MODE_LOOP;
static const char *k_mode_names[] = { "依序播放", "單一重複", "隨機播放" };

// =============================================================================
// 模式提示：畫面中下方的深色膠囊，左邊圖示、右邊中文字（顯示 2 秒）
//   點陣資料由 tools/make_mode_overlay.py 產生（src/mode_overlay.h）。
//   提示的位置定義在「轉正後的畫面」上，所以會跟著影片一起依陀螺儀轉正，
//   不管板子怎麼拿，字都是正的（舊版畫在螢幕實體底部，板子一轉就跑到側邊）。
// =============================================================================
#define MODE_NOTIF_MS 2000
static uint32_t  g_notif_until = 0;
static int       g_notif_idx   = 0;            // 要顯示哪一個提示（k_mode_ovl 的索引）
#define NOTIF_AUTOROT_ON  3                     // 提示索引：0–2 = 播放模式，3 / 4 = 自動旋轉開 / 關，5 = 回到原點
#define NOTIF_AUTOROT_OFF 4

// 自動旋轉：開 = 畫面依陀螺儀/重力方向轉正；關 = 固定在關閉當下的方向
//   用模式按鈕（GPIO6）長按切換，設定存在 NVS，重開機後還在
#define BTN2_LONG_MS 800
static volatile bool  g_auto_rotate = true;
static volatile float g_lock_angle  = 0.0f;    // 固定方向時使用的角度（弧度，與 gyro_get_angle 同一個基準）

// 膠囊範圍內：影片調暗到 1/4，再依濃度疊上白色（像素是螢幕用的位元組順序）
static inline uint16_t ovl_blend(uint16_t be, uint8_t v) {
    uint16_t p = (uint16_t)((be >> 8) | (be << 8));
    uint32_t r = (p >> 11) >> 2, g = ((p >> 5) & 63) >> 2, b = (p & 31) >> 2;
    const uint32_t a = (v & 15) * 17;          // 0..255（a/15 ≈ a*17/256，用乘法代替除法）
    if (a) {
        r += ((31 - r) * a + 128) >> 8;
        g += ((63 - g) * a + 128) >> 8;
        b += ((31 - b) * a + 128) >> 8;
    }
    p = (uint16_t)((r << 11) | (g << 5) | b);
    return (uint16_t)((p >> 8) | (p << 8));
}

// 把提示疊到已經旋轉好的一段畫面上 — 只處理落在 [y0, y0+h) 的列
//   chunk 指向螢幕第 y0 列；cs / sn 與 rotate_rows 用的是同一組（同樣的反向映射）
static void draw_mode_overlay_rows(uint16_t *chunk, int y0, int h,
                                   float cs, float sn, int mode) {
    const int   W  = SCREEN_WIDTH, H = SCREEN_HEIGHT;
    const float cx = W * 0.5f, cy = H * 0.5f;
    const uint8_t *map = k_mode_ovl[mode];

    // 膠囊中心（轉正後的畫面座標，相對螢幕中心）→ 轉到螢幕實體座標，取外接範圍
    const float ox = MODE_OVL_X0 + MODE_OVL_W * 0.5f - cx;
    const float oy = MODE_OVL_Y0 + MODE_OVL_H * 0.5f - cy;
    const float px = cs * ox + sn * oy, py = -sn * ox + cs * oy;
    const int rad = (int)sqrtf(MODE_OVL_W * MODE_OVL_W * 0.25f + MODE_OVL_H * MODE_OVL_H * 0.25f) + 2;
    int ya = (int)(cy + py) - rad, yb = (int)(cy + py) + rad + 1;
    int xa = (int)(cx + px) - rad, xb = (int)(cx + px) + rad + 1;
    if (ya < y0) ya = y0;
    if (yb > y0 + h) yb = y0 + h;
    if (xa < 0) xa = 0;
    if (xb > W) xb = W;
    if (ya >= yb || xa >= xb) return;

    const int32_t csf = (int32_t)lroundf(cs * 65536.0f);
    const int32_t snf = (int32_t)lroundf(sn * 65536.0f);
    for (int y = ya; y < yb; y++) {
        // 這一列上，來源座標是 x 的一次函數：sx = sx0 + cs*x，sy = sy0 + sn*x。
        // 先解出「落在膠囊矩形內」的 x 區間，只處理那一段（外接方形有 3/4 是不相干的像素）
        const float dy  = (float)y - cy;
        const float sx0 = -cs * cx - sn * dy + cx + 0.5f;
        const float sy0 = -sn * cx + cs * dy + cy + 0.5f;
        float lo = (float)xa, hi = (float)xb;
        const float lim[2][3] = {
            { sx0, cs, (float)MODE_OVL_X0 }, { sy0, sn, (float)MODE_OVL_Y0 } };
        const float len[2] = { (float)MODE_OVL_W, (float)MODE_OVL_H };
        bool empty = false;
        for (int k = 0; k < 2; k++) {
            const float s0 = lim[k][0], c = lim[k][1], a0 = lim[k][2], a1 = a0 + len[k];
            if (fabsf(c) < 1e-4f) {
                if (s0 < a0 || s0 >= a1) empty = true;
            } else {
                float t0 = (a0 - s0) / c, t1 = (a1 - s0) / c;
                if (t0 > t1) { float t = t0; t0 = t1; t1 = t; }
                if (t0 - 1 > lo) lo = t0 - 1;          // 留 1 像素餘裕，下面仍會逐點檢查
                if (t1 + 1 < hi) hi = t1 + 1;
            }
        }
        if (empty || hi <= lo) continue;
        const int x0r = (int)lo, x1r = (int)hi + 1 > xb ? xb : (int)hi + 1;
        const float dx = (float)x0r - cx;
        int32_t sxf = (int32_t)lroundf((cs * dx - sn * dy + cx + 0.5f) * 65536.0f);
        int32_t syf = (int32_t)lroundf((sn * dx + cs * dy + cy + 0.5f) * 65536.0f);
        uint16_t *d = chunk + (uint32_t)(y - y0) * W + x0r;
        for (int n = x1r - x0r; n > 0; n--, d++) {
            const uint32_t ux = (uint32_t)((sxf >> 16) - MODE_OVL_X0);
            const uint32_t uy = (uint32_t)((syf >> 16) - MODE_OVL_Y0);
            if (ux < (uint32_t)MODE_OVL_W && uy < (uint32_t)MODE_OVL_H) {
                const uint8_t v = map[uy * MODE_OVL_W + ux];
                if (v & 0x80) *d = ovl_blend(*d, v);
            }
            sxf += csf;
            syf += snf;
        }
    }
}

// =============================================================================
// 音量：手指沿著畫面右側的圓弧上下滑動調整（觸控），並在那段圓弧上顯示音量條
//   ・「右側」指的是看到的畫面右邊：觸控晶片回報的是面板實體座標，這裡用目前畫面的
//     旋轉（g_view_cs / g_view_sn，與 rotate_rows 同一組）換算到畫面座標。
//   ・相對調整：音量跟著「滑過的角度」增減，手指剛碰到時不會跳到那個位置，
//     拿板子時不小心碰到邊緣也不會讓音量亂變。往上滑變大、往下滑變小。
//   ・只有起點落在右側靠邊的弧形區域才算，畫面中間不受影響。
//   ・放開手指時把音量存進 NVS，重開機後還在。
// =============================================================================
#define VOL_ARC_DEG     110.0f    // 音量條涵蓋的角度（右側正中上下各 55 度）；滑過這麼多 = 0 → 100
#define VOL_ARC_R0      150       // 音量條的內 / 外半徑（畫面座標，中心在 180,180）
#define VOL_ARC_R1      165
#define VOL_TOUCH_R_MIN 105.0f    // 觸碰起點離中心至少這麼遠才算
#define VOL_TOUCH_DEG   70.0f     // 觸碰起點要在右側正中的上下這麼多度以內
#define VOL_SHOW_MS     1500      // 放開後音量條還顯示多久

static volatile uint32_t g_vol_show_until = 0;
static volatile float    g_view_cs = 1.0f, g_view_sn = 0.0f;   // 目前畫面用的旋轉（flush_rotated 每幀更新）
static volatile uint32_t g_touch_downs = 0;                    // 診斷：偵測到幾次觸碰
static TaskHandle_t      g_touch_task_hdl = nullptr;           // 診斷：看觸控工作的堆疊餘量

// 音量條對照表（畫面座標裡的一塊矩形）：0 = 不在弧上；1–255 = 沿圓弧由下到上的位置
static uint8_t *g_vol_map = nullptr;
static int      g_vol_x0 = 0, g_vol_y0 = 0, g_vol_w = 0, g_vol_h = 0;

static void vol_map_init() {
    const float half = VOL_ARC_DEG * 0.5f * (float)M_PI / 180.0f;
    const float cx = SCREEN_WIDTH * 0.5f, cy = SCREEN_HEIGHT * 0.5f;
    g_vol_x0 = (int)(cx + VOL_ARC_R0 * cosf(half)) - 2;
    g_vol_w  = (int)(cx + VOL_ARC_R1) + 2 - g_vol_x0;
    if (g_vol_x0 + g_vol_w > SCREEN_WIDTH) g_vol_w = SCREEN_WIDTH - g_vol_x0;
    g_vol_y0 = (int)(cy - VOL_ARC_R1 * sinf(half)) - 2;
    g_vol_h  = (int)(2 * VOL_ARC_R1 * sinf(half)) + 5;
    g_vol_map = (uint8_t *)ps_malloc((size_t)g_vol_w * g_vol_h);
    if (!g_vol_map) return;
    for (int y = 0; y < g_vol_h; y++) {
        for (int x = 0; x < g_vol_w; x++) {
            const float dx = g_vol_x0 + x + 0.5f - cx, dy = g_vol_y0 + y + 0.5f - cy;
            const float r  = sqrtf(dx * dx + dy * dy);
            const float th = atan2f(-dy, dx);                    // 0 = 正右方，往上為正
            uint8_t v = 0;
            if (r >= VOL_ARC_R0 && r <= VOL_ARC_R1 && fabsf(th) <= half)
                v = (uint8_t)(1 + (int)((th + half) / (2 * half) * 254.0f));
            g_vol_map[y * g_vol_w + x] = v;
        }
    }
}

// 把音量條疊到已經旋轉好的一段畫面上（做法與 draw_mode_overlay_rows 相同）
//   填滿的部分 = 白色；還沒到的部分 = 把影片調暗（看得出軌道）
static void draw_volume_rows(uint16_t *chunk, int y0, int h, float cs, float sn, int vol) {
    if (!g_vol_map) return;
    const int   W  = SCREEN_WIDTH, H = SCREEN_HEIGHT;
    const int   OW = g_vol_w, OH = g_vol_h, X0 = g_vol_x0, Y0 = g_vol_y0;
    const float cx = W * 0.5f, cy = H * 0.5f;
    const int   thr = vol <= 0 ? 0 : 1 + vol * 254 / 100;

    const float ox = X0 + OW * 0.5f - cx, oy = Y0 + OH * 0.5f - cy;
    const float px = cs * ox + sn * oy, py = -sn * ox + cs * oy;
    const int rad = (int)sqrtf(OW * OW * 0.25f + OH * OH * 0.25f) + 2;
    int ya = (int)(cy + py) - rad, yb = (int)(cy + py) + rad + 1;
    int xa = (int)(cx + px) - rad, xb = (int)(cx + px) + rad + 1;
    if (ya < y0) ya = y0;
    if (yb > y0 + h) yb = y0 + h;
    if (xa < 0) xa = 0;
    if (xb > W) xb = W;
    if (ya >= yb || xa >= xb) return;

    const int32_t csf = (int32_t)lroundf(cs * 65536.0f);
    const int32_t snf = (int32_t)lroundf(sn * 65536.0f);
    for (int y = ya; y < yb; y++) {
        const float dy  = (float)y - cy;
        const float sx0 = -cs * cx - sn * dy + cx + 0.5f;
        const float sy0 = -sn * cx + cs * dy + cy + 0.5f;
        float lo = (float)xa, hi = (float)xb;
        bool empty = false;
        for (int k = 0; k < 2; k++) {
            const float s0 = k ? sy0 : sx0, c = k ? sn : cs;
            const float a0 = k ? (float)Y0 : (float)X0, a1 = a0 + (k ? (float)OH : (float)OW);
            if (fabsf(c) < 1e-4f) {
                if (s0 < a0 || s0 >= a1) empty = true;
            } else {
                float t0 = (a0 - s0) / c, t1 = (a1 - s0) / c;
                if (t0 > t1) { float t = t0; t0 = t1; t1 = t; }
                if (t0 - 1 > lo) lo = t0 - 1;
                if (t1 + 1 < hi) hi = t1 + 1;
            }
        }
        if (empty || hi <= lo) continue;
        const int x0r = (int)lo, x1r = (int)hi + 1 > xb ? xb : (int)hi + 1;
        const float dx = (float)x0r - cx;
        int32_t sxf = (int32_t)lroundf((cs * dx - sn * dy + cx + 0.5f) * 65536.0f);
        int32_t syf = (int32_t)lroundf((sn * dx + cs * dy + cy + 0.5f) * 65536.0f);
        uint16_t *d = chunk + (uint32_t)(y - y0) * W + x0r;
        for (int n = x1r - x0r; n > 0; n--, d++) {
            const uint32_t ux = (uint32_t)((sxf >> 16) - X0);
            const uint32_t uy = (uint32_t)((syf >> 16) - Y0);
            if (ux < (uint32_t)OW && uy < (uint32_t)OH) {
                const uint8_t v = g_vol_map[uy * OW + ux];
                if (v) *d = (v <= thr) ? (uint16_t)0xFFFF : ovl_blend(*d, 0x80);
            }
            sxf += csf;
            syf += snf;
        }
    }
}

static void volume_set(int v) {
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    g_volume_pct = v;
    g_vol_show_until = millis() + VOL_SHOW_MS;
}

static void volume_save() {
    Preferences p;
    if (p.begin("player", false)) { p.putInt("vol", g_volume_pct); p.end(); }
}

// 觸控工作：每 15ms 讀一次，處理右側圓弧的音量手勢
static void touch_task(void *) {
    bool  was_down = false, active = false;
    float last_th = 0, vol_f = 0;
    int   start_vol = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(15));
        TouchSample t;
        touch_read(t);
        if (t.down) {
            // 面板實體座標 → 看到的畫面座標（與 rotate_rows 的反向映射相同）
            const float cs = g_view_cs, sn = g_view_sn;
            const float dx = t.x - SCREEN_WIDTH * 0.5f, dy = t.y - SCREEN_HEIGHT * 0.5f;
            const float ix = cs * dx - sn * dy, iy = sn * dx + cs * dy;
            const float r  = sqrtf(ix * ix + iy * iy);
            const float th = atan2f(-iy, ix) * (180.0f / (float)M_PI);   // 0 = 畫面正右方，往上為正
            if (!was_down) {
                active    = (r >= VOL_TOUCH_R_MIN && fabsf(th) <= VOL_TOUCH_DEG);
                last_th   = th;
                vol_f     = (float)g_volume_pct;
                start_vol = g_volume_pct;
                g_touch_downs++;
                Serial.printf("[觸控] 按下：面板 (%d,%d) → 畫面 (%d,%d)，半徑 %d，角度 %d 度%s\n",
                              t.x, t.y, (int)(ix + 180), (int)(iy + 180), (int)r, (int)th,
                              active ? "  ← 音量區" : "");
                if (active) g_vol_show_until = millis() + VOL_SHOW_MS;
            } else if (active) {
                float d = th - last_th;
                if (d > 180) d -= 360;
                if (d < -180) d += 360;
                last_th = th;
                if (r > 60 && fabsf(d) < 40) {              // 太靠中心角度不穩；一次跳太多當作雜訊
                    vol_f += d * (100.0f / VOL_ARC_DEG);
                    if (vol_f < 0) vol_f = 0;
                    if (vol_f > 100) vol_f = 100;
                }
                volume_set((int)lroundf(vol_f));
            }
        } else if (was_down) {
            if (active) {
                Serial.printf("[觸控] 放開：音量 %d → %d\n", start_vol, (int)g_volume_pct);
                if (g_volume_pct != start_vol) volume_save();
            }
            active = false;
        }
        was_down = t.down;
    }
}

// 開機：讀回音量、準備音量條、啟動觸控
static void volume_touch_start() {
    Preferences p;
    if (p.begin("player", true)) { g_volume_pct = p.getInt("vol", 100); p.end(); }
    if (g_volume_pct < 0 || g_volume_pct > 100) g_volume_pct = 100;
    vol_map_init();
    // 注意：這裡不能再呼叫 ioExpander.resetTouch()（會讓已經初始化好的螢幕變全黑）。
    // 觸控晶片已在 setup() 開頭重置後設定過；萬一那時沒抓到，touch_read() 讀成功時會補設定。
    xTaskCreatePinnedToCore(touch_task, "touch", 4096, nullptr, 3, &g_touch_task_hdl, 1);
    Serial.printf("[音量] %d%%（觸控%s）\n", (int)g_volume_pct, g_touch_seen ? "可用" : "尚未回應");
}

// =============================================================================
// 等比縮放狀態（所有解碼器共用）
// =============================================================================
static struct {
    int imgW, imgH;   // 原始圖片尺寸
    int outW, outH;   // 縮放後輸出尺寸
    int offX, offY;   // 螢幕居中偏移
} g_ctx;

// =============================================================================
// 幀緩衝與雙核心分工
//   g_psram_buf[2] : 兩張 PSRAM 幀緩衝（各 360×360×2≈259KB，ping-pong）
//     - Core1：GIF Turbo 解碼 → 寫入 g_psram_buf[g_decode_idx]
//     - Core0：讀 g_psram_buf[1-g_decode_idx]，邊旋轉邊寫進 SRAM 小緩衝，
//              同時用 DMA 把上一段送到 LCD（旋轉與 SPI 重疊）
//   兩張緩衝只寫入「髒矩形」，所以解碼完要把上一幀改過、這幀沒蓋到的區域
//   從另一張補過來（sync_from_prev），保持每張都是完整畫面。
// =============================================================================
static uint16_t *g_psram_buf[2]  = {nullptr, nullptr};
static uint16_t *g_frameBuf      = nullptr;  // 解碼目標（= g_psram_buf[g_decode_idx]）
static int        g_decode_idx    = 0;

#define FLUSH_ROWS 24   // 每段 24 列 = 8640 px（< SPI 單次 16384 px 上限）；360/24 = 15 段
static uint16_t g_flushBuf[2][SCREEN_WIDTH * FLUSH_ROWS] __attribute__((aligned(4)));  // SRAM，Core0 專用

// FreeRTOS 雙核心同步
struct FlushReq {
    const uint16_t *buf;      // 完整來源幀（PSRAM）
    int      notif_mode;      // 要顯示的提示（k_mode_ovl 的索引）；-1 = 不顯示
    int      vol_show;        // 要顯示的音量 0–100；-1 = 不顯示音量條
};
static QueueHandle_t     g_flush_queue     = nullptr;  // 深度 1
static SemaphoreHandle_t g_sema_flush_done = nullptr;  // Core0 flush 完成通知
static TaskHandle_t      g_flush_task_hdl  = nullptr;

// 效能分析累計（微秒；gifdelay 為毫秒）
static uint32_t g_prof_dec = 0, g_prof_sync = 0, g_prof_wait = 0, g_prof_gifdelay = 0;
static volatile uint32_t g_prof_gyro = 0, g_prof_flush = 0;

// 計算等比縮放後的輸出尺寸及置中偏移
static void calc_scale(int imgW, int imgH) {
    g_ctx.imgW = imgW;  g_ctx.imgH = imgH;
    float s = 1.0f;
    if (imgW > SCREEN_WIDTH || imgH > SCREEN_HEIGHT) {
        float sx = (float)SCREEN_WIDTH  / imgW;
        float sy = (float)SCREEN_HEIGHT / imgH;
        s = sx < sy ? sx : sy;
    }
    g_ctx.outW = (int)(imgW * s);
    g_ctx.outH = (int)(imgH * s);
    if (g_ctx.outW > SCREEN_WIDTH)  g_ctx.outW = SCREEN_WIDTH;
    if (g_ctx.outH > SCREEN_HEIGHT) g_ctx.outH = SCREEN_HEIGHT;
    g_ctx.offX = (SCREEN_WIDTH  - g_ctx.outW) / 2;
    g_ctx.offY = (SCREEN_HEIGHT - g_ctx.outH) / 2;
}

// =============================================================================
// 儲存裝置：SD 卡優先，沒有就用內建 Flash
// =============================================================================
static fs::FS     *g_fs     = nullptr;   // 目前使用的檔案系統
static const char *g_root   = "";        // POSIX 掛載點（"/sd" 或 "/ffat"），給 open() 用
static bool        g_use_sd = false;
static const char *storage_name() { return g_use_sd ? "SD" : "Flash"; }

// =============================================================================
// 輔助：將整個檔案載入 PSRAM（GIF 用）
// =============================================================================
static uint8_t *load_to_psram(const char *path, size_t &outSize) {
    File f = g_fs->open(path);
    if (!f) { Serial.printf("[IO] 無法開啟: %s\n", path); return nullptr; }
    outSize = f.size();
    uint8_t *buf = (uint8_t*)ps_malloc(outSize);
    if (!buf) {
        Serial.printf("[IO] PSRAM 不足（需 %u bytes）\n", (unsigned)outSize);
        f.close(); return nullptr;
    }
    if (f.read(buf, outSize) < outSize) {
        Serial.println("[IO] 讀取不完整");
        free(buf); f.close(); return nullptr;
    }
    f.close();
    return buf;
}

// =============================================================================
// GIF 解碼 — Turbo + RAW 模式
//   callback 收到本幀子矩形的 8-bit 調色盤索引；透明像素沿用上一幀
//   （g_frameBuf_bg = 另一張完整的幀緩衝）。
//   注意：函式庫 COOKED 模式的 RGB565 透明處理有 bug（透明像素不寫輸出 →
//   殘留 turbo 緩衝的垃圾 = 雜訊），所以不用 COOKED。
// =============================================================================
static AnimatedGIF gGif;

// X 比例查表（縮放時用）
static int16_t g_gifXmap[SCREEN_WIDTH];
static void gif_build_xmap() {
    for (int x = 0; x < g_ctx.outW; x++)
        g_gifXmap[x] = (int16_t)((int64_t)x * g_ctx.imgW / g_ctx.outW);
}

// 1:1 不縮放
static bool g_gifNoScale;

// 髒矩形（螢幕座標，[x0,x1) × [y0,y1)）
struct DirtyRect { int x0, y0, x1, y1; };
static DirtyRect g_dirty;          // 本幀
static DirtyRect g_prev_dirty;     // 上一幀
static inline void dirty_reset(DirtyRect &d) {
    d.x0 = SCREEN_WIDTH; d.y0 = SCREEN_HEIGHT; d.x1 = 0; d.y1 = 0;
}
static inline bool dirty_empty(const DirtyRect &d) { return d.x1 <= d.x0 || d.y1 <= d.y0; }

static const uint16_t *g_frameBuf_bg = nullptr;   // 上一幀完整畫面（透明像素來源）

static void IRAM_ATTR gif_cb(GIFDRAW *pDraw) {
    uint16_t *fb = g_frameBuf;
    const uint16_t *bg = g_frameBuf_bg;
    if (!fb || !bg) return;
    int canvas_y = pDraw->iY + pDraw->y;

    int ys, ye;
    if (g_gifNoScale) {
        ys = g_ctx.offY + canvas_y;
        ye = ys + 1;
    } else {
        int d0 = (int)((int64_t)canvas_y     * g_ctx.outH / g_ctx.imgH);
        int d1 = (int)((int64_t)(canvas_y+1) * g_ctx.outH / g_ctx.imgH);
        if (d1 <= d0) return;
        ys = g_ctx.offY + d0;
        ye = g_ctx.offY + d1;
    }
    if (ys >= SCREEN_HEIGHT || ye <= 0) return;
    if (ys < 0) ys = 0;
    if (ye > SCREEN_HEIGHT) ye = SCREEN_HEIGHT;

    const uint8_t  *s    = pDraw->pPixels;      // 8-bit 調色盤索引
    const uint16_t *pal  = pDraw->pPalette;     // RGB565（BE）
    const uint8_t   tr   = pDraw->ucTransparent;
    const bool      hasT = pDraw->ucHasTransparency;
    const int fX = pDraw->iX, fW = pDraw->iWidth;
    int x0, x1;

    if (g_gifNoScale) {
        x0 = g_ctx.offX + fX;
        x1 = x0 + fW;
        int so = 0;
        if (x0 < 0) { so = -x0; x0 = 0; }
        if (x1 > SCREEN_WIDTH) x1 = SCREEN_WIDTH;
        if (x1 <= x0) return;
        const int n = x1 - x0;
        const uint8_t *sp = s + so;
        for (int y = ys; y < ye; y++) {
            const uint32_t o = (uint32_t)y * SCREEN_WIDTH + x0;
            uint16_t *d = fb + o;
            if (hasT) {
                const uint16_t *b = bg + o;
                for (int i = 0; i < n; i++) {
                    const uint8_t c = sp[i];
                    d[i] = (c != tr) ? pal[c] : b[i];
                }
            } else {
                for (int i = 0; i < n; i++) d[i] = pal[sp[i]];
            }
        }
    } else {
        // 輸出欄 ox 對應來源欄 xmap[ox]；只處理落在 [fX, fX+fW) 的欄
        int ox0 = (fX * g_ctx.outW + g_ctx.imgW - 1) / g_ctx.imgW;
        int ox1 = ((fX + fW) * g_ctx.outW + g_ctx.imgW - 1) / g_ctx.imgW;
        if (ox1 > g_ctx.outW) ox1 = g_ctx.outW;
        if (ox1 <= ox0) return;
        const uint8_t *sm = s - fX;
        for (int y = ys; y < ye; y++) {
            const uint32_t o = (uint32_t)y * SCREEN_WIDTH + g_ctx.offX;
            uint16_t *row = fb + o;
            if (hasT) {
                const uint16_t *brow = bg + o;
                for (int ox = ox0; ox < ox1; ox++) {
                    const uint8_t c = sm[g_gifXmap[ox]];
                    row[ox] = (c != tr) ? pal[c] : brow[ox];
                }
            } else {
                for (int ox = ox0; ox < ox1; ox++)
                    row[ox] = pal[sm[g_gifXmap[ox]]];
            }
        }
        x0 = g_ctx.offX + ox0;
        x1 = g_ctx.offX + ox1;
    }
    if (x0 < g_dirty.x0) g_dirty.x0 = x0;
    if (x1 > g_dirty.x1) g_dirty.x1 = x1;
    if (ys < g_dirty.y0) g_dirty.y0 = ys;
    if (ye > g_dirty.y1) g_dirty.y1 = ye;
}

// 把「上一幀改過、本幀沒覆蓋」的區域從 prev 補到 cur，讓 cur 成為完整畫面
static void sync_from_prev(uint16_t *cur, const uint16_t *prev,
                           const DirtyRect &pd, const DirtyRect &cd) {
    if (dirty_empty(pd)) return;
    const bool cEmpty = dirty_empty(cd);
    for (int y = pd.y0; y < pd.y1; y++) {
        const uint32_t o = (uint32_t)y * SCREEN_WIDTH;
        if (cEmpty || y < cd.y0 || y >= cd.y1) {
            memcpy(&cur[o + pd.x0], &prev[o + pd.x0], (pd.x1 - pd.x0) * sizeof(uint16_t));
        } else {
            int l1 = pd.x1 < cd.x0 ? pd.x1 : cd.x0;   // 左段 [pd.x0, l1)
            if (l1 > pd.x0)
                memcpy(&cur[o + pd.x0], &prev[o + pd.x0], (l1 - pd.x0) * sizeof(uint16_t));
            int r0 = pd.x0 > cd.x1 ? pd.x0 : cd.x1;   // 右段 [r0, pd.x1)
            if (pd.x1 > r0)
                memcpy(&cur[o + r0], &prev[o + r0], (pd.x1 - r0) * sizeof(uint16_t));
        }
    }
}

// =============================================================================
// Core0：讀陀螺儀 → 分段旋轉進 SRAM → DMA 送 LCD（旋轉下一段時 DMA 同時在送上一段）
//   ST77916 RAMWRC (0x3C) = Memory Write Continue：視窗設一次，後續段直接續寫
// =============================================================================
static void flush_rotated(const FlushReq &req) {
    uint32_t ug = micros();
    const float ga = gyro_get_angle();
    const float a  = (g_auto_rotate ? ga : (float)g_lock_angle) - (float)M_PI / 2.0f;
    const float cs = cosf(a), sn = sinf(a);
    g_view_cs = cs; g_view_sn = sn;            // 給觸控換算座標用
    g_prof_gyro += micros() - ug;

    spi_device_acquire_bus(g_lcd_spi, portMAX_DELAY);
    lcd_set_window(0, 0, SCREEN_WIDTH - 1, SCREEN_HEIGHT - 1);

    static spi_transaction_ext_t tx;
    int  cur    = 0;
    bool active = false;
    bool first  = true;
    for (int y = 0; y < SCREEN_HEIGHT; ) {
        int h = (SCREEN_HEIGHT - y < FLUSH_ROWS) ? (SCREEN_HEIGHT - y) : FLUSH_ROWS;
        uint16_t *chunk = g_flushBuf[cur];

        rotate_rows(req.buf, chunk, y, h, cs, sn);          // 與前一段 DMA 重疊
        if (req.notif_mode >= 0)
            draw_mode_overlay_rows(chunk, y, h, cs, sn, req.notif_mode);
        if (req.vol_show >= 0)
            draw_volume_rows(chunk, y, h, cs, sn, req.vol_show);

        if (active) spi_device_polling_end(g_lcd_spi, portMAX_DELAY);

        memset(&tx, 0, sizeof(tx));
        tx.base.flags     = SPI_TRANS_VARIABLE_CMD | SPI_TRANS_VARIABLE_ADDR | SPI_TRANS_MODE_QIO;
        tx.command_bits   = 8;
        tx.address_bits   = 24;
        tx.base.cmd       = 0x32;
        tx.base.addr      = first ? 0x002C00 : 0x003C00;   // RAMWR vs RAMWRC
        tx.base.length    = (uint32_t)h * SCREEN_WIDTH * 16;
        tx.base.tx_buffer = chunk;
        spi_device_polling_start(g_lcd_spi, (spi_transaction_t *)&tx, portMAX_DELAY);
        active = true;
        first  = false;

        y   += h;
        cur ^= 1;
    }
    if (active) spi_device_polling_end(g_lcd_spi, portMAX_DELAY);
    spi_device_release_bus(g_lcd_spi);
}

// Core0 專用 flush task
static void flush_task(void *) {
    FlushReq req;
    for (;;) {
        if (xQueueReceive(g_flush_queue, &req, portMAX_DELAY) == pdTRUE) {
            uint32_t uf = micros();
            flush_rotated(req);
            g_prof_flush += micros() - uf;
            xSemaphoreGive(g_sema_flush_done);
        }
    }
}

// =============================================================================
// show_gif — 雙核心 pipeline：Core1 解碼 / Core0 旋轉 + SPI 真正並行
//   Core1: [decode F0]→send→[decode F1]→wait→send→[decode F2]...
//   Core0:              [rotate+flush F0]      [rotate+flush F1]...
// 回傳 true = 使用者短按按鍵要切下一張; false = 計時到或其他原因
// =============================================================================
// =============================================================================
// 播放中的按鈕處理（GIF / 影片共用）
//   GPIO6 短按：切換播放模式（不中斷播放）
//   BOOT 短按：下一個檔案；長按 3 秒：USB 隨身碟模式
// =============================================================================
enum BtnAction { BTN_NONE = 0, BTN_NEXT, BTN_USB };

static void print_status();   // 序列埠指令 'i'：顯示儲存裝置與檔案清單
static void print_diag();     // 顯示上次看門狗紀錄
static void diag_boot();      // 開機時取出上次看門狗紀錄
static void crash_record_boot();   // 開機時取出上次當機紀錄
static void boot_fixup_soft_reset();

// =============================================================================
// 模式按鈕（GPIO6）偵測：獨立計時器每 5ms 取樣一次，與播放幀率無關
//   實測這顆按鈕按住時訊號會抖動（中途短暫讀到「放開」）。若每播一幀才看一次、
//   讀到放開就當作放開，長按會被拆成好幾次短按（先跳出幾次模式切換才觸發長按）。
//   所以：穩定按下 BTN2_DOWN_MS 才算按下（擋雜訊），穩定放開 BTN2_UP_MS 才算放開
//   （忽略按住期間的抖動）。按住累計滿 BTN2_LONG_MS 就觸發長按，放開時若沒觸發過
//   長按就是短按。結果放在 g_btn2_evt，由 poll_buttons() 取走。
// =============================================================================
#define BTN2_TICK_MS  5
#define BTN2_DOWN_MS  30
#define BTN2_UP_MS    100
#define BTN2_COMBO_MS 300      // 模式按鈕按住期間，BOOT 也按著超過這麼久 = 組合鍵
#define BTN2_EVT_SHORT 1
#define BTN2_EVT_LONG  2
#define BTN2_EVT_COMBO 3       // 模式按鈕 + BOOT 一起長按
static volatile uint8_t  g_btn2_evt = 0;
static volatile bool     g_btn2_down = false;   // 模式按鈕目前（去抖動後）是否按著
static volatile uint16_t g_btn2_held_ms = 0, g_btn2_glitches = 0, g_btn2_max_gap_ms = 0;   // 診斷用

static void btn2_tick(void *) {
    static bool     down = false, long_fired = false;
    static uint16_t low_ms = 0, gap_ms = 0, held_ms = 0, glitches = 0, max_gap = 0, boot_ms = 0;
    const bool low = digitalRead(BTN2_PIN) == LOW;
    if (!down) {
        low_ms = low ? low_ms + BTN2_TICK_MS : 0;
        if (low_ms >= BTN2_DOWN_MS) {
            down = true; long_fired = false; g_btn2_down = true;
            held_ms = low_ms; gap_ms = 0; glitches = 0; max_gap = 0; boot_ms = 0;
        }
        return;
    }
    held_ms += BTN2_TICK_MS;
    if (digitalRead(BTN_PIN) == LOW && boot_ms < 60000) boot_ms += BTN2_TICK_MS;   // BOOT 同時按著的時間
    if (low) {
        if (gap_ms) { glitches++; if (gap_ms > max_gap) max_gap = gap_ms; }
        gap_ms = 0;
    } else {
        gap_ms += BTN2_TICK_MS;
        if (gap_ms >= BTN2_UP_MS) {                       // 真的放開了
            if (!long_fired && boot_ms < BTN2_COMBO_MS) {     // 有同時按 BOOT 就不算短按
                g_btn2_held_ms = held_ms - gap_ms; g_btn2_glitches = glitches; g_btn2_max_gap_ms = max_gap;
                g_btn2_evt = BTN2_EVT_SHORT;
            }
            down = false; low_ms = 0; g_btn2_down = false;
            return;
        }
    }
    if (!long_fired && held_ms >= BTN2_LONG_MS) {
        long_fired = true;
        g_btn2_held_ms = held_ms; g_btn2_glitches = glitches; g_btn2_max_gap_ms = max_gap;
        g_btn2_evt = (boot_ms >= BTN2_COMBO_MS) ? BTN2_EVT_COMBO : BTN2_EVT_LONG;
    }
}

static void btn2_start() {
    esp_timer_create_args_t args = {};
    args.callback = &btn2_tick;
    args.name     = "btn2";
    esp_timer_handle_t h = nullptr;
    if (esp_timer_create(&args, &h) == ESP_OK) esp_timer_start_periodic(h, BTN2_TICK_MS * 1000);
}

// 切換到下一個播放模式，並在畫面上顯示提示
static void next_play_mode() {
    g_play_mode = (PlayMode)((g_play_mode + 1) % 3);
    Serial.printf("[模式] 切換為：%s\n", k_mode_names[g_play_mode]);
    g_notif_idx   = (int)g_play_mode;
    g_notif_until = millis() + MODE_NOTIF_MS;
}

// 開 / 關自動旋轉，並在畫面上顯示提示；設定寫入 NVS
static void toggle_auto_rotate() {
    if (g_auto_rotate) {
        g_lock_angle  = g_angle_rad;           // 固定在目前的方向
        g_auto_rotate = false;
    } else {
        g_auto_rotate = true;
    }
    Serial.printf("[旋轉] %s\n", g_auto_rotate ? "自動旋轉" : "固定方向");
    g_notif_idx   = g_auto_rotate ? NOTIF_AUTOROT_ON : NOTIF_AUTOROT_OFF;
    g_notif_until = millis() + MODE_NOTIF_MS;
    Preferences p;
    if (p.begin("player", false)) {
        p.putBool("autorot", g_auto_rotate);
        p.putFloat("lockang", g_lock_angle);
        p.end();
    }
}

// 回到 0 度原點並固定：畫面用面板原本的方向顯示，完全不旋轉
//   （模式按鈕 + BOOT 一起長按；陀螺儀角度 90 度 = 旋轉量 0）
#define NOTIF_ZERO 5
static void lock_zero_angle() {
    g_lock_angle  = (float)M_PI / 2.0f;
    g_auto_rotate = false;
    Serial.println("[旋轉] 回到原點（0 度）並固定");
    g_notif_idx   = NOTIF_ZERO;
    g_notif_until = millis() + MODE_NOTIF_MS;
    Preferences p;
    if (p.begin("player", false)) {
        p.putBool("autorot", false);
        p.putFloat("lockang", g_lock_angle);
        p.end();
    }
}

// 處理模式按鈕計時器送來的結果（短按 / 長按 / 與 BOOT 一起長按）
static void handle_btn2_evt() {
    const uint8_t evt = g_btn2_evt;
    if (!evt) return;
    g_btn2_evt = 0;
    if (evt == BTN2_EVT_SHORT)      next_play_mode();
    else if (evt == BTN2_EVT_LONG)  toggle_auto_rotate();
    else                            lock_zero_angle();
    Serial.printf("[按鈕] %s：按住 %u ms，期間訊號抖動 %u 次，最長一次中斷 %u ms\n",
                  evt == BTN2_EVT_SHORT ? "短按" : evt == BTN2_EVT_LONG ? "長按" : "與 BOOT 一起長按",
                  (unsigned)g_btn2_held_ms, (unsigned)g_btn2_glitches, (unsigned)g_btn2_max_gap_ms);
}

// 開機時讀回自動旋轉設定
static void load_auto_rotate() {
    Preferences p;
    if (p.begin("player", true)) {
        g_auto_rotate = p.getBool("autorot", true);
        g_lock_angle  = p.getFloat("lockang", 0.0f);
        p.end();
    }
    Serial.printf("[旋轉] 開機設定：%s\n", g_auto_rotate ? "自動旋轉" : "固定方向");
}

static BtnAction poll_buttons() {
    usb_health_check();
    if (Serial.available()) {
        int c = Serial.read();
        if (c == 'i') print_status();
        if (c == 'e') uev_print();
        if (c == 'r') usb_clean_restart();   // 測試：乾淨重開機（完全重置）
        if (c == 'R') esp_restart();         // 測試：一般軟體重開機（開機時會自動補完全重置）
        if (c == 'X') { volatile int *bad = nullptr; *bad = 1; }   // 測試：故意當機，驗證當機紀錄
        if (c == 'm') next_play_mode();  // 序列埠指令 'm'：切換播放模式（同按 GPIO6 按鈕，測試用）
        if (c == 'a') toggle_auto_rotate();  // 序列埠指令 'a'：開關自動旋轉（同長按 GPIO6 按鈕，測試用）
        if (c == 'z') lock_zero_angle();     // 序列埠指令 'z'：回到原點並固定（同模式按鈕 + BOOT 一起長按，測試用）
        if (c == '+' || c == '-') {          // 序列埠指令 '+' / '-'：音量加減 10（測試用）
            volume_set(g_volume_pct + (c == '+' ? 10 : -10));
            volume_save();
            Serial.printf("[音量] %d%%\n", (int)g_volume_pct);
        }
        if (c == 'n') return BTN_NEXT;   // 序列埠指令 'n'：下一個檔案（測試用）
        if (c == 'u') return BTN_USB;    // 序列埠指令 'u'：USB 隨身碟模式（同長按 BOOT）
    }
    // 模式按鈕（GPIO6）：實際偵測在 btn2_tick()（每 5ms 一次），這裡只取結果
    handle_btn2_evt();
    if (digitalRead(BTN_PIN) == LOW) {
        // BOOT：短按 = 下一個；長按 3 秒 = 隨身碟模式。
        // 但如果模式按鈕也按著 = 組合鍵（回到原點），這次 BOOT 不做自己的動作。
        uint32_t t_hold = millis();
        bool combo = g_btn2_down;
        while (digitalRead(BTN_PIN) == LOW) {
            delay(10);
            if (g_btn2_down) combo = true;
            if (combo) { if (g_btn2_evt == BTN2_EVT_COMBO) break; }   // 組合鍵已觸發，不必等放開
            else if (millis() - t_hold >= 3000) break;
        }
        if (combo) {
            handle_btn2_evt();           // 先顯示提示
            btn_wait_release();          // 等 BOOT 放開，免得被當成新的一次按鍵
            return BTN_NONE;
        }
        bool longp = millis() - t_hold >= 3000;
        btn_wait_release();
        return longp ? BTN_USB : BTN_NEXT;
    }
    return BTN_NONE;
}

// =============================================================================
// 隨身碟模式改用「重開機進入」：
//   在播放中直接切換，要把影片、聲音、畫面、陀螺儀等一堆背景工作停乾淨再把 SD 卡
//   交給 USB，任何一個沒收好都可能干擾 USB（實測偶爾會讓板子從電腦上消失）。
//   改成：記下旗標 → 重開機 → setup() 看到旗標就只啟動螢幕 + SD + USB 隨身碟，
//   播放相關的東西完全不啟動。電腦「退出」或長按離開時再重開機回到播放。
//   旗標放 RTC 記憶體：軟體重開機後還在、不耗 flash；開機讀到就立刻清掉，
//   所以隨身碟模式中若當機重開，會回到播放模式。
// =============================================================================
#define BOOT_USB_MAGIC 0x05B0D15Cu
RTC_NOINIT_ATTR static uint32_t g_boot_usb_magic;

static void reboot_into_usb_mode() {
    Serial.println("[USB] 重新開機進入隨身碟模式…");
    display_fill_screen(0x07E0);   // 綠屏 = USB 模式
    g_boot_usb_magic = BOOT_USB_MAGIC;
    Serial.flush();
    delay(100);
    usb_clean_restart();
}

static void reboot_into_playback() {
    Serial.println("[USB] 重新開機回到播放…");
    display_fill_screen(0x0000);
    g_boot_usb_magic = 0;
    Serial.flush();
    delay(100);
    usb_clean_restart();
}

// =============================================================================
// 隨身碟模式狀態燈（螢幕中央一排 5 個方塊，主迴圈每 250ms 更新）
//   板子卡住時看方塊就知道哪一部分停了：
//   1 主程式心跳：白/黑交替閃 = 主程式活著；停住不閃 = 主程式卡死
//   2 USB 程式心跳：綠 = 正常；紅 = USB 程式卡住超過 1 秒
//   3 電腦連線：綠 = 已連線；黃 = 電腦讓它休眠；紅 = 沒連線
//   4 USB 訊號：綠 = 電腦每毫秒都有送訊號；紅 = 電腦停止送訊號
//   5 正在做什麼：灰 = 閒置；藍 = 讀取；紫 = 寫入；橘 = 等預讀
// =============================================================================
static void fill_rect(int x, int y, int w, int h, uint16_t color) {
    static uint16_t buf[40 * 40];
    uint16_t c = RGB565_BE(color);
    for (int i = 0; i < w * h; i++) buf[i] = c;
    display_push_image(x, y, w, h, buf);
}

static void usb_status_draw() {
    static uint32_t last = 0, last_fn = 0, fn_change = 0;
    static bool blink = false;
    uint32_t now = millis();
    uint32_t fn = (USB0.dsts >> 8) & 0x3FFF;
    if (fn != last_fn) { last_fn = fn; fn_change = now; }
    if (now - last < 250) return;
    last = now;
    blink = !blink;
    const int y = 160, sz = 40, gap = 16, x0 = 180 - (5 * sz + 4 * gap) / 2;
    char st = g_usbd_stage;
    uint16_t c[5] = {
        (uint16_t)(blink ? 0xFFFF : 0x0000),
        (uint16_t)(now - g_usbd_beat < 1000 ? 0x07E0 : 0xF800),
        (uint16_t)(!tud_mounted() ? 0xF800 : tud_suspended() ? 0xFFE0 : 0x07E0),
        (uint16_t)(now - fn_change < 500 ? 0x07E0 : 0xF800),
        (uint16_t)(st == 'R' ? 0x001F : st == 'W' ? 0xF81F : st == 'I' ? 0xFD20 : 0x8410),
    };
    for (int i = 0; i < 5; i++) fill_rect(x0 + i * (sz + gap), y, sz, sz, c[i]);
}

// 開機進入隨身碟模式（setup 用；此時 SD 還沒掛載）
//   畫面：黃 = 準備中（SD 卡 + USB）→ 綠 = 準備好
static void start_usb_mode_at_boot() {
    uint32_t t0 = millis();
    if (usb_msc_enter_sd()) {
        g_use_sd = true;
    } else {
        g_use_sd = false;            // 沒有 SD 卡 → 內建 Flash
        usb_msc_enter();
    }
    Serial.printf("[USB] 開機進入隨身碟模式（%s），準備 %lu ms\n",
                  storage_name(), (unsigned long)(millis() - t0));
    display_fill_screen(0x0300);   // 深綠屏 = 隨身碟準備好（狀態燈的亮綠方塊才看得到）
}

// 進入 USB 隨身碟模式（播放中切換：改為重開機進入）
//   2026-12-03：改回「播放中直接切換」。實測板子軟體重開機後，Windows 偶爾會
//   認不出它（要求裝置描述元失敗，要按 RESET 才恢復），所以平常切換不重開機；
//   重開機只留給看門狗當最後手段。
static void enter_usb_mode() {
    Serial.printf("[USB] 進入 USB 隨身碟模式（%s）\n", storage_name());
    display_fill_screen(0x0300);   // 深綠屏 = USB 模式
    if (g_use_sd) {
        sd_unmount();
        if (!usb_msc_enter_sd()) display_fill_screen(0xF800);
    } else {
        FFat.end();
        usb_msc_enter();
    }
}

#define GIF_TURBO_DICT_BYTES (4096 * 4 + 4096 * 2)   // pSymbols + pLengths
static uint8_t *g_turbo_dict = nullptr;              // 常駐內部 SRAM（setup 配置）

static void *gif_alloc_fast(size_t sz) {
    void *p = heap_caps_malloc(sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p ? p : ps_malloc(sz);
}

static bool show_gif(const char *path) {
    if (!g_psram_buf[0] || !g_psram_buf[1]) {
        Serial.println("[GIF] 無 PSRAM 幀緩衝");
        return false;
    }

    size_t sz;
    uint8_t *buf = load_to_psram(path, sz);
    if (!buf) return false;

    gGif.begin(GIF_PALETTE_RGB565_BE);
    if (!gGif.open(buf, (int)sz, gif_cb)) {
        Serial.printf("[GIF] 開啟失敗 (err=%d): %s\n", gGif.getLastError(), path);
        free(buf); return false;
    }

    int cw = gGif.getCanvasWidth(), ch = gGif.getCanvasHeight();

    // Turbo 緩衝：8-bit 解碼輸出（隨機存取多 → 優先放內部 SRAM）
    //   字典另外放時只需：畫布 + 尾端餘量（256B 根符號 + 最後一個 LZW 字串溢寫 ≤4095B + 對齊）
    //   需要函式庫補丁 ANIMATEDGIF_TURBO_RAW_PATCH（Turbo 模式輸出 RAW 列）；沒有就用一般解碼
    uint8_t *turbo = nullptr;
#ifdef ANIMATEDGIF_TURBO_RAW_PATCH
    size_t sram_max = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t turbo_sz = g_turbo_dict ? (size_t)cw * ch + 256 + 4096 + 64
                                   : (size_t)cw * ch + TURBO_BUFFER_SIZE;
    turbo = (uint8_t *)gif_alloc_fast(turbo_sz);
    if (turbo) {
        gGif.setTurboBuf(turbo);
        if (g_turbo_dict) gGif.setTurboDict(g_turbo_dict);
    }
    Serial.printf("[GIF] %s  canvas=%dx%d  turbo(%uKB)@%s dict@%s  (SRAM 最大區塊 %uKB)\n", path, cw, ch,
                  (unsigned)(turbo_sz / 1024),
                  !turbo ? "無" : esp_ptr_external_ram(turbo) ? "PSRAM" : "SRAM",
                  g_turbo_dict ? "SRAM" : "turbo", (unsigned)(sram_max / 1024));
#else
    Serial.printf("[GIF] %s  canvas=%dx%d  (一般解碼)\n", path, cw, ch);
#endif

    calc_scale(cw, ch);
    g_gifNoScale = (g_ctx.outW == g_ctx.imgW && g_ctx.outH == g_ctx.imgH);
    if (!g_gifNoScale) gif_build_xmap();

    // 兩張幀緩衝初始化為黑色
    const size_t frame_bytes = (size_t)SCREEN_WIDTH * SCREEN_HEIGHT * sizeof(uint16_t);
    memset(g_psram_buf[0], 0, frame_bytes);
    memset(g_psram_buf[1], 0, frame_bytes);
    display_fill_screen(0x0000);

    g_decode_idx = 0;
    g_frameBuf    = g_psram_buf[0];
    g_frameBuf_bg = g_psram_buf[1];
    dirty_reset(g_prev_dirty);

    bool skipped   = false;
    bool user_btn  = false;   // true = 使用者短按切換
    int  frame_num  = 0;
    uint32_t fps_t   = millis();
    int      fps_n   = 0;
    uint32_t slide_t = millis();   // 計時切換

#define SLIDE_MS 10000   // 每張播放時長（毫秒）

    while (!skipped) {
        // ── 10 秒後切下一張（單一播放模式不切換）────────────────────────
        if (g_play_mode != MODE_SINGLE && millis() - slide_t >= SLIDE_MS) { skipped = true; break; }

        // ── 按鈕 ──────────────────────────────────────────────────────────
        BtnAction act = poll_buttons();
        if (act == BTN_USB) {
            // 先等 Core0 送完最後一幀，避免與綠屏搶 SPI
            if (frame_num > 0) { xSemaphoreTake(g_sema_flush_done, portMAX_DELAY); frame_num = 0; }
            gGif.close(); free(turbo); free(buf);
            enter_usb_mode();
            return false;
        }
        if (act == BTN_NEXT) { user_btn = true; break; }

        // ① Core1 Turbo 解碼當前幀 → g_psram_buf[g_decode_idx]
        //    （Core0 此時正在讀另一張緩衝做旋轉 + flush）
        uint32_t t_frame = millis();   // 記本幀開始，用於 tail-wait
        int delay_ms = 0;
        dirty_reset(g_dirty);
        uint32_t u0 = micros();
        int rc = gGif.playFrame(false, &delay_ms);
        uint32_t u1 = micros();
        if (rc <= 0 && dirty_empty(g_dirty)) {
            // 沒有畫出任何東西：檔尾或錯誤 → 從頭播放（空幀則直接跳過）
            if (gGif.getLastError() != GIF_EMPTY_FRAME) gGif.reset();
            continue;
        }

        // ② 補齊上一幀改過、這幀沒蓋到的區域 → 本緩衝成為完整畫面
        sync_from_prev(g_psram_buf[g_decode_idx], g_psram_buf[1 - g_decode_idx],
                       g_prev_dirty, g_dirty);
        uint32_t u2 = micros();

        // ③ 等前一幀 flush 完成（第一幀跳過）
        if (frame_num > 0) {
            xSemaphoreTake(g_sema_flush_done, portMAX_DELAY);
        }
        uint32_t u3 = micros();

        // ④ 送給 Core0：旋轉 + 模式提示 + SPI
        FlushReq req;
        req.buf         = g_psram_buf[g_decode_idx];
        req.notif_mode = (millis() < g_notif_until) ? g_notif_idx : -1;
        req.vol_show   = (millis() < g_vol_show_until) ? (int)g_volume_pct : -1;
        xQueueSend(g_flush_queue, &req, portMAX_DELAY);

        // ⑤ 切換解碼緩衝
        g_prev_dirty  = g_dirty;
        g_decode_idx ^= 1;
        g_frameBuf    = g_psram_buf[g_decode_idx];
        g_frameBuf_bg = g_psram_buf[1 - g_decode_idx];   // 剛完成的幀 = 下一幀的透明背景

        if (rc == 0) gGif.reset();   // 最後一幀已顯示 → 下次從頭

        g_prof_dec  += u1 - u0;
        g_prof_sync += u2 - u1;
        g_prof_wait += u3 - u2;
        g_prof_gifdelay += delay_ms;

        frame_num++;
        fps_n++;
        if (millis() - fps_t >= 3000) {
            Serial.printf("[GIF] FPS=%.1f  avg(ms): decode=%.1f sync=%.1f wait=%.1f | core0: gyro=%.1f rot+flush=%.1f | gifdelay=%.1f\n",
                          fps_n * 1000.0f / (millis() - fps_t),
                          g_prof_dec / 1000.0f / fps_n, g_prof_sync / 1000.0f / fps_n,
                          g_prof_wait / 1000.0f / fps_n,
                          g_prof_gyro / 1000.0f / fps_n, g_prof_flush / 1000.0f / fps_n,
                          (float)g_prof_gifdelay / fps_n);
            g_prof_dec = g_prof_sync = g_prof_wait = g_prof_gyro = g_prof_flush = g_prof_gifdelay = 0;
            fps_n = 0;
            fps_t = millis();
        }

        // ⑥ 遵守 GIF 內建 delay：扣除已耗費時間後補齊剩餘
        if (delay_ms > 0) {
            int32_t remain = (int32_t)delay_ms - (int32_t)(millis() - t_frame);
            if (remain > 1) vTaskDelay(pdMS_TO_TICKS(remain));
        } else {
            taskYIELD();   // 0ms delay GIF → 盡快播放，但仍讓 scheduler 切換
        }
    }

    // 等最後一幀 flush 完成再釋放記憶體
    if (frame_num > 0) {
        xSemaphoreTake(g_sema_flush_done, portMAX_DELAY);
    }

    gGif.close();
    free(turbo);
    free(buf);
    Serial.printf("[GIF] 跳下一張: %s (%dx%d → %dx%d)\n",
                  path, g_ctx.imgW, g_ctx.imgH, g_ctx.outW, g_ctx.outH);
    return user_btn;
}

// =============================================================================
// MJPEG AVI 影片 — SD 卡邊讀邊播
//   Core0：avi_read task 預讀 JPEG 幀（優先度最高，大部分時間在等 SD DMA）
//          + flush task 旋轉 / 送螢幕
//   Core1：JPEG 解碼（JPEGDEC，ESP32-S3 SIMD）→ PSRAM 幀緩衝
//   循環 / 隨機模式：整部播完才換下一個；單一播放模式：一直重播
// =============================================================================
#define AUDIO_TASK_PRIO  (configMAX_PRIORITIES - 1)   // 聲音最優先（大多在等 I2S DMA）
#define AVI_READER_PRIO  (configMAX_PRIORITIES - 2)   // 讀檔（大多在等 SD DMA）
#define FLUSH_TASK_PRIO  (configMAX_PRIORITIES - 3)   // 旋轉 + 送螢幕
#define FLUSH_LEAD_US    10000   // 送出後約 10ms 畫面才更新到一半，提早送出對齊聲音

static int g_jpeg_offX = 0, g_jpeg_offY = 0;

static int jpeg_draw_cb(JPEGDRAW *p) {
    uint16_t *fb = g_frameBuf;
    int x = p->x + g_jpeg_offX, y = p->y + g_jpeg_offY;
    int w = p->iWidthUsed, h = p->iHeight;
    int sx = 0;
    if (x < 0) { sx = -x; w -= sx; x = 0; }
    if (x + w > SCREEN_WIDTH) w = SCREEN_WIDTH - x;
    if (w <= 0) return 1;
    const uint16_t *src = p->pPixels + sx;
    for (int r = 0; r < h; r++) {
        int yy = y + r;
        if (yy < 0) continue;
        if (yy >= SCREEN_HEIGHT) break;
        memcpy(&fb[(uint32_t)yy * SCREEN_WIDTH + x], src + r * p->iWidth, w * sizeof(uint16_t));
    }
    return 1;
}

static void make_posix_path(char *out, size_t n, const char *path) {
    snprintf(out, n, "%s%s", g_root, path);
}

// 回傳 true = 使用者短按要切下一個
static bool show_mjpeg(const char *path) {
    if (!g_psram_buf[0] || !g_psram_buf[1]) return false;

    char ppath[160];
    make_posix_path(ppath, sizeof(ppath), path);
    AviStream *st = avi_open(ppath, AVI_READER_PRIO, 0);
    if (!st) return false;

    // JPEGDEC 物件約 20KB：播放影片時才配置在內部 SRAM，播完釋放（讓 GIF Turbo 解碼有空間）
    void *jmem = heap_caps_malloc(sizeof(JPEGDEC), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!jmem) jmem = ps_malloc(sizeof(JPEGDEC));
    if (!jmem) { avi_close(st); return false; }
    JPEGDEC *jpeg = new (jmem) JPEGDEC();

    float fps_nominal = 1e6f / st->us_per_frame;
    Serial.printf("[AVI] %s  %dx%d  %.2f fps  %u 幀  %.1f MB\n", path, st->width, st->height,
                  fps_nominal, (unsigned)st->frames_total, st->br.file_size / 1048576.0);

    // 有聲音就以聲音為時鐘：畫面依「喇叭播到哪」顯示，解碼跟不上就跳幀
    AudioOut *au = nullptr;
    if (st->has_audio) {
        au = audio_out_start(&st->ring, st->aud_rate, st->aud_channels, AUDIO_TASK_PRIO, 0);
        Serial.printf("[AVI] 聲音：PCM %u Hz %s%s\n", (unsigned)st->aud_rate,
                      st->aud_channels == 1 ? "單聲道" : "立體聲", au ? "" : "（I2S 失敗，靜音播放）");
    } else {
        Serial.println("[AVI] 沒有聲音軌（或格式不支援），只播影像");
    }
    int64_t  loop_base_us = 0;   // 本輪第 0 幀對應的聲音時間
    uint32_t vf = 0;             // 本輪第幾幀
    uint32_t late_n = 0;         // 為了追上聲音而跳過的幀

    const size_t frame_bytes = (size_t)SCREEN_WIDTH * SCREEN_HEIGHT * sizeof(uint16_t);
    memset(g_psram_buf[0], 0, frame_bytes);
    memset(g_psram_buf[1], 0, frame_bytes);
    display_fill_screen(0x0000);
    g_decode_idx = 0;
    g_frameBuf   = g_psram_buf[0];

    bool     user_btn  = false;
    bool     go_usb    = false;
    int      frame_num = 0;
    uint32_t fps_t = millis(), fps_n = 0, drop_n = 0;
    uint32_t p_dec = 0, p_wait_rd = 0, p_wait_fl = 0, bytes0 = st->bytes_read;
    uint32_t next_due = micros();

    for (;;) {
        BtnAction act = poll_buttons();
        if (act == BTN_USB)  { go_usb = true; break; }
        if (act == BTN_NEXT) { user_btn = true; break; }

        // ① 等預讀好的下一幀
        uint32_t u0 = micros();
        AviMsg m;
        if (xQueueReceive(st->full_q, &m, pdMS_TO_TICKS(1000)) != pdTRUE) continue;
        uint32_t u1 = micros();
        if (m.eof) {
            xQueueSend(st->free_q, &m.slot, 0);
            if (m.error) { Serial.println("[AVI] 讀檔錯誤，停止播放"); break; }
            if (g_play_mode != MODE_SINGLE) break;   // 播完一輪 → 換下一個
            // 單一播放：繼續從頭，下一輪的畫面對齊下一輪聲音的起點
            if (au) loop_base_us = (int64_t)m.audio_pos * 1000000LL / st->aud_rate;
            vf = 0;
            continue;
        }

        // 這幀應該在聲音時間 target 顯示；已經落後超過一幀就跳過不解碼
        int64_t target = loop_base_us + (int64_t)vf * st->us_per_frame;
        vf++;
        if (au && au->go && audio_clock_us(au) > target + st->us_per_frame) {
            xQueueSend(st->free_q, &m.slot, 0);
            late_n++;
            continue;
        }

        // ② 解碼到 g_psram_buf[g_decode_idx]
        bool ok = false;
        if (jpeg->openRAM(st->slot[m.slot], (int)m.size, jpeg_draw_cb)) {
            jpeg->setPixelType(RGB565_BIG_ENDIAN);
            int iw = jpeg->getWidth(), ih = jpeg->getHeight();
            g_jpeg_offX = (SCREEN_WIDTH  - iw) / 2;   // 不是 360×360 時置中（超出部分裁掉）
            g_jpeg_offY = (SCREEN_HEIGHT - ih) / 2;
            ok = jpeg->decode(0, 0, 0) != 0;
            jpeg->close();
        }
        xQueueSend(st->free_q, &m.slot, 0);
        uint32_t u2 = micros();
        if (!ok) { drop_n++; continue; }

        // ③ 等 Core0 送完上一幀，再把這幀交給它
        if (frame_num > 0) xSemaphoreTake(g_sema_flush_done, portMAX_DELAY);
        uint32_t u3 = micros();
        if (au) {
            if (!au->go) {
                au->go = true;   // 第一幀 → 開始出聲
            } else {
                // 等聲音播到這幀的時間（聲音卡住時最多等兩幀，避免畫面卡死）
                uint32_t w0 = micros();
                while (audio_clock_us(au) + FLUSH_LEAD_US < target &&
                       micros() - w0 < 2 * st->us_per_frame + 20000)
                    vTaskDelay(1);
            }
        }
        FlushReq req;
        req.buf         = g_psram_buf[g_decode_idx];
        req.notif_mode = (millis() < g_notif_until) ? g_notif_idx : -1;
        req.vol_show   = (millis() < g_vol_show_until) ? (int)g_volume_pct : -1;
        xQueueSend(g_flush_queue, &req, portMAX_DELAY);
        g_decode_idx ^= 1;
        g_frameBuf    = g_psram_buf[g_decode_idx];
        frame_num++;

        p_dec += u2 - u1; p_wait_rd += u1 - u0; p_wait_fl += u3 - u2;
        fps_n++;
        if (millis() - fps_t >= 3000) {
            float secs = (millis() - fps_t) / 1000.0f;
            Serial.printf("[AVI] FPS=%.1f/%.1f  avg(ms): decode=%.1f 等讀檔=%.1f 等送出=%.1f | core0: rot+flush=%.1f | 讀取 %.2f MB/s  壞幀 %u  追聲音跳幀 %u",
                          fps_n / secs, fps_nominal,
                          p_dec / 1000.0f / fps_n, p_wait_rd / 1000.0f / fps_n, p_wait_fl / 1000.0f / fps_n,
                          g_prof_flush / 1000.0f / fps_n,
                          (st->bytes_read - bytes0) / secs / 1048576.0f, (unsigned)drop_n, (unsigned)late_n);
            if (au) Serial.printf("  聲音緩衝 %u ms", (unsigned)((uint64_t)st->ring.used() / st->aud_channels * 1000 / st->aud_rate));
            Serial.println();
            p_dec = p_wait_rd = p_wait_fl = 0; g_prof_flush = 0; g_prof_gyro = 0;
            fps_n = 0; drop_n = 0; late_n = 0; bytes0 = st->bytes_read; fps_t = millis();
        }

        // ④ 沒有聲音時：依影片幀率等待（解碼太慢時不等，落後超過 0.5 秒就重新對時）
        if (au) continue;
        next_due += st->us_per_frame;
        int32_t remain = (int32_t)(next_due - micros());
        if (remain > 1000) vTaskDelay(pdMS_TO_TICKS(remain / 1000));
        else if (remain < -500000) next_due = micros();
    }

    if (frame_num > 0) xSemaphoreTake(g_sema_flush_done, portMAX_DELAY);
    audio_out_stop(au);          // 先停聲音（它在讀 st 的 ring），再關檔
    jpeg->~JPEGDEC();
    heap_caps_free(jmem);
    avi_close(st);
    Serial.printf("[AVI] 結束: %s\n", path);
    if (go_usb) { enter_usb_mode(); return false; }
    return user_btn;
}

// =============================================================================
// 副檔名比對與分發
// =============================================================================
static bool has_ext(const char *name, const char *ext) {
    int nlen = strlen(name), elen = strlen(ext);
    return nlen >= elen && strcasecmp(name + nlen - elen, ext) == 0;
}

// 回傳 true = 使用者短按要切下一個
static bool show_media(const char *path) {
    g_now_playing = path;
    if (has_ext(path, ".avi")) return show_mjpeg(path);
    return show_gif(path);
}

// =============================================================================
// 根目錄掃描（.gif / .avi）
// =============================================================================
#define MAX_IMGS  128
#define PATH_LEN  128
static char (*g_img_paths)[PATH_LEN] = nullptr;   // PSRAM（省內部 SRAM 給 GIF Turbo）
static int  g_img_count = 0;

static void scan_images() {
    g_img_count = 0;
    if (!g_img_paths) g_img_paths = (char (*)[PATH_LEN])ps_malloc(MAX_IMGS * PATH_LEN);
    if (!g_img_paths) return;
    File root = g_fs->open("/");
    if (!root || !root.isDirectory()) {
        Serial.printf("[%s] 無法開啟根目錄\n", storage_name());
        return;
    }
    int n_gif = 0, n_avi = 0;
    while (g_img_count < MAX_IMGS) {
        File e = root.openNextFile();
        if (!e) break;
        if (!e.isDirectory()) {
            const char *raw = e.name();
            while (*raw == '/') raw++;
            bool gif = has_ext(raw, ".gif"), avi = has_ext(raw, ".avi");
            if ((gif || avi) && raw[0] != '.') {   // 略過 macOS 的 ._ 隱藏檔
                snprintf(g_img_paths[g_img_count], PATH_LEN, "/%s", raw);
                Serial.printf("[%s] 找到: %s\n", storage_name(), g_img_paths[g_img_count]);
                g_img_count++;
                if (gif) n_gif++; else n_avi++;
            }
        }
        e.close();
    }
    root.close();
    Serial.printf("[%s] 共 %d 個 GIF、%d 個影片\n", storage_name(), n_gif, n_avi);
}

static void print_status() {
    Serial.printf("[狀態] 韌體版本 %s（識別碼 %s，程式區 %s）\n",
                  fw_running_stamp_text(), fw_running_id(), fw_running_slot());
    Serial.printf("[狀態] 儲存：%s  檔案 %d 個  模式：%s  內部 SRAM 最大區塊 %u KB\n",
                  storage_name(), g_img_count, k_mode_names[g_play_mode],
                  (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
    if (g_use_sd && g_sd_card)
        Serial.printf("[狀態] SD：%s  %.1f GB  %d MHz\n", g_sd_card->cid.name,
                      (double)g_sd_card->csd.capacity * g_sd_card->csd.sector_size / 1e9,
                      g_sd_card->max_freq_khz / 1000);
    Serial.printf("[狀態] USB 隨身碟：%s  電腦詢問次數 %u  讀 %u 寫 %u 錯 %u\n",
                  usb_msc_active() ? "開啟" : "關閉", (unsigned)g_msc_tur_count,
                  (unsigned)g_msc_reads, (unsigned)g_msc_writes, (unsigned)g_msc_errs);
    Serial.printf("[狀態] 預讀：命中 %u 次、未命中 %u 次  SD 最長忙碌 %u ms\n", (unsigned)g_ra_hits, (unsigned)g_ra_miss, (unsigned)g_sd_max_busy_ms);
    Serial.printf("[狀態] SCSI：同步快取 %u 次、不支援指令 %u 次（最後 0x%02x）\n",
                  (unsigned)g_msc_sync_count, (unsigned)g_msc_unsup_count, (unsigned)g_msc_unsup_last);
    Serial.printf("[狀態] 堆疊最少剩餘：送畫面工作 %u bytes、觸控工作 %u bytes\n",
                  g_flush_task_hdl ? (unsigned)uxTaskGetStackHighWaterMark(g_flush_task_hdl) : 0,
                  g_touch_task_hdl ? (unsigned)uxTaskGetStackHighWaterMark(g_touch_task_hdl) : 0);
    Serial.printf("[狀態] 畫面方向：%s（鎖定角度 %.1f 度，目前陀螺儀 %.1f 度）\n",
                  g_auto_rotate ? "自動旋轉" : "固定方向",
                  (float)g_lock_angle * 57.29578f, g_angle_rad * 57.29578f);
    Serial.printf("[狀態] 音量 %d%%  觸控%s（晶片 ID 0x%02X，偵測到 %u 次觸碰）\n",
                  (int)g_volume_pct, g_touch_seen ? "可用" : "尚未回應", g_touch_chip_id, (unsigned)g_touch_downs);
    Serial.printf("[狀態] USB 傳輸轉交給 USB task：%u 次（等不到完成 %u 次）  被電腦重置 %u 次\n",
                  (unsigned)g_usb_xfer_fwd, (unsigned)g_usb_xfer_fwd_to, (unsigned)g_usb_unmounts);
    Serial.printf("[狀態] SD 指令：等 ready 逾時 %u 次（當時狀態 0x%x）  救回重讀成功 %u 次  指令錯誤 %u 次（最後 CMD%u, 0x%x）\n",
                  (unsigned)g_sd_ready_timeouts, (unsigned)g_sd_timeout_status, (unsigned)g_sd_recoveries,
                  (unsigned)g_sd_cmd_errors, (unsigned)g_sd_last_err_op, (unsigned)g_sd_last_cmd_err);
    if (g_msc_t_enter) {
        auto rel = [](uint32_t t) { return t ? (long)(t - g_msc_t_enter) : -1L; };
        Serial.printf("[時間軸] 進入後：第一次詢問 %ld ms、送出媒體已更換 %ld ms、第一次讀取 %ld ms\n",
                      rel(g_msc_t_first_tur), rel(g_msc_t_ua), rel(g_msc_t_first_read));
        Serial.print("[時間軸] 每秒讀取次數：");
        for (int i = 0; i < 40; i++) Serial.printf("%u ", (unsigned)g_msc_hist[i]);
        Serial.println();
    }
    print_diag();
    for (int i = 0; i < g_img_count; i++) Serial.printf("  %2d %s\n", i, g_img_paths[i]);
}

// =============================================================================
// 掛載儲存裝置：SD 卡優先，失敗改用內建 Flash
// =============================================================================
static bool fs_start() {
    if (sd_mount()) {
        g_fs = &SDCARD; g_root = SD_MOUNT; g_use_sd = true;
        return true;
    }
    g_use_sd = false;
    // formatOnFail=true：首次使用空白 Flash 時自動格式化
    if (!FFat.begin(true, "/ffat", 10, "fatfs")) {
        Serial.println("[Flash] FFat 挂載失敗！");
        return false;
    }
    g_fs = &FFat; g_root = "/ffat";
    Serial.printf("[Flash] 沒有 SD 卡，改用內建 Flash，可用: %llu KB / %llu KB\n",
                  FFat.freeBytes() / 1024ULL,
                  FFat.totalBytes() / 1024ULL);
    return true;
}

// =============================================================================
// setup / loop
// =============================================================================
void setup() {
    boot_fixup_soft_reset();           // 軟體重開機 → 補一次完全重置（等同按 RESET，見 usb_msc.h）
    uev_boot();                        // USB 黑盒子：保存上次紀錄（要在 USB 有動作之前）
    usb_boot_clean_attach();           // 先讓電腦看到「拔掉」再接上（見 usb_msc.h）
    // USB 必須在所有內容之前初始化（包括 Serial 节點就緒就緒）
    usb_msc_begin();

    Serial.begin(115200);
    uint32_t t0 = millis();
    while (!Serial && millis() - t0 < 2000) delay(10);
    Serial.println("\n=== GIF / MJPEG 播放器 ===");
    Serial.printf("[韌體] 版本 %s（識別碼 %s），從程式區 %s 開機\n",
                  fw_running_stamp_text(), fw_running_id(), fw_running_slot());
    diag_boot();
    crash_record_boot();
    Serial.println("[提示] 長按按鈕 (GPIO0) 3 秒→進入 USB 隨身碟模式");

    pinMode(BTN_PIN,  INPUT_PULLUP);    // 電池供電控制按鍵（GPIO 0，按下 = LOW）
    pinMode(BTN2_PIN, INPUT_PULLUP);    // 播放模式切換按鍵（GPIO 6，按下 = LOW）

    // ── 重開機進入隨身碟模式：只啟動螢幕 + SD + USB，播放相關全部不啟動 ──────────
    bool boot_usb = (g_boot_usb_magic == BOOT_USB_MAGIC);
    g_boot_usb_magic = 0;              // 立刻清掉：隨身碟模式中若當機重開 → 回到播放
    if (boot_usb) {
        Wire.begin(I2C_SDA, I2C_SCL, 400000UL);
        ioExpander.begin();            // SD 卡的 D3 腳在 IO 擴充晶片上
        backlight_init();
        ioExpander.resetLCD();
        ioExpander.resetTouch();
        if (display_init()) display_fill_screen(0xFFE0);   // 黃屏 = 隨身碟模式準備中
        start_usb_mode_at_boot();
        // 隨身碟模式：主迴圈或 CPU0 閒置工作卡住 10 秒 → 強制重開（不用再按 RESET）
        esp_task_wdt_init(10, true);
        esp_task_wdt_add(nullptr);
        return;
    }

    g_frameBuf    = nullptr;  // 由 show_gif() 初始化

#ifdef ANIMATEDGIF_TURBO_DICT_PATCH
    g_turbo_dict = (uint8_t *)heap_caps_malloc(GIF_TURBO_DICT_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif

    const size_t frame_sz = (size_t)SCREEN_WIDTH * SCREEN_HEIGHT * sizeof(uint16_t);
    g_psram_buf[0] = (uint16_t*)ps_malloc(frame_sz);
    g_psram_buf[1] = (uint16_t*)ps_malloc(frame_sz);
    if (!g_psram_buf[0] || !g_psram_buf[1]) {
        Serial.println("[WARN] PSRAM 幀緩衝分配失敗，GIF 無法播放");
    } else {
        memset(g_psram_buf[0], 0, frame_sz);
        memset(g_psram_buf[1], 0, frame_sz);
        Serial.printf("[INFO] psram_buf[0]=%p [1]=%p  各 %u KB，內部 SRAM 可用 %u KB（最大區塊 %u KB）\n",
                      g_psram_buf[0], g_psram_buf[1], (unsigned)(frame_sz / 1024),
                      (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                      (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
    }

    // FreeRTOS：建立 flush 佇列 + 信號量 + Core0 flush task
    g_flush_queue     = xQueueCreate(1, sizeof(FlushReq));
    g_sema_flush_done = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(
        flush_task,                  // 函式
        "gif_flush",                 // 名稱
        4096,                        // stack（bytes）
        nullptr,                     // arg
        FLUSH_TASK_PRIO,             // 高優先度（僅次於影片預讀 task，後者大多在等 SD DMA）
        &g_flush_task_hdl,           // handle
        0                            // CPU Core 0
    );

    Wire.begin(I2C_SDA, I2C_SCL, 400000UL);
    bool tca_ok = ioExpander.begin();
    Serial.printf("[TCA9554] %s\n", tca_ok ? "OK" : "FAIL");

    backlight_init();
    ioExpander.resetLCD();
    ioExpander.resetTouch();
    touch_begin();                // 觸控晶片剛重置完還醒著，趁現在設定（一定要在螢幕初始化之前：
                                  // 實測在螢幕初始化之後再重置觸控，螢幕會跟著變成全黑、背燈亮著）

    if (!display_init()) {
        Serial.println("[Display] 初始化失敗");
        while (true) delay(1000);
    }
    display_fill_screen(0x0000);

    if (!fs_start()) {
        display_fill_screen(0xF800);    // 紅屏 = 儲存裝置錯誤
        while (true) delay(1000);
    }

    if (g_use_sd) sd_update_check();    // SD 卡上有新的 firmware.bin → 更新後重開機（見 sd_update.h）

    scan_images();

    if (g_img_count == 0) {
        Serial.printf("[%s] 沒有 GIF / AVI，請長按 BOOT 3 秒進入 USB 隨身碟模式傳檔\n", storage_name());
        display_fill_screen(0x001F);    // 藍屏 = 無圖片
    }

    // 初始化陀螺儀（Wire.begin 已在上方執行）
    qmi8658_init();
    load_auto_rotate();
    btn2_start();
    volume_touch_start();
}

// =============================================================================
// USB 模式切換：長按 3 秒進入 / 已在 USB 模式就長按離開
// =============================================================================
static void check_usb_toggle() {
    bool by_serial = false;
    if (usb_msc_active() && g_msc_eject_req) {   // 電腦端按了「退出」
        g_msc_eject_req = false;
        Serial.println("[USB] 電腦已退出磁碟機 → 回到播放");
        by_serial = true;                         // 走同一段離開流程
    } else
    if (Serial.available()) {
        int c = Serial.read();
        if (c == 'i') print_status();
        if (c == 'e') uev_print();
        if (c == 'r') usb_clean_restart();
        if (c == 'R') esp_restart();
        by_serial = (c == 'u');          // 序列埠指令 'u'：切換 USB 模式
    }
    if (!by_serial) {
        if (digitalRead(BTN_PIN) != LOW) return;

        // 長按計時
        uint32_t t = millis();
        while (digitalRead(BTN_PIN) == LOW) {
            delay(10);
            if (millis() - t >= 3000) break;
        }
        uint32_t held_ms = millis() - t;

        if (held_ms < 3000) return;  // 短按：不理會（由 gif 跳幀處理）
        btn_wait_release();
    }

    if (!usb_msc_active()) {
        // ── 進入 USB 模式 ──────────────────────────────────────────────
        enter_usb_mode();
    } else {
        // ── 離開 USB 模式：收好隨身碟（Flash 模式會等寫回完成）→ 重開機回到播放 ──
        Serial.println("[USB] 離開 USB 模式，重新掛載儲存裝置...");
        usb_msc_leave();
        display_fill_screen(0x0000);
        if (fs_start()) {
            if (g_use_sd) sd_update_check();   // 剛從電腦放了新的 firmware.bin → 直接更新（見 sd_update.h）
            g_img_count = 0;
            scan_images();
            if (g_img_count == 0) display_fill_screen(0x001F);  // 藍屏 = 沒有檔案
        } else {
            display_fill_screen(0xF800);  // 紅屏 = 儲存裝置錯誤
        }
    }
}

// =============================================================================
// 診斷看門狗（USB 隨身碟模式）：讀寫卡住 3 秒或 USB 斷線 5 秒 → 記錄原因並重新開機
//   紀錄放在 RTC 記憶體（軟體重開機後還在），開機後用序列埠 'i' 可以看到
// =============================================================================
RTC_NOINIT_ATTR static uint32_t g_diag_magic;
RTC_NOINIT_ATTR static char     g_diag_text[480];
static char g_diag_last[480] = "";   // 開機時從 RTC 複製出來

static void diag_restart(const char *why) {
    uint32_t now = millis(), since = g_sd_inflight_since;
    int32_t inflight_ms = since ? (int32_t)(now - since) : -1;
    char trace[220];
    sd_trace_dump(trace, sizeof(trace));
    snprintf(g_diag_text, sizeof(g_diag_text),
             "%s | %c lba=%u n=%u 讀%u 寫%u | 進行中CMD%u %dms 共%u指令 錯%u | 最近(指令/ms/回應): %s",
             why, g_msc_last_op, (unsigned)g_msc_last_lba, (unsigned)g_msc_last_n,
             (unsigned)g_msc_reads, (unsigned)g_msc_writes,
             (unsigned)g_sd_inflight_op, (int)inflight_ms, (unsigned)g_sd_trace_n,
             (unsigned)g_sd_cmd_errors, trace);
    g_diag_magic = 0xD1A6C0DE;
    usb_clean_restart();
}

// 軟體重開機後：把重開原因與看門狗紀錄存進 NVS（flash），再做一次完全重置。
// （完全重置會清掉 RTC 記憶體，所以要先存；只有軟體重開時才寫 flash，次數很少）
static void boot_fixup_soft_reset() {
    if (!usb_boot_was_soft_reset()) return;
    Preferences p;
    if (p.begin("usbdiag", false)) {
        p.putUInt("rr", (uint32_t)rtc_get_reset_reason(0));
        p.putUInt("rn", p.getUInt("rn", 0) + 1);
        if (g_diag_magic == 0xD1A6C0DE) {
            g_diag_text[sizeof(g_diag_text) - 1] = 0;
            p.putString("wd", g_diag_text);
        }
        p.end();
    }
    g_diag_magic = 0;
    usb_full_reset();
}

// =============================================================================
// 當機紀錄：程式當掉時，系統會把現場存進 flash 的 coredump 分割區（partitions.csv）。
//   下次開機在這裡讀出重點（哪個工作、當在哪個位址、呼叫路徑），存進 NVS 後清掉現場。
//   序列埠指令 'i' 會顯示最後一次的紀錄；位址可以用 firmware.elf 查出是哪一行程式：
//     xtensa-esp32s3-elf-addr2line -pfiaC -e .pio/build/esp32s3_media/firmware.elf <位址…>
//   （要用當機當時那一版的 firmware.elf，紀錄裡有韌體版本可以對照）
// =============================================================================
static char g_crash_text[320] = "";
static uint32_t g_crash_count = 0;

static void crash_record_boot() {
    Preferences p;
    if (esp_core_dump_image_check() == ESP_OK) {
        esp_core_dump_summary_t *sm = (esp_core_dump_summary_t *)malloc(sizeof(esp_core_dump_summary_t));
        if (sm && esp_core_dump_get_summary(sm) == ESP_OK) {
            int n = snprintf(g_crash_text, sizeof(g_crash_text),
                             "韌體 %s｜工作 %s｜位址 0x%08x｜原因碼 %u（存取位址 0x%08x）｜呼叫路徑%s",
                             fw_running_stamp_text(), sm->exc_task, (unsigned)sm->exc_pc,
                             (unsigned)sm->ex_info.exc_cause, (unsigned)sm->ex_info.exc_vaddr,
                             sm->exc_bt_info.corrupted ? "（不完整）" : "");
            for (uint32_t i = 0; i < sm->exc_bt_info.depth && i < 16 && n < (int)sizeof(g_crash_text) - 12; i++)
                n += snprintf(g_crash_text + n, sizeof(g_crash_text) - n, " 0x%08x", (unsigned)sm->exc_bt_info.bt[i]);
        } else {
            strlcpy(g_crash_text, "有當機現場但讀不出摘要", sizeof(g_crash_text));
        }
        free(sm);
        esp_core_dump_image_erase();
        if (p.begin("usbdiag", false)) {
            g_crash_count = p.getUInt("cn", 0) + 1;
            p.putUInt("cn", g_crash_count);
            p.putString("cd", g_crash_text);
            p.end();
        }
        Serial.printf("[當機紀錄] 上次執行時當機：%s\n", g_crash_text);
    } else if (p.begin("usbdiag", true)) {
        g_crash_count = p.getUInt("cn", 0);
        strlcpy(g_crash_text, p.getString("cd", "").c_str(), sizeof(g_crash_text));
        p.end();
    }
}

static void diag_boot() {
    if (g_diag_magic == 0xD1A6C0DE) {
        g_diag_text[sizeof(g_diag_text) - 1] = 0;
        strlcpy(g_diag_last, g_diag_text, sizeof(g_diag_last));
        g_diag_magic = 0;
    }
    print_diag();
}

static void print_diag() {
    Serial.printf("[狀態] 重開原因 %d  上次看門狗紀錄：%s\n", (int)esp_reset_reason(),
                  g_diag_last[0] ? g_diag_last : "無");
    usb_health_print();
    Serial.printf("[狀態] 當機紀錄累計 %u 次  最後一次：%s\n", (unsigned)g_crash_count,
                  g_crash_text[0] ? g_crash_text : "無");
    Preferences p;
    if (p.begin("usbdiag", true)) {
        Serial.printf("[狀態] 軟體重開機累計 %u 次（最後一次原因碼 %u）  當時紀錄：%s\n",
                      (unsigned)p.getUInt("rn", 0), (unsigned)p.getUInt("rr", 0),
                      p.getString("wd", "無").c_str());
        p.end();
    }
}

static void usb_mode_watchdog() {
    static uint32_t unmounted_since = 0;
    // 「卡住」= 讀寫進行中，且連續 20 秒都沒有任何一次讀寫完成。
    // （SD 卡寫入燒錄可能忙好幾秒，SD 層最多等 15 秒，這裡要比它長）
    // （不能只看「這次讀寫開始多久」：電腦大量讀取時 USB task 佔滿 CPU，本迴圈可能
    //   被擱置好幾秒，回來時拿到的是舊的開始時間，會誤判成卡住。）
    static uint32_t stuck_since = 0, last_done = 0;
    uint32_t done = g_msc_reads + g_msc_writes;
    if (g_msc_busy_since && done == last_done) {
        if (!stuck_since) stuck_since = millis() | 1;
        else if (millis() - stuck_since > 20000) diag_restart("SD 讀寫卡住超過 20 秒（期間沒有完成任何讀寫）");
    } else {
        stuck_since = 0;
    }
    last_done = done;
    if (g_usbd_beat && millis() - g_usbd_beat > 8000) {
        // 記下 USB task 的狀態與兩個核心當下在跑誰（找出是誰卡住它）
        static const char *st_name[] = { "執行中", "可執行", "等待中", "暫停", "已刪除", "?" };
        int st = g_usbd_task ? (int)eTaskGetState(g_usbd_task) : 5;
        if (st < 0 || st > 5) st = 5;
        TaskHandle_t c0 = xTaskGetCurrentTaskHandleForCPU(0), c1 = xTaskGetCurrentTaskHandleForCPU(1);
        char why[200];
        snprintf(why, sizeof(why),
                 "USB task 停住 8 秒（在 %c，狀態 %s，優先 %u，SD守門 %c%u）核心0=%s 核心1=%s",
                 g_usbd_stage, st_name[st],
                 g_usbd_task ? (unsigned)uxTaskPriorityGet(g_usbd_task) : 0,
                 g_sd_guard_where, (unsigned)g_sd_guard_op,
                 c0 ? pcTaskGetName(c0) : "-", c1 ? pcTaskGetName(c1) : "-");
        diag_restart(why);
    }
    if (!tud_mounted()) {
        if (!unmounted_since) unmounted_since = millis() | 1;
        else if (millis() - unmounted_since > 5000) diag_restart("USB 斷線超過 5 秒");
    } else {
        unmounted_since = 0;
    }
}

void loop() {
    // ── USB 模式中：等待長按離開 ────────────────────────────────────────────
    if (usb_msc_active()) {
        esp_task_wdt_reset();
        if (USB_EXTRAS) usb_status_draw();
        usb_mode_watchdog();
        usb_health_check();
        check_usb_toggle();
        delay(50);
        return;
    }

    // ── 無 GIF 時：等待長按進入 USB ────────────────────────────────────────
    if (g_img_count == 0) {
        usb_health_check();
        check_usb_toggle();
        delay(500);
        return;
    }

    static int idx = 0;
    if (idx >= g_img_count) idx = 0;   // 重新掃描後檔案數可能變少
    bool user_skip = show_media(g_img_paths[idx]);
    if (usb_msc_active()) return;      // 播放中長按進了 USB 模式
    // 決定下一張索引：
    //   使用者按鍵 → 任何模式都推進（單一模式也可手動切換）
    //   計時自動切換 → 依模式決定
    if (g_play_mode == MODE_SINGLE && !user_skip) {
        // 單一模式且非按鍵 → idx 保持不動
    } else if (g_play_mode == MODE_RANDOM && !user_skip) {
        // 隨機模式且非按鍵 → 隨機跳
        if (g_img_count > 1) {
            int r;
            do { r = (int)(esp_random() % (uint32_t)g_img_count); } while (r == idx);
            idx = r;
        }
    } else {
        // 循環模式，或任意模式下按鍵 → 順序推進
        idx = (idx + 1) % g_img_count;
    }
}

