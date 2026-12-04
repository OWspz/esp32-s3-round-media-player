// =============================================================================
// sd_manager.h — SD 卡初始化 + 檔案列舉
// SD CS 腳位透過 TCA9554 EXIO3 控制。
// 策略：啟動時將 EXIO3 拉低（永久選擇），並使用 GPIO8 作為虛擬 CS 傳給
//       SD 函式庫（SD SPI 匯流排為專屬匯流排，無其他裝置共用）。
// =============================================================================
#pragma once
#include <SPI.h>
#include <SD.h>
#include "hal_config.h"

// SD 專屬 SPI 物件（使用 HSPI）
static SPIClass g_sd_spi(HSPI);

// 支援的副檔名清單
static const char *MUSIC_EXTS[]  = {".mp3", ".wav", ".aac", ".flac", nullptr};
static const char *IMAGE_EXTS[]  = {".jpg", ".jpeg", ".bmp", ".png",  nullptr};
static const char *VIDEO_EXTS[]  = {".mjpeg", ".avi", nullptr};

// 檔案清單容器
#define MAX_FILES 64
struct FileList {
    char  paths[MAX_FILES][64];
    int   count = 0;

    void clear() { count = 0; }
    bool add(const char *path) {
        if (count >= MAX_FILES) return false;
        strlcpy(paths[count++], path, sizeof(paths[0]));
        return true;
    }
};

FileList g_music_files;
FileList g_image_files;
FileList g_video_files;

// =============================================================================
// 輔助：檢查副檔名是否符合
// =============================================================================
static bool ext_match(const char *filename, const char **exts) {
    const char *dot = strrchr(filename, '.');
    if (!dot) return false;
    char lower[8];
    int  i = 0;
    for (const char *p = dot; *p && i < 7; p++, i++) {
        lower[i] = tolower((unsigned char)*p);
    }
    lower[i] = '\0';
    for (int j = 0; exts[j]; j++) {
        if (strcmp(lower, exts[j]) == 0) return true;
    }
    return false;
}

// =============================================================================
// 遞迴掃描目錄並依副檔名分類
// =============================================================================
static void scan_dir(const char *dirPath, int depth = 0) {
    if (depth > 3) return;   // 防止過深遞迴
    File dir = SD.open(dirPath);
    if (!dir || !dir.isDirectory()) return;

    while (true) {
        File entry = dir.openNextFile();
        if (!entry) break;

        char fullPath[128];
        if (strcmp(dirPath, "/") == 0) {
            snprintf(fullPath, sizeof(fullPath), "/%s", entry.name());
        } else {
            snprintf(fullPath, sizeof(fullPath), "%s/%s", dirPath, entry.name());
        }

        if (entry.isDirectory()) {
            scan_dir(fullPath, depth + 1);
        } else {
            if (ext_match(entry.name(), MUSIC_EXTS))  g_music_files.add(fullPath);
            if (ext_match(entry.name(), IMAGE_EXTS))  g_image_files.add(fullPath);
            if (ext_match(entry.name(), VIDEO_EXTS))  g_video_files.add(fullPath);
        }
        entry.close();
    }
    dir.close();
}

// =============================================================================
// 初始化 SD 卡
// 回傳 true = 成功；false = 失敗
// =============================================================================
bool sd_init() {
    extern TCA9554Driver ioExpander;

    // 1. 設定虛擬 CS 腳（GPIO8）為輸出，預設高電位
    //    SD 函式庫會切換此腳，但因為 SD SPI 匯流排上只有 SD 卡，
    //    實際上不影響通訊。真正的 CS 由下一步設定。
    pinMode(SD_CS_DUMMY, OUTPUT);
    digitalWrite(SD_CS_DUMMY, HIGH);

    // 2. 透過 TCA9554 將 EXIO3（SD CS）永久拉低 = 選擇 SD 卡
    ioExpander.sdCSEnable();
    delay(10);

    // 3. 啟動 HSPI 匯流排
    g_sd_spi.begin(SD_SCLK, SD_MISO, SD_MOSI, SD_CS_DUMMY);

    // 4. 掛載 SD 卡（FAT32 格式）
    if (!SD.begin(SD_CS_DUMMY, g_sd_spi, 20000000UL)) {
        Serial.println("[SD] 掛載失敗！請確認 SD 卡已插入並格式化為 FAT32");
        return false;
    }

    uint64_t total = SD.totalBytes() / (1024 * 1024);
    uint64_t used  = SD.usedBytes()  / (1024 * 1024);
    Serial.printf("[SD] 掛載成功 — 容量 %llu MB / 已用 %llu MB\n", total, used);

    // 5. 掃描媒體檔案
    Serial.println("[SD] 掃描媒體檔案中…");
    g_music_files.clear();
    g_image_files.clear();
    g_video_files.clear();
    scan_dir("/");

    Serial.printf("[SD] 音樂:%d  圖片:%d  影片:%d\n",
                  g_music_files.count, g_image_files.count, g_video_files.count);
    return true;
}

// =============================================================================
// 重新掃描（例如換 SD 卡後）
// =============================================================================
void sd_rescan() {
    g_music_files.clear();
    g_image_files.clear();
    g_video_files.clear();
    scan_dir("/");
}

// 取得純檔名（去掉路徑）
inline const char *sd_basename(const char *path) {
    const char *p = strrchr(path, '/');
    return p ? p + 1 : path;
}
