// =============================================================================
// audio_driver.h — 音訊播放（ESP32-audioI2S 函式庫封裝）
// 音訊在獨立的 FreeRTOS Task（核心 1）上執行，避免干擾 UI。
// =============================================================================
#pragma once
#include <Audio.h>
#include <SD.h>
#include "hal_config.h"

// 全域 Audio 物件
static Audio g_audio;

// 播放狀態
static volatile bool  g_audio_playing = false;
static volatile bool  g_audio_paused  = false;
static char           g_current_track[128] = {0};
static int            g_current_index = -1;

// 音量（0–21）
static int g_volume = 12;

// 前向宣告（ui_screens.h 中實作）
void ui_on_track_end();
void ui_update_song_title(const char *name);

// =============================================================================
// ESP32-audioI2S 事件回呼（可選）
// =============================================================================
void audio_info(const char *info) {
    // Serial.printf("[Audio] %s\n", info);
}

void audio_eof_mp3(const char *info) {
    // 歌曲播放完畢
    g_audio_playing = false;
    g_audio_paused  = false;
    // 通知 UI（從 audio task 呼叫，注意 LVGL 非執行緒安全）
    // 在 main task 的 loop() 裡透過 flag 處理
}

// =============================================================================
// 音訊 FreeRTOS Task（固定在核心 1）
// =============================================================================
static void audio_task(void *param) {
    while (true) {
        if (g_audio_playing && !g_audio_paused) {
            g_audio.loop();
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// =============================================================================
// 初始化音訊
// =============================================================================
void audio_init() {
    g_audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
    g_audio.setVolume(g_volume);

    // 在核心 1 建立高優先音訊任務
    xTaskCreatePinnedToCore(audio_task, "AudioTask",
                            8192, nullptr, 2, nullptr, 1);
    Serial.println("[Audio] I2S 初始化完成，音訊任務已啟動（核心 1）");
}

// =============================================================================
// 播放指定路徑的音樂檔案
// =============================================================================
bool audio_play(const char *path, int index = -1) {
    g_audio.stopSong();
    g_audio_playing = false;
    g_audio_paused  = false;

    if (!g_audio.connecttoFS(SD, path)) {
        Serial.printf("[Audio] 無法開啟檔案：%s\n", path);
        return false;
    }

    strlcpy(g_current_track, path, sizeof(g_current_track));
    g_current_index = index;
    g_audio_playing = true;
    g_audio_paused  = false;
    g_audio.setVolume(g_volume);

    Serial.printf("[Audio] 播放：%s\n", path);
    return true;
}

// =============================================================================
// 暫停 / 繼續
// =============================================================================
void audio_pause_resume() {
    if (!g_audio_playing) return;
    g_audio_paused = !g_audio_paused;
    if (!g_audio_paused) {
        // 繼續播放：重新連接（ESP32-audioI2S 不支援真正的 pause，
        // 最簡單的方式是 seek 到上次位置；此處採用靜音方式）
        g_audio.setVolume(g_audio_paused ? 0 : g_volume);
    }
    g_audio.setVolume(g_audio_paused ? 0 : g_volume);
}

// =============================================================================
// 停止
// =============================================================================
void audio_stop() {
    g_audio.stopSong();
    g_audio_playing = false;
    g_audio_paused  = false;
    g_current_track[0] = '\0';
    g_current_index = -1;
}

// =============================================================================
// 音量控制（0–21）
// =============================================================================
void audio_set_volume(int vol) {
    g_volume = constrain(vol, 0, 21);
    g_audio.setVolume(g_volume);
}

int audio_get_volume() { return g_volume; }

// =============================================================================
// 狀態查詢
// =============================================================================
bool audio_is_playing() { return g_audio_playing && !g_audio_paused; }
bool audio_is_paused()  { return g_audio_playing && g_audio_paused; }
bool audio_has_track()  { return g_current_track[0] != '\0'; }

uint32_t audio_duration() { return g_audio.getAudioFileDuration(); }
uint32_t audio_position() { return g_audio.getAudioCurrentTime(); }
