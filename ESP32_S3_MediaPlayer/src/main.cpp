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
#include "ctl_overlay.h"          // 播放控制圖示與時間數字（tools/make_ctl_overlay.py 產生）
#include "list_font.h"            // 播放清單顯示檔名用的點陣字型（內建在韌體裡）
#include "touch_input.h"
#include "sd_update.h"
#ifndef PROJECT_SWITCH
#define PROJECT_SWITCH 1          // 專案切換（只在本機版；公開版由發布工具拿掉）
#endif
#if PROJECT_SWITCH
#define DUAL_APP_SELF "player"
#include "dual_app.h"             // 與ESP32電子姬共存：兩鍵按住 5 秒切換（見 dual_app.h）
#endif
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
    if (!(v & 15)) {                 // 只調暗（底色）：三個顏色各右移 2 位一次做完（遮掉跨到隔壁顏色的位元）
        p = (uint16_t)((p >> 2) & 0x39E7);
        return (uint16_t)((p >> 8) | (p << 8));
    }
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

// 只疊白色（不調暗）：a = 白色濃度 0–15；像素是螢幕用的位元組順序
static inline uint16_t ovl_white(uint16_t be, uint8_t a15) {
    uint16_t p = (uint16_t)((be >> 8) | (be << 8));
    uint32_t r = p >> 11, g = (p >> 5) & 63, b = p & 31;
    const uint32_t a = a15 * 17;
    r += ((31 - r) * a + 128) >> 8;
    g += ((63 - g) * a + 128) >> 8;
    b += ((31 - b) * a + 128) >> 8;
    p = (uint16_t)((r << 11) | (g << 5) | b);
    return (uint16_t)((p >> 8) | (p << 8));
}

// 把「轉正後畫面」上的一塊矩形 [X0,X0+OW)×[Y0,Y0+OH) 疊到已經旋轉好的一段螢幕列上
//   只處理落在 [y0, y0+h) 的列；chunk 指向螢幕第 y0 列；cs / sn 與 rotate_rows 用的是同一組。
//   pix(ux, uy, d)：(ux, uy) = 矩形內的座標，d = 要修改的螢幕像素
template <typename F>
static inline void draw_rot_rect(uint16_t *chunk, int y0, int h, float cs, float sn,
                                 int X0, int Y0, int OW, int OH, F pix) {
    const int   W  = SCREEN_WIDTH, H = SCREEN_HEIGHT;
    const float cx = W * 0.5f, cy = H * 0.5f;

    // 矩形中心（相對螢幕中心）→ 轉到螢幕實體座標，取外接範圍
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
        // 這一列上，來源座標是 x 的一次函數：sx = sx0 + cs*x，sy = sy0 + sn*x。
        // 先解出「落在矩形內」的 x 區間，只處理那一段（外接方形有大半是不相干的像素）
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
            const uint32_t ux = (uint32_t)((sxf >> 16) - X0);
            const uint32_t uy = (uint32_t)((syf >> 16) - Y0);
            if (ux < (uint32_t)OW && uy < (uint32_t)OH) pix(ux, uy, *d);
            sxf += csf;
            syf += snf;
        }
    }
}

// 底色範圍（bit7）內調暗，再疊上白色（低 4 位）— 提示膠囊、控制圖示、時間都用這種點陣
static void draw_ovl_map(uint16_t *chunk, int y0, int h, float cs, float sn,
                         const uint8_t *map, int X0, int Y0, int OW, int OH) {
    draw_rot_rect(chunk, y0, h, cs, sn, X0, Y0, OW, OH,
                  [map, OW](uint32_t ux, uint32_t uy, uint16_t &d) {
                      const uint8_t v = map[uy * OW + ux];
                      if (v & 0x80) d = ovl_blend(d, v);
                  });
}

static void draw_mode_overlay_rows(uint16_t *chunk, int y0, int h,
                                   float cs, float sn, int mode) {
    draw_ovl_map(chunk, y0, h, cs, sn, k_mode_ovl[mode], MODE_OVL_X0, MODE_OVL_Y0, MODE_OVL_W, MODE_OVL_H);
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
//   亮度：左側圓弧，做法相同（往上滑變亮）。
//   進度：下方圓弧（只有影片），左右滑動拖曳，放開才跳過去。
#define VOL_ARC_DEG     80.0f     // 音量 / 亮度條涵蓋的角度（左右正中上下各 40 度，和下方進度條之間各留 10 度）；滑過這麼多 = 0 → 100
#define PROG_ARC_DEG    80.0f     // 進度條涵蓋的角度（正下方左右各 40 度）
#define VOL_ARC_R0      150       // 圓弧條的內 / 外半徑（畫面座標，中心在 180,180）
#define VOL_ARC_R1      165
#define VOL_TOUCH_R_MIN 105.0f    // 觸碰起點離中心至少這麼遠才算圓弧手勢；更裡面 = 點一下的區域
#define VOL_SHOW_MS     1500      // 放開後音量 / 亮度條還顯示多久
// 觸碰起點的角度（0 = 畫面正右方，往上為正）決定是哪一種手勢：
//   右 -45～70 度 = 音量；左 110～180、-180～-135 度 = 亮度；下 -135～-45 度 = 進度；正上方不使用
//   （分界在圓弧之間空隙的正中間）
#define ZONE_VOL_LO    -45.0f
#define ZONE_VOL_HI     70.0f
#define ZONE_BRI_LO    110.0f
#define ZONE_BRI_HI   -135.0f

static volatile uint32_t g_vol_show_until = 0;
static volatile float    g_view_cs = 1.0f, g_view_sn = 0.0f;   // 目前畫面用的旋轉（flush_rotated 每幀更新）
static volatile uint32_t g_touch_downs = 0;                    // 診斷：偵測到幾次觸碰
static TaskHandle_t      g_touch_task_hdl = nullptr;           // 診斷：看觸控工作的堆疊餘量

// 圓弧條對照表（畫面座標裡的一塊矩形）：0 = 不在弧上；1–255 = 沿著圓弧的位置
struct ArcMap { uint8_t *map = nullptr; int x0 = 0, y0 = 0, w = 0, h = 0; };
static ArcMap g_vol_arc, g_bri_arc, g_prog_arc;

//   center_deg = 圓弧中心的角度，half_deg = 往兩邊各多少度；
//   dir = +1：角度增加的方向（逆時針）數值變大；-1：反過來
static void arc_map_init(ArcMap &a, float center_deg, float half_deg, int dir) {
    const float cx = SCREEN_WIDTH * 0.5f, cy = SCREEN_HEIGHT * 0.5f;
    const float d2r = (float)M_PI / 180.0f;
    float xa = SCREEN_WIDTH, ya = SCREEN_HEIGHT, xb = 0, yb = 0;
    for (float t = -half_deg; t <= half_deg + 0.01f; t += 1.0f) {
        for (int k = 0; k < 2; k++) {
            const float r = k ? VOL_ARC_R1 : VOL_ARC_R0, ang = (center_deg + t) * d2r;
            const float x = cx + r * cosf(ang), y = cy - r * sinf(ang);
            if (x < xa) xa = x;
            if (x > xb) xb = x;
            if (y < ya) ya = y;
            if (y > yb) yb = y;
        }
    }
    a.x0 = (int)xa - 2; a.y0 = (int)ya - 2;
    if (a.x0 < 0) a.x0 = 0;
    if (a.y0 < 0) a.y0 = 0;
    a.w = (int)xb + 3 - a.x0; a.h = (int)yb + 3 - a.y0;
    if (a.x0 + a.w > SCREEN_WIDTH) a.w = SCREEN_WIDTH - a.x0;
    if (a.y0 + a.h > SCREEN_HEIGHT) a.h = SCREEN_HEIGHT - a.y0;
    a.map = (uint8_t *)ps_malloc((size_t)a.w * a.h);
    if (!a.map) return;
    for (int y = 0; y < a.h; y++) {
        for (int x = 0; x < a.w; x++) {
            const float dx = a.x0 + x + 0.5f - cx, dy = a.y0 + y + 0.5f - cy;
            const float r  = sqrtf(dx * dx + dy * dy);
            float d = atan2f(-dy, dx) / d2r - center_deg;          // 和圓弧中心差幾度
            while (d > 180) d -= 360;
            while (d < -180) d += 360;
            uint8_t v = 0;
            if (r >= VOL_ARC_R0 && r <= VOL_ARC_R1 && fabsf(d) <= half_deg)
                v = (uint8_t)(1 + (int)((d * dir + half_deg) / (2 * half_deg) * 254.0f));
            a.map[y * a.w + x] = v;
        }
    }
}

// 把圓弧條疊到已經旋轉好的一段畫面上：填滿的部分（位置 ≤ thr）= 白色；其餘 = 把影片調暗（看得出軌道）
static void draw_arc_rows(uint16_t *chunk, int y0, int h, float cs, float sn, const ArcMap &a, int thr) {
    if (!a.map) return;
    const uint8_t *map = a.map;
    const int OW = a.w;
    draw_rot_rect(chunk, y0, h, cs, sn, a.x0, a.y0, a.w, a.h,
                  [map, OW, thr](uint32_t ux, uint32_t uy, uint16_t &d) {
                      const uint8_t v = map[uy * OW + ux];
                      if (v) d = ((int)v <= thr) ? (uint16_t)0xFFFF : ovl_blend(d, 0x80);
                  });
}
static inline int arc_thr_pct(int pct)       { return pct <= 0 ? 0 : 1 + pct * 254 / 100; }
static inline int arc_thr_permille(int pm)   { return pm <= 0 ? 0 : 1 + pm * 254 / 1000; }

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

// =============================================================================
// 亮度：背光 PWM，5–100%（太暗會以為當機，所以最低 5%）；存在 NVS
// =============================================================================
#define BRI_MIN_PCT 5
static volatile int      g_bright_pct = 78;      // 預設約等於舊版固定的 200/255
static volatile uint32_t g_bri_show_until = 0;

static void bright_apply() { backlight_set((uint8_t)(g_bright_pct * 255 / 100)); }

static void bright_set(int v) {
    if (v < BRI_MIN_PCT) v = BRI_MIN_PCT;
    if (v > 100) v = 100;
    g_bright_pct = v;
    bright_apply();
    g_bri_show_until = millis() + VOL_SHOW_MS;
}

static void bright_save() {
    Preferences p;
    if (p.begin("player", false)) { p.putInt("bright", g_bright_pct); p.end(); }
}

static void bright_load() {
    Preferences p;
    if (p.begin("player", true)) { g_bright_pct = p.getInt("bright", 78); p.end(); }
    if (g_bright_pct < BRI_MIN_PCT || g_bright_pct > 100) g_bright_pct = 78;
    bright_apply();
}

// =============================================================================
// 播放控制（觸控 / 序列埠送指令，播放迴圈取走執行）
//   點畫面中間 = 暫停 / 繼續；點左邊 / 右邊 = 倒退 / 快轉 10 秒（GIF：上一個 / 下一個）
//   沿下方圓弧左右滑 = 拖曳進度（放開才跳）
//   控制介面：圓形按鈕圖示、下方進度條、時間（目前 / 全長），都跟著畫面轉正
// =============================================================================
#define CTL_SHOW_MS   3000        // 操作後進度條與時間顯示多久（暫停中一直顯示）
#define ICON_SHOW_MS  700         // 倒退 / 快轉圖示顯示多久
#define SKIP_SEC      10          // 點左右一次跳幾秒
#define SCRUB_PREVIEW_MS 80       // 拖曳進度條時，最快每隔多久跳一次預覽畫面
#define TAP_MAX_MS    400         // 按下到放開在這個時間內、移動不超過 TAP_MAX_MOVE 才算「點一下」
#define TAP_MAX_MOVE  25.0f
#define TAP_SIDE_X    40.0f       // 點的位置離中心左右超過這麼多 = 點左邊 / 右邊

static volatile int32_t  g_touch_tap  = 0;        // 觸控：1 = 點左邊、2 = 點中間、3 = 點右邊
static volatile int32_t  g_cmd_pause  = 0;        // 序列埠：切換暫停
static volatile int32_t  g_cmd_skip   = 0;        // 序列埠：往後 / 往前幾次（每次 SKIP_SEC 秒）
static volatile int32_t  g_cmd_seek_ms = -1;      // 跳到這個時間（毫秒）；-1 = 沒有
static volatile bool     g_paused     = false;
static volatile bool     g_go_prev    = false;    // 播放迴圈結束時要回到上一個檔案
static volatile uint32_t g_pos_ms = 0, g_dur_ms = 0;   // 目前影片的位置 / 全長；全長 0 = 沒有進度條（GIF）
static volatile bool     g_seekable   = false;
static volatile bool     g_scrubbing  = false;    // 正在沿下方圓弧拖曳
static volatile uint32_t g_scrub_ms   = 0;        // 拖曳中預覽的位置
static volatile uint32_t g_ctl_show_until = 0;
static volatile int32_t  g_icon = -1, g_icon_x = 180;
static volatile uint32_t g_icon_until = 0;

// ── 選單（兩層，內容見下面「選單」那一段）：長按畫面中間開啟；上下滑捲動，放開時對齊到最近的一行；
//   正中間那一行（有底色條、字最亮）= 選中的那一行，點畫面任何地方就選它（螢幕小，不用對準）。
//   退出：短按 BOOT 鍵回上一層、再長按一次中間，或 10 秒沒操作自動關閉。
//   畫面：中間一個深色圓，文字一行一行置中排列（越靠上下邊緣可用寬度越窄，太長就截斷）。
#define LONG_PRESS_MS  600        // 按住不動這麼久 = 長按
#define LIST_R         148        // 清單圓的半徑（外面一圈留給音量 / 亮度 / 進度的滑動手勢）
#define LIST_D         (LIST_R * 2)
#define LIST_ROW_H     36         // 每行高度
#define LIST_TEXT_R    136        // 文字不超出這個半徑
#define LIST_TOUCH_R   140.0f     // 清單開著時，離中心這麼近的觸碰都算清單的操作
#define LIST_IDLE_MS   10000
#define LIST_DRAG_MIN  10.0f      // 手指移動超過這麼多才開始捲動（避免點一下時抖動）

static volatile bool    g_list_open      = false;
static volatile int32_t g_list_toggle    = 0;     // 觸控：長按中間
static volatile int32_t g_list_scroll_px = 0;     // 觸控：累積的上下拖曳量（畫面像素，往下為正）
static volatile int32_t g_list_tap       = 0;     // 觸控：點了清單（= 選正中間那一行）
static volatile int32_t g_list_release   = 0;     // 觸控：拖曳後放開（對齊到最近的一行）
static volatile int32_t g_jump_to        = -1;    // 播放迴圈結束時要跳到第幾個檔案
static int  g_play_idx = 0;                       // 目前播放第幾個檔案（loop 設定）
static volatile uint32_t g_list_renders = 0, g_list_render_us = 0, g_list_draw_us = 0, g_list_draws = 0;   // 診斷
static uint8_t *g_list_map = nullptr;             // 清單點陣（PSRAM，LIST_D × LIST_D，每像素 1 byte），內容變了才重畫
static uint8_t *g_list_map4 = nullptr;            // 同一份壓成每像素 4 bits，放內部 SRAM，送畫面工作每幀讀這份
//   （8-bit 那份放 PSRAM 每幀疊一次要 30 多 ms：和影片解碼搶 PSRAM；內部 SRAM 快很多。
//     清單開著時才配置，關掉後在 fill_overlay_req 釋放，不佔 GIF 解碼要用的內部 SRAM）
//   4-bit 值：0 = 圓外；1–15 = 圓內，白色濃度 (n-1)×15/14
//   疊上畫面分兩步（逐點旋轉換算很慢，8 萬多個像素每幀要 30 多 ms）：
//     ① 深色圓底：圓心就在螢幕中心，轉到哪都一樣 → 直接按螢幕座標一段一段調暗，不用換算
//     ② 文字和底色條：只在記下來的幾個矩形（每行文字的範圍）裡逐點換算
struct ListRect { int16_t x0, y0, w, h; };
#define LIST_MAX_RECTS 24
static ListRect g_list_rects[LIST_MAX_RECTS];
static int      g_list_nrects = 0;
static void list_render();
static bool list_poll();
static void list_set_open(bool open);
static void menu_back();

struct PlayerCmd { bool pause = false; int skip = 0; int32_t seek_ms = -1; };

// 取走累積的控制指令（觸控工作的優先度較高，用原子交換避免漏掉）
static PlayerCmd take_player_cmd() {
    PlayerCmd c;
    const int32_t tap = __atomic_exchange_n(&g_touch_tap, 0, __ATOMIC_SEQ_CST);
    if (tap == 2) c.pause = true;
    else if (tap == 1) c.skip = -1;
    else if (tap == 3) c.skip = 1;
    if (__atomic_exchange_n(&g_cmd_pause, 0, __ATOMIC_SEQ_CST)) c.pause = !c.pause;
    c.skip += __atomic_exchange_n(&g_cmd_skip, 0, __ATOMIC_SEQ_CST);
    c.seek_ms = __atomic_exchange_n(&g_cmd_seek_ms, -1, __ATOMIC_SEQ_CST);
    return c;
}

static void show_icon(int icon, int x) {
    g_icon = icon; g_icon_x = x;
    g_icon_until = millis() + ICON_SHOW_MS;
}

// 「1:23 / 4:56」（一小時以上：「1:02:03 / 2:22:03」）
static int fmt_time(char *o, size_t n, uint32_t ms, bool hours) {
    const uint32_t t = ms / 1000;
    return hours ? snprintf(o, n, "%u:%02u:%02u", (unsigned)(t / 3600), (unsigned)(t / 60 % 60), (unsigned)(t % 60))
                 : snprintf(o, n, "%u:%02u", (unsigned)(t / 60), (unsigned)(t % 60));
}

// 時間膠囊：PSRAM 一塊 TIME_OVL_W × TIME_OVL_H 的點陣，文字變了才重畫
static uint8_t *g_time_map = nullptr;
static char     g_time_text[32] = "";

static void time_map_render(const char *txt) {
    if (!g_time_map && !(g_time_map = (uint8_t *)ps_malloc(TIME_OVL_W * TIME_OVL_H))) return;
    const float r = TIME_OVL_H * 0.5f;
    for (int y = 0; y < TIME_OVL_H; y++) {             // 膠囊底色
        for (int x = 0; x < TIME_OVL_W; x++) {
            float dx = r - x - 0.5f;
            if (x + 0.5f - (TIME_OVL_W - r) > dx) dx = x + 0.5f - (TIME_OVL_W - r);
            if (dx < 0) dx = 0;
            const float dy = y + 0.5f - r;
            g_time_map[y * TIME_OVL_W + x] = (dx * dx + dy * dy <= r * r) ? 0x80 : 0;
        }
    }
    int w = 0;
    for (const char *c = txt; *c; c++) {
        const char *f = strchr(k_time_chars, *c);
        if (f) w += k_time_glyph_adv[f - k_time_chars];
    }
    int gx = (TIME_OVL_W - w) / 2;
    const int gy = (TIME_OVL_H - TIME_GLYPH_H) / 2;
    for (const char *c = txt; *c; c++) {
        const char *f = strchr(k_time_chars, *c);
        if (!f) continue;
        const int gi = f - k_time_chars;
        for (int y = 0; y < TIME_GLYPH_H; y++) {
            const int ty = gy + y;
            if (ty < 0 || ty >= TIME_OVL_H) continue;
            for (int x = 0; x < TIME_GLYPH_W; x++) {
                const int tx = gx + x;
                if (tx < 0 || tx >= TIME_OVL_W) continue;
                const uint8_t v = k_time_glyph[gi][y * TIME_GLYPH_W + x];
                uint8_t &d = g_time_map[ty * TIME_OVL_W + tx];
                if (v && (d & 0x80) && v > (d & 15)) d = 0x80 | v;
            }
        }
        gx += k_time_glyph_adv[gi];
    }
}

// 觸控工作：每 15ms 讀一次
//   起點在外圈（離中心 ≥ VOL_TOUCH_R_MIN）：依角度分成音量（右）、亮度（左）、進度（下）三種滑動手勢，
//     都是「相對調整」：跟著滑過的角度增減，手指剛碰到時不會跳到那個位置，拿板子時碰到邊緣也不會亂變。
//   起點在內圈：放開時若時間短、沒什麼移動 = 點一下（左 / 中 / 右）
//   一次只動一個條：按下時就決定是哪一條，放開前不會換；滑過別的條的範圍也不影響它。
//   觸控晶片偶爾會漏報一兩次「沒按著」，所以要連續放開 RELEASE_SAMPLES 次才算真的放開，
//   否則中途掉一下再按回來，會被當成新的一次按下而換成別的條。
enum { TZ_NONE = 0, TZ_VOL, TZ_BRI, TZ_PROG, TZ_TAP, TZ_LIST };
#define RELEASE_SAMPLES 6                      // × 15ms ≈ 90ms
//   觸控晶片偶爾會在沒人碰的時候亂報按下（只出現一兩筆、位置還會跳）。
//   新的一次按下要連續 CONFIRM_SAMPLES 筆、位置都在 CONFIRM_MOVE 以內才算數；真的手指點一下都比這久。
#define CONFIRM_SAMPLES 3                      // × 15ms ≈ 45ms
#define CONFIRM_MOVE    30
static volatile uint32_t g_touch_ghosts = 0;   // 濾掉的疑似雜訊次數
static volatile int g_drag_zone = TZ_NONE;     // 正在拖的條（畫面上只顯示這一條）
static volatile bool g_touch_dump = false;     // 序列埠 'T'：逐筆印出觸控原始資料
static void touch_task(void *) {
    bool  was_down = false, lp_fired = false, dragging = false;
    int   zone = TZ_NONE, up_count = 0;
    float last_th = 0, val_f = 0, x_start = 0, y_start = 0, max_move = 0, last_y = 0;
    int   start_val = 0;
    uint32_t t_down = 0, t_up = 0, cand_t = 0;
    int   cand_n = 0, cand_x = 0, cand_y = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(15));
        TouchSample t;
        const bool rd_ok = touch_read(t);
        static bool dump_prev = false;
        if (g_touch_dump && (t.down || dump_prev))
            Serial.printf("[原始] %lu ok=%d 手指=%d 手勢=0x%02X (%d,%d)\n", (unsigned long)millis(), rd_ok, t.fingers, t.gest, t.x, t.y);
        dump_prev = t.down;
        if (!was_down) {                                // 還沒按著：先確認是不是真的手指
            if (!t.down) {
                if (cand_n) {
                    g_touch_ghosts++;
                    Serial.printf("[觸控] 忽略疑似雜訊（只出現 %d 筆，面板 (%d,%d)）\n", cand_n, cand_x, cand_y);
                }
                cand_n = 0;
                continue;
            }
            if (cand_n && (abs(t.x - cand_x) > CONFIRM_MOVE || abs(t.y - cand_y) > CONFIRM_MOVE)) {
                g_touch_ghosts++;                       // 位置亂跳：重新從這一筆開始算
                Serial.printf("[觸控] 忽略疑似雜訊（位置跳動 (%d,%d)→(%d,%d)）\n", cand_x, cand_y, t.x, t.y);
                cand_n = 0;
            }
            if (cand_n == 0) { cand_x = t.x; cand_y = t.y; cand_t = millis(); }
            if (++cand_n < CONFIRM_SAMPLES) continue;
            cand_n = 0;                                 // 確認是手指：以下照一般按下處理
        }
        if (t.down) up_count = 0;
        else if (was_down) {
            if (++up_count == 1) t_up = millis();
            if (up_count < RELEASE_SAMPLES) continue;   // 還不確定是真的放開，維持原本的按住狀態
        }
        if (t.down) {
            // 面板實體座標 → 看到的畫面座標（與 rotate_rows 的反向映射相同）
            const float cs = g_view_cs, sn = g_view_sn;
            const float dx = t.x - SCREEN_WIDTH * 0.5f, dy = t.y - SCREEN_HEIGHT * 0.5f;
            const float ix = cs * dx - sn * dy, iy = sn * dx + cs * dy;
            const float r  = sqrtf(ix * ix + iy * iy);
            const float th = atan2f(-iy, ix) * (180.0f / (float)M_PI);   // 0 = 畫面正右方，往上為正
            if (!was_down) {
                g_touch_downs++;
                t_down = cand_t; x_start = ix; y_start = iy; max_move = 0; last_th = th;
                last_y = iy; lp_fired = false; dragging = false;
                if (g_list_open && r < LIST_TOUCH_R)                       zone = TZ_LIST;
                else if (r < VOL_TOUCH_R_MIN)                              zone = TZ_TAP;
                else if (th >= ZONE_VOL_LO && th <= ZONE_VOL_HI)           zone = TZ_VOL;
                else if (th >= ZONE_BRI_LO || th <= ZONE_BRI_HI)           zone = TZ_BRI;
                else if (th < ZONE_VOL_LO && g_dur_ms > 0 && g_seekable)   zone = TZ_PROG;
                else                                                       zone = TZ_NONE;
                if (zone == TZ_VOL) {
                    val_f = start_val = g_volume_pct;
                    g_vol_show_until = millis() + VOL_SHOW_MS;
                } else if (zone == TZ_BRI) {
                    val_f = start_val = g_bright_pct;
                    g_bri_show_until = millis() + VOL_SHOW_MS;
                } else if (zone == TZ_PROG) {
                    val_f = start_val = (int)g_pos_ms;
                    g_scrub_ms = g_pos_ms;
                    g_scrubbing = true;
                    g_ctl_show_until = millis() + CTL_SHOW_MS;
                }
                if (zone == TZ_VOL || zone == TZ_BRI || zone == TZ_PROG) g_drag_zone = zone;
                static const char *const kz[] = { "", "  ← 音量", "  ← 亮度", "  ← 進度", "", "  ← 清單" };
                Serial.printf("[觸控] 按下：面板 (%d,%d) → 畫面 (%d,%d)，半徑 %d，角度 %d 度%s\n",
                              t.x, t.y, (int)(ix + 180), (int)(iy + 180), (int)r, (int)th, kz[zone]);
            } else {
                const float mv = sqrtf((ix - x_start) * (ix - x_start) + (iy - y_start) * (iy - y_start));
                if (mv > max_move) max_move = mv;
                // 中間按住不動 = 長按：開啟 / 關閉選單（按住時就觸發，不用等放開）
                if ((zone == TZ_TAP || zone == TZ_LIST) && !lp_fired && !dragging &&
                    millis() - t_down >= LONG_PRESS_MS && max_move <= TAP_MAX_MOVE) {
                    lp_fired = true;
                    g_list_toggle = 1;
                    Serial.println("[觸控] 長按中間");
                }
                // 清單：上下拖曳捲動
                if (zone == TZ_LIST && !lp_fired) {
                    if (!dragging && max_move > LIST_DRAG_MIN) dragging = true;
                    if (dragging) {
                        const int d = (int)(iy - last_y);
                        if (d) { __atomic_fetch_add(&g_list_scroll_px, d, __ATOMIC_SEQ_CST); last_y += d; }
                    }
                }
                if (zone == TZ_VOL || zone == TZ_BRI || zone == TZ_PROG) {
                    float d = th - last_th;
                    if (d > 180) d -= 360;
                    if (d < -180) d += 360;
                    last_th = th;
                    if (r > 60 && fabsf(d) < 40) {          // 太靠中心角度不穩；一次跳太多當作雜訊
                        if (zone == TZ_VOL) {
                            val_f += d * (100.0f / VOL_ARC_DEG);           // 右側：往上（角度增加）變大
                            if (val_f < 0) val_f = 0;
                            if (val_f > 100) val_f = 100;
                        } else if (zone == TZ_BRI) {
                            val_f -= d * (100.0f / VOL_ARC_DEG);           // 左側：往上是角度減少
                            if (val_f < BRI_MIN_PCT) val_f = BRI_MIN_PCT;
                            if (val_f > 100) val_f = 100;
                        } else {
                            val_f += d * ((float)g_dur_ms / PROG_ARC_DEG); // 下方：往右（角度增加）往後
                            if (val_f < 0) val_f = 0;
                            if (val_f > (float)g_dur_ms) val_f = (float)g_dur_ms;
                        }
                    }
                    if (zone == TZ_VOL)      volume_set((int)lroundf(val_f));
                    else if (zone == TZ_BRI) bright_set((int)lroundf(val_f));
                    else { g_scrub_ms = (uint32_t)val_f; g_ctl_show_until = millis() + CTL_SHOW_MS; }
                }
            }
        } else if (was_down) {
            const uint32_t held = t_up - t_down;
            g_drag_zone = TZ_NONE;
            if (zone == TZ_VOL) {
                Serial.printf("[觸控] 放開：音量 %d → %d\n", start_val, (int)g_volume_pct);
                if (g_volume_pct != start_val) volume_save();
            } else if (zone == TZ_BRI) {
                Serial.printf("[觸控] 放開：亮度 %d → %d\n", start_val, (int)g_bright_pct);
                if (g_bright_pct != start_val) bright_save();
            } else if (zone == TZ_PROG) {
                const int32_t to = (int32_t)g_scrub_ms;
                Serial.printf("[觸控] 放開：進度 %d → %d 秒\n", start_val / 1000, (int)(to / 1000));
                if (abs(to - start_val) >= 500) g_cmd_seek_ms = to;
                g_scrubbing = false;
                g_ctl_show_until = millis() + CTL_SHOW_MS;
            } else if (zone == TZ_LIST && dragging) {
                g_list_release = 1;
            } else if (zone == TZ_LIST && !lp_fired && held <= TAP_MAX_MS) {
                g_list_tap = 1;
                Serial.println("[觸控] 點一下：清單");
            } else if (zone == TZ_TAP && !lp_fired && held <= TAP_MAX_MS && max_move <= TAP_MAX_MOVE) {
                g_touch_tap = x_start < -TAP_SIDE_X ? 1 : x_start > TAP_SIDE_X ? 3 : 2;
                Serial.printf("[觸控] 點一下：%s\n", g_touch_tap == 1 ? "左邊" : g_touch_tap == 3 ? "右邊" : "中間");
            }
            zone = TZ_NONE;
        }
        was_down = t.down;
    }
}

// 開機：讀回音量、準備圓弧條、啟動觸控
static void volume_touch_start() {
    Preferences p;
    if (p.begin("player", true)) { g_volume_pct = p.getInt("vol", 100); p.end(); }
    if (g_volume_pct < 0 || g_volume_pct > 100) g_volume_pct = 100;
    arc_map_init(g_vol_arc, 0.0f, VOL_ARC_DEG * 0.5f, +1);        // 右側：由下往上
    arc_map_init(g_bri_arc, 180.0f, VOL_ARC_DEG * 0.5f, -1);      // 左側：由下往上
    arc_map_init(g_prog_arc, -90.0f, PROG_ARC_DEG * 0.5f, +1);    // 下方：由左往右
    // 注意：這裡不能再呼叫 ioExpander.resetTouch()（會讓已經初始化好的螢幕變全黑）。
    // 觸控晶片已在 setup() 開頭重置後設定過；萬一那時沒抓到，touch_read() 讀成功時會補設定。
    xTaskCreatePinnedToCore(touch_task, "touch", 4096, nullptr, 3, &g_touch_task_hdl, 1);
    Serial.printf("[音量] %d%%  [亮度] %d%%（觸控%s）\n", (int)g_volume_pct, (int)g_bright_pct,
                  g_touch_seen ? "可用" : "尚未回應");
    Serial.println("[操作] 點畫面中間 = 暫停 / 繼續；點左 / 右 = 倒退 / 快轉 10 秒（GIF：上一個 / 下一個）；"
#if PROJECT_SWITCH
                   "長按中間 = 選單（播放清單、模式、畫面方向、切換專案）；"
#else
                   "長按中間 = 選單（播放清單、模式、畫面方向）；"
#endif
                   "沿下緣左右滑 = 拖曳進度；右緣上下滑 = 音量；左緣上下滑 = 亮度");
    Serial.printf("[清單] 內建字型：%s（%u 字，字級 %u）\n", lfont_init() ? "OK" : "讀不到",
                  (unsigned)g_lfont.n, (unsigned)g_lfont.px);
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
    int      bri_show;        // 要顯示的亮度 0–100；-1 = 不顯示亮度條
    int      prog;            // 進度條 0–1000；-1 = 不顯示
    bool     time;            // 顯示時間膠囊（g_time_map）
    int      icon, icon_x;    // 圓形按鈕圖示（CTL_ICON_*）與中心 x；-1 = 不顯示
    bool     list;            // 顯示選單（g_list_map）
};

// 依目前狀態決定這一幀要疊哪些東西。
//   一定要在 g_sema_flush_done 取到之後呼叫（送畫面工作這時沒在讀 g_time_map）
static void fill_overlay_req(FlushReq &req) {
    const uint32_t now = millis();
    req.notif_mode = (now < g_notif_until) ? g_notif_idx : -1;
    req.vol_show   = (now < g_vol_show_until) ? (int)g_volume_pct : -1;
    req.bri_show   = (now < g_bri_show_until) ? (int)g_bright_pct : -1;
    req.prog = -1; req.time = false; req.icon = -1; req.icon_x = 180;
    const int drag = g_drag_zone;                 // 拖著某一條時，別的條先收起來
    if (drag == TZ_VOL || drag == TZ_PROG) req.bri_show = -1;
    if (drag == TZ_BRI || drag == TZ_PROG) req.vol_show = -1;
    const uint32_t dur = g_dur_ms;
    if (dur && (g_paused || g_scrubbing || now < g_ctl_show_until) && drag != TZ_VOL && drag != TZ_BRI) {
        uint32_t pos = g_scrubbing ? g_scrub_ms : g_pos_ms;
        if (pos > dur) pos = dur;
        req.prog = (int)((uint64_t)pos * 1000 / dur);
        if (req.notif_mode < 0) {                 // 和模式提示膠囊同一個位置，提示優先
            char txt[32];
            const bool hrs = dur >= 3600000;
            int n = fmt_time(txt, sizeof(txt), pos, hrs);
            n += snprintf(txt + n, sizeof(txt) - n, " / ");
            fmt_time(txt + n, sizeof(txt) - n, dur, hrs);
            if (strcmp(txt, g_time_text) != 0) {
                strcpy(g_time_text, txt);
                time_map_render(txt);
            }
            req.time = g_time_map != nullptr;
        }
    }
    if (now < g_icon_until)  { req.icon = g_icon; req.icon_x = g_icon_x; }
    else if (g_paused)       { req.icon = CTL_ICON_PLAY; }
    req.list = false;
    if (!g_list_open && g_list_map4) {    // 清單關了：釋放內部 SRAM（這時送畫面工作沒在讀）
        heap_caps_free(g_list_map4);
        g_list_map4 = nullptr;
    }
    if (g_list_open) {                    // 清單開著：只留音量 / 亮度條，其他都收起來
        list_render();
        req.list = g_list_map4 != nullptr;
        req.notif_mode = -1; req.prog = -1; req.time = false; req.icon = -1;
    }
}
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
        if (req.list) {
            const uint32_t ul = micros();
            // ① 深色圓底（螢幕座標）
            for (int yy = y; yy < y + h; yy++) {
                const float dy = yy + 0.5f - SCREEN_HEIGHT * 0.5f;
                if (fabsf(dy) >= LIST_R) continue;
                const float half = sqrtf((float)LIST_R * LIST_R - dy * dy);
                int xa = (int)ceilf(SCREEN_WIDTH * 0.5f - half - 0.5f), xb = (int)(SCREEN_WIDTH * 0.5f + half - 0.5f);
                if (xa < 0) xa = 0;
                if (xb > SCREEN_WIDTH - 1) xb = SCREEN_WIDTH - 1;
                uint16_t *d = chunk + (uint32_t)(yy - y) * SCREEN_WIDTH;
                for (int x = xa; x <= xb; x++) {
                    uint16_t p = (uint16_t)((d[x] >> 8) | (d[x] << 8));
                    p = (uint16_t)((p >> 2) & 0x39E7);
                    d[x] = (uint16_t)((p >> 8) | (p << 8));
                }
            }
            // ② 文字（只處理每行文字的矩形）
            static uint8_t lut[16] = { 0 };
            if (!lut[2]) for (int n = 1; n < 16; n++) lut[n] = (uint8_t)(((n - 1) * 15 + 7) / 14);
            const uint8_t *m4 = g_list_map4;
            for (int k = 0; k < g_list_nrects; k++) {
                const ListRect r = g_list_rects[k];
                draw_rot_rect(chunk, y, h, cs, sn, SCREEN_WIDTH / 2 - LIST_R + r.x0, SCREEN_HEIGHT / 2 - LIST_R + r.y0,
                              r.w, r.h,
                              [m4, r](uint32_t ux, uint32_t uy, uint16_t &d) {
                                  const uint32_t i = (uy + r.y0) * LIST_D + ux + r.x0;
                                  const uint8_t n = (m4[i >> 1] >> ((i & 1) * 4)) & 15;
                                  if (n > 1) d = ovl_white(d, lut[n]);
                              });
            }
            g_list_draw_us += micros() - ul;
            if (y == 0) g_list_draws++;
        }
        if (req.notif_mode >= 0)
            draw_mode_overlay_rows(chunk, y, h, cs, sn, req.notif_mode);
        if (req.prog >= 0)
            draw_arc_rows(chunk, y, h, cs, sn, g_prog_arc, arc_thr_permille(req.prog));
        if (req.time)
            draw_ovl_map(chunk, y, h, cs, sn, g_time_map, TIME_OVL_X0, TIME_OVL_Y0, TIME_OVL_W, TIME_OVL_H);
        if (req.icon >= 0)
            draw_ovl_map(chunk, y, h, cs, sn, k_ctl_icon[req.icon], req.icon_x - CTL_ICON_D / 2,
                         SCREEN_HEIGHT / 2 - CTL_ICON_D / 2, CTL_ICON_D, CTL_ICON_D);
        if (req.vol_show >= 0)
            draw_arc_rows(chunk, y, h, cs, sn, g_vol_arc, arc_thr_pct(req.vol_show));
        if (req.bri_show >= 0)
            draw_arc_rows(chunk, y, h, cs, sn, g_bri_arc, arc_thr_pct(req.bri_show));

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
#if PROJECT_SWITCH
#define BTN2_EVT_COMBO 3       // 模式按鈕 + BOOT 一起長按（放開時才算，未滿 5 秒）
#define BTN2_EVT_SWITCH 4      // 模式按鈕 + BOOT 一起按滿 DUAL_APP_HOLD_MS → 切換到ESP32電子姬
#else
#define BTN2_EVT_COMBO 3       // 模式按鈕 + BOOT 一起長按
#endif
static volatile uint8_t  g_btn2_evt = 0;
static volatile bool     g_btn2_down = false;   // 模式按鈕目前（去抖動後）是否按著
static volatile uint16_t g_btn2_held_ms = 0, g_btn2_glitches = 0, g_btn2_max_gap_ms = 0;   // 診斷用

#if PROJECT_SWITCH
static void btn2_tick(void *) {
    static bool     down = false, long_fired = false, combo = false, switch_fired = false;
    static uint16_t low_ms = 0, gap_ms = 0, held_ms = 0, glitches = 0, max_gap = 0, boot_ms = 0;
    const bool low = digitalRead(BTN2_PIN) == LOW;
    if (!down) {
        low_ms = low ? low_ms + BTN2_TICK_MS : 0;
        if (low_ms >= BTN2_DOWN_MS) {
            down = true; long_fired = false; combo = false; switch_fired = false; g_btn2_down = true;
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
            if (combo) {                                      // 一起按、沒按滿 5 秒就放開 = 回到原點
                if (!switch_fired) {
                    g_btn2_held_ms = held_ms - gap_ms; g_btn2_glitches = glitches; g_btn2_max_gap_ms = max_gap;
                    g_btn2_evt = BTN2_EVT_COMBO;
                }
            } else if (!long_fired && boot_ms < BTN2_COMBO_MS) {     // 有同時按 BOOT 就不算短按
                g_btn2_held_ms = held_ms - gap_ms; g_btn2_glitches = glitches; g_btn2_max_gap_ms = max_gap;
                g_btn2_evt = BTN2_EVT_SHORT;
            }
            down = false; low_ms = 0; g_btn2_down = false;
            return;
        }
    }
    if (!long_fired && held_ms >= BTN2_LONG_MS) {
        long_fired = true;
        if (boot_ms >= BTN2_COMBO_MS) {
            combo = true;          // 一起按：先不動作，放開時才「回到原點」；按滿 5 秒則改成切換程式
        } else {
            g_btn2_held_ms = held_ms; g_btn2_glitches = glitches; g_btn2_max_gap_ms = max_gap;
            g_btn2_evt = BTN2_EVT_LONG;
        }
    }
    // 兩顆一起按滿 5 秒（BOOT 現在也還按著）→ 切換到ESP32電子姬
    if (combo && !switch_fired && held_ms >= DUAL_APP_HOLD_MS &&
        boot_ms >= DUAL_APP_HOLD_MS - 500 && digitalRead(BTN_PIN) == LOW) {
        switch_fired = true;
        g_btn2_held_ms = held_ms; g_btn2_glitches = glitches; g_btn2_max_gap_ms = max_gap;
        g_btn2_evt = BTN2_EVT_SWITCH;
    }
}
#else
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
#endif

static void btn2_start() {
    esp_timer_create_args_t args = {};
    args.callback = &btn2_tick;
    args.name     = "btn2";
    esp_timer_handle_t h = nullptr;
    if (esp_timer_create(&args, &h) == ESP_OK) esp_timer_start_periodic(h, BTN2_TICK_MS * 1000);
}

// 切換到下一個播放模式，並在畫面上顯示提示
// 播放模式寫入 NVS（重開機後還是同一個模式）
static void play_mode_save() {
    Preferences p;
    if (p.begin("player", false)) { p.putUChar("pmode", (uint8_t)g_play_mode); p.end(); }
}

static void next_play_mode() {
    g_play_mode = (PlayMode)((g_play_mode + 1) % 3);
    play_mode_save();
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

#if PROJECT_SWITCH
// 切換到ESP32電子姬：另一區真的是ESP32電子姬才切換並重開機；不是就顯示「沒有電子姬」
#define NOTIF_NO_PET 6
static void switch_to_pet() {
    Serial.println("[切換] 要切換到ESP32電子姬，檢查另一個程式區…");
    const char *err = dual_app_prepare_switch(DUAL_PET);
    if (err) {
        Serial.printf("[切換] 不切換：%s\n", err);
        g_notif_idx   = NOTIF_NO_PET;
        g_notif_until = millis() + MODE_NOTIF_MS;
        return;
    }
    Serial.println("[切換] 下次從ESP32電子姬開機，重新開機");
    Serial.flush();
    usb_clean_restart();               // 不會返回（完全重置，等同按 RESET）
}
#endif

#if PROJECT_SWITCH
// 處理模式按鈕計時器送來的結果（短按 / 長按 / 與 BOOT 一起長按 / 一起按滿 5 秒）
static void handle_btn2_evt() {
    const uint8_t evt = g_btn2_evt;
    if (!evt) return;
    g_btn2_evt = 0;
    Serial.printf("[按鈕] %s：按住 %u ms，期間訊號抖動 %u 次，最長一次中斷 %u ms\n",
                  evt == BTN2_EVT_SHORT ? "短按" : evt == BTN2_EVT_LONG ? "長按" :
                  evt == BTN2_EVT_SWITCH ? "與 BOOT 一起按滿 5 秒" : "與 BOOT 一起長按",
                  (unsigned)g_btn2_held_ms, (unsigned)g_btn2_glitches, (unsigned)g_btn2_max_gap_ms);
    if (evt == BTN2_EVT_SHORT)       next_play_mode();
    else if (evt == BTN2_EVT_LONG)   toggle_auto_rotate();
    else if (evt == BTN2_EVT_SWITCH) switch_to_pet();
    else                             lock_zero_angle();
}
#else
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
#endif

// 開機時讀回自動旋轉設定
static void load_auto_rotate() {
    Preferences p;
    if (p.begin("player", true)) {
        g_auto_rotate = p.getBool("autorot", true);
        g_lock_angle  = p.getFloat("lockang", 0.0f);
        const uint8_t m = p.getUChar("pmode", MODE_LOOP);      // 播放模式也一起讀回
        g_play_mode = m < 3 ? (PlayMode)m : MODE_LOOP;
        p.end();
    }
    Serial.printf("[旋轉] 開機設定：%s  [模式] %s\n", g_auto_rotate ? "自動旋轉" : "固定方向", k_mode_names[g_play_mode]);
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
        if (c == 'k') g_cmd_pause = 1;                    // 'k'：暫停 / 繼續（同點畫面中間）
        if (c == 'j') g_cmd_skip = g_cmd_skip - 1;        // 'j'：倒退 10 秒（GIF：上一個）
        if (c == 'l') g_cmd_skip = g_cmd_skip + 1;        // 'l'：快轉 10 秒（GIF：下一個）
        if (c >= '0' && c <= '9' && g_dur_ms)             // '0'–'9'：跳到全長的 0%–90%
            g_cmd_seek_ms = (int32_t)((uint64_t)g_dur_ms * (c - '0') / 10);
        if (c == '[' || c == ']') {                       // '[' / ']'：亮度減加 10
            bright_set(g_bright_pct + (c == ']' ? 10 : -10));
            bright_save();
            Serial.printf("[亮度] %d%%\n", (int)g_bright_pct);
        }
        if (c == 'T') { g_touch_dump = !g_touch_dump; Serial.printf("[觸控] 原始資料 %s\n", g_touch_dump ? "開" : "關"); }
        if (c == 'L') g_list_toggle = 1;                  // 'L'：開 / 關選單（同長按中間）
        if (c == '<' || c == '>')                         // '<' / '>'：選單往上 / 往下捲一行
            __atomic_fetch_add(&g_list_scroll_px, c == '<' ? LIST_ROW_H : -LIST_ROW_H, __ATOMIC_SEQ_CST);
        if (c == 'B' && g_list_open) menu_back();          // 'B'：選單回上一層（同短按 BOOT）
        if (c == '.') g_list_tap = 1;                    // '.'：選正中間那一行（同點一下選單）
        if (c == 'n') return BTN_NEXT;   // 序列埠指令 'n'：下一個檔案（測試用）
        if (c == 'u') return BTN_USB;    // 序列埠指令 'u'：USB 隨身碟模式（同長按 BOOT）
#if PROJECT_SWITCH
        if (c == 'p') switch_to_pet();   // 序列埠指令 'p'：切換到ESP32電子姬（同兩鍵按住 5 秒）
#endif
    }
    if (list_poll()) return BTN_NEXT;    // 在播放清單選了檔案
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
#if PROJECT_SWITCH
            if (combo) {                 // 組合鍵已觸發（含按滿 5 秒切換專案），不必等放開
                if (g_btn2_evt == BTN2_EVT_COMBO || g_btn2_evt == BTN2_EVT_SWITCH) break;
            }
#else
            if (combo) { if (g_btn2_evt == BTN2_EVT_COMBO) break; }   // 組合鍵已觸發，不必等放開
#endif
            else if (millis() - t_hold >= 3000) break;
        }
        if (combo) {
            handle_btn2_evt();           // 先顯示提示
            btn_wait_release();          // 等 BOOT 放開，免得被當成新的一次按鍵
            return BTN_NONE;
        }
        bool longp = millis() - t_hold >= 3000;
        btn_wait_release();
        if (!longp && g_list_open) {     // 選單開著：短按 BOOT = 回上一層（第一層就關閉；不換下一個）
            menu_back();
            return BTN_NONE;
        }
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

// 暫停中：每 40ms 把最後一幀再送一次（畫面才會跟著板子轉正，控制介面也會更新）
//   呼叫前必須已經送出過至少一幀（有一個 g_sema_flush_done 等著取）
#define PAUSE_REFRESH_MS 40
static void refresh_paused_frame(const uint16_t *last, uint32_t &t_last) {
    if (millis() - t_last < PAUSE_REFRESH_MS) { vTaskDelay(pdMS_TO_TICKS(5)); return; }
    xSemaphoreTake(g_sema_flush_done, portMAX_DELAY);
    FlushReq req;
    req.buf = last;
    fill_overlay_req(req);
    xQueueSend(g_flush_queue, &req, portMAX_DELAY);
    t_last = millis();
}

// 開始播一個檔案：清掉上一個檔案留下的控制狀態與沒處理的指令
static void player_reset_state() {
    g_paused = false; g_go_prev = false; g_scrubbing = false;
    g_dur_ms = 0; g_pos_ms = 0; g_seekable = false;
    g_icon_until = 0; g_ctl_show_until = 0;
    take_player_cmd();
}

// =============================================================================
// 保存播放狀態：重開機後回到上次的檔案、位置與暫停狀態
//   （音量、亮度、畫面方向、播放模式各自改了就存，這裡只管「播到哪」）
//   NVS "player"：lastfile = 檔案路徑、lastpos = 位置（毫秒）、paused = 是否暫停
//   什麼時候存：換檔時、暫停 / 繼續時、跳轉後、播放中每 STATE_SAVE_MS 一次。
//   突然斷電最多只差 STATE_SAVE_MS。
// =============================================================================
#define STATE_SAVE_MS 10000
static int32_t g_resume_ms     = -1;     // 開機要接著播的位置（-1 = 沒有）；第一個檔案開始播時用掉
static bool    g_resume_paused = false;
static void state_save(const char *path, uint32_t pos_ms, bool paused);   // 定義在檔案清單之後

static bool show_gif(const char *path) {
    player_reset_state();
    bool pend_pause = false;               // 開機還原「暫停中」：先畫出第一幀再停
    if (g_resume_ms >= 0) { pend_pause = g_resume_paused; g_resume_ms = -1; }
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

    uint32_t pause_t0 = 0, refresh_t = 0;

    while (!skipped) {
        if (pend_pause && frame_num > 0) {
            pend_pause = false;
            g_paused = true;
            pause_t0 = millis();
        }
        // ── 10 秒後切下一張（單一播放模式不切換；暫停中不計時）──────────
        if (!g_paused && g_play_mode != MODE_SINGLE && millis() - slide_t >= SLIDE_MS) { skipped = true; break; }

        // ── 按鈕 ──────────────────────────────────────────────────────────
        BtnAction act = poll_buttons();
        if (act == BTN_USB) {
            // 先等 Core0 送完最後一幀，避免與綠屏搶 SPI
            if (frame_num > 0) { xSemaphoreTake(g_sema_flush_done, portMAX_DELAY); frame_num = 0; }
            gGif.close(); free(turbo); free(buf);
            g_paused = false;
            enter_usb_mode();
            return false;
        }
        if (act == BTN_NEXT) { user_btn = true; break; }

        // ── 觸控 / 序列埠控制：點中間 = 暫停 / 繼續；點左右 = 上一個 / 下一個 ──
        PlayerCmd cmd = take_player_cmd();
        if (cmd.pause) {
            g_paused = !g_paused;
            if (g_paused) pause_t0 = millis();
            else          slide_t += millis() - pause_t0;      // 暫停的時間不算進這張的播放時間
            Serial.printf("[播放] %s\n", g_paused ? "暫停" : "繼續");
            state_save(path, 0, g_paused);
        }
        if (cmd.skip) {
            g_go_prev = cmd.skip < 0;
            user_btn = true;
            break;
        }
        if (g_paused) {
            if (frame_num > 0) refresh_paused_frame(g_psram_buf[1 - g_decode_idx], refresh_t);
            else vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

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
        fill_overlay_req(req);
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
    g_paused = false;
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

// 影片跳轉：讓聲音停下來 → 請讀檔 task 移過去 → 丟掉佇列裡的舊幀 → 依新位置重新對時
//   成功時更新 vf（下一幀的編號）與 loop_base_us（聲音時鐘和影片時間的對應）
static bool mjpeg_seek(AviStream *st, AudioOut *au, uint32_t frame, int64_t &loop_base_us, uint32_t &vf) {
    const uint32_t t0 = millis();
    if (au) {
        au->go = false;
        while (!au->idle && millis() - t0 < 200) vTaskDelay(1);
        i2s_zero_dma_buffer(AUDIO_I2S_PORT);   // 喇叭裡剩的舊聲音也不要
    }
    st->seek_frame = frame;
    st->seek_pending = true;
    for (;;) {
        AviMsg m;
        if (xQueueReceive(st->full_q, &m, pdMS_TO_TICKS(15000)) != pdTRUE) {
            Serial.println("[播放] 跳轉逾時");
            return false;
        }
        if (!m.seeked) {                        // 跳轉前已經讀好的幀：不要了
            if (m.slot >= 0) xQueueSend(st->free_q, &m.slot, 0);
            continue;
        }
        if (m.error) {
            Serial.println("[播放] 這個影片沒有索引，不能跳轉");
            g_seekable = false;
            return false;
        }
        vf = m.frame;
        if (au) loop_base_us = ((int64_t)m.audio_pos - (int64_t)m.aud_media) * 1000000LL / st->aud_rate;
        g_pos_ms = (uint32_t)((uint64_t)vf * st->us_per_frame / 1000);
        char t[16];
        fmt_time(t, sizeof(t), g_pos_ms, g_dur_ms >= 3600000);
        Serial.printf("[播放] 跳到 %s（第 %u 幀），花了 %lu ms\n", t, (unsigned)vf, (unsigned long)(millis() - t0));
        return true;
    }
}

// 回傳 true = 使用者短按要切下一個
static bool show_mjpeg(const char *path) {
    player_reset_state();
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
    const uint32_t frames_all = st->frames_all ? st->frames_all : st->frames_total;
    g_dur_ms   = (uint32_t)((uint64_t)frames_all * st->us_per_frame / 1000);
    g_seekable = frames_all > 0;
    bool resume_step = false;
    if (g_resume_ms >= 0) {                // 開機還原：跳到上次的位置；上次暫停就顯示那一幀後停住
        if (g_resume_ms >= 1000 && g_seekable && (uint32_t)g_resume_ms < g_dur_ms) g_cmd_seek_ms = g_resume_ms;
        g_paused = g_resume_paused;
        resume_step = g_paused;
        g_resume_ms = -1;
    }
    Serial.printf("[AVI] %s  %dx%d  %.2f fps  %u 幀（%u:%02u）  %.1f MB\n", path, st->width, st->height,
                  fps_nominal, (unsigned)frames_all, (unsigned)(g_dur_ms / 60000), (unsigned)(g_dur_ms / 1000 % 60),
                  st->br.file_size / 1048576.0);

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
    bool     step_one = resume_step; // 暫停中跳轉 / 拖曳預覽：顯示新位置的一幀，然後停住
    uint32_t save_t = millis();
    uint32_t refresh_t = 0;
    bool     scrub_prev = false;    // 拖曳預覽中（手指還在下方圓弧上）
    bool     scrub_moved = false;   // 這次拖曳有跳過去預覽
    uint32_t scrub_shown = 0, scrub_t = 0;

    for (;;) {
        BtnAction act = poll_buttons();
        if (act == BTN_USB)  { go_usb = true; break; }
        if (act == BTN_NEXT) { user_btn = true; break; }

        // ── 觸控 / 序列埠控制 ─────────────────────────────────────────────
        PlayerCmd cmd = take_player_cmd();
        if (cmd.pause) {
            g_paused = !g_paused;
            if (au && frame_num > 0) au->go = !g_paused;   // 聲音停住 = 聲音時鐘停住，畫面也跟著停
            if (!g_paused) {
                next_due = micros();
                // 統計重新算：暫停期間沒有播放，混進去 FPS 會變得很怪
                p_dec = p_wait_rd = p_wait_fl = 0; g_prof_flush = 0; g_prof_gyro = 0;
                fps_n = 0; drop_n = 0; late_n = 0; bytes0 = st->bytes_read; fps_t = millis();
            }
            g_ctl_show_until = millis() + CTL_SHOW_MS;
            char t[16];
            fmt_time(t, sizeof(t), g_pos_ms, g_dur_ms >= 3600000);
            Serial.printf("[播放] %s（%s）\n", g_paused ? "暫停" : "繼續", t);
            state_save(path, g_pos_ms, g_paused);
        }
        int32_t seek_ms = cmd.seek_ms;
        // ── 拖曳進度條：手指還在滑時就跳過去顯示那一幀（不出聲），放開後從那裡繼續播 ──
        const bool scrubbing = g_scrubbing && g_seekable;
        if (scrubbing) {
            if (!scrub_prev) { scrub_prev = true; scrub_moved = false; scrub_shown = g_pos_ms; }
            const uint32_t want = g_scrub_ms;
            const uint32_t diff = want > scrub_shown ? want - scrub_shown : scrub_shown - want;
            if (seek_ms < 0 && !step_one && diff * 1000 >= st->us_per_frame &&
                millis() - scrub_t >= SCRUB_PREVIEW_MS) {
                uint32_t k = (uint32_t)((uint64_t)want * 1000 / st->us_per_frame);
                if (frames_all && k >= frames_all) k = frames_all - 1;
                if (mjpeg_seek(st, au, k, loop_base_us, vf)) { step_one = true; scrub_moved = true; }
                scrub_shown = want;
                scrub_t = millis();
            }
        } else if (scrub_prev) {
            scrub_prev = false;
            // 放開：預覽過就從手指最後的位置開始播（觸控那邊位置變化太小時不會送跳轉指令）
            if (scrub_moved && seek_ms < 0) seek_ms = (int32_t)g_scrub_ms;
        }
        if (cmd.skip) {
            int64_t to = (int64_t)g_pos_ms + (int64_t)cmd.skip * SKIP_SEC * 1000;
            if (to < 0) to = 0;
            if (to > (int64_t)g_dur_ms) to = g_dur_ms;
            seek_ms = (int32_t)to;
            show_icon(cmd.skip < 0 ? CTL_ICON_REW : CTL_ICON_FWD, cmd.skip < 0 ? 95 : 265);
        }
        if (seek_ms >= 0 && g_seekable) {
            uint32_t k = (uint32_t)((uint64_t)seek_ms * 1000 / st->us_per_frame);
            if (frames_all && k >= frames_all) k = frames_all - 1;
            if (mjpeg_seek(st, au, k, loop_base_us, vf)) {
                step_one = g_paused || scrubbing;
                next_due = micros();
                state_save(path, (uint32_t)seek_ms, g_paused);
            }
            g_ctl_show_until = millis() + CTL_SHOW_MS;
        }
        if (!g_paused && !scrubbing && millis() - save_t >= STATE_SAVE_MS) {   // 播放中定時記下位置
            save_t = millis();
            state_save(path, g_pos_ms, false);
        }
        if ((g_paused || scrubbing) && !step_one) {
            if (frame_num > 0) refresh_paused_frame(g_psram_buf[g_decode_idx ^ 1], refresh_t);
            else vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        // ① 等預讀好的下一幀
        uint32_t u0 = micros();
        AviMsg m;
        if (xQueueReceive(st->full_q, &m, pdMS_TO_TICKS(1000)) != pdTRUE) continue;
        uint32_t u1 = micros();
        if (m.seeked) continue;      // 逾時之後才到的跳轉結果（沒有 slot）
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
        g_pos_ms = (uint32_t)((uint64_t)vf * st->us_per_frame / 1000);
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
                if (!g_paused && !scrubbing) au->go = true;   // 第一幀（或跳轉後第一幀）→ 開始出聲；暫停 / 拖曳中不出聲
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
        fill_overlay_req(req);
        xQueueSend(g_flush_queue, &req, portMAX_DELAY);
        g_decode_idx ^= 1;
        g_frameBuf    = g_psram_buf[g_decode_idx];
        frame_num++;
        step_one = false;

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
    g_paused = false; g_dur_ms = 0; g_seekable = false; g_scrubbing = false;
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
    state_save(path, 0, false);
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

// 保存播放狀態（續）：要用到檔案清單，所以放在這裡
static char    g_saved_path[PATH_LEN] = "";

static void state_save(const char *path, uint32_t pos_ms, bool paused) {
    if (g_resume_ms >= 0) return;          // 開機還原還沒套用：不要先把舊紀錄蓋掉
    Preferences p;
    if (!p.begin("player", false)) return;
    if (path && strcmp(path, g_saved_path) != 0) {
        p.putString("lastfile", path);
        strlcpy(g_saved_path, path, sizeof(g_saved_path));
    }
    p.putUInt("lastpos", pos_ms);
    p.putBool("paused", paused);
    p.end();
}

// 開機：找回上次的檔案（回傳它的索引，找不到 = -1），位置與暫停狀態留給播放時套用
static int state_restore() {
    Preferences p;
    if (!p.begin("player", true)) return -1;
    char path[PATH_LEN] = "";
    p.getString("lastfile", path, sizeof(path));
    const uint32_t pos = p.getUInt("lastpos", 0);
    const bool paused = p.getBool("paused", false);
    p.end();
    if (!path[0]) return -1;
    for (int i = 0; i < g_img_count; i++) {
        if (strcmp(g_img_paths[i], path) == 0) {
            strlcpy(g_saved_path, path, sizeof(g_saved_path));
            g_resume_ms = (int32_t)pos;
            g_resume_paused = paused;
            Serial.printf("[狀態] 接著上次播：%s（%u:%02u%s）\n", path, (unsigned)(pos / 60000),
                          (unsigned)(pos / 1000 % 60), paused ? "，暫停中" : "");
            return i;
        }
    }
    Serial.printf("[狀態] 上次播的檔案不在了：%s\n", path);
    return -1;
}

// =============================================================================
// 選單（兩層）：長按中間開啟
//   第一層：關閉選單、播放清單、播放模式、畫面方向
//   第二層：檔案 / 三種播放模式 / 三種畫面方向；第一行都是「‹ 返回」
//   操作：上下滑讓要選的那一行停在正中間的底色條，點畫面任何地方 = 選它
//         短按 BOOT = 回上一層（第一層就關閉）；再長按中間 = 關閉；10 秒沒動作自動關閉
// =============================================================================
#if PROJECT_SWITCH
// 本機版多一項「切換專案 ›」：第二層是播放器與ESP32電子姬
enum MenuPage { PG_MAIN = 0, PG_FILES, PG_MODE, PG_ROTATE, PG_APP };
enum { MR_CLOSE = 0, MR_FILES, MR_MODE, MR_ROTATE, MR_APP, MR_N };   // 第一層的各行
#else
enum MenuPage { PG_MAIN = 0, PG_FILES, PG_MODE, PG_ROTATE };
enum { MR_CLOSE = 0, MR_FILES, MR_MODE, MR_ROTATE, MR_N };           // 第一層的各行
#endif
static int      g_menu_page   = PG_MAIN;
static int      g_list_scroll = 0;        // 捲動位置（像素）：第 i 行在畫面中心時 = i × LIST_ROW_H
static uint32_t g_list_until  = 0;
static bool     g_list_dirty  = true;
static int      g_list_drawn_idx = -1;    // 畫的時候正在播哪一個（換檔了要重畫）
#if PROJECT_SWITCH
static int      g_list_drawn_app = -2;    // 畫的時候另一區的檢查結果
static volatile int g_other_app = -1;     // 另一個程式區放的是什麼（DualAppKind；-1 = 還在檢查）

// 開機後在背景檢查另一區放的是什麼（要讀完整個韌體，約 1 秒，不要卡住播放）
static void other_app_probe_task(void *) {
    g_other_app = (int)dual_app_identify(dual_app_other_partition());
    Serial.printf("[切換] 另一個程式區：%s\n", dual_app_kind_name((DualAppKind)g_other_app));
    vTaskDelete(nullptr);
}
static void other_app_probe_start() {
    xTaskCreatePinnedToCore(other_app_probe_task, "app_probe", 4096, nullptr, 1, nullptr, 0);
}
#endif

static int menu_rows() {
    switch (g_menu_page) {
        case PG_FILES:  return 1 + g_img_count;
        case PG_MODE:   return 1 + 3;
        case PG_ROTATE: return 1 + 3;
#if PROJECT_SWITCH
        case PG_APP:    return 1 + 2;
#endif
        default:        return MR_N;
    }
}

// 畫面方向目前是哪一種：0 = 自動旋轉、1 = 固定方向、2 = 回到原點（固定在 0 度）
static int rotate_state() {
    if (g_auto_rotate) return 0;
    return fabsf(g_lock_angle - (float)M_PI / 2.0f) < 0.001f ? 2 : 1;
}

// 第 i 行的文字（UTF-8）
static int menu_row_text(int i, char *buf, int cap) {
    static const char *const k_rot[] = { "自動旋轉", "固定目前方向", "回到原點" };
    if (g_menu_page != PG_MAIN && i == 0) return snprintf(buf, cap, "‹ 返回");
    switch (g_menu_page) {
        case PG_FILES: {                          // 檔名：去掉開頭的 / 和副檔名；正在播的前面加「▶ 」
            const char *name = g_img_paths[i - 1];
            while (*name == '/') name++;
            const char *dot = strrchr(name, '.');
            const int len = dot && dot > name ? (int)(dot - name) : (int)strlen(name);
            return snprintf(buf, cap, "%s%.*s", i - 1 == g_play_idx ? "▶ " : "", len, name);
        }
        case PG_MODE:
            return snprintf(buf, cap, "%s %s", i - 1 == (int)g_play_mode ? "●" : "○", k_mode_names[i - 1]);
        case PG_ROTATE:
            return snprintf(buf, cap, "%s %s", i - 1 == rotate_state() ? "●" : "○", k_rot[i - 1]);
#if PROJECT_SWITCH
        case PG_APP:
            if (i == 1) return snprintf(buf, cap, "● 播放器（使用中）");
            return snprintf(buf, cap, "%s", g_other_app == DUAL_PET ? "○ ESP32電子姬" :
                            g_other_app < 0 ? "ESP32電子姬（檢查中…）" : "ESP32電子姬（沒有安裝）");
#endif
        default:
            switch (i) {
                case MR_CLOSE:  return snprintf(buf, cap, "× 關閉選單");
                case MR_FILES:  return snprintf(buf, cap, "播放清單 ›");
                case MR_MODE:   return snprintf(buf, cap, "播放模式：%s ›", k_mode_names[g_play_mode]);
#if PROJECT_SWITCH
                case MR_ROTATE: return snprintf(buf, cap, "畫面方向：%s ›", g_auto_rotate ? "自動" : "固定");
                default:        return snprintf(buf, cap, "切換專案 ›");
#else
                default:        return snprintf(buf, cap, "畫面方向：%s ›", g_auto_rotate ? "自動" : "固定");
#endif
            }
    }
}

static void menu_goto(int page, int row) {
    g_menu_page   = page;
    g_list_scroll = row * LIST_ROW_H;
    g_list_dirty  = true;
}

static void list_set_open(bool open) {
    g_list_open = open;
    if (open) {
        menu_goto(PG_MAIN, MR_FILES);
        g_list_until = millis() + LIST_IDLE_MS;
    }
    Serial.printf("[選單] %s\n", open ? "開啟" : "關閉");
}

// 回上一層（第一層就關閉）
static void menu_back() {
    if (g_menu_page == PG_MAIN) { list_set_open(false); return; }
#if PROJECT_SWITCH
    static const int k_row[] = { MR_FILES, MR_FILES, MR_MODE, MR_ROTATE, MR_APP };
#else
    static const int k_row[] = { MR_FILES, MR_FILES, MR_MODE, MR_ROTATE };
#endif
    menu_goto(PG_MAIN, k_row[g_menu_page]);
    g_list_until = millis() + LIST_IDLE_MS;
    Serial.println("[選單] 回到第一層");
}

// 選了正中間那一行。回傳 true = 選了檔案（g_jump_to 已設定）
static bool menu_select(int i) {
    char t[PATH_LEN + 16];
    menu_row_text(i, t, sizeof(t));
    Serial.printf("[選單] 選了：%s\n", t);
    if (g_menu_page != PG_MAIN && i == 0) { menu_back(); return false; }
    switch (g_menu_page) {
        case PG_MAIN:
            if (i == MR_CLOSE)       list_set_open(false);
            else if (i == MR_FILES)  menu_goto(PG_FILES, 1 + (g_play_idx >= 0 && g_play_idx < g_img_count ? g_play_idx : 0));
            else if (i == MR_MODE)   menu_goto(PG_MODE, 1 + (int)g_play_mode);
            else if (i == MR_ROTATE) menu_goto(PG_ROTATE, 1 + rotate_state());
#if PROJECT_SWITCH
            else                     menu_goto(PG_APP, 2);
#endif
            return false;
        case PG_FILES:
            list_set_open(false);
            g_jump_to = i - 1;
            return true;
        case PG_MODE:
            g_play_mode = (PlayMode)(i - 1);
            play_mode_save();
            Serial.printf("[模式] 切換為：%s\n", k_mode_names[g_play_mode]);
            menu_back();
            return false;
        case PG_ROTATE:
            if (i == 1 && !g_auto_rotate) toggle_auto_rotate();
            else if (i == 2 && rotate_state() != 1) {
                if (!g_auto_rotate) g_auto_rotate = true;   // 從「回到原點」改成固定目前方向：先回到自動再鎖住
                toggle_auto_rotate();
            } else if (i == 3) lock_zero_angle();
            menu_back();
            return false;
#if PROJECT_SWITCH
        case PG_APP:
            if (i == 2 && g_other_app == DUAL_PET) {
                list_set_open(false);              // 先關選單，切換失敗時才看得到提示
                switch_to_pet();                   // 成功就重開機，不會回來
            }
            return false;
#endif
    }
    return false;
}

// 主程式呼叫：處理觸控 / 序列埠送來的選單操作。回傳 true = 選了檔案（g_jump_to 已設定）
static bool list_poll() {
    if (__atomic_exchange_n(&g_list_toggle, 0, __ATOMIC_SEQ_CST)) list_set_open(!g_list_open);
    const int32_t d = __atomic_exchange_n(&g_list_scroll_px, 0, __ATOMIC_SEQ_CST);
    const int32_t tap = __atomic_exchange_n(&g_list_tap, 0, __ATOMIC_SEQ_CST);
    const int32_t rel = __atomic_exchange_n(&g_list_release, 0, __ATOMIC_SEQ_CST);
    if (!g_list_open) return false;
    const uint32_t now = millis();
    if (d) {
        g_list_scroll -= d;                       // 手指往上（d < 0）→ 內容往上 → 看到後面的行
        const int maxs = (menu_rows() - 1) * LIST_ROW_H;
        if (g_list_scroll < 0) g_list_scroll = 0;
        if (g_list_scroll > maxs) g_list_scroll = maxs;
        g_list_dirty = true;
        g_list_until = now + LIST_IDLE_MS;
    }
    if (rel || tap) {                             // 放開 / 點一下：對齊到最近的一行
        const int snapped = (int)lroundf((float)g_list_scroll / LIST_ROW_H) * LIST_ROW_H;
        if (snapped != g_list_scroll) { g_list_scroll = snapped; g_list_dirty = true; }
        g_list_until = now + LIST_IDLE_MS;
    }
    if (tap) {                                    // 點一下（任何地方）= 選正中間那一行
        const int i = g_list_scroll / LIST_ROW_H;
        if (i >= 0 && i < menu_rows() && menu_select(i)) return true;
    }
    if (g_list_drawn_idx != g_play_idx) g_list_dirty = true;   // 換檔了：重畫「▶」
#if PROJECT_SWITCH
    if (g_list_drawn_app != g_other_app) g_list_dirty = true;  // 另一區檢查完了
#endif
    if (g_list_open && (int32_t)(now - g_list_until) >= 0) list_set_open(false);
    return false;
}

// 畫清單點陣（在 fill_overlay_req 裡呼叫：送畫面工作這時沒在讀 g_list_map）
static void list_render() {
    if (!g_list_map4) {
        g_list_map4 = (uint8_t *)heap_caps_malloc(LIST_D * LIST_D / 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!g_list_map4) g_list_map4 = (uint8_t *)ps_malloc(LIST_D * LIST_D / 2);   // 內部 SRAM 不夠就放 PSRAM（較慢）
        if (!g_list_map4) return;
        g_list_dirty = true;
    }
    if (!g_list_dirty) return;
    if (!g_list_map && !(g_list_map = (uint8_t *)ps_malloc(LIST_D * LIST_D))) return;
    g_list_dirty = false;
    const uint32_t ur = micros();
    int nrects = 0;
    g_list_drawn_idx = g_play_idx;
#if PROJECT_SWITCH
    g_list_drawn_app = g_other_app;
#endif
    uint8_t *m = g_list_map;
    for (int y = 0; y < LIST_D; y++) {                 // 深色圓底
        const float dy = y + 0.5f - LIST_R;
        for (int x = 0; x < LIST_D; x++) {
            const float dx = x + 0.5f - LIST_R;
            m[y * LIST_D + x] = (dx * dx + dy * dy <= (float)LIST_R * LIST_R) ? 0x80 : 0;
        }
    }
    {                                                     // 正中間的選取底色條（固定在中間，檔名捲過去）
        const int y0 = LIST_R - LIST_ROW_H / 2 + 3, y1 = LIST_R + LIST_ROW_H / 2 - 3;
        for (int y = y0; y < y1; y++)
            for (int x = 10; x < LIST_D - 10; x++) {
                uint8_t &v = m[y * LIST_D + x];
                if (v & 0x80) v = 0x80 | 3;
            }
        ListRect &r = g_list_rects[nrects++];
        r.x0 = 10; r.y0 = (int16_t)y0; r.w = LIST_D - 20; r.h = (int16_t)(y1 - y0);
    }
    const int nrows = menu_rows();
    for (int i = 0; i < nrows; i++) {
        const int yc = i * LIST_ROW_H - g_list_scroll;    // 這一行中心（相對圓心）
        if (abs(yc) > LIST_R - 12) continue;
        const int edge = abs(yc) + LIST_ROW_H / 2 - 6;    // 這一行離圓心最遠的地方
        const int halfw = edge < LIST_TEXT_R ? (int)sqrtf((float)(LIST_TEXT_R * LIST_TEXT_R - edge * edge)) : 0;
        if (halfw < 30) continue;
        const int cy = LIST_R + yc;
        const int by = cy + 7;                            // 基線（中日文字的筆畫大約在基線上方 14 像素內）
        char buf[PATH_LEN + 16];
        int blen = menu_row_text(i, buf, sizeof(buf));
        if (blen >= (int)sizeof(buf)) blen = (int)sizeof(buf) - 1;
        // 正中間那一行（選中的）字最亮，其他行暗一點
        const int tw = lfont_draw_centered(m, LIST_D, LIST_D, LIST_R, by, buf, blen, 2 * halfw,
                                           abs(yc) < LIST_ROW_H / 2 ? 15 : 9);
        // 記下這一行要疊的範圍（字的上下緣）；和中間底色條重疊的部分切掉（底色條那塊已經整條記過，
        // 重複疊會讓那裡的白色疊兩次、變得比較亮）
        int x0 = LIST_R - tw / 2 - 2, x1 = LIST_R + tw / 2 + 2;
        int y0 = cy - LIST_ROW_H / 2, y1 = cy + LIST_ROW_H / 2;
        if (x0 < 0) x0 = 0;
        if (x1 > LIST_D) x1 = LIST_D;
        if (y0 < 0) y0 = 0;
        if (y1 > LIST_D) y1 = LIST_D;
        const ListRect band = g_list_rects[0];
        const int pieces[2][2] = { { y0, y1 < band.y0 ? y1 : band.y0 },
                                   { y0 > band.y0 + band.h ? y0 : band.y0 + band.h, y1 } };
        for (int k = 0; k < 2; k++) {
            if (pieces[k][1] <= pieces[k][0] || nrects >= LIST_MAX_RECTS) continue;
            ListRect &r = g_list_rects[nrects++];
            r.x0 = (int16_t)x0; r.y0 = (int16_t)pieces[k][0];
            r.w = (int16_t)(x1 - x0); r.h = (int16_t)(pieces[k][1] - pieces[k][0]);
        }
    }
    g_list_nrects = nrects;
    g_list_render_us += micros() - ur;
    g_list_renders++;
    for (int i = 0; i < LIST_D * LIST_D; i += 2) {       // 壓成 4 bits 給送畫面工作用
        uint8_t q[2];
        for (int k = 0; k < 2; k++) {
            const uint8_t v = m[i + k];
            q[k] = (v & 0x80) ? (uint8_t)(1 + ((v & 15) * 14 + 7) / 15) : 0;
        }
        g_list_map4[i >> 1] = (uint8_t)(q[0] | (q[1] << 4));
    }
}

static void print_status() {
    Serial.printf("[狀態] 韌體版本 %s（識別碼 %s，程式區 %s）\n",
                  fw_running_stamp_text(), fw_running_id(), fw_running_slot());
#if PROJECT_SWITCH
    {
        const esp_partition_t *other = dual_app_other_partition();
        Serial.printf("[狀態] 另一個程式區 %s：%s（兩鍵按住 5 秒或序列埠 'p' 切換）\n",
                      other ? other->label : "?", dual_app_kind_name(dual_app_identify(other)));
    }
#endif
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
    Serial.printf("[狀態] 清單：重畫 %u 次（平均 %u us）、疊上畫面 %u 次（平均每幀 %u us）\n",
                  (unsigned)g_list_renders, g_list_renders ? (unsigned)(g_list_render_us / g_list_renders) : 0,
                  (unsigned)g_list_draws, g_list_draws ? (unsigned)(g_list_draw_us / g_list_draws) : 0);
    Serial.printf("[狀態] 亮度 %d%%  %s  位置 %u / %u 秒\n", (int)g_bright_pct, g_paused ? "暫停中" : "播放中",
                  (unsigned)(g_pos_ms / 1000), (unsigned)(g_dur_ms / 1000));
    Serial.printf("[狀態] 音量 %d%%  觸控%s（晶片 ID 0x%02X，偵測到 %u 次觸碰、濾掉 %u 次雜訊）\n",
                  (int)g_volume_pct, g_touch_seen ? "可用" : "尚未回應", g_touch_chip_id, (unsigned)g_touch_downs,
                  (unsigned)g_touch_ghosts);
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
        bright_load();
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
    bright_load();                // 亮度設定（NVS）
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
#if PROJECT_SWITCH
    other_app_probe_start();      // 背景檢查另一個程式區（選單的「切換專案」要用）
#endif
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
#if PROJECT_SWITCH
        if (c == 'p' && !usb_msc_active()) switch_to_pet();
#endif
        by_serial = (c == 'u');          // 序列埠指令 'u'：切換 USB 模式
    }
    if (!by_serial) {
        if (digitalRead(BTN_PIN) != LOW) return;

        // 長按計時
        uint32_t t = millis();
#if PROJECT_SWITCH
        bool combo = false;              // 模式按鈕也按著 = 兩鍵一起按，不進隨身碟模式
        while (digitalRead(BTN_PIN) == LOW) {
            delay(10);
            if (g_btn2_down) combo = true;
            if (g_btn2_evt == BTN2_EVT_SWITCH) break;
            if (!combo && millis() - t >= 3000) break;
        }
        if (combo) {
            if (g_btn2_evt == BTN2_EVT_SWITCH && !usb_msc_active()) { g_btn2_evt = 0; switch_to_pet(); }
            btn_wait_release();
            return;
        }
#else
        while (digitalRead(BTN_PIN) == LOW) {
            delay(10);
            if (millis() - t >= 3000) break;
        }
#endif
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
    static bool restored = false;
    if (!restored) {                   // 開機第一次：回到上次播的檔案
        restored = true;
        const int r = state_restore();
        if (r >= 0) idx = r;
    }
    if (idx >= g_img_count) idx = 0;   // 重新掃描後檔案數可能變少
    g_play_idx = idx;
    bool user_skip = show_media(g_img_paths[idx]);
    if (usb_msc_active()) return;      // 播放中長按進了 USB 模式
    const int32_t jump = __atomic_exchange_n(&g_jump_to, -1, __ATOMIC_SEQ_CST);
    if (jump >= 0 && jump < g_img_count) {   // 在播放清單選了檔案
        g_go_prev = false;
        idx = jump;
        return;
    }
    if (g_go_prev) {                   // 點左邊（GIF）→ 上一個
        g_go_prev = false;
        idx = (idx - 1 + g_img_count) % g_img_count;
        return;
    }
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

