// =============================================================================
// sd_card.h — SD 卡（SDMMC 1-bit，40MHz）
//
// 接線（Waveshare ESP32-S3-Touch-LCD-1.85）：
//   CLK = GPIO14, CMD = GPIO17, D0 = GPIO16, D3 = TCA9554 EXIO3（D1/D2 未接 → 只能 1-bit）
//   D3 在卡片初始化時必須是高電位，卡片才會進 SD 模式（低電位會進 SPI 模式）
//
// 兩種用法：
//   sd_mount()     — 掛 FAT 檔案系統到 /sd（播放用），同時提供 Arduino FS 物件 SDCARD
//   sd_raw_begin() — 只初始化卡片、不掛檔案系統（USB 隨身碟模式直接讀寫磁區用）
//   兩者不能同時使用：進 USB 模式前先 sd_unmount()，離開後再 sd_mount()
// =============================================================================
#pragma once
#include <Arduino.h>
#include <FS.h>
#include <vfs_api.h>
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "driver/sdmmc_defs.h"
#include "driver/gpio.h"
#include "hal_config.h"

#define SD_PIN_CLK   GPIO_NUM_14
#define SD_PIN_CMD   GPIO_NUM_17
#define SD_PIN_D0    GPIO_NUM_16
#define SD_MOUNT     "/sd"

static sdmmc_card_t *g_sd_card    = nullptr;   // 目前的卡片（掛載或 raw 模式時有效）
static bool          g_sd_mounted = false;
static bool          g_sd_raw     = false;

// Arduino FS 包裝：讓 File / openNextFile 等 API 可以用在 /sd
class SDCardFS : public fs::FS {
public:
    SDCardFS() : fs::FS(fs::FSImplPtr(new VFSImpl())) {}
    void setMountpoint(const char *m) { _impl->mountpoint(m); }
};
static SDCardFS SDCARD;

// =============================================================================
// SD 指令守門員（包住 sdmmc_host_do_transaction）
//   ESP-IDF 4.4 的 sdmmc_read_sectors 讀完資料後，會一直送 CMD13 等卡片回報
//   「READY_FOR_DATA」，這個迴圈沒有時間上限。卡片若一直不回報 ready，呼叫端
//   （例如 USB 隨身碟的讀取）就永遠卡住。這裡：
//     1. 記錄目前進行中的指令與卡片狀態（診斷用，看門狗會印出）
//     2. CMD13 連續等超過 SD_READY_TIMEOUT_MS 仍未 ready → 回傳逾時，讓上層得到錯誤而不是卡死
//     3. CMD13 輪詢之間讓出 CPU（原本是全速空轉）
// =============================================================================
// 卡片狀態（CMD13 回應 bit 12:9）：4=tran 5=data 6=rcv 7=prg（寫入燒錄中）
#define SD_STATE(r)          (((r) >> 9) & 0xF)
#define SD_ST_DATA           5
#define SD_ST_RCV            6
#define SD_ST_PRG            7
#define SD_READY_TIMEOUT_MS  1000    // 傳輸中卻一直不 ready → 視為卡住
#define SD_PRG_TIMEOUT_MS    15000   // 寫入燒錄中：有些卡會忙超過 1 秒，必須等它做完

static volatile uint32_t g_sd_inflight_op    = 0xFF;   // 進行中的指令（0xFF = 無）
static volatile uint32_t g_sd_inflight_since = 0;
static volatile uint32_t g_sd_last_status    = 0;      // 最近一次 CMD13 回應
static volatile uint32_t g_sd_poll_since     = 0;      // 開始等 ready 的時間
static volatile uint32_t g_sd_poll_count     = 0;      // 這次等 ready 送了幾次 CMD13
static volatile uint32_t g_sd_ready_timeouts = 0;      // 等 ready 逾時次數
static volatile uint32_t g_sd_timeout_status = 0;      // 逾時當下卡片回報的狀態
static volatile uint32_t g_sd_recoveries     = 0;      // 送 CMD12 救回並重讀成功的次數
static volatile uint32_t g_sd_cmd_errors     = 0;
static volatile int      g_sd_last_cmd_err   = 0;
static volatile uint32_t g_sd_last_err_op    = 0;
static volatile uint32_t g_sd_max_busy_ms    = 0;      // 最長一次等 ready（寫入燒錄）的時間

// 最近 16 個 SD 指令（診斷用）：指令號、耗時 ms、結果、回應
struct SdTrace { uint8_t op; uint8_t err; uint16_t ms; uint32_t resp; uint32_t arg; };
static SdTrace           g_sd_trace[16];
static volatile uint32_t g_sd_trace_n = 0;

static void sd_trace_dump(char *out, size_t n) {
    size_t p = 0;
    uint32_t total = g_sd_trace_n;
    uint32_t cnt = total < 16 ? total : 16;
    for (uint32_t i = 0; i < cnt && p + 24 < n; i++) {
        const SdTrace &t = g_sd_trace[(total - cnt + i) & 15];
        p += snprintf(out + p, n - p, "%u/%u%s/%x ", t.op, t.ms, t.err ? "E" : "", (unsigned)(t.resp & 0xFFFF));
    }
    if (p < n) out[p] = 0;
}

// 診斷：守門員目前執行到哪（a=剛進入 b=送指令中 c=已離開）
static volatile char     g_sd_guard_where = '-';
static volatile uint32_t g_sd_guard_op    = 0;

static esp_err_t sd_do_transaction_guard(int slot, sdmmc_command_t *cmd) {
    g_sd_guard_where = 'a'; g_sd_guard_op = cmd->opcode;
    if (cmd->opcode == MMC_SEND_STATUS) {
        uint32_t now = millis();
        // 注意：g_sd_poll_since 存的是 now|1（保證非 0），可能比實際時間多 1ms。
        // 計算已等多久時一定要先 &~1 還原，否則同一毫秒內再問一次會算出 -1
        // （無號數 = 42 億 ms）→ 誤判逾時。寫入時卡片回報「燒錄中」會立刻再問，
        // 這個誤判曾讓每次寫入有一半機率失敗、進而讓 USB 卡死。
        if (!g_sd_poll_since) { g_sd_poll_since = now | 1; g_sd_poll_count = 0; }
        else if (now - (g_sd_poll_since & ~1u) >
                 (SD_STATE(g_sd_last_status) == SD_ST_PRG ? SD_PRG_TIMEOUT_MS : SD_READY_TIMEOUT_MS)) {
            g_sd_ready_timeouts++;
            g_sd_timeout_status = g_sd_last_status;
            g_sd_poll_since = 0;
            return ESP_ERR_TIMEOUT;
        }
        // 第二次以後稍等一下再問。注意不能用 vTaskDelay：這裡是在 USB task（最高優先權）
        // 裡執行，實測 vTaskDelay(1) 在寫入時會好幾秒都沒回來 → USB 停擺、電腦重置裝置。
        if (g_sd_poll_count++ > 0) esp_rom_delay_us(50);
    } else {
        g_sd_poll_since = 0;
    }
    g_sd_inflight_op    = cmd->opcode;
    g_sd_inflight_since = millis() | 1;
    uint32_t t0 = millis();
    g_sd_guard_where = 'b';
    esp_err_t e = sdmmc_host_do_transaction(slot, cmd);
    g_sd_guard_where = 'c';
    g_sd_inflight_op    = 0xFF;
    g_sd_inflight_since = 0;
    {
        SdTrace &t = g_sd_trace[g_sd_trace_n & 15];
        t.op = (uint8_t)cmd->opcode; t.err = e != ESP_OK; t.ms = (uint16_t)(millis() - t0);
        t.resp = cmd->response[0]; t.arg = cmd->arg;
        g_sd_trace_n++;
    }
    if (e != ESP_OK) { g_sd_cmd_errors++; g_sd_last_cmd_err = e; g_sd_last_err_op = cmd->opcode; }
    if (cmd->opcode == MMC_SEND_STATUS && e == ESP_OK) {
        g_sd_last_status = cmd->response[0];
        if (cmd->response[0] & MMC_R1_READY_FOR_DATA) {
            if (g_sd_poll_since) {
                uint32_t w = millis() - (g_sd_poll_since & ~1u);
                if (w < 100000 && w > g_sd_max_busy_ms) g_sd_max_busy_ms = w;
            }
            g_sd_poll_since = 0;
        }
    }
    return e;
}

// 讀寫出錯後讓卡片回到待命：
//   卡片停在傳輸中（data/rcv）→ 送 CMD12（STOP_TRANSMISSION）結束傳輸
//   卡片正在寫入燒錄（prg）→ 不能打斷（CMD12 在此狀態無效），只能等它做完
// 然後等它回報 ready（最多 SD_PRG_TIMEOUT_MS）
static bool sd_query_status(uint32_t *r) {
    sdmmc_command_t st = {};
    st.opcode = MMC_SEND_STATUS;
    st.arg    = g_sd_card->rca << 16;
    st.flags  = SCF_CMD_AC | SCF_RSP_R1;
    st.timeout_ms = 1000;     // 一定要設：0 會讓驅動立刻回逾時、內部狀態錯亂
    if (sdmmc_host_do_transaction(g_sd_card->host.slot, &st) != ESP_OK) return false;
    *r = st.response[0];
    return true;
}

static void sd_recover() {
    if (!g_sd_card) return;
    uint32_t r = 0;
    bool ok = sd_query_status(&r);
    if (!ok || SD_STATE(r) == SD_ST_DATA || SD_STATE(r) == SD_ST_RCV) {
        sdmmc_command_t stop = {};
        stop.opcode     = MMC_STOP_TRANSMISSION;
        stop.flags      = SCF_CMD_AC | SCF_RSP_R1B;
        stop.timeout_ms = 500;
        sdmmc_host_do_transaction(g_sd_card->host.slot, &stop);
    }
    uint32_t t0 = millis();
    while (millis() - t0 < SD_PRG_TIMEOUT_MS) {
        if (sd_query_status(&r) && (r & MMC_R1_READY_FOR_DATA) && SD_STATE(r) != SD_ST_PRG) break;
        vTaskDelay(2);
    }
}

static sdmmc_host_t sd_host_config(int khz) {
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags          = SDMMC_HOST_FLAG_1BIT;
    host.max_freq_khz   = khz;
    host.do_transaction = &sd_do_transaction_guard;
    return host;
}

static sdmmc_slot_config_t sd_slot_config() {
    sdmmc_slot_config_t s = SDMMC_SLOT_CONFIG_DEFAULT();
    s.width = 1;
    s.clk = SD_PIN_CLK;
    s.cmd = SD_PIN_CMD;
    s.d0  = SD_PIN_D0;
    s.d1 = s.d2 = s.d3 = s.d4 = s.d5 = s.d6 = s.d7 = GPIO_NUM_NC;
    s.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    return s;
}

static void sd_select_sd_mode() {
    ioExpander.pinHigh(EXIO_SD_CS);   // D3 = 高 → SD 模式
    delay(2);
}

// 掛載 FAT（先試 40MHz，失敗再用 20MHz）
static bool sd_mount() {
    if (g_sd_mounted) return true;
    sd_select_sd_mode();
    esp_vfs_fat_sdmmc_mount_config_t mc = {};
    mc.format_if_mount_failed = false;
    mc.max_files              = 4;
    mc.allocation_unit_size   = 16 * 1024;
    sdmmc_slot_config_t slot = sd_slot_config();

    const int speeds[] = { SDMMC_FREQ_HIGHSPEED, SDMMC_FREQ_DEFAULT };
    esp_err_t r = ESP_FAIL;
    for (int khz : speeds) {
        sdmmc_host_t host = sd_host_config(khz);
        r = esp_vfs_fat_sdmmc_mount(SD_MOUNT, &host, &slot, &mc, &g_sd_card);
        if (r == ESP_OK) break;
        g_sd_card = nullptr;
    }
    if (r != ESP_OK) {
        Serial.printf("[SD] 掛載失敗 (0x%x)：沒插卡，或不是 FAT32/exFAT 格式\n", r);
        return false;
    }
    SDCARD.setMountpoint(SD_MOUNT);
    g_sd_mounted = true;
    uint64_t mb = (uint64_t)g_sd_card->csd.capacity * g_sd_card->csd.sector_size / (1024 * 1024);
    Serial.printf("[SD] 掛載成功：%s  %llu MB  %d MHz 1-bit\n",
                  g_sd_card->cid.name, mb, g_sd_card->max_freq_khz / 1000);
    return true;
}

static void sd_unmount() {
    if (!g_sd_mounted) return;
    esp_vfs_fat_sdcard_unmount(SD_MOUNT, g_sd_card);   // 也會釋放卡片與 host
    g_sd_card    = nullptr;
    g_sd_mounted = false;
}

// ── raw 模式（USB 隨身碟）：只初始化卡片 ────────────────────────────────────
static bool sd_raw_begin() {
    if (g_sd_raw) return true;
    if (g_sd_mounted) sd_unmount();
    sd_select_sd_mode();
    sdmmc_slot_config_t slot = sd_slot_config();
    // USB 隨身碟模式固定 20MHz。
    // 實測（2026-12-03）：其他條件相同，20MHz 連續 3 輪完整讀寫全過；改 40MHz 後
    // 進入隨身碟模式就頻繁失敗（電腦顯示「要求裝置描述元失敗」，要按 RESET 才恢復）。
    // 速度差異不大：USB 1.1 本身上限約 1MB/s。
    const int speeds[] = { SDMMC_FREQ_DEFAULT };
    for (int khz : speeds) {
        sdmmc_host_t host = sd_host_config(khz);
        if (sdmmc_host_init() != ESP_OK) continue;
        if (sdmmc_host_init_slot(host.slot, &slot) != ESP_OK) { sdmmc_host_deinit(); continue; }
        sdmmc_card_t *card = (sdmmc_card_t *)calloc(1, sizeof(sdmmc_card_t));
        if (card && sdmmc_card_init(&host, card) == ESP_OK) {
            g_sd_card = card;
            g_sd_raw  = true;
            return true;
        }
        free(card);
        sdmmc_host_deinit();
    }
    Serial.println("[SD] raw 初始化失敗");
    return false;
}

static void sd_raw_end() {
    if (!g_sd_raw) return;
    free(g_sd_card);
    g_sd_card = nullptr;
    sdmmc_host_deinit();
    g_sd_raw = false;
}
