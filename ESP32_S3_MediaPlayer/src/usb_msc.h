// =============================================================================
// usb_msc.h — USB Mass Storage（Flash FAT + PSRAM write-back cache）
//
// 架構：
//   USB write callback → 資料寫入 PSRAM cache（微秒）→ 立即回傳 → USB 不卡頓
//   背景 flush task → 每次收到信號就把 dirty sector 寫進 Flash（wl_erase+write）
//   usb_msc_leave() → 等所有 dirty sector flush 完畢再 wl_unmount()
//
// PSRAM cache：最多 WB_SLOTS 個 slot，每 slot = wl_sector_size()（4096 bytes）
//   cache 滿時用 round-robin 強制 flush & 釋放（同步，但此路徑極少觸發）
//
// USB sector size = wl_sector_size() = FFat sector size（避免 BytsPerSec 不符）
// =============================================================================
#pragma once
#include <Arduino.h>
#include <USB.h>
#include <USBMSC.h>
#include <FFat.h>
#include "esp_partition.h"
#include "wear_levelling.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sd_card.h"
#include "tusb.h"

// ── PSRAM 快取大小（每個 slot = wl_sector_size，通常 4096 bytes）─────────────
#define WB_SLOTS 256   // 256 × 4096 = 1 MB PSRAM cache

struct WbEntry {
    uint32_t lba;     // 0xFFFFFFFF = 空槽位
    bool     dirty;   // true = 需要寫入 Flash
};

static USBMSC        g_msc;
static volatile bool g_msc_active    = false;
static volatile bool g_usb_connected = false;
static wl_handle_t   s_wl_handle     = WL_INVALID_HANDLE;
static uint32_t      s_wl_sec_sz     = 4096;

// ── write-back cache ────────────────────────────────────────────────────────
static uint8_t  *s_wb_buf  = nullptr;        // PSRAM: WB_SLOTS × s_wl_sec_sz
static WbEntry   s_wb_map[WB_SLOTS];         // metadata（SRAM，~1.5 KB）
static int       s_wb_evict = 0;             // round-robin 驅逐指標
static SemaphoreHandle_t s_wb_mutex = nullptr;
static SemaphoreHandle_t s_wb_flush_sem = nullptr;  // 通知 flush task
static SemaphoreHandle_t s_wb_idle_sem  = nullptr;  // flush task 已閒置
static TaskHandle_t      s_wb_task_hdl  = nullptr;
static volatile bool     s_wb_task_stop = false;
static SemaphoreHandle_t s_wb_flush_sem_fwd() { return s_wb_flush_sem; }

// USB 連接/斷線事件
static void usb_conn_event(void *, esp_event_base_t, int32_t id, void *) {
    g_usb_connected = (id == ARDUINO_USB_STARTED_EVENT ||
                       id == ARDUINO_USB_RESUME_EVENT);
}
static inline bool usb_host_connected() { return g_usb_connected; }

// =============================================================================
// USB 黑盒子：把電腦送來的每個指令記在 RTC 記憶體（重開機後還在），
// 板子卡住或重開後，序列埠 'e' 可以看到出事前最後發生了什麼。
//   T=準備好了嗎(a=結果,b=連續次數)  S=其他SCSI指令(a=指令碼,b=回傳)
//   R/W=讀/寫(c=起始磁區,b=累計磁區)  E=讀寫錯誤  X=開始/停止(a=start,b=eject)
//   M=連線狀態改變(a=mounted,b=suspended)  H=健康檢查重連  B=開機
// =============================================================================
struct UsbEv { uint32_t ms; char t; uint8_t a; uint16_t b; uint32_t c; };
#define UEV_N     96
#define UEV_MAGIC 0xB1ACB0C5u
RTC_NOINIT_ATTR static UsbEv    g_uev[UEV_N];
RTC_NOINIT_ATTR static uint32_t g_uev_n;
RTC_NOINIT_ATTR static uint32_t g_uev_magic;
static UsbEv    g_uev_prev[UEV_N];        // 上次開機的紀錄（開機時複製出來）
static uint32_t g_uev_prev_n = 0;
static portMUX_TYPE s_uev_mux = portMUX_INITIALIZER_UNLOCKED;

static void uev(char t, uint8_t a, uint16_t b, uint32_t c) {
    uint32_t now = millis();
    portENTER_CRITICAL_SAFE(&s_uev_mux);
    if (g_uev_n) {
        UsbEv &l = g_uev[(g_uev_n - 1) % UEV_N];
        // 合併：連續相同的「準備好了嗎」、連續磁區的讀/寫
        if (t == 'T' && l.t == 'T' && l.a == a) { l.b++; l.ms = now; portEXIT_CRITICAL_SAFE(&s_uev_mux); return; }
        if ((t == 'R' || t == 'W') && l.t == t && l.c + l.b == c && l.b + b < 65000) {
            l.b += b; l.ms = now; portEXIT_CRITICAL_SAFE(&s_uev_mux); return;
        }
    }
    UsbEv &e = g_uev[g_uev_n % UEV_N];
    e.ms = now; e.t = t; e.a = a; e.b = b; e.c = c;
    g_uev_n++;
    portEXIT_CRITICAL_SAFE(&s_uev_mux);
}

// setup() 第一行呼叫：保存上次的紀錄，開始新的
static void uev_boot() {
    if (g_uev_magic == UEV_MAGIC && g_uev_n < 10000000) {
        g_uev_prev_n = g_uev_n;
        memcpy(g_uev_prev, g_uev, sizeof(g_uev));
    }
    g_uev_n = 0;
    g_uev_magic = UEV_MAGIC;
    uev('B', (uint8_t)esp_reset_reason(), 0, 0);
}

static void uev_print_ring(const UsbEv *r, uint32_t n) {
    uint32_t cnt = n < UEV_N ? n : UEV_N;
    for (uint32_t i = n - cnt; i < n; i++) {
        const UsbEv &e = r[i % UEV_N];
        Serial.printf("  %7lu ms  %c  a=%02x b=%u c=%lu\n", (unsigned long)e.ms, e.t, e.a, e.b, (unsigned long)e.c);
    }
}
static void uev_print() {
    Serial.printf("[黑盒子] 上次開機最後 %u 筆（共 %u）：\n",
                  (unsigned)(g_uev_prev_n < UEV_N ? g_uev_prev_n : UEV_N), (unsigned)g_uev_prev_n);
    uev_print_ring(g_uev_prev, g_uev_prev_n);
    Serial.printf("[黑盒子] 本次開機最後 %u 筆（共 %u）：\n",
                  (unsigned)(g_uev_n < UEV_N ? g_uev_n : UEV_N), (unsigned)g_uev_n);
    uev_print_ring(g_uev, g_uev_n);
}

// =============================================================================
// USB 雙核心修正（板子偶爾「從電腦上消失」的根本原因）
//   ESP32-S3 的 USB 驅動（TinyUSB dcd_esp32sx）原本是給單核心的 ESP32-S2 寫的：
//   「工作」和「中斷」會改同一個硬體暫存器（讀出→改→寫回），沒有跨核心保護。
//   S3 是雙核心，Arduino 又把 USB task 設成不固定核心、主程式（核心 1）印序列埠時
//   也直接呼叫驅動；而 USB 中斷在核心 0（USB.begin 在核心 0 執行）。
//   兩邊同時改暫存器 → 其中一邊的設定被蓋掉 → 某次傳輸永遠不會完成
//   → 電腦等到逾時、重置 USB、之後也連不回來。
//   修正：
//     1. USB task 固定在核心 0（跟 USB 中斷同一核心 = 驅動設計時的單核心情況）
//        做法：攔截 tud_task_ext（-Wl,--wrap=tud_task_ext），Arduino 原本的 task
//        第一次呼叫時改開一個固定核心的新 task 來跑，自己永久休眠。
//     2. 其他工作要啟動 USB 傳輸時（例如主程式印序列埠），攔截 usbd_edpt_xfer
//        （-Wl,--wrap=usbd_edpt_xfer），轉交給 USB task 執行，不在別的核心碰 USB 硬體。
//   同時提供心跳（主迴圈可發現 USB task 卡住）並記錄連線狀態變化。
// =============================================================================
#define USBD_CORE 0
// USB_EXTRAS：2026-12-03 晚上為了抓問題陸續加進來的東西的總開關
//   （USB task 心跳/固定核心、傳輸轉交、螢幕狀態燈、自動重連/重開、開機乾淨接手）
//   實測：加入這些之前，「讀取」從沒出過問題（壞的只有寫入，已修）；加入之後讀取
//   反而頻繁失敗。所以預設關閉（0），回到原本測過穩定的 USB 架構。
//   設成 1 時，platformio.ini 也要打開 --wrap=tud_task_ext 與 --wrap=usbd_edpt_xfer。
#define USB_EXTRAS 0
static volatile uint32_t g_usbd_beat  = 0;
static volatile char     g_usbd_stage = '-';   // USB task 目前在哪個 callback 裡
static TaskHandle_t      g_usbd_task  = nullptr;
static volatile uint32_t g_usb_unmounts = 0;     // 「已連線 → 斷線」的次數（電腦重置 USB 時會發生）
static volatile uint32_t g_usb_xfer_fwd = 0;     // 轉交給 USB task 的傳輸次數（診斷）
static volatile uint32_t g_usb_xfer_fwd_to = 0;  // 轉交後等不到完成的次數（診斷）

#if USB_EXTRAS
extern "C" void __real_tud_task_ext(uint32_t timeout_ms, bool in_isr);

static void usbd_pinned_task(void *) {
    int last_m = -1, last_s = -1;
    g_usbd_task = xTaskGetCurrentTaskHandle();
    for (;;) {
        g_usbd_beat = millis();
        __real_tud_task_ext(100, false);
        g_usbd_beat = millis();
        int m = tud_mounted(), s = tud_suspended();
        if (m != last_m || s != last_s) {
            if (last_m == 1 && m == 0) g_usb_unmounts++;
            uev('M', m, s, 0); last_m = m; last_s = s;
        }
    }
}

extern "C" void __wrap_tud_task_ext(uint32_t timeout_ms, bool in_isr) {
    (void)timeout_ms; (void)in_isr;
    static bool started = false;
    if (!started) {
        started = true;
        xTaskCreatePinnedToCore(usbd_pinned_task, "usbd0", 6144, nullptr,
                                configMAX_PRIORITIES - 1, nullptr, USBD_CORE);
    }
    vTaskDelay(portMAX_DELAY);     // Arduino 原本的 USB task：交棒後永久休眠
}

// 其他工作啟動 USB 傳輸 → 轉交 USB task 執行
struct UsbXferReq { uint8_t rhport, ep; uint8_t *buf; uint16_t n; volatile bool ret; };
static SemaphoreHandle_t s_xfer_mtx  = xSemaphoreCreateMutex();
static SemaphoreHandle_t s_xfer_done = xSemaphoreCreateBinary();
static UsbXferReq        s_xfer_req;

extern "C" bool __real_usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes);
extern "C" void usbd_defer_func(void (*func)(void *), void *param, bool in_isr);

static void usb_xfer_in_usbd(void *p) {
    UsbXferReq *r = (UsbXferReq *)p;
    r->ret = __real_usbd_edpt_xfer(r->rhport, r->ep, r->buf, r->n);
    xSemaphoreGive(s_xfer_done);
}

extern "C" bool __wrap_usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes) {
    if (!g_usbd_task || xTaskGetCurrentTaskHandle() == g_usbd_task || xPortInIsrContext())
        return __real_usbd_edpt_xfer(rhport, ep_addr, buffer, total_bytes);
    xSemaphoreTake(s_xfer_mtx, portMAX_DELAY);
    xSemaphoreTake(s_xfer_done, 0);                       // 清掉上次逾時殘留的完成信號
    s_xfer_req.rhport = rhport; s_xfer_req.ep = ep_addr;
    s_xfer_req.buf = buffer;    s_xfer_req.n = total_bytes; s_xfer_req.ret = true;
    g_usb_xfer_fwd++;
    usbd_defer_func(usb_xfer_in_usbd, &s_xfer_req, false);
    bool ret = true;
    if (xSemaphoreTake(s_xfer_done, pdMS_TO_TICKS(3000)) == pdTRUE) ret = s_xfer_req.ret;
    else g_usb_xfer_fwd_to++;                             // USB task 忙太久：當作稍後會送出
    xSemaphoreGive(s_xfer_mtx);
    return ret;
}
#endif  // USB_EXTRAS

// =============================================================================
// 乾淨重開機：先讓電腦看到「USB 拔掉了」，再重開
//   直接 esp_restart() 時 USB 的「我插著」訊號（D+ 上拉）沒有先關掉，電腦不知道板子
//   在重開，繼續對它送查詢、一直沒回應 → Windows 判定裝置故障（錯誤碼 43）並停用，
//   之後板子就算正常開機，電腦也不再理它（板子「從電腦上消失」，要按 RESET 才回來）。
// =============================================================================
//
// 完全重置（等同按 RESET 鍵）：
//   實測（2026-12-03）：軟體重開機（esp_restart、當機重開）後，板子有一定機率不再
//   出現在電腦上（主程式照常執行，但電腦看不到 USB 裝置），按 RESET 鍵則每次都正常。
//   差別：RESET 會連同 RTC 區域一起重置（包含 USB 接頭要給「內建下載裝置」還是
//   「本韌體」用的切換設定），軟體重開機不會。
//   這裡用 RTC 看門狗觸發「連 RTC 一起重置」，效果等同按 RESET 鍵。
#include "hal/wdt_hal.h"
#include "esp32s3/rom/rtc.h"

static void usb_full_reset() {
    wdt_hal_context_t ctx;
    wdt_hal_init(&ctx, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&ctx);
    // 逾時單位是 RTC 慢速時脈的週期（約 136kHz）：10000 ≈ 70ms 後重置
    wdt_hal_config_stage(&ctx, WDT_STAGE0, 10000, WDT_STAGE_ACTION_RESET_RTC);
    wdt_hal_enable(&ctx);
    wdt_hal_write_protect_enable(&ctx);
    for (;;) { }
}

// 這次開機是不是「軟體類」的重開（esp_restart、當機、各種看門狗的 CPU/系統重置）
static bool usb_boot_was_soft_reset() {
    int r = (int)rtc_get_reset_reason(0);
    // 3=軟體系統重置 12=軟體 CPU 重置 7/8/9=看門狗系統重置 11/13/17=看門狗 CPU 重置
    return r == 3 || r == 12 || r == 7 || r == 8 || r == 9 || r == 11 || r == 13 || r == 17;
}

static void usb_clean_restart() {
    tud_disconnect();      // 關掉上拉 = 電腦看到拔除
    delay(600);            // 讓 Windows 處理完拔除
    usb_full_reset();
}

// =============================================================================
// 媒體插入通知（SCSI UNIT ATTENTION）
//   切換到隨身碟模式時，下一次電腦詢問「準備好了嗎」(TEST UNIT READY) 先回覆
//   「媒體已更換」(sense 06/28/00)，電腦就會立刻重新讀取容量與檔案系統，
//   不必等 Windows 自己慢慢發現（實測不通知要 20–30 秒以上）。
//   做法：用連結器 --wrap 攔截 Arduino USBMSC 的 tud_msc_test_unit_ready_cb
//         （platformio.ini：-Wl,--wrap=tud_msc_test_unit_ready_cb）
// =============================================================================
static volatile bool     g_msc_media_changed = false;
static volatile uint32_t g_msc_tur_count     = 0;     // 電腦詢問次數（診斷用）
static volatile bool     g_msc_eject_req     = false; // 電腦按了「退出」

// 進入隨身碟模式後的時間軸（診斷用，序列埠 'i' 會印出）
static volatile uint32_t g_msc_t_enter = 0, g_msc_t_first_tur = 0, g_msc_t_ua = 0, g_msc_t_first_read = 0;
static volatile uint16_t g_msc_hist[40];          // 進入後每秒的讀取次數
static void msc_timeline_reset() {
    g_msc_t_first_tur = g_msc_t_ua = g_msc_t_first_read = 0;
    for (auto &h : g_msc_hist) h = 0;
    g_msc_t_enter = millis() | 1;
}

extern "C" bool __real_tud_msc_test_unit_ready_cb(uint8_t lun);
extern "C" bool __wrap_tud_msc_test_unit_ready_cb(uint8_t lun) {
    g_msc_tur_count++;
    if (g_msc_t_enter && !g_msc_t_first_tur) g_msc_t_first_tur = millis() | 1;
    if (g_msc_media_changed) {
        g_msc_media_changed = false;
        if (g_msc_t_enter) g_msc_t_ua = millis() | 1;
        tud_msc_set_sense(lun, SCSI_SENSE_UNIT_ATTENTION, 0x28, 0x00);   // not ready → ready, medium may have changed
        uev('T', 2, 1, 0);
        return false;
    }
    bool ready = __real_tud_msc_test_unit_ready_cb(lun);
    if (!ready) tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00); // medium not present
    uev('T', ready, 1, 0);
    return ready;
}

// =============================================================================
// 修正 Arduino-ESP32 2.0.17 USBMSC 的 tud_msc_scsi_cb 錯誤：
//   它把回傳值宣告成 uint16_t，「不支援的指令」本該回 -1（錯誤），卻變成 65535 →
//   再被截成 bufsize → 告訴 TinyUSB「有 bufsize 位元組資料要回傳」。
//   Windows 寫完檔案會送 SYNCHRONIZE CACHE（沒有資料階段），板子卻回一包資料 →
//   USB 協定階段錯亂 → Windows 重置裝置 → 板子從電腦上消失。
//   這裡用 --wrap 接手（platformio.ini：-Wl,--wrap=tud_msc_scsi_cb）：
//     SYNCHRONIZE CACHE → 成功（SD 寫入是直接寫進卡片；Flash 模式則通知背景寫回）
//     PREVENT/ALLOW MEDIUM REMOVAL → 成功
//     其他 → 正確回報「不支援」
// =============================================================================
#define SCSI_OP_SYNC_CACHE10 0x35
#define SCSI_OP_SYNC_CACHE16 0x91
static volatile uint32_t g_msc_sync_count  = 0;   // 診斷：收到幾次 SYNCHRONIZE CACHE
static volatile uint32_t g_msc_unsup_count = 0;   // 診斷：不支援的指令次數
static volatile uint8_t  g_msc_unsup_last  = 0;
static SemaphoreHandle_t s_wb_flush_sem_fwd();    // Flash 模式的寫回信號（下方定義）

extern "C" int32_t __wrap_tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize) {
    (void)buffer;
    uev('S', scsi_cmd[0], bufsize, 0);
    switch (scsi_cmd[0]) {
    case SCSI_OP_SYNC_CACHE10:
    case SCSI_OP_SYNC_CACHE16: {
        g_msc_sync_count++;
        SemaphoreHandle_t s = s_wb_flush_sem_fwd();
        if (s) xSemaphoreGive(s);
        return 0;
    }
    case SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL:
        return 0;
    default:
        g_msc_unsup_count++;
        g_msc_unsup_last = scsi_cmd[0];
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
        return -1;
    }
}

// =============================================================================
// USB 健康檢查：電腦每 1ms 送一個 SOF，硬體暫存器的幀編號會跟著跳。
//   幀編號停住超過 3 秒 = 電腦不再跟板子溝通（例如 Windows 把裝置停用、板子
//   「從電腦上消失」）→ 模擬拔插讓電腦重新偵測，並把當時狀態記到 flash（NVS），
//   按 RESET 也不會消失，序列埠 'i' 可以看到。
//   重試間隔 3 秒起、每次加倍，最多 60 秒（例如拔掉 USB 線只用電池時）。
// =============================================================================
#include <Preferences.h>
#include "soc/usb_struct.h"

static volatile uint32_t g_usb_heals = 0;
static const char *g_now_playing = "";

static void usb_health_log(const char *msg) {
    Preferences p;
    if (!p.begin("usbdiag", false)) return;
    p.putUInt("n", p.getUInt("n", 0) + 1);
    p.putString("last", msg);
    p.end();
}

static void usb_health_print() {
    Preferences p;
    if (!p.begin("usbdiag", true)) { Serial.println("[USB健康] 沒有紀錄"); return; }
    Serial.printf("[USB健康] 累計斷線 %u 次（本次開機自動修復 %u 次）  最後一次：%s\n",
                  (unsigned)p.getUInt("n", 0), (unsigned)g_usb_heals, p.getString("last", "無").c_str());
    p.end();
}

// 「重開機救援」連續次數（RTC 記憶體：軟體重開機後還在）
RTC_NOINIT_ATTR static uint32_t g_usb_fix_magic;
RTC_NOINIT_ATTR static uint32_t g_usb_fix_count;
static uint32_t usb_fix_count_get() {
    if (g_usb_fix_magic != 0xF1C0F1C0u) { g_usb_fix_magic = 0xF1C0F1C0u; g_usb_fix_count = 0; }
    return g_usb_fix_count;
}
static void usb_fix_count_set(uint32_t v) { usb_fix_count_get(); g_usb_fix_count = v; }

// 開機時的乾淨接手（setup() 一開始呼叫）
//   ESP32-S3 重置後，USB 接頭先由晶片內建的「下載/除錯裝置」接手，電腦會開始辨識它；
//   幾百毫秒後本韌體把接頭切換成自己的裝置（序列埠 + 隨身碟）。若沒有先讓電腦看到
//   「拔掉」，電腦辨識到一半裝置就變了 → 偶爾被判定故障（錯誤碼 43，要求裝置描述元
//   失敗），之後不再理會板子。這裡先保持「拔掉」0.5 秒，再接上。
static void usb_boot_clean_attach() {
    if (!USB_EXTRAS) return;
    tud_disconnect();
    delay(500);
    tud_connect();
}

static void usb_health_check() {
    static uint32_t last_fn = 0xFFFFFFFF, last_change = 0, backoff = 3000;
    static bool ever = false;
    if (!USB_EXTRAS) return;
    uint32_t fn = (USB0.dsts >> 8) & 0x3FFF;
    uint32_t now = millis();

    // 反覆斷線偵測：20 秒內被電腦重置 3 次以上 = 連線卡在「連上又斷」的壞狀態
    //   （實測寫入出錯、Windows 重置 USB 後，板子就一直無法重新連上）
    //   → 記錄後乾淨重開機（先讓電腦看到拔除），USB 硬體從頭開始
    {
        static uint32_t win_start = 0, win_base = 0;
        if (!win_start || now - (win_start & ~1u) > 20000) { win_start = now | 1; win_base = g_usb_unmounts; }
        else if (g_usb_unmounts - win_base >= 3) {
            char msg[160];
            snprintf(msg, sizeof(msg), "開機後 %lus：20 秒內被電腦重置 %u 次｜%s｜播放：%s → 重開機",
                     (unsigned long)(now / 1000), (unsigned)(g_usb_unmounts - win_base),
                     g_msc_active ? "隨身碟模式" : "播放模式", g_now_playing);
            Serial.printf("[USB健康] %s\n", msg);
            usb_health_log(msg);
            uev('H', 1, (uint16_t)(g_usb_unmounts - win_base), 0);
            usb_clean_restart();
        }
    }

    if (tud_mounted()) usb_fix_count_set(0);          // 連線成功：重開機救援次數歸零

    // ── 電腦有在送訊號（SOF 有在跳）──────────────────────────────────────────
    if (fn != last_fn) {
        last_fn = fn; last_change = now; ever = true; backoff = 3000;
        // 電腦在線，卻超過 8 秒都沒完成連線 = 卡在「要求裝置描述元失敗」之類的壞狀態
        //   → 乾淨重開機，USB 硬體從頭開始。連續最多 3 次（之後不再重開，避免一直打斷播放）
        static uint32_t unm_since = 0;
        if (tud_mounted()) unm_since = 0;
        else if (!unm_since) unm_since = now | 1;
        else if (now - (unm_since & ~1u) > 8000 && usb_fix_count_get() < 3) {
            usb_fix_count_set(usb_fix_count_get() + 1);
            char msg[160];
            snprintf(msg, sizeof(msg), "開機後 %lus：電腦在線但 8 秒連不上（第 %u 次）｜%s｜播放：%s → 重開機",
                     (unsigned long)(now / 1000), (unsigned)usb_fix_count_get(),
                     g_msc_active ? "隨身碟模式" : "播放模式", g_now_playing);
            Serial.printf("[USB健康] %s\n", msg);
            usb_health_log(msg);
            uev('H', 2, 0, 0);
            usb_clean_restart();
        }
        return;
    }

    // ── 電腦沒有送訊號 ─────────────────────────────────────────────────────
    //   可能：電腦把裝置停用了（錯誤碼 43）、電腦休眠、或根本沒接電腦（電池/充電器）。
    //   做法：模擬拔插（關掉再打開上拉），電腦若在就會重新偵測；沒接電腦則無害。
    //   間隔 3 秒起、每次加倍，最多 60 秒。
    if (now < 10000 && !ever) return;                // 剛開機：先給電腦時間
    if (now - last_change < backoff) return;
    if (backoff == 3000 && ever) {                   // 只記錄每一輪的第一次（避免一直寫 flash）
        char msg[200];
        snprintf(msg, sizeof(msg), "開機後 %lus：SOF 停 %lus｜mounted=%d suspended=%d｜%s｜播放：%s",
                 (unsigned long)(now / 1000), (unsigned long)((now - last_change) / 1000),
                 (int)tud_mounted(), (int)tud_suspended(),
                 g_msc_active ? "隨身碟模式" : "播放模式", g_now_playing);
        Serial.printf("[USB健康] %s → 模擬拔插重新連線\n", msg);
        usb_health_log(msg);
    }
    uev('H', 0, 0, 0);
    tud_disconnect();
    delay(500);
    tud_connect();
    g_usb_heals++;
    last_change = millis();
    backoff = backoff * 2 > 60000 ? 60000 : backoff * 2;
}

// Windows「退出」會送 START STOP UNIT（load_eject=1, start=0）→ 通知主程式離開 USB 模式
static bool msc_start_stop(uint8_t power_condition, bool start, bool load_eject) {
    (void)power_condition;
    uev('X', start, load_eject, 0);
    if (load_eject && !start) g_msc_eject_req = true;
    return true;
}

// =============================================================================
// cache 查找
// =============================================================================
static int wb_find(uint32_t lba) {
    for (int i = 0; i < WB_SLOTS; i++)
        if (s_wb_map[i].lba == lba) return i;
    return -1;
}
static int wb_find_empty() {
    for (int i = 0; i < WB_SLOTS; i++)
        if (s_wb_map[i].lba == 0xFFFFFFFF) return i;
    return -1;
}

// ── 將一個 slot 同步寫入 Flash（在持有 mutex 的情況下呼叫）──────────────────
static void wb_flush_slot_locked(int i) {
    if (!s_wb_map[i].dirty) { s_wb_map[i].lba = 0xFFFFFFFF; return; }
    size_t off = (size_t)s_wb_map[i].lba * s_wl_sec_sz;
    wl_erase_range(s_wl_handle, off, s_wl_sec_sz);
    wl_write(s_wl_handle, off, s_wb_buf + (size_t)i * s_wl_sec_sz, s_wl_sec_sz);
    s_wb_map[i].dirty = false;
    s_wb_map[i].lba   = 0xFFFFFFFF;
}

// ── 驅逐一個 slot（round-robin）以騰出空間──────────────────────────────────
static int wb_evict_one_locked() {
    int v = s_wb_evict;
    s_wb_evict = (s_wb_evict + 1) % WB_SLOTS;
    while (s_wb_map[v].lba == 0xFFFFFFFF) {   // 跳過已空的
        v = s_wb_evict;
        s_wb_evict = (s_wb_evict + 1) % WB_SLOTS;
    }
    wb_flush_slot_locked(v);
    return v;
}

// =============================================================================
// 背景 flush task（Core1，低優先度）
// =============================================================================
static void wb_flush_task(void *) {
    for (;;) {
        xSemaphoreTake(s_wb_flush_sem, portMAX_DELAY);
        if (s_wb_task_stop) break;

        // 逐一 flush 所有 dirty slot
        for (int i = 0; i < WB_SLOTS; i++) {
            xSemaphoreTake(s_wb_mutex, portMAX_DELAY);
            if (s_wb_map[i].dirty) wb_flush_slot_locked(i);
            xSemaphoreGive(s_wb_mutex);
        }
        xSemaphoreGive(s_wb_idle_sem);
    }
    vTaskDelete(nullptr);
}

// =============================================================================
// MSC read callback — cache 優先，miss 時讀 Flash
// =============================================================================
static int32_t IRAM_ATTR flash_sector_read(uint32_t lba, uint32_t offset,
                                           void *buffer, uint32_t bufsize) {
    (void)offset;
    if (s_wl_handle == WL_INVALID_HANDLE) return -1;
    uint32_t count = bufsize / s_wl_sec_sz;
    uint8_t *dst = (uint8_t *)buffer;
    for (uint32_t c = 0; c < count; c++, dst += s_wl_sec_sz) {
        uint32_t cur = lba + c;
        xSemaphoreTake(s_wb_mutex, portMAX_DELAY);
        int idx = wb_find(cur);
        if (idx >= 0) {
            memcpy(dst, s_wb_buf + (size_t)idx * s_wl_sec_sz, s_wl_sec_sz);
            xSemaphoreGive(s_wb_mutex);
        } else {
            xSemaphoreGive(s_wb_mutex);
            esp_err_t ret = wl_read(s_wl_handle, (size_t)cur * s_wl_sec_sz,
                                    dst, s_wl_sec_sz);
            if (ret != ESP_OK) return -1;
        }
    }
    return (int32_t)bufsize;
}

// =============================================================================
// MSC write callback — 寫入 PSRAM cache（微秒），信號通知 flush task
// =============================================================================
static int32_t IRAM_ATTR flash_sector_write(uint32_t lba, uint32_t offset,
                                            uint8_t *buffer, uint32_t bufsize) {
    (void)offset;
    if (s_wl_handle == WL_INVALID_HANDLE || !s_wb_buf) return -1;
    uint32_t count = bufsize / s_wl_sec_sz;
    for (uint32_t c = 0; c < count; c++) {
        uint32_t cur = lba + c;
        xSemaphoreTake(s_wb_mutex, portMAX_DELAY);
        int idx = wb_find(cur);
        if (idx < 0) {
            idx = wb_find_empty();
            if (idx < 0) idx = wb_evict_one_locked();   // cache 滿 → 驅逐（罕見）
            s_wb_map[idx].lba = cur;
        }
        memcpy(s_wb_buf + (size_t)idx * s_wl_sec_sz,
               buffer + (size_t)c * s_wl_sec_sz, s_wl_sec_sz);
        s_wb_map[idx].dirty = true;
        xSemaphoreGive(s_wb_mutex);
    }
    xSemaphoreGive(s_wb_flush_sem);   // 通知背景 task 非同步寫入 Flash
    return (int32_t)bufsize;
}

// =============================================================================
// usb_msc_begin — 初始化 TinyUSB
// =============================================================================
static void usb_msc_begin() {
    USB.productName("ESP32-S3 Flash");
    USB.manufacturerName("Waveshare");
    USB.serialNumber("GIFPLAYER001");
    USB.onEvent(usb_conn_event);
    USB.begin();
}

// =============================================================================
// usb_msc_enter — 進入 USB 隨身碟模式
// =============================================================================
static bool usb_msc_enter() {
    if (g_msc_active) return true;

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "fatfs");
    if (!part) { Serial.println("[MSC] FAT partition not found"); return false; }

    esp_err_t ret = wl_mount(part, &s_wl_handle);
    if (ret != ESP_OK) { Serial.printf("[MSC] wl_mount: 0x%x\n", ret); return false; }

    s_wl_sec_sz = (uint32_t)wl_sector_size(s_wl_handle);
    uint32_t sector_count = (uint32_t)(wl_size(s_wl_handle) / s_wl_sec_sz);

    // ── PSRAM cache 初始化 ──────────────────────────────────────────────────
    s_wb_buf = (uint8_t *)ps_malloc((size_t)WB_SLOTS * s_wl_sec_sz);
    if (!s_wb_buf) {
        Serial.println("[MSC] PSRAM cache alloc failed");
        wl_unmount(s_wl_handle); s_wl_handle = WL_INVALID_HANDLE;
        return false;
    }
    for (int i = 0; i < WB_SLOTS; i++) { s_wb_map[i].lba = 0xFFFFFFFF; s_wb_map[i].dirty = false; }
    s_wb_evict = 0;

    s_wb_mutex     = xSemaphoreCreateMutex();
    s_wb_flush_sem = xSemaphoreCreateBinary();
    s_wb_idle_sem  = xSemaphoreCreateBinary();
    s_wb_task_stop = false;
    xTaskCreatePinnedToCore(wb_flush_task, "wb_flush", 4096, nullptr, 2,
                            &s_wb_task_hdl, 1);

    g_msc.vendorID("ESP32");
    g_msc.productID("Flash");
    g_msc.productRevision("1.0");
    g_msc.onRead(flash_sector_read);
    g_msc.onWrite(flash_sector_write);
    g_msc.mediaPresent(true);
    g_msc.onStartStop(msc_start_stop);
    g_msc_eject_req     = false;
    g_msc_media_changed = true;
    g_msc.begin(sector_count, s_wl_sec_sz);

    g_msc_active = true;
    Serial.printf("[MSC] 啟動（%u 扇區×%u B = %.1f MB，PSRAM cache %u KB）\n",
                  sector_count, s_wl_sec_sz,
                  (float)sector_count * s_wl_sec_sz / 1048576.0f,
                  (unsigned)(WB_SLOTS * s_wl_sec_sz / 1024));
    return true;
}

// =============================================================================
// SD 卡隨身碟模式：直接讀寫 SD 磁區（多磁區一次傳，無需 write-back cache）
// =============================================================================
static bool g_msc_sd = false;

// ── 診斷：記錄最近一次讀寫，主迴圈的看門狗用來判斷是否卡住 ─────────────────
static volatile uint32_t g_msc_busy_since = 0;          // 讀寫進行中的開始時間（0 = 閒置）
static volatile uint32_t g_msc_last_lba = 0, g_msc_last_n = 0, g_msc_last_ptr = 0;
static volatile char     g_msc_last_op = '-';
static volatile uint32_t g_msc_reads = 0, g_msc_writes = 0, g_msc_errs = 0;
static volatile int      g_msc_last_err = 0;

// ── SD 讀寫（失敗時送 CMD12 救回並重試一次）───────────────────────────────
static esp_err_t sd_io(bool wr, void *buf, uint32_t lba, uint32_t n) {
    esp_err_t e = wr ? sdmmc_write_sectors(g_sd_card, buf, lba, n)
                     : sdmmc_read_sectors(g_sd_card, buf, lba, n);
    if (e != ESP_OK) {   // 卡片偶爾不回報 ready：讓它回到待命，再試一次
        sd_recover();
        e = wr ? sdmmc_write_sectors(g_sd_card, buf, lba, n)
               : sdmmc_read_sectors(g_sd_card, buf, lba, n);
        if (e == ESP_OK) g_sd_recoveries++;
    }
    return e;
}

// =============================================================================
// 預讀快取：兩個 32KB 視窗。電腦讀到一個視窗時，背景 task 先把下一段讀進另一個
// 視窗，SD 讀取和 USB 傳送同時進行（原本是「讀 SD → 送 USB」輪流，約 0.66 MB/s）
// =============================================================================
#define MSC_READAHEAD 0                     // 1 = 開啟背景預讀（較快但實測不穩，見 usb_msc_enter_sd）
#define RA_SECT 64                          // 每個視窗 64 磁區 = 32KB
enum { RA_EMPTY = 0, RA_LOADING, RA_READY, RA_FAIL };
struct RaBuf { uint8_t *data; volatile uint32_t lba, n; volatile int state; };
static RaBuf             s_ra[2] = {};
static QueueHandle_t     s_ra_q    = nullptr;
static SemaphoreHandle_t s_ra_sig  = nullptr;
static volatile bool     s_ra_on   = false, s_ra_stop = false, s_ra_alive = false;
static volatile uint32_t g_ra_hits = 0, g_ra_miss = 0;

static void ra_worker(void *) {
    s_ra_alive = true;
    int bi;
    while (!s_ra_stop) {
        if (xQueueReceive(s_ra_q, &bi, pdMS_TO_TICKS(50)) != pdTRUE) continue;
        RaBuf &b = s_ra[bi];
        b.state = (sd_io(false, b.data, b.lba, b.n) == ESP_OK) ? RA_READY : RA_FAIL;
        xSemaphoreGive(s_ra_sig);
    }
    s_ra_alive = false;
    vTaskDelete(nullptr);
}

static inline bool ra_covers(int bi, uint32_t lba) {
    int st = s_ra[bi].state;
    return (st == RA_READY || st == RA_LOADING) &&
           lba >= s_ra[bi].lba && lba < s_ra[bi].lba + s_ra[bi].n;
}
static void ra_request(int bi, uint32_t lba) {
    uint32_t cap = g_sd_card->csd.capacity;
    if (lba >= cap) return;
    s_ra[bi].lba   = lba;
    s_ra[bi].n     = (cap - lba < RA_SECT) ? cap - lba : RA_SECT;
    s_ra[bi].state = RA_LOADING;
    xQueueSend(s_ra_q, &bi, portMAX_DELAY);
}
static void ra_wait(int bi) {
    while (s_ra[bi].state == RA_LOADING) xSemaphoreTake(s_ra_sig, pdMS_TO_TICKS(20));
}

static bool ra_start() {
    for (int i = 0; i < 2; i++) {
        s_ra[i].data  = (uint8_t *)heap_caps_aligned_alloc(4, RA_SECT * 512, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        s_ra[i].state = RA_EMPTY;
    }
    if (!s_ra[0].data || !s_ra[1].data) {
        for (auto &b : s_ra) { if (b.data) heap_caps_free(b.data); b.data = nullptr; }
        return false;
    }
    s_ra_q    = xQueueCreate(2, sizeof(int));
    s_ra_sig  = xSemaphoreCreateBinary();
    s_ra_stop = false;
    xTaskCreatePinnedToCore(ra_worker, "sd_ra", 4096, nullptr, configMAX_PRIORITIES - 2, nullptr, 1);   // 核心 1：USB task 在核心 0
    s_ra_on = true;
    return true;
}
static void ra_shutdown() {
    if (!s_ra_on) return;
    s_ra_on   = false;
    s_ra_stop = true;
    for (int i = 0; i < 50 && s_ra_alive; i++) delay(10);
    for (auto &b : s_ra) { if (b.data) heap_caps_free(b.data); b.data = nullptr; b.state = RA_EMPTY; }
    vQueueDelete(s_ra_q);      s_ra_q = nullptr;
    vSemaphoreDelete(s_ra_sig); s_ra_sig = nullptr;
}

static esp_err_t ra_read(uint8_t *dst, uint32_t lba, uint32_t count) {
    const uint32_t ss = g_sd_card->csd.sector_size;
    while (count) {
        int bi = ra_covers(0, lba) ? 0 : ra_covers(1, lba) ? 1 : -1;
        if (bi < 0) {                                   // 沒命中：讀一個新視窗
            g_ra_miss++;
            if (s_ra[0].state != RA_LOADING)      bi = 0;
            else if (s_ra[1].state != RA_LOADING) bi = 1;
            else { ra_wait(0); bi = 0; }
            ra_request(bi, lba);
        } else {
            g_ra_hits++;
        }
        ra_wait(bi);
        if (s_ra[bi].state != RA_READY) {              // 背景讀失敗：直接讀
            s_ra[bi].state = RA_EMPTY;
            return sd_io(false, dst, lba, count);
        }
        uint32_t off = lba - s_ra[bi].lba;
        uint32_t cnt = s_ra[bi].n - off;
        if (cnt > count) cnt = count;
        memcpy(dst, s_ra[bi].data + off * ss, cnt * ss);
        // 預讀下一段到另一個視窗
        int ob = 1 - bi;
        uint32_t next = s_ra[bi].lba + s_ra[bi].n;
        if (s_ra[ob].state != RA_LOADING && !ra_covers(ob, next)) ra_request(ob, next);
        lba += cnt; count -= cnt; dst += cnt * ss;
    }
    return ESP_OK;
}

// 寫入前：等背景讀完，整個快取作廢（避免讀到寫入前的舊資料）
static void ra_invalidate() {
    if (!s_ra_on) return;
    ra_wait(0); ra_wait(1);
    s_ra[0].state = s_ra[1].state = RA_EMPTY;
}

static int32_t sd_msc_read(uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
    (void)offset;
    if (!g_sd_card) return -1;
    g_msc_last_op = 'R'; g_msc_last_lba = lba; g_msc_last_n = bufsize / g_sd_card->csd.sector_size;
    g_msc_last_ptr = (uint32_t)buffer;
    g_msc_busy_since = millis() | 1;
    if (g_msc_t_enter) {
        uint32_t now = millis();
        if (!g_msc_t_first_read) g_msc_t_first_read = now | 1;
        uint32_t sec = (now - g_msc_t_enter) / 1000;
        if (sec < 40) g_msc_hist[sec]++;
    }
    uint32_t n = bufsize / g_sd_card->csd.sector_size;
    uev('R', 0, n, lba);
    g_usbd_stage = 'R';
    esp_err_t e = s_ra_on ? ra_read((uint8_t *)buffer, lba, n) : sd_io(false, buffer, lba, n);
    g_usbd_stage = '-';
    g_msc_busy_since = 0;
    g_msc_reads++;
    if (e != ESP_OK) { g_msc_errs++; g_msc_last_err = e; uev('E', 'R', (uint16_t)e, lba); return -1; }
    return (int32_t)bufsize;
}

static int32_t sd_msc_write(uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
    (void)offset;
    if (!g_sd_card) return -1;
    g_msc_last_op = 'W'; g_msc_last_lba = lba; g_msc_last_n = bufsize / g_sd_card->csd.sector_size;
    g_msc_last_ptr = (uint32_t)buffer;
    g_msc_busy_since = millis() | 1;
    uev('W', 0, bufsize / g_sd_card->csd.sector_size, lba);
    g_usbd_stage = 'I';
    ra_invalidate();
    g_usbd_stage = 'W';
    esp_err_t e = sd_io(true, buffer, lba, bufsize / g_sd_card->csd.sector_size);
    g_usbd_stage = '-';
    g_msc_busy_since = 0;
    g_msc_writes++;
    if (e != ESP_OK) { g_msc_errs++; g_msc_last_err = e; uev('E', 'W', (uint16_t)e, lba); return -1; }
    return (int32_t)bufsize;
}

// 呼叫前必須先 sd_unmount()（不能同時掛著檔案系統又讓電腦寫磁區）
static bool usb_msc_enter_sd() {
    if (g_msc_active) return true;
    if (!sd_raw_begin()) return false;
    // 背景預讀預設關閉（MSC_READAHEAD 0）：
    //   預讀讓「讀 SD」和「送 USB」同時進行，速度約快一倍，但實測（2026-12-03）開啟後
    //   讀取大約每 100MB 會有一次 USB 傳輸卡住（電腦等 20 秒逾時後重置 USB）。
    //   關閉時兩者輪流做，稍早連續讀 468MB 都穩定。
    bool ra = MSC_READAHEAD ? ra_start() : false;
    g_msc.vendorID("ESP32");
    g_msc.productID("SD Card");
    g_msc.productRevision("1.0");
    g_msc.onRead(sd_msc_read);
    g_msc.onWrite(sd_msc_write);
    g_msc.mediaPresent(true);
    g_msc.onStartStop(msc_start_stop);
    g_msc_eject_req     = false;
    msc_timeline_reset();
    g_msc_media_changed = true;
    g_msc.begin(g_sd_card->csd.capacity, g_sd_card->csd.sector_size);
    g_msc_sd     = true;
    g_msc_active = true;
    Serial.printf("[MSC] SD 卡隨身碟模式（%.1f GB，%d MHz，預讀%s）\n",
                  (double)g_sd_card->csd.capacity * g_sd_card->csd.sector_size / 1e9,
                  g_sd_card->max_freq_khz / 1000, ra ? "開" : "關（記憶體不足）");
    return true;
}

// =============================================================================
// usb_msc_leave — 離開 USB 隨身碟模式（Flash：等全部寫完才離開）
// =============================================================================
static bool wb_any_dirty() {
    bool any = false;
    xSemaphoreTake(s_wb_mutex, portMAX_DELAY);
    for (int i = 0; i < WB_SLOTS && !any; i++) any = s_wb_map[i].dirty;
    xSemaphoreGive(s_wb_mutex);
    return any;
}

static void usb_msc_leave() {
    if (!g_msc_active) return;

    if (g_msc_sd) {                       // SD：寫入是同步的，直接結束即可
        g_msc.mediaPresent(false);
        g_msc.end();
        ra_shutdown();
        sd_raw_end();
        g_msc_sd     = false;
        g_msc_active = false;
        Serial.println("[MSC] SD 卡隨身碟模式已關閉");
        return;
    }

    // 先停止接受電腦寫入，再把 cache 全部寫回 Flash（不設時間上限，避免檔案寫一半）
    g_msc.mediaPresent(false);
    xSemaphoreTake(s_wb_idle_sem, 0);     // 清掉之前留下的「閒置」信號
    uint32_t t0 = millis();
    while (wb_any_dirty()) {
        xSemaphoreGive(s_wb_flush_sem);
        xSemaphoreTake(s_wb_idle_sem, pdMS_TO_TICKS(1000));
        Serial.printf("[MSC] 寫回 Flash 中…（%lu 秒）\n", (unsigned long)((millis() - t0) / 1000));
    }

    // 停止 flush task
    s_wb_task_stop = true;
    xSemaphoreGive(s_wb_flush_sem);
    vTaskDelay(pdMS_TO_TICKS(50));

    g_msc.end();

    if (s_wb_buf) { free(s_wb_buf); s_wb_buf = nullptr; }
    if (s_wb_mutex)     { vSemaphoreDelete(s_wb_mutex);     s_wb_mutex = nullptr; }
    if (s_wb_flush_sem) { vSemaphoreDelete(s_wb_flush_sem); s_wb_flush_sem = nullptr; }
    if (s_wb_idle_sem)  { vSemaphoreDelete(s_wb_idle_sem);  s_wb_idle_sem = nullptr; }

    if (s_wl_handle != WL_INVALID_HANDLE) {
        wl_unmount(s_wl_handle);
        s_wl_handle = WL_INVALID_HANDLE;
    }
    g_msc_active = false;
    Serial.println("[MSC] Flash 隨身碟模式已關閉");
}

static inline bool usb_msc_active() { return g_msc_active; }
