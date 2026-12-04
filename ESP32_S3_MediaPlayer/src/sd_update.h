// =============================================================================
// sd_update.h — 從 SD 卡更新韌體
//
//   用法：把編譯出來的 firmware.bin 放到 SD 卡最外層（檔名固定 firmware.bin），
//   插卡開機（或用隨身碟模式放進去後離開隨身碟模式）。卡上的韌體比板子上的新，
//   就自動更新並重開機，大約 5 秒。
//
//   檔案更新完「不會」被刪掉或改名：同一張卡可以拿去更新下一塊板子。
//   什麼時候會更新（依序判斷）：
//     1. 檔案和目前執行中的韌體相同（比對韌體檔結尾的 SHA-256）→ 不更新
//     2. 檔案裡找不到版本時間（不是本專案的韌體，或太舊的版本）→ 不更新
//     3. 檔案的版本時間沒有比板子上的新 → 不更新
//        （所以卡上留著舊檔不會把板子降版；要降版請用 USB 燒錄）
//     4. 同一個檔案在這塊板子已連續失敗 3 次（紀錄在 NVS「fwupd」）→ 不再嘗試
//   版本時間 = 原始碼最後修改時間，編譯前由 extra_stamp.py 寫進 build_stamp.h，
//   再以「FWSTAMP=年月日時分秒」的字串放進韌體檔，更新前從檔案裡找出來比較。
//
//   安全性：flash 上有兩個程式區（partitions.csv 的 app0 / app1），新韌體寫到
//   「沒在用的那一區」，全部寫完並通過 SHA-256 驗證後才切換開機區。
//   寫到一半斷電、檔案壞掉 → 仍然從原本那一區開機，不會變磚。
//
//   注意：板子必須已經用 USB 燒過「有兩個程式區」的分割表（2026-12-04 之後的版本）。
//   舊分割表的板子會顯示更新失敗（找不到可寫入的程式區），要先用 USB 燒一次。
// =============================================================================
#pragma once
#include <Arduino.h>
#include <Update.h>
#include <Preferences.h>
#include <sys/stat.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include "hal_config.h"
#include "display_driver.h"
#include "sd_card.h"
#include "usb_msc.h"
#include "update_text.h"
#include "build_stamp.h"                    // FW_BUILD_STAMP_STR（編譯前自動產生）

#define SD_UPDATE_PATH      SD_MOUNT "/firmware.bin"
#define SD_UPDATE_MIN_BYTES (64 * 1024)     // 比這還小不可能是完整韌體
#define SD_UPDATE_MAX_FAILS 3
#define UPD_CHIP_ID_S3      9               // 韌體檔頭的晶片代號：ESP32-S3
#define UPD_TXT_UPDATING 0
#define UPD_TXT_DONE     1
#define UPD_TXT_FAILED   2

// ── 畫面（面板原本的方向，不旋轉；此時播放功能還沒啟動）──────────────────────
#define UPD_BAR_W 240
#define UPD_BAR_H 14
#define UPD_BAR_X ((SCREEN_WIDTH - UPD_BAR_W) / 2)
#define UPD_BAR_Y 208
#define UPD_TXT_X ((SCREEN_WIDTH - UPD_TXT_W) / 2)
#define UPD_TXT_Y 132

static void upd_fill(int x, int y, int w, int h, uint16_t color) {
    static uint16_t line[UPD_BAR_W];
    if (w > UPD_BAR_W) w = UPD_BAR_W;
    const uint16_t c = RGB565_BE(color);
    for (int i = 0; i < w; i++) line[i] = c;
    for (int r = 0; r < h; r++) display_push_image(x, y + r, w, 1, line);
}

// 在深色底上畫一行字（color = 字的顏色，一般 RGB565）
static void upd_text(int idx, uint16_t color) {
    static uint16_t line[UPD_TXT_W];
    const int fr = (color >> 11) & 31, fg = (color >> 5) & 63, fb = color & 31;
    const uint8_t *src = k_upd_txt[idx];
    for (int y = 0; y < UPD_TXT_H; y++) {
        for (int x = 0; x < UPD_TXT_W; x++) {
            const uint8_t b = pgm_read_byte(src + y * (UPD_TXT_W / 2) + x / 2);
            const int a = (x & 1) ? (b & 15) : (b >> 4);            // 0–15
            const uint16_t c = (uint16_t)(((fr * a / 15) << 11) | ((fg * a / 15) << 5) | (fb * a / 15));
            line[x] = RGB565_BE(c);
        }
        display_push_image(UPD_TXT_X, UPD_TXT_Y + y, UPD_TXT_W, 1, line);
    }
}

static void upd_progress(int pct) {
    static int drawn = 0;
    if (pct <= 0) { drawn = 0; upd_fill(UPD_BAR_X, UPD_BAR_Y, UPD_BAR_W, UPD_BAR_H, 0x2104); return; }   // 深灰底
    int w = UPD_BAR_W * pct / 100;
    if (w > UPD_BAR_W) w = UPD_BAR_W;
    if (w > drawn) { upd_fill(UPD_BAR_X + drawn, UPD_BAR_Y, w - drawn, UPD_BAR_H, 0xFFFF); drawn = w; }
}

static void upd_hex8(char *out, const uint8_t *sha) {       // 前 4 bytes → 8 個十六進位字
    snprintf(out, 9, "%02x%02x%02x%02x", sha[0], sha[1], sha[2], sha[3]);
}

// 目前執行中韌體的識別碼（韌體檔結尾 SHA-256 的前 8 碼）；和燒錄包說明裡的識別碼相同
static const char *fw_running_id() {
    static char id[9] = "";
    if (!id[0]) {
        uint8_t sha[32];
        const esp_partition_t *run = esp_ota_get_running_partition();
        if (run && esp_partition_get_sha256(run, sha) == ESP_OK) upd_hex8(id, sha);
        else strcpy(id, "????????");
    }
    return id;
}

// 版本時間標記：放進韌體檔，讓更新程式能從 firmware.bin 裡找出這個版本的時間
#define FW_STAMP_KEY_LEN 8                  // "FWSTAMP=" 的長度
#define FW_STAMP_DIGITS  14                 // 年月日時分秒
static const char k_fw_stamp[] __attribute__((used)) = "FWSTAMP=" FW_BUILD_STAMP_STR;

// 14 個數字 → 整數；格式不對回傳 0
static uint64_t fw_parse_stamp(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < FW_STAMP_DIGITS; i++) {
        if (p[i] < '0' || p[i] > '9') return 0;
        v = v * 10 + (p[i] - '0');
    }
    return v;
}

static uint64_t fw_running_stamp() {
    return fw_parse_stamp((const uint8_t *)k_fw_stamp + FW_STAMP_KEY_LEN);
}

// 版本時間轉成好讀的字串（"2026-12-04 15:30:12"）；0 → "不明"
static const char *fw_stamp_text(uint64_t v, char *out, size_t n) {
    if (!v) { strlcpy(out, "不明", n); return out; }
    snprintf(out, n, "%04u-%02u-%02u %02u:%02u:%02u",
             (unsigned)(v / 10000000000ULL), (unsigned)(v / 100000000ULL % 100), (unsigned)(v / 1000000ULL % 100),
             (unsigned)(v / 10000ULL % 100), (unsigned)(v / 100ULL % 100), (unsigned)(v % 100));
    return out;
}

static const char *fw_running_stamp_text() {
    static char t[24] = "";
    if (!t[0]) fw_stamp_text(fw_running_stamp(), t, sizeof(t));
    return t;
}

// 從韌體檔裡找版本時間標記；找不到回傳 0（整個檔案掃一遍，60 萬 bytes 約 0.2 秒）
static uint64_t upd_file_stamp(FILE *f) {
    const size_t CH = 4096, KEEP = FW_STAMP_KEY_LEN + FW_STAMP_DIGITS;   // 每塊保留結尾，標記跨兩塊也找得到
    uint8_t *buf = (uint8_t *)malloc(CH + KEEP);
    if (!buf) return 0;
    uint64_t found = 0;
    size_t have = 0;
    fseek(f, 0, SEEK_SET);
    for (;;) {
        const size_t n = fread(buf + have, 1, CH, f);
        if (n == 0) break;
        have += n;
        for (size_t i = 0; i + KEEP <= have && !found; i++) {
            if (buf[i] == 'F' && memcmp(buf + i, k_fw_stamp, FW_STAMP_KEY_LEN) == 0)
                found = fw_parse_stamp(buf + i + FW_STAMP_KEY_LEN);
        }
        if (found) break;
        if (have > KEEP) { memmove(buf, buf + have - KEEP, KEEP); have = KEEP; }
    }
    free(buf);
    return found;
}

static const char *fw_running_slot() {
    const esp_partition_t *run = esp_ota_get_running_partition();
    return run ? run->label : "?";
}

// 記錄某個檔案在這塊板子連續更新失敗的次數（fails = 0 表示清掉紀錄）
static void upd_remember(const uint8_t *sig, uint32_t size, uint8_t fails) {
    Preferences p;
    if (!p.begin("fwupd", false)) return;
    p.putBytes("sig", sig, 32);
    p.putUInt("size", size);
    p.putUChar("fail", fails);
    p.end();
}

// 實際寫入。成功回傳 true；失敗時 err 是原因
static bool upd_write_file(FILE *f, uint32_t size, const char **err) {
    *err = "";
    if (!Update.begin(size, U_FLASH)) {
        *err = Update.errorString();
        return false;
    }
    const size_t CH = 4096;
    uint8_t *buf = (uint8_t *)malloc(CH);
    if (!buf) { Update.abort(); *err = "記憶體不足"; return false; }
    uint32_t done = 0;
    int last_pct = -1;
    bool ok = true;
    fseek(f, 0, SEEK_SET);
    while (done < size) {
        const size_t want = (size - done) < CH ? (size - done) : CH;
        const size_t n = fread(buf, 1, want, f);
        if (n != want) { *err = "讀 SD 卡失敗"; ok = false; break; }
        if (Update.write(buf, n) != n) { *err = Update.errorString(); ok = false; break; }
        done += n;
        const int pct = (int)((uint64_t)done * 100 / size);
        if (pct != last_pct) {
            upd_progress(pct);
            if (pct / 10 != last_pct / 10) Serial.printf("[更新] %d%%\n", pct);
            last_pct = pct;
        }
    }
    free(buf);
    if (!ok) { Update.abort(); return false; }
    if (!Update.end(true)) {              // 這裡會驗證整個韌體的 SHA-256，通過才切換開機區
        *err = Update.errorString();
        return false;
    }
    return true;
}

// 開機時呼叫（SD 卡已掛載、螢幕已初始化、播放還沒開始）。
// 有更新就不會返回（更新完直接重開機）；沒有更新或更新失敗 → 返回，照常播放。
static void sd_update_check() {
    struct stat st;
    if (stat(SD_UPDATE_PATH, &st) != 0 || !S_ISREG(st.st_mode)) return;
    const uint32_t size = (uint32_t)st.st_size;
    Serial.printf("[更新] SD 卡上有 firmware.bin（%u bytes）；目前韌體 %s（版本 %s，程式區 %s）\n",
                  (unsigned)size, fw_running_id(), fw_running_stamp_text(), fw_running_slot());

    FILE *f = fopen(SD_UPDATE_PATH, "rb");
    if (!f) { Serial.println("[更新] 檔案打不開，略過"); return; }
    uint8_t head[24], sig[32];
    bool readable = size >= SD_UPDATE_MIN_BYTES &&
                    fread(head, 1, sizeof(head), f) == sizeof(head) &&
                    fseek(f, (long)size - 32, SEEK_SET) == 0 &&
                    fread(sig, 1, 32, f) == 32;
    if (!readable) { Serial.println("[更新] 檔案太小或讀不到，略過"); fclose(f); return; }
    const int chip = head[12] | (head[13] << 8);
    if (head[0] != 0xE9 || chip != UPD_CHIP_ID_S3 || head[23] != 1) {
        Serial.printf("[更新] 這不是本板（ESP32-S3）的韌體檔，略過（開頭 0x%02x、晶片代號 %d）\n", head[0], chip);
        fclose(f);
        return;
    }
    char fid[9];
    upd_hex8(fid, sig);

    // 1. 和目前執行的相同 → 不用更新
    uint8_t run_sha[32];
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run && esp_partition_get_sha256(run, run_sha) == ESP_OK && memcmp(run_sha, sig, 32) == 0) {
        Serial.printf("[更新] 卡上的韌體（%s）就是目前執行的版本，不需要更新\n", fid);
        fclose(f);
        return;
    }
    // 2、3. 版本時間：卡上的要比板子上的新才更新
    const uint64_t fstamp = upd_file_stamp(f);
    char ftxt[24];
    fw_stamp_text(fstamp, ftxt, sizeof(ftxt));
    if (!fstamp) {
        Serial.printf("[更新] 卡上的韌體（%s）裡找不到版本時間，不更新（不是本專案的韌體，或版本太舊）\n", fid);
        fclose(f);
        return;
    }
    if (fstamp <= fw_running_stamp()) {
        Serial.printf("[更新] 卡上的韌體（%s，版本 %s）沒有比板子上的（版本 %s）新，不更新\n",
                      fid, ftxt, fw_running_stamp_text());
        fclose(f);
        return;
    }
    // 4. 同一個檔案在這塊板子連續失敗太多次 → 不再嘗試
    uint8_t fails = 0;
    {
        Preferences p;
        uint8_t last[32];
        if (p.begin("fwupd", true)) {
            if (p.getBytes("sig", last, 32) == 32 && p.getUInt("size", 0) == size && memcmp(last, sig, 32) == 0)
                fails = p.getUChar("fail", 0);
            p.end();
        }
    }
    if (fails >= SD_UPDATE_MAX_FAILS) {
        Serial.printf("[更新] 卡上的韌體（%s）已連續失敗 %d 次，不再嘗試。請換一個重新編譯的 firmware.bin\n",
                      fid, (int)fails);
        fclose(f);
        return;
    }

    Serial.printf("[更新] 開始更新：%s（版本 %s）→ %s（版本 %s），請不要拔電\n",
                  fw_running_id(), fw_running_stamp_text(), fid, ftxt);
    display_fill_screen(0x0000);
    upd_text(UPD_TXT_UPDATING, 0xFFFF);
    upd_progress(0);

    const uint32_t t0 = millis();
    const char *err = "";
    const bool ok = upd_write_file(f, size, &err);
    fclose(f);

    if (ok) {
        if (fails) upd_remember(sig, size, 0);   // 清掉之前的失敗紀錄
        Serial.printf("[更新] 完成（%lu ms），重新開機\n", (unsigned long)(millis() - t0));
        upd_text(UPD_TXT_DONE, 0x07E0);
        Serial.flush();
        delay(1500);
        sd_unmount();
        usb_clean_restart();              // 不會返回
    }
    upd_remember(sig, size, (uint8_t)(fails + 1));
    Serial.printf("[更新] 失敗：%s（第 %d 次；原本的韌體沒有被動到，繼續播放）\n", err, (int)fails + 1);
    upd_text(UPD_TXT_FAILED, 0xF800);
    delay(3000);
    display_fill_screen(0x0000);
}
