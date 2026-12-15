// =============================================================================
// audio_out.h — 影片聲音輸出（I2S → PCM5101 DAC → 喇叭）
//
//   從 AudioRing（avi_stream.h 讀檔 task 填入）取 PCM 16-bit，轉成立體聲送 I2S。
//   audio_clock_us() = 目前「喇叭正在播」的媒體時間，影片依它決定何時顯示哪一幀。
//   ring 空了（SD 來不及）就停住時鐘、輸出靜音，畫面會跟著等，不會跑掉。
//
//   腳位：BCLK = GPIO48, LRCK = GPIO38, DIN = GPIO47（PCM5101 不需要 MCLK）
//   音量：板子上有實體音量旋鈕；軟體音量用 AUDIO_GAIN_PCT 調整
// =============================================================================
#pragma once
#include <Arduino.h>
#include "driver/i2s.h"
#include "avi_stream.h"
#include "hal_config.h"

#define AUDIO_I2S_PORT   I2S_NUM_0
#define AUDIO_DMA_COUNT  8
#define AUDIO_DMA_LEN    256            // 每個 DMA 緩衝的幀數 → 總延遲 8×256 幀
#ifndef AUDIO_GAIN_PCT
#define AUDIO_GAIN_PCT   100            // 軟體音量上限 %（音量 100 時的增益；實體旋鈕另外調）
#endif

// 目前音量 0–100（觸控沿右側圓弧滑動調整，見 main.cpp）。
// 實際增益用平方曲線（音量 50 ≈ 1/4 振幅），聽起來的大小變化比較平均。
static volatile int g_volume_pct = 100;

struct AudioOut {
    AudioRing *ring = nullptr;
    int        channels = 1;
    uint32_t   rate = 32000;
    volatile bool go = false;           // 播放端顯示第一幀時才開始出聲；暫停 / 跳轉時設回 false
    volatile bool idle = false;         // true = 已經停在「等 go」的地方，沒在動 ring（跳轉時播放端要等這個）
    volatile bool stop = false;
    volatile uint64_t frames_played = 0;   // 已送進 I2S 的媒體幀數
    SemaphoreHandle_t done = nullptr;
    TaskHandle_t task = nullptr;
};

static void audio_out_task(void *arg) {
    AudioOut *a = (AudioOut *)arg;
    static int16_t st[AUDIO_DMA_LEN * 2];   // 立體聲輸出緩衝

    while (!a->stop) {
        a->idle = false;                    // 先標記「在動」再看 go，播放端看到 idle 才一定是真的停了
        if (!a->go) { a->idle = true; vTaskDelay(pdMS_TO_TICKS(2)); continue; }
        AudioRing *rg = a->ring;
        uint32_t avail_frames = rg->used() / a->channels;
        if (avail_frames == 0) { vTaskDelay(pdMS_TO_TICKS(2)); continue; }   // 等資料（DMA 自動補 0）
        uint32_t n = avail_frames > AUDIO_DMA_LEN ? AUDIO_DMA_LEN : avail_frames;
        uint32_t r = rg->r, mask = rg->cap - 1;
        const int32_t vol  = g_volume_pct;
        const int32_t gain = (int32_t)AUDIO_GAIN_PCT * vol * vol * 256 / (100 * 100 * 100);
        for (uint32_t i = 0; i < n; i++) {
            int32_t L, R;
            if (a->channels == 1) {
                L = R = rg->buf[(r + i) & mask];
            } else {
                L = rg->buf[(r + 2 * i) & mask];
                R = rg->buf[(r + 2 * i + 1) & mask];
            }
            if (gain != 256) {
                L = (L * gain) >> 8; R = (R * gain) >> 8;
                if (L > 32767) L = 32767; else if (L < -32768) L = -32768;
                if (R > 32767) R = 32767; else if (R < -32768) R = -32768;
            }
            st[2 * i] = (int16_t)L;
            st[2 * i + 1] = (int16_t)R;
        }
        rg->r = r + n * a->channels;
        size_t written = 0;
        i2s_write(AUDIO_I2S_PORT, st, n * 4, &written, portMAX_DELAY);
        a->frames_played += n;
    }
    i2s_zero_dma_buffer(AUDIO_I2S_PORT);
    xSemaphoreGive(a->done);
    vTaskDelete(nullptr);
}

// 啟動聲音輸出（尚未出聲，設 a->go = true 才開始）；失敗回傳 nullptr
static AudioOut *audio_out_start(AudioRing *ring, uint32_t rate, int channels,
                                 UBaseType_t prio, BaseType_t core) {
    i2s_config_t cfg = {};
    cfg.mode                 = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
    cfg.sample_rate          = rate;
    cfg.bits_per_sample      = I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format       = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags     = 0;
    cfg.dma_buf_count        = AUDIO_DMA_COUNT;
    cfg.dma_buf_len          = AUDIO_DMA_LEN;
    cfg.use_apll             = false;
    cfg.tx_desc_auto_clear   = true;    // 沒資料時自動送 0（靜音），不會重複播舊聲音
    if (i2s_driver_install(AUDIO_I2S_PORT, &cfg, 0, nullptr) != ESP_OK) {
        Serial.println("[Audio] I2S 初始化失敗");
        return nullptr;
    }
    i2s_pin_config_t pins = {};
    pins.mck_io_num   = I2S_PIN_NO_CHANGE;
    pins.bck_io_num   = I2S_BCLK;
    pins.ws_io_num    = I2S_LRC;
    pins.data_out_num = I2S_DOUT;
    pins.data_in_num  = I2S_PIN_NO_CHANGE;
    i2s_set_pin(AUDIO_I2S_PORT, &pins);
    i2s_zero_dma_buffer(AUDIO_I2S_PORT);

    AudioOut *a = new AudioOut();
    a->ring = ring; a->rate = rate; a->channels = channels;
    a->done = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(audio_out_task, "audio_out", 4096, a, prio, &a->task, core);
    return a;
}

static void audio_out_stop(AudioOut *a) {
    if (!a) return;
    a->stop = true;
    xSemaphoreTake(a->done, portMAX_DELAY);
    i2s_driver_uninstall(AUDIO_I2S_PORT);
    vSemaphoreDelete(a->done);
    delete a;
}

// 喇叭目前正在播的媒體時間（扣掉 DMA 緩衝中尚未播出的部分）
//   跳轉時丟掉的聲音（ring.skipped）也算「播過」，這樣時鐘和 ring 裡的位置一直對得上
static int64_t audio_clock_us(const AudioOut *a) {
    int64_t f = (int64_t)(a->frames_played + a->ring->skipped) - (int64_t)(AUDIO_DMA_COUNT - 1) * AUDIO_DMA_LEN;
    if (f < 0) f = 0;
    return f * 1000000LL / a->rate;
}
