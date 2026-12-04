// =============================================================================
// avi_stream.h — MJPEG AVI 串流讀取（邊讀邊播，檔案大小不受 PSRAM 限制）
//
//   背景 task（Core0）把每一幀 JPEG 預讀到 PSRAM 的 AVI_SLOTS 個 slot，
//   播放端（Core1）從 full 佇列拿 slot 解碼，用完還回 free 佇列。
//
//   讀檔一律以 AVI_BLK 對齊的區塊讀進內部 SRAM（DMA 可直接寫入），
//   再複製到 PSRAM slot。若直接把未對齊的 PSRAM 位址交給 FatFs，
//   SD 驅動會退化成一次讀一個 512B 磁區，速度慢很多。
//
//   支援 ffmpeg 產生的 AVI（含 >1GB 的 OpenDML：RIFF AVIX 延伸段）。
//   播到檔尾會自動從頭再讀，並在每次檔尾送出一個 eof 訊息。
//
//   聲音：支援 PCM 16-bit（單聲道 / 立體聲）音軌。讀到的聲音區塊放進
//   AudioRing（PSRAM 環形緩衝，約 2 秒），由 audio_out.h 的 I2S task 播放。
// =============================================================================
#pragma once
#include <Arduino.h>
#include <fcntl.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <esp_heap_caps.h>

#define AVI_BLK       (32 * 1024)     // 對齊讀取區塊（內部 SRAM）
#define AVI_SLOTS     8               // 預讀幀數（也決定聲音能超前多少：8 幀 ≈ 0.3 秒）
#define AVI_SLOT_CAP  (256 * 1024)    // 單幀 JPEG 上限（360×360 通常 15–60KB）

// ── 聲音環形緩衝（單一寫入者 = 讀檔 task，單一讀取者 = I2S task）────────────
struct AudioRing {
    int16_t *buf = nullptr;
    uint32_t cap = 0;              // 容量（int16 樣本數，2 的次方）
    volatile uint32_t w = 0, r = 0;  // 累計寫入 / 讀出的樣本數（自然溢位）
    uint32_t used()  const { return w - r; }
    uint32_t space() const { return cap - (w - r); }
};

static inline uint32_t avi_fourcc(const char *s) {
    return (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24);
}
static inline uint32_t avi_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ── 以對齊區塊為單位的循序讀取器 ────────────────────────────────────────────
struct AviBlockReader {
    int      fd      = -1;
    uint8_t *blk     = nullptr;   // 內部 SRAM，AVI_BLK bytes
    uint32_t blk_len = 0;         // 區塊內有效 bytes
    uint32_t blk_pos = 0;         // 目前讀取位置（區塊內）
    uint64_t blk_off = 0;         // blk[0] 的檔案位移
    uint64_t file_size = 0;

    uint64_t tell() const { return blk_off + blk_pos; }

    bool fill(uint64_t pos) {
        uint64_t aligned = pos & ~(uint64_t)(AVI_BLK - 1);
        if (aligned != blk_off + blk_len || blk_len == 0) {
            if (lseek(fd, (off_t)aligned, SEEK_SET) < 0) { blk_len = 0; return false; }
        }
        int n = ::read(fd, blk, AVI_BLK);
        blk_off = aligned;
        blk_len = n > 0 ? (uint32_t)n : 0;
        blk_pos = (uint32_t)(pos - aligned);
        return blk_pos < blk_len;
    }
    bool seek(uint64_t pos) {
        if (pos >= blk_off && pos < blk_off + blk_len) { blk_pos = (uint32_t)(pos - blk_off); return true; }
        return fill(pos);
    }
    bool read(void *dst, uint32_t n) {
        uint8_t *d = (uint8_t *)dst;
        while (n) {
            if (blk_pos >= blk_len && !fill(tell())) return false;
            uint32_t c = blk_len - blk_pos;
            if (c > n) c = n;
            memcpy(d, blk + blk_pos, c);
            blk_pos += c; d += c; n -= c;
        }
        return true;
    }
    bool skip(uint64_t n) { return seek(tell() + n); }
};

// 播放端收到的訊息
struct AviMsg {
    int      slot;    // slot 索引（eof 訊息也帶一個 slot，用完一樣要還）
    uint32_t size;    // JPEG bytes
    bool     eof;     // true = 讀到檔尾（之後會從頭繼續）
    bool     error;   // true = 讀檔錯誤，串流已停止
    uint64_t audio_pos;   // eof 時：下一輪第一個聲音樣本在整條聲音流中的位置（幀）
};

struct AviStream {
    AviBlockReader br;
    uint32_t us_per_frame = 40000;
    int      width = 0, height = 0;
    uint32_t frames_total = 0;          // avih 的總幀數（僅供顯示）
    uint64_t first_movi = 0, first_movi_end = 0;
    uint64_t movi_end = 0;              // 目前 movi 段的結尾

    uint8_t *slot[AVI_SLOTS] = {};
    QueueHandle_t free_q = nullptr, full_q = nullptr;
    SemaphoreHandle_t done = nullptr;
    TaskHandle_t task = nullptr;
    volatile bool stop = false;
    volatile uint32_t bytes_read = 0;   // 統計用

    // 聲音
    int      n_streams = 0;
    int      vid_stream = -1, aud_stream = -1;
    uint16_t aud_format = 0, aud_channels = 0, aud_bits = 0;
    uint32_t aud_rate = 0;
    bool     has_audio = false;         // 有可播放的 PCM 16-bit 音軌
    AudioRing ring;
    volatile uint64_t aud_frames_in = 0;   // 已放進 ring 的聲音幀數（每聲道一個樣本 = 1 幀）
};

// ── 解析 hdrl：avih（幀間隔/總幀數）、strh vids（rate/scale）、strf（寬高）──
// cur_type：目前 strl 的類型（0 = 其他，1 = 影像，2 = 聲音），strf 依它解讀
static void avi_walk_hdrl(AviStream *s, const uint8_t *p, uint32_t len, int *cur_type) {
    uint32_t i = 0;
    while (i + 8 <= len) {
        uint32_t id = avi_rd32(p + i), sz = avi_rd32(p + i + 4);
        const uint8_t *d = p + i + 8;
        if (i + 8 + sz > len) sz = len - i - 8;
        if (id == avi_fourcc("LIST") && sz >= 4) {
            avi_walk_hdrl(s, d + 4, sz - 4, cur_type);
        } else if (id == avi_fourcc("avih") && sz >= 24) {
            uint32_t us = avi_rd32(d);
            if (us > 0) s->us_per_frame = us;
            s->frames_total = avi_rd32(d + 16);
        } else if (id == avi_fourcc("strh") && sz >= 28) {
            int idx = s->n_streams++;
            uint32_t type = avi_rd32(d);
            *cur_type = 0;
            if (type == avi_fourcc("vids") && s->vid_stream < 0) {
                *cur_type = 1;
                s->vid_stream = idx;
                uint32_t scale = avi_rd32(d + 20), rate = avi_rd32(d + 24);
                if (scale && rate) s->us_per_frame = (uint32_t)((uint64_t)scale * 1000000ULL / rate);
            } else if (type == avi_fourcc("auds") && s->aud_stream < 0) {
                *cur_type = 2;
                s->aud_stream = idx;
            }
        } else if (id == avi_fourcc("strf") && *cur_type == 1 && sz >= 12) {
            s->width  = (int)avi_rd32(d + 4);
            int32_t h = (int32_t)avi_rd32(d + 8);
            s->height = h < 0 ? -h : h;
            *cur_type = 0;
        } else if (id == avi_fourcc("strf") && *cur_type == 2 && sz >= 16) {
            // WAVEFORMATEX：wFormatTag, nChannels, nSamplesPerSec, nAvgBytesPerSec, nBlockAlign, wBitsPerSample
            s->aud_format   = (uint16_t)(d[0] | (d[1] << 8));
            s->aud_channels = (uint16_t)(d[2] | (d[3] << 8));
            s->aud_rate     = avi_rd32(d + 4);
            s->aud_bits     = (uint16_t)(d[14] | (d[15] << 8));
            *cur_type = 0;
        }
        i += 8 + sz + (sz & 1);
    }
}

// 從目前位置往後找下一個 LIST movi（跨 RIFF AVIX 延伸段）；找到回傳 true
static bool avi_find_movi(AviStream *s) {
    uint8_t h[12];
    for (;;) {
        if (!s->br.read(h, 8)) return false;
        uint32_t id = avi_rd32(h), sz = avi_rd32(h + 4);
        if (id == avi_fourcc("RIFF")) {               // AVIX 延伸段：進去找
            if (!s->br.read(h + 8, 4)) return false;
            continue;
        }
        if (id == avi_fourcc("LIST")) {
            if (!s->br.read(h + 8, 4)) return false;
            if (avi_rd32(h + 8) == avi_fourcc("movi")) {
                s->movi_end = s->br.tell() + sz - 4;
                return true;
            }
            if (!s->br.skip((uint64_t)sz - 4 + (sz & 1))) return false;
            continue;
        }
        if (!s->br.skip((uint64_t)sz + (sz & 1))) return false;
    }
}

// 把一個聲音區塊（PCM 16-bit）搬進 ring；ring 滿了就等 I2S task 消化
static bool avi_push_audio(AviStream *s, uint32_t sz) {
    static int16_t tmp[1024];
    const uint32_t frame_bytes = 2u * s->aud_channels;
    uint32_t usable = sz - (sz % frame_bytes);
    uint32_t left = usable;
    while (left) {
        uint32_t n = left > sizeof(tmp) ? sizeof(tmp) : left;
        if (!s->br.read(tmp, n)) return false;
        uint32_t ns = n / 2;
        while (s->ring.space() < ns) {
            if (s->stop) return false;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
        uint32_t w = s->ring.w;
        for (uint32_t i = 0; i < ns; i++) s->ring.buf[(w + i) & (s->ring.cap - 1)] = tmp[i];
        s->ring.w = w + ns;
        left -= n;
    }
    s->aud_frames_in += usable / frame_bytes;
    s->bytes_read += sz;
    if (sz - usable) s->br.skip(sz - usable);
    return true;
}

static inline int avi_chunk_stream(const uint8_t *h) {
    if (h[0] < '0' || h[0] > '9' || h[1] < '0' || h[1] > '9') return -1;
    return (h[0] - '0') * 10 + (h[1] - '0');
}

// 讀下一幀 JPEG 到 dst（途中遇到的聲音區塊放進 ring）；回傳 >0 = bytes，0 = 檔尾，<0 = 錯誤
static int32_t avi_next_frame(AviStream *s, uint8_t *dst, uint32_t cap) {
    uint8_t h[12];
    for (;;) {
        if (s->br.tell() + 8 > s->movi_end) {
            if (!s->br.seek(s->movi_end)) return 0;
            if (!avi_find_movi(s)) return 0;          // 沒有下一段 → 檔尾
            continue;
        }
        if (!s->br.read(h, 8)) return 0;
        uint32_t id = avi_rd32(h), sz = avi_rd32(h + 4);
        if (id == avi_fourcc("LIST")) {               // 'rec ' 群組：直接往裡面讀
            if (!s->br.read(h + 8, 4)) return 0;
            continue;
        }
        // ##wb = 聲音
        if (s->has_audio && h[2] == 'w' && h[3] == 'b' && avi_chunk_stream(h) == s->aud_stream) {
            if (!avi_push_audio(s, sz)) return s->stop ? 0 : -1;
            if (sz & 1) s->br.skip(1);
            continue;
        }
        // ##dc / ##db = 影像幀
        if ((h[2] == 'd' && (h[3] == 'c' || h[3] == 'b')) && sz > 0) {
            if (sz > cap) {                           // 太大：跳過這幀
                if (!s->br.skip((uint64_t)sz + (sz & 1))) return 0;
                continue;
            }
            if (!s->br.read(dst, sz)) return -1;
            if (sz & 1) s->br.skip(1);
            s->bytes_read += sz;
            return (int32_t)sz;
        }
        if (!s->br.skip((uint64_t)sz + (sz & 1))) return 0;   // idx1 / ix00 / JUNK / 音訊…
    }
}

static void avi_rewind(AviStream *s) {
    s->br.seek(s->first_movi);
    s->movi_end = s->first_movi_end;
}

static void avi_reader_task(void *arg) {
    AviStream *s = (AviStream *)arg;
    bool failed = false;
    while (!s->stop) {
        int si;
        if (xQueueReceive(s->free_q, &si, pdMS_TO_TICKS(50)) != pdTRUE) continue;
        if (failed) { xQueueSend(s->free_q, &si, 0); vTaskDelay(pdMS_TO_TICKS(50)); continue; }
        AviMsg m = { si, 0, false, false, 0 };
        int32_t r = avi_next_frame(s, s->slot[si], AVI_SLOT_CAP);
        if (r > 0) {
            m.size = (uint32_t)r;
        } else if (r == 0) {
            m.eof = true;
            m.audio_pos = s->aud_frames_in;   // 下一輪的聲音從這個位置開始
            avi_rewind(s);
        } else {
            m.eof = m.error = true;
            failed = true;
        }
        xQueueSend(s->full_q, &m, portMAX_DELAY);    // 深度 ≥ slot 數，不會卡住
    }
    xSemaphoreGive(s->done);
    vTaskDelete(nullptr);
}

static void avi_close(AviStream *s);

// 開檔 + 解析標頭 + 啟動預讀 task；失敗回傳 nullptr
static AviStream *avi_open(const char *posix_path, UBaseType_t prio, BaseType_t core) {
    AviStream *s = new AviStream();
    s->br.blk = (uint8_t *)heap_caps_aligned_alloc(4, AVI_BLK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s->br.fd  = ::open(posix_path, O_RDONLY);
    if (!s->br.blk || s->br.fd < 0) {
        Serial.printf("[AVI] 無法開啟 %s（fd=%d, blk=%p）\n", posix_path, s->br.fd, s->br.blk);
        avi_close(s); return nullptr;
    }
    s->br.file_size = (uint64_t)lseek(s->br.fd, 0, SEEK_END);
    s->br.fill(0);

    uint8_t h[12];
    if (!s->br.read(h, 12) || avi_rd32(h) != avi_fourcc("RIFF") || avi_rd32(h + 8) != avi_fourcc("AVI ")) {
        Serial.println("[AVI] 不是 AVI 檔");
        avi_close(s); return nullptr;
    }
    // 頂層：找 hdrl 與第一個 movi
    for (;;) {
        if (!s->br.read(h, 8)) { Serial.println("[AVI] 找不到影像資料 (movi)"); avi_close(s); return nullptr; }
        uint32_t id = avi_rd32(h), sz = avi_rd32(h + 4);
        if (id == avi_fourcc("LIST")) {
            if (!s->br.read(h + 8, 4)) { avi_close(s); return nullptr; }
            uint32_t type = avi_rd32(h + 8);
            if (type == avi_fourcc("movi")) {
                s->first_movi     = s->br.tell();
                s->first_movi_end = s->br.tell() + sz - 4;
                s->movi_end       = s->first_movi_end;
                break;
            }
            if (type == avi_fourcc("hdrl") && sz > 4 && sz < 64 * 1024) {
                uint8_t *hb = (uint8_t *)malloc(sz - 4);
                if (hb && s->br.read(hb, sz - 4)) {
                    int cur_type = 0;
                    avi_walk_hdrl(s, hb, sz - 4, &cur_type);
                }
                free(hb);
                if (sz & 1) s->br.skip(1);
                continue;
            }
            s->br.skip((uint64_t)sz - 4 + (sz & 1));
            continue;
        }
        s->br.skip((uint64_t)sz + (sz & 1));
    }

    // 聲音：只支援 PCM 16-bit 單聲道 / 立體聲
    if (s->aud_stream >= 0) {
        if (s->aud_format == 1 && s->aud_bits == 16 && (s->aud_channels == 1 || s->aud_channels == 2)
            && s->aud_rate >= 8000 && s->aud_rate <= 48000) {
            uint32_t need = s->aud_rate * s->aud_channels * 2;   // 約 2 秒
            uint32_t cap = 1;
            while (cap < need) cap <<= 1;
            s->ring.buf = (int16_t *)ps_malloc(cap * sizeof(int16_t));
            if (s->ring.buf) { s->ring.cap = cap; s->has_audio = true; }
        } else {
            Serial.printf("[AVI] 不支援的聲音格式（tag=%u, %u-bit, %u ch, %u Hz），只播影像\n",
                          s->aud_format, s->aud_bits, s->aud_channels, (unsigned)s->aud_rate);
        }
    }

    for (int i = 0; i < AVI_SLOTS; i++) {
        s->slot[i] = (uint8_t *)ps_malloc(AVI_SLOT_CAP);
        if (!s->slot[i]) { Serial.println("[AVI] PSRAM 不足"); avi_close(s); return nullptr; }
    }
    s->free_q = xQueueCreate(AVI_SLOTS, sizeof(int));
    s->full_q = xQueueCreate(AVI_SLOTS + 1, sizeof(AviMsg));
    s->done   = xSemaphoreCreateBinary();
    for (int i = 0; i < AVI_SLOTS; i++) xQueueSend(s->free_q, &i, 0);
    xTaskCreatePinnedToCore(avi_reader_task, "avi_read", 4096, s, prio, &s->task, core);
    return s;
}

// 停止 task、關檔、釋放記憶體
static void avi_close(AviStream *s) {
    if (!s) return;
    if (s->task) {
        s->stop = true;
        xSemaphoreTake(s->done, portMAX_DELAY);
        s->task = nullptr;
    }
    if (s->br.fd >= 0) ::close(s->br.fd);
    if (s->br.blk) heap_caps_free(s->br.blk);
    for (int i = 0; i < AVI_SLOTS; i++) free(s->slot[i]);
    free(s->ring.buf);
    if (s->free_q) vQueueDelete(s->free_q);
    if (s->full_q) vQueueDelete(s->full_q);
    if (s->done) vSemaphoreDelete(s->done);
    delete s;
}
