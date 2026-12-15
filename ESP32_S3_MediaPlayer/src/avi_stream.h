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
//
//   跳轉（快轉 / 倒退 / 拖曳進度條）：播放端設 seek_frame + seek_pending，
//   讀檔 task 第一次跳轉時用檔案裡的索引建一份「第幾幀在檔案哪裡、之前有多少聲音」
//   的對照表（idx1；超過 1GB 的 OpenDML 檔用 indx / ix00），之後直接移過去，
//   丟掉 ring 裡還沒播的聲音，送一個 seeked 訊息告訴播放端新的位置。
// =============================================================================
#pragma once
#include <Arduino.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <esp_heap_caps.h>

#define AVI_BLK       (32 * 1024)     // 對齊讀取區塊（內部 SRAM）
#define AVI_SLOTS     8               // 預讀幀數（也決定聲音能超前多少：8 幀 ≈ 0.3 秒）
#define AVI_SLOT_CAP  (256 * 1024)    // 單幀 JPEG 上限（360×360 通常 15–60KB）
#define AVI_SUPER_MAX 32              // OpenDML 超級索引最多記幾段（每段約 1GB）
#define AVI_IDX_MAX   32768           // 跳轉對照表最多幾筆（幀數更多時每隔幾幀記一筆）

// ── 聲音環形緩衝（單一寫入者 = 讀檔 task，單一讀取者 = I2S task）────────────
struct AudioRing {
    int16_t *buf = nullptr;
    uint32_t cap = 0;              // 容量（int16 樣本數，2 的次方）
    volatile uint32_t w = 0, r = 0;  // 累計寫入 / 讀出的樣本數（自然溢位）
    volatile uint64_t skipped = 0;   // 跳轉時丟掉、沒有播出來的聲音幀數（聲音時鐘要算進去）
    uint32_t used()  const { return w - r; }
    uint32_t space() const { return cap - (w - r); }
};

static inline uint32_t avi_fourcc(const char *s) {
    return (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24);
}
static inline uint32_t avi_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ── 檔案位置（2GB 以上）──────────────────────────────────────────────────────
//   ESP32 的 off_t 是 32 位元有號數：超過 2GB 的位置傳進 lseek 會變成負數，
//   回傳值也是負數，但 FAT 底層用的是 32 位元無號數，實際上移到的位置是對的。
//   所以這裡把位置當成無號數看待，只用 errno 判斷有沒有出錯（FAT32 單檔上限 4GB）。
static bool avi_lseek(int fd, uint64_t pos) {
    if (pos > 0xFFFFFFFFull) return false;
    errno = 0;
    const off_t r = lseek(fd, (off_t)(uint32_t)pos, SEEK_SET);
    if (r == (off_t)-1 && errno) return false;
    return (uint32_t)r == (uint32_t)pos;
}
static uint64_t avi_file_size(int fd) {
    errno = 0;
    const off_t r = lseek(fd, 0, SEEK_END);
    if (r == (off_t)-1 && errno) return 0;
    return (uint64_t)(uint32_t)r;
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
            if (!avi_lseek(fd, aligned)) { blk_len = 0; return false; }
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
    bool     error;   // true = 讀檔錯誤，串流已停止（seeked 時：沒有索引，跳轉失敗）
    uint64_t audio_pos;   // eof / seeked 時：接下來第一個聲音樣本在整條聲音流中的位置（幀）
    bool     seeked;      // true = 跳轉完成（slot = -1，不用還）
    uint32_t frame;       // seeked：接下來第一幀是影片的第幾幀
    uint32_t aud_media;   // seeked：那一幀之前有多少聲音幀（媒體時間）
};

struct AviStream {
    AviBlockReader br;
    uint32_t us_per_frame = 40000;
    int      width = 0, height = 0;
    uint32_t frames_total = 0;          // avih 的總幀數（OpenDML 大檔只算第一段）
    uint32_t frames_all = 0;            // 整部影片的幀數（影像 strh 的長度 / dmlh）；0 = 不知道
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

    // 跳轉
    volatile bool     seek_pending = false;
    volatile uint32_t seek_frame = 0;
    uint64_t vsup[AVI_SUPER_MAX] = {}, asup[AVI_SUPER_MAX] = {};   // OpenDML：影像 / 聲音各段 ix## 的位置
    int      n_vsup = 0, n_asup = 0;
    uint64_t *idx_pos = nullptr;        // 對照表：該幀 chunk 標頭的檔案位置（PSRAM）
    uint32_t *idx_aud = nullptr;        //         該幀之前的聲音幀數
    uint32_t idx_n = 0, idx_cap = 0, idx_step = 1;
    int8_t   idx_state = 0;             // 0 = 還沒建，1 = 可以跳轉，-1 = 建不起來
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
                if (sz >= 36 && avi_rd32(d + 32) > s->frames_all) s->frames_all = avi_rd32(d + 32);
            } else if (type == avi_fourcc("auds") && s->aud_stream < 0) {
                *cur_type = 2;
                s->aud_stream = idx;
            }
        } else if (id == avi_fourcc("strf") && *cur_type == 1 && sz >= 12) {
            s->width  = (int)avi_rd32(d + 4);
            int32_t h = (int32_t)avi_rd32(d + 8);
            s->height = h < 0 ? -h : h;
        } else if (id == avi_fourcc("strf") && *cur_type == 2 && sz >= 16) {
            // WAVEFORMATEX：wFormatTag, nChannels, nSamplesPerSec, nAvgBytesPerSec, nBlockAlign, wBitsPerSample
            s->aud_format   = (uint16_t)(d[0] | (d[1] << 8));
            s->aud_channels = (uint16_t)(d[2] | (d[3] << 8));
            s->aud_rate     = avi_rd32(d + 4);
            s->aud_bits     = (uint16_t)(d[14] | (d[15] << 8));
        } else if (id == avi_fourcc("indx") && (*cur_type == 1 || *cur_type == 2) && sz >= 24 &&
                   d[3] == 0 /* AVI_INDEX_OF_INDEXES */ && (d[0] | (d[1] << 8)) == 4) {
            // OpenDML 超級索引：每筆 16 bytes = ix## 的位置(8) + 大小(4) + 長度(4)
            uint32_t n = avi_rd32(d + 4);
            uint64_t *dst = *cur_type == 1 ? s->vsup : s->asup;
            int &cnt = *cur_type == 1 ? s->n_vsup : s->n_asup;
            for (uint32_t k = 0; k < n && cnt < AVI_SUPER_MAX && 24 + (k + 1) * 16 <= sz; k++) {
                const uint8_t *e = d + 24 + k * 16;
                uint64_t off = (uint64_t)avi_rd32(e) | ((uint64_t)avi_rd32(e + 4) << 32);
                if (off) dst[cnt++] = off;
            }
        } else if (id == avi_fourcc("dmlh") && sz >= 4) {
            if (avi_rd32(d) > s->frames_all) s->frames_all = avi_rd32(d);   // OpenDML：整部的幀數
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
            if (s->stop || s->seek_pending) return false;   // 暫停時 ring 會滿；要跳轉就別再等
            vTaskDelay(pdMS_TO_TICKS(2));
        }
        uint32_t w = s->ring.w;
        for (uint32_t i = 0; i < ns; i++) s->ring.buf[(w + i) & (s->ring.cap - 1)] = tmp[i];
        s->ring.w = w + ns;
        s->aud_frames_in += n / frame_bytes;               // 一段一段算：中途放棄時計數也是對的
        left -= n;
    }
    s->bytes_read += sz;
    if (sz - usable) s->br.skip(sz - usable);
    return true;
}

static inline int avi_chunk_stream(const uint8_t *h) {
    if (h[0] < '0' || h[0] > '9' || h[1] < '0' || h[1] > '9') return -1;
    return (h[0] - '0') * 10 + (h[1] - '0');
}

// 讀下一幀 JPEG 到 dst（途中遇到的聲音區塊放進 ring）
//   回傳 >0 = bytes，0 = 檔尾，-1 = 錯誤，-2 = 要跳轉了（讀到一半放棄）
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
        if (id == avi_fourcc("LIST") || id == avi_fourcc("RIFF")) {
            // 'rec ' 群組 / 下一段 movi：直接往裡面讀
            // （RIFF AVIX：跳轉後 movi_end 設成檔尾，讀到下一段 OpenDML 延伸段時從這裡進去）
            if (!s->br.read(h + 8, 4)) return 0;
            continue;
        }
        // ##wb = 聲音
        if (s->has_audio && h[2] == 'w' && h[3] == 'b' && avi_chunk_stream(h) == s->aud_stream) {
            if (!avi_push_audio(s, sz)) return s->stop ? 0 : s->seek_pending ? -2 : -1;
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

// ── 跳轉對照表 ──────────────────────────────────────────────────────────────
static inline uint64_t avi_rd64(const uint8_t *p) { return (uint64_t)avi_rd32(p) | ((uint64_t)avi_rd32(p + 4) << 32); }

static bool avi_idx_add(AviStream *s, uint32_t frame, uint64_t pos, uint64_t aud) {
    if (frame % s->idx_step) return true;
    if (s->idx_n >= s->idx_cap) {
        uint32_t nc = s->idx_cap ? s->idx_cap * 2 : 1024;
        uint64_t *p = (uint64_t *)heap_caps_realloc(s->idx_pos, (size_t)nc * 8, MALLOC_CAP_SPIRAM);
        if (!p) return false;
        s->idx_pos = p;
        uint32_t *a = (uint32_t *)heap_caps_realloc(s->idx_aud, (size_t)nc * 4, MALLOC_CAP_SPIRAM);
        if (!a) return false;
        s->idx_aud = a;
        s->idx_cap = nc;
    }
    s->idx_pos[s->idx_n] = pos;
    s->idx_aud[s->idx_n] = (uint32_t)aud;
    s->idx_n++;
    return true;
}

// 一般 AVI：movi 後面的 idx1（每筆 16 bytes：chunk id、旗標、位置、大小；按檔案順序）
static bool avi_index_idx1(AviStream *s, uint8_t *tmp) {
    uint64_t p = (s->first_movi_end + 1) & ~1ULL;
    uint8_t h[8];
    for (;;) {
        if (p + 8 > s->br.file_size || !s->br.seek(p) || !s->br.read(h, 8)) return false;
        uint32_t id = avi_rd32(h), sz = avi_rd32(h + 4);
        if (id == avi_fourcc("RIFF")) return false;          // 到 OpenDML 延伸段了還沒看到 idx1
        if (id != avi_fourcc("idx1")) { p += 8 + (uint64_t)sz + (sz & 1); continue; }
        const uint32_t fb = s->aud_channels ? 2u * s->aud_channels : 2u;
        uint32_t n = sz / 16, frame = 0, batches = 0;
        uint64_t aud = 0;
        int64_t base = -1;
        while (n) {
            uint32_t k = n > 256 ? 256 : n;
            if (!s->br.read(tmp, k * 16)) return false;
            for (uint32_t i = 0; i < k; i++) {
                const uint8_t *e = tmp + i * 16;
                uint32_t off = avi_rd32(e + 8), size = avi_rd32(e + 12);
                // 位置通常是相對 'movi' 四個字的位置；少數程式寫的是檔案絕對位置
                if (base < 0) base = off < s->first_movi ? (int64_t)s->first_movi - 4 : 0;
                int stn = avi_chunk_stream(e);
                if (e[2] == 'd' && (e[3] == 'c' || e[3] == 'b') && stn == s->vid_stream && size > 0) {
                    if (!avi_idx_add(s, frame, (uint64_t)base + off, aud)) return false;
                    frame++;
                } else if (e[2] == 'w' && e[3] == 'b' && stn == s->aud_stream) {
                    aud += size / fb;
                }
            }
            n -= k;
            if ((++batches & 63) == 0) vTaskDelay(1);
        }
        return frame > 0;
    }
}

// OpenDML ix##：標頭 32 bytes（含 chunk 標頭），之後每筆 8 bytes = 相對 base 的資料位置 + 大小
static bool avi_read_ix(AviStream *s, uint64_t pos, uint64_t &base, uint32_t &n) {
    uint8_t h[32];
    if (!s->br.seek(pos) || !s->br.read(h, 32)) return false;
    if (h[11] != 1 /* AVI_INDEX_OF_CHUNKS */ || (h[8] | (h[9] << 8)) != 2) return false;
    n    = avi_rd32(h + 12);
    base = avi_rd64(h + 20);
    return true;
}

// 超過 1GB 的 OpenDML 檔：影像、聲音各自有索引，按檔案位置合併算出每幀之前的聲音
static bool avi_index_odml(AviStream *s, uint8_t *tmp) {
    const uint32_t fb = s->aud_channels ? 2u * s->aud_channels : 2u;
    uint8_t *aent = nullptr;                  // 目前這一段聲音索引（整段讀進 PSRAM）
    uint32_t acap = 0, an = 0, ai = 0;
    uint64_t abase = 0;
    int aseg = 0;
    auto a_load = [&]() -> bool {             // 載入下一段聲音索引；沒有了回傳 false
        while (ai >= an) {
            if (!s->has_audio || aseg >= s->n_asup) return false;
            uint32_t n;
            if (!avi_read_ix(s, s->asup[aseg++], abase, n)) return false;
            if (n * 8 > acap) {
                uint8_t *p = (uint8_t *)heap_caps_realloc(aent, (size_t)n * 8, MALLOC_CAP_SPIRAM);
                if (!p) return false;
                aent = p; acap = n * 8;
            }
            if (n && !s->br.read(aent, n * 8)) return false;
            an = n; ai = 0;
        }
        return true;
    };
    bool a_more = a_load();
    uint64_t aud = 0;
    uint32_t frame = 0, batches = 0;
    bool ok = true;
    for (int v = 0; v < s->n_vsup && ok; v++) {
        uint64_t vbase; uint32_t vn;
        if (!avi_read_ix(s, s->vsup[v], vbase, vn)) { ok = false; break; }
        uint64_t vcur = s->vsup[v] + 32;
        while (vn && ok) {
            uint32_t k = vn > 512 ? 512 : vn;
            if (!s->br.seek(vcur) || !s->br.read(tmp, k * 8)) { ok = false; break; }   // 每批重新定位：中間可能去讀了聲音索引
            vcur += k * 8; vn -= k;
            for (uint32_t i = 0; i < k; i++) {
                uint32_t off = avi_rd32(tmp + i * 8), size = avi_rd32(tmp + i * 8 + 4) & 0x7FFFFFFF;
                if (!size) continue;
                uint64_t vpos = vbase + off - 8;   // 索引指向資料，往前 8 bytes 是 chunk 標頭
                while (a_more) {
                    const uint8_t *e = aent + ai * 8;
                    if (abase + avi_rd32(e) - 8 >= vpos) break;
                    aud += (avi_rd32(e + 4) & 0x7FFFFFFF) / fb;
                    if (++ai >= an) a_more = a_load();
                }
                if (!avi_idx_add(s, frame, vpos, aud)) { ok = false; break; }
                frame++;
            }
            if ((++batches & 63) == 0) vTaskDelay(1);
        }
    }
    heap_caps_free(aent);
    return ok && frame > 0;
}

static void avi_build_index(AviStream *s) {
    uint32_t t0 = millis();
    uint8_t *tmp = (uint8_t *)malloc(4096);
    const uint32_t fa = s->frames_all ? s->frames_all : s->frames_total;
    s->idx_step = fa > AVI_IDX_MAX ? (fa + AVI_IDX_MAX - 1) / AVI_IDX_MAX : 1;
    bool ok = false;
    const char *how = "沒有索引";
    if (tmp && s->n_vsup > 0) { ok = avi_index_odml(s, tmp); how = "OpenDML 索引"; }
    if (tmp && !ok) { s->idx_n = 0; ok = avi_index_idx1(s, tmp); how = ok ? "idx1 索引" : "沒有可用的索引"; }
    free(tmp);
    s->idx_state = ok ? 1 : -1;
    Serial.printf("[AVI] 跳轉對照表：%s，%u 筆（每 %u 幀一筆），花了 %lu ms\n",
                  how, (unsigned)s->idx_n, (unsigned)s->idx_step, (unsigned long)(millis() - t0));
}

// 讀檔 task 執行跳轉：移到目標幀、丟掉還沒播的聲音、通知播放端
//   （播放端已先讓聲音停下來，ring 只有這裡在動）
static bool avi_do_seek(AviStream *s) {
    AviMsg m = {};
    m.slot = -1;
    m.seeked = true;
    if (s->idx_state == 0) avi_build_index(s);
    bool ok = false;
    if (s->idx_state > 0 && s->idx_n) {
        uint32_t k = s->seek_frame / s->idx_step;
        if (k >= s->idx_n) k = s->idx_n - 1;
        if (s->br.seek(s->idx_pos[k])) {
            s->movi_end = s->br.file_size;   // 可能跳到後面的 OpenDML 延伸段：讀到 RIFF / LIST 會自己進去
            uint32_t left = s->ring.used();
            s->ring.skipped += left / (s->aud_channels ? s->aud_channels : 1);
            s->ring.r = s->ring.w;
            m.frame = k * s->idx_step;
            m.aud_media = s->idx_aud[k];
            m.audio_pos = s->aud_frames_in;
            ok = true;
        }
    }
    m.error = !ok;
    s->seek_pending = false;
    xQueueSend(s->full_q, &m, portMAX_DELAY);
    return ok;
}

static void avi_reader_task(void *arg) {
    AviStream *s = (AviStream *)arg;
    bool failed = false;
    while (!s->stop) {
        if (s->seek_pending) {
            if (avi_do_seek(s)) failed = false;
            continue;
        }
        int si;
        if (xQueueReceive(s->free_q, &si, pdMS_TO_TICKS(50)) != pdTRUE) continue;
        if (failed) { xQueueSend(s->free_q, &si, 0); vTaskDelay(pdMS_TO_TICKS(50)); continue; }
        AviMsg m = {};
        m.slot = si;
        int32_t r = avi_next_frame(s, s->slot[si], AVI_SLOT_CAP);
        if (r == -2) { xQueueSend(s->free_q, &si, 0); continue; }   // 要跳轉：這一幀不要了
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
    s->br.file_size = avi_file_size(s->br.fd);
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
    heap_caps_free(s->idx_pos);
    heap_caps_free(s->idx_aud);
    if (s->free_q) vQueueDelete(s->free_q);
    if (s->full_q) vQueueDelete(s->full_q);
    if (s->done) vSemaphoreDelete(s->done);
    delete s;
}
