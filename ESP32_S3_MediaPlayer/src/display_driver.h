// =============================================================================
// display_driver.h — ST77916 QSPI 顯示器驅動（使用 ESP-IDF SPI Master API）
//
// ST77916 QSPI 協定：
//   單線寫入 (指令+參數, 同一 transaction)：[0x02][0x00][reg][0x00][data...]
//   四線寫入 (像素資料)：[0x32][0x00][0x2C][0x00][pixels in quad IO]
//
// 重要：指令與所有參數必須在同一 SPI transaction 中傳送，
//        不能分開成多次 transaction（否則位址欄位會錯誤）。
// =============================================================================
#pragma once
#include <Arduino.h>
#include <driver/spi_master.h>
#include <string.h>
#include <math.h>
#include "hal_config.h"

// ── 使用 SPI2_HOST（FSPI）；SD 卡用 SPI3_HOST（HSPI），不衝突 ──────────
#define LCD_SPI_HOST  SPI2_HOST

// ── 顏色常數 ────────────────────────────────────────────────────────────
// 螢幕緩衝裡的像素是「高位元組在前」(big-endian)；一般 RGB565 常數要先轉換
#define RGB565_BE(c)  ((uint16_t)((((c) >> 8) & 0xFF) | (((c) & 0xFF) << 8)))

#define TFT_BLACK   0x0000
#define TFT_WHITE   0xFFFF

// ── 全域 SPI 裝置控制代碼 ─────────────────────────────────────────────
static spi_device_handle_t g_lcd_spi = nullptr;

// =============================================================================
// 底層 SPI 傳輸：一次 transaction 傳送指令 + 所有參數
// 格式：[0x02][0x00][cmd][0x00][param0][param1]...
// param_len == 0 時僅送指令（不含資料相位）
// =============================================================================
static void IRAM_ATTR lcd_write_cmd(uint8_t cmd,
                                    const uint8_t *params, size_t param_len) {
    spi_transaction_ext_t t = {};
    t.base.flags     = SPI_TRANS_VARIABLE_CMD | SPI_TRANS_VARIABLE_ADDR;
    t.command_bits   = 8;
    t.address_bits   = 24;
    t.base.cmd       = 0x02;
    t.base.addr      = (uint32_t)cmd << 8;   // [0x00][cmd][0x00]
    if (params && param_len > 0) {
        t.base.length    = param_len * 8;
        t.base.tx_buffer = params;
    }
    spi_device_polling_transmit(g_lcd_spi, (spi_transaction_t *)&t);
}

// 設定繪製視窗（CASET 0x2A + RASET 0x2B），各含 4 byte 參數
static void IRAM_ATTR lcd_set_window(uint16_t x1, uint16_t y1,
                                     uint16_t x2, uint16_t y2) {
    uint8_t ca[4] = { (uint8_t)(x1 >> 8), (uint8_t)x1,
                      (uint8_t)(x2 >> 8), (uint8_t)x2 };
    uint8_t ra[4] = { (uint8_t)(y1 >> 8), (uint8_t)y1,
                      (uint8_t)(y2 >> 8), (uint8_t)y2 };
    lcd_write_cmd(0x2A, ca, 4);
    lcd_write_cmd(0x2B, ra, 4);
}

// 四線模式發送像素資料（RAMWR 0x2C，quad IO）
// 每批最多 32768 像素（= 65536 bytes），符合 SPI bus max_transfer_sz
static void IRAM_ATTR lcd_pixels_qspi(const uint16_t *pixels, uint32_t count) {
    if (!pixels || count == 0) return;
    const uint32_t BATCH = 32768;
    while (count > 0) {
        uint32_t batch = (count > BATCH) ? BATCH : count;
        spi_transaction_ext_t t = {};
        t.base.flags     = SPI_TRANS_VARIABLE_CMD | SPI_TRANS_VARIABLE_ADDR
                           | SPI_TRANS_MODE_QIO;
        t.command_bits   = 8;
        t.address_bits   = 24;
        t.base.cmd       = 0x32;        // quad-write 前綴
        t.base.addr      = 0x002C00;    // RAMWR (0x2C) 在 addr[15:8]
        t.base.length    = batch * 16;  // bits
        t.base.tx_buffer = pixels;
        spi_device_polling_transmit(g_lcd_spi, (spi_transaction_t *)&t);
        pixels += batch;
        count  -= batch;
    }
}

// =============================================================================
// 公用繪圖輔助函式（供 ui_screens.h 使用）
// =============================================================================
void display_fill_screen(uint16_t color) {
    // ST77916 每次 RAMWR (0x2C) 都會將寫入位置重置到視窗原點。
    // ESP32-S3 SPI 硬體 SPI_MS_DLEN 上限 = 2^18 bits = 262144 bits = 16384 pixels。
    // 只在切換畫面時呼叫，速度不重要 → 用小緩衝（8 列 ≈ 5.6KB）把內部 SRAM 留給 GIF Turbo 解碼
    const int ROWS = 8;
    static uint16_t fill_buf[SCREEN_WIDTH * ROWS];
    uint32_t n = (uint32_t)SCREEN_WIDTH * ROWS;
    const uint16_t c = RGB565_BE(color);   // 參數是一般 RGB565（例如 0x07E0 = 綠）
    for (uint32_t i = 0; i < n; i++) fill_buf[i] = c;
    for (int y = 0; y < SCREEN_HEIGHT; y += ROWS) {
        int h = ((y + ROWS) > SCREEN_HEIGHT) ? (SCREEN_HEIGHT - y) : ROWS;
        lcd_set_window(0, (uint16_t)y, SCREEN_WIDTH - 1, (uint16_t)(y + h - 1));
        lcd_pixels_qspi(fill_buf, (uint32_t)SCREEN_WIDTH * h);
    }
}

void display_push_image(int32_t x, int32_t y, int32_t w, int32_t h,
                        const uint16_t *pixels) {
    if (w <= 0 || h <= 0 || !pixels) return;
    lcd_set_window((uint16_t)x, (uint16_t)y,
                   (uint16_t)(x + w - 1), (uint16_t)(y + h - 1));
    lcd_pixels_qspi(pixels, (uint32_t)w * h);
}

// =============================================================================
// 設定螢幕旋轉（透過 MADCTL 0x36）
// rot: 0=0°(預設), 1=90°CW, 2=180°, 3=270°CW
// 注意：呼叫時必須確保 flush_task 不在進行 SPI 傳輸
//       （使用 spi_device_acquire_bus 串列化，可安全從任意任務呼叫）
// =============================================================================
static void lcd_set_rotation(uint8_t rot) {
    // MADCTL 值（保持 BGR=0，即 RGB 色序，與 display_init 的 0x36=0x00 一致）
    static const uint8_t MADCTL[4] = { 0x00, 0x60, 0xC0, 0xA0 };
    if (rot > 3) rot = 0;
    spi_device_acquire_bus(g_lcd_spi, portMAX_DELAY);
    lcd_write_cmd(0x36, &MADCTL[rot], 1);
    spi_device_release_bus(g_lcd_spi);
}

// =============================================================================
// 軟體任意角旋轉（最近鄰插值，16.16 定點增量法）— 一次處理一段列
//   src : 完整 SCREEN_WIDTH×SCREEN_HEIGHT 來源幀（PSRAM）
//   dst : 輸出 h 列（通常是 SRAM DMA 緩衝），對應螢幕列 y0 ~ y0+h-1
//   cs/sn = cos/sin(旋轉角)；angle > 0 → 影像逆時鐘旋轉
// 圓形螢幕：圓外像素看不到，直接填 0 不讀 PSRAM（省 ~21% 讀取）
// =============================================================================
static int16_t g_circ_x0[SCREEN_HEIGHT], g_circ_x1[SCREEN_HEIGHT];  // 每列可見範圍 [x0, x1)
static bool    g_circ_ready = false;

static void circle_spans_init() {
    const float c = SCREEN_WIDTH * 0.5f, R = SCREEN_WIDTH * 0.5f;
    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        float dy = (float)y + 0.5f - c;
        float r2 = R * R - dy * dy;
        if (r2 <= 0.0f) { g_circ_x0[y] = 0; g_circ_x1[y] = 0; continue; }
        float half = sqrtf(r2);
        int x0 = (int)floorf(c - half) - 1;   // 外擴 1px 保險
        int x1 = (int)ceilf (c + half) + 1;
        if (x0 < 0) x0 = 0;
        if (x1 > SCREEN_WIDTH) x1 = SCREEN_WIDTH;
        g_circ_x0[y] = (int16_t)x0;
        g_circ_x1[y] = (int16_t)x1;
    }
    g_circ_ready = true;
}

static void IRAM_ATTR rotate_rows(const uint16_t *src, uint16_t *dst,
                                  int y0, int h, float cs, float sn) {
    const int   W  = SCREEN_WIDTH, H = SCREEN_HEIGHT;
    const float cx = W * 0.5f, cy = H * 0.5f;
    if (!g_circ_ready) circle_spans_init();
    const int32_t csf = (int32_t)lroundf(cs * 65536.0f);
    const int32_t snf = (int32_t)lroundf(sn * 65536.0f);
    for (int r = 0; r < h; r++) {
        const int y = y0 + r;
        uint16_t *drow = dst + r * W;
        const int xs = g_circ_x0[y], xe = g_circ_x1[y];
        if (xe <= xs) { memset(drow, 0, W * sizeof(uint16_t)); continue; }
        if (xs > 0)  memset(drow, 0, xs * sizeof(uint16_t));
        if (xe < W)  memset(drow + xe, 0, (W - xe) * sizeof(uint16_t));
        // 反向映射：src_x = cs*dx - sn*dy + cx，src_y = sn*dx + cs*dy + cy（+0.5 四捨五入）
        const float dy = (float)y - cy;
        const float dx = (float)xs - cx;
        int32_t sxf = (int32_t)lroundf((cs * dx - sn * dy + cx + 0.5f) * 65536.0f);
        int32_t syf = (int32_t)lroundf((sn * dx + cs * dy + cy + 0.5f) * 65536.0f);
        uint16_t *d = drow + xs;
        for (int n = xe - xs; n > 0; n--) {
            const uint32_t sx = (uint32_t)(sxf >> 16);
            const uint32_t sy = (uint32_t)(syf >> 16);
            *d++ = (sx < (uint32_t)W && sy < (uint32_t)H) ? src[sy * W + sx] : 0;
            sxf += csf;
            syf += snf;
        }
    }
}

// =============================================================================// ST77916 完整廠商初始化指令序列
// 來源：Espressif esp-iot-solution esp_lcd_st77916_spi.c
//       vendor_specific_init_default[]
// =============================================================================
static void st77916_init_regs() {
    static const uint8_t d0[] = {0x00};   // 單一 dummy byte（QSPI 無參指令需要）
    // ── Page 0 setup ──────────────────────────────────────────────────────
    static const uint8_t f0_08[]={0x08}, f2_08[]={0x08}, d9b[]={0x51}, d86[]={0x53};
    lcd_write_cmd(0xF0, f0_08, 1);
    lcd_write_cmd(0xF2, f2_08, 1);
    lcd_write_cmd(0x9B, d9b,   1);
    lcd_write_cmd(0x86, d86,   1);
    static const uint8_t f2_80[]={0x80};
    lcd_write_cmd(0xF2, f2_80, 1);
    static const uint8_t f0_00[]={0x00}, f0_01[]={0x01}, f1_01[]={0x01};
    lcd_write_cmd(0xF0, f0_00, 1);
    lcd_write_cmd(0xF0, f0_01, 1);
    lcd_write_cmd(0xF1, f1_01, 1);
    // ── Power / timing ────────────────────────────────────────────────────
    static const uint8_t bx[] = {
        0x54,  // B0
        0x3F,  // B1
        0x2A,  // B2
        0x00,  // B3 placeholder (skip B3)
        0x46,  // B4
        0x34,  // B5
        0xD5,  // B6
        0x30,  // B7
        0x04,  // B8
    };
    lcd_write_cmd(0xB0, &bx[0], 1);
    lcd_write_cmd(0xB1, &bx[1], 1);
    lcd_write_cmd(0xB2, &bx[2], 1);
    lcd_write_cmd(0xB4, &bx[4], 1);
    lcd_write_cmd(0xB5, &bx[5], 1);
    lcd_write_cmd(0xB6, &bx[6], 1);
    lcd_write_cmd(0xB7, &bx[7], 1);
    lcd_write_cmd(0xB8, &bx[8], 1);
    static const uint8_t ba00[]={0x00}, bb08[]={0x08}, bc08[]={0x08}, bd00[]={0x00};
    lcd_write_cmd(0xBA, ba00, 1);
    lcd_write_cmd(0xBB, bb08, 1);
    lcd_write_cmd(0xBC, bc08, 1);
    lcd_write_cmd(0xBD, bd00, 1);
    // ── VCOM / gate ────────────────────────────────────────────────────────
    static const uint8_t c0[]={0x80},c1[]={0x10},c2[]={0x37},c3[]={0x80};
    static const uint8_t c4[]={0x10},c5[]={0x37},c6[]={0xA9},c7[]={0x41};
    static const uint8_t c8[]={0x51},c9[]={0xA9},ca[]={0x41},cb[]={0x51};
    lcd_write_cmd(0xC0,c0,1); lcd_write_cmd(0xC1,c1,1); lcd_write_cmd(0xC2,c2,1);
    lcd_write_cmd(0xC3,c3,1); lcd_write_cmd(0xC4,c4,1); lcd_write_cmd(0xC5,c5,1);
    lcd_write_cmd(0xC6,c6,1); lcd_write_cmd(0xC7,c7,1); lcd_write_cmd(0xC8,c8,1);
    lcd_write_cmd(0xC9,c9,1); lcd_write_cmd(0xCA,ca,1); lcd_write_cmd(0xCB,cb,1);
    static const uint8_t d0v[]={0x91},d1[]={0x68},d2[]={0x69};
    lcd_write_cmd(0xD0,d0v,1); lcd_write_cmd(0xD1,d1,1); lcd_write_cmd(0xD2,d2,1);
    static const uint8_t f5[]={0x00,0xA5};
    lcd_write_cmd(0xF5,f5,2);
    static const uint8_t dd[]={0x35},de[]={0x35};
    lcd_write_cmd(0xDD,dd,1); lcd_write_cmd(0xDE,de,1);
    static const uint8_t f1_10[]={0x10};
    lcd_write_cmd(0xF1,f1_10,1);
    lcd_write_cmd(0xF0,f0_00,1);
    static const uint8_t f0_02[]={0x02};
    lcd_write_cmd(0xF0,f0_02,1);
    // ── Gamma ────────────────────────────────────────────────────────────
    static const uint8_t gamma_p[]={0x70,0x09,0x12,0x0C,0x0B,0x27,0x38,0x54,0x4E,0x19,0x15,0x15,0x2C,0x2F};
    static const uint8_t gamma_n[]={0x70,0x08,0x11,0x0C,0x0B,0x27,0x38,0x43,0x4C,0x18,0x14,0x14,0x2B,0x2D};
    lcd_write_cmd(0xE0,gamma_p,14);
    lcd_write_cmd(0xE1,gamma_n,14);
    static const uint8_t f0_10[]={0x10};
    lcd_write_cmd(0xF0,f0_10,1);
    // ── Page 3 ────────────────────────────────────────────────────────────
    static const uint8_t f3_10[]={0x10};
    lcd_write_cmd(0xF3,f3_10,1);
    static const uint8_t e0[]={0x0A},e1[]={0x00},e2[]={0x0B},e3[]={0x00};
    static const uint8_t e4[]={0xE0},e5[]={0x06},e6[]={0x21},e7[]={0x00};
    static const uint8_t e8[]={0x05},e9[]={0x82},ea[]={0xDF},eb[]={0x89};
    static const uint8_t ec[]={0x20},ed[]={0x14},ee[]={0xFF},ef[]={0x00};
    lcd_write_cmd(0xE0,e0,1); lcd_write_cmd(0xE1,e1,1); lcd_write_cmd(0xE2,e2,1);
    lcd_write_cmd(0xE3,e3,1); lcd_write_cmd(0xE4,e4,1); lcd_write_cmd(0xE5,e5,1);
    lcd_write_cmd(0xE6,e6,1); lcd_write_cmd(0xE7,e7,1); lcd_write_cmd(0xE8,e8,1);
    lcd_write_cmd(0xE9,e9,1); lcd_write_cmd(0xEA,ea,1); lcd_write_cmd(0xEB,eb,1);
    lcd_write_cmd(0xEC,ec,1); lcd_write_cmd(0xED,ed,1); lcd_write_cmd(0xEE,ee,1);
    lcd_write_cmd(0xEF,ef,1);
    static const uint8_t f8[]={0xFF},f9[]={0x00},fa[]={0x00},fb[]={0x30};
    static const uint8_t fc[]={0x00},fd[]={0x00},fe[]={0x00},ff[]={0x00};
    lcd_write_cmd(0xF8,f8,1); lcd_write_cmd(0xF9,f9,1); lcd_write_cmd(0xFA,fa,1);
    lcd_write_cmd(0xFB,fb,1); lcd_write_cmd(0xFC,fc,1); lcd_write_cmd(0xFD,fd,1);
    lcd_write_cmd(0xFE,fe,1); lcd_write_cmd(0xFF,ff,1);
    // ── Source / gate timing ──────────────────────────────────────────────
    static const uint8_t r60[]={0x42},r61[]={0xE0},r62[]={0x40},r63[]={0x40};
    static const uint8_t r64[]={0x02},r65[]={0x00},r66[]={0x40},r67[]={0x03};
    static const uint8_t r68[]={0x00},r69[]={0x00},r6A[]={0x00},r6B[]={0x00};
    lcd_write_cmd(0x60,r60,1); lcd_write_cmd(0x61,r61,1); lcd_write_cmd(0x62,r62,1);
    lcd_write_cmd(0x63,r63,1); lcd_write_cmd(0x64,r64,1); lcd_write_cmd(0x65,r65,1);
    lcd_write_cmd(0x66,r66,1); lcd_write_cmd(0x67,r67,1); lcd_write_cmd(0x68,r68,1);
    lcd_write_cmd(0x69,r69,1); lcd_write_cmd(0x6A,r6A,1); lcd_write_cmd(0x6B,r6B,1);

    static const uint8_t r70[]={0x42},r71[]={0xE0},r72[]={0x40},r73[]={0x40};
    static const uint8_t r74[]={0x02},r75[]={0x00},r76[]={0x40},r77[]={0x03};
    static const uint8_t r78[]={0x00},r79[]={0x00},r7A[]={0x00},r7B[]={0x00};
    lcd_write_cmd(0x70,r70,1); lcd_write_cmd(0x71,r71,1); lcd_write_cmd(0x72,r72,1);
    lcd_write_cmd(0x73,r73,1); lcd_write_cmd(0x74,r74,1); lcd_write_cmd(0x75,r75,1);
    lcd_write_cmd(0x76,r76,1); lcd_write_cmd(0x77,r77,1); lcd_write_cmd(0x78,r78,1);
    lcd_write_cmd(0x79,r79,1); lcd_write_cmd(0x7A,r7A,1); lcd_write_cmd(0x7B,r7B,1);
    // ── Gate scan / GOA ───────────────────────────────────────────────────
    static const uint8_t r80[]={0x38},r81[]={0x00},r82[]={0x04},r83[]={0x02};
    static const uint8_t r84[]={0xDC},r85[]={0x00},r86[]={0x00},r87[]={0x00};
    lcd_write_cmd(0x80,r80,1); lcd_write_cmd(0x81,r81,1); lcd_write_cmd(0x82,r82,1);
    lcd_write_cmd(0x83,r83,1); lcd_write_cmd(0x84,r84,1); lcd_write_cmd(0x85,r85,1);
    lcd_write_cmd(0x86,r86,1); lcd_write_cmd(0x87,r87,1);
    static const uint8_t r88[]={0x38},r89[]={0x00},r8A[]={0x06},r8B[]={0x02};
    static const uint8_t r8C[]={0xDE},r8D[]={0x00},r8E[]={0x00},r8F[]={0x00};
    lcd_write_cmd(0x88,r88,1); lcd_write_cmd(0x89,r89,1); lcd_write_cmd(0x8A,r8A,1);
    lcd_write_cmd(0x8B,r8B,1); lcd_write_cmd(0x8C,r8C,1); lcd_write_cmd(0x8D,r8D,1);
    lcd_write_cmd(0x8E,r8E,1); lcd_write_cmd(0x8F,r8F,1);
    static const uint8_t r90[]={0x38},r91[]={0x00},r92[]={0x08},r93[]={0x02};
    static const uint8_t r94[]={0xE0},r95[]={0x00},r96[]={0x00},r97[]={0x00};
    lcd_write_cmd(0x90,r90,1); lcd_write_cmd(0x91,r91,1); lcd_write_cmd(0x92,r92,1);
    lcd_write_cmd(0x93,r93,1); lcd_write_cmd(0x94,r94,1); lcd_write_cmd(0x95,r95,1);
    lcd_write_cmd(0x96,r96,1); lcd_write_cmd(0x97,r97,1);
    static const uint8_t r98[]={0x38},r99[]={0x00},r9A[]={0x0A},r9B[]={0x02};
    static const uint8_t r9C[]={0xE2},r9D[]={0x00},r9E[]={0x00},r9F[]={0x00};
    lcd_write_cmd(0x98,r98,1); lcd_write_cmd(0x99,r99,1); lcd_write_cmd(0x9A,r9A,1);
    lcd_write_cmd(0x9B,r9B,1); lcd_write_cmd(0x9C,r9C,1); lcd_write_cmd(0x9D,r9D,1);
    lcd_write_cmd(0x9E,r9E,1); lcd_write_cmd(0x9F,r9F,1);
    static const uint8_t rA0[]={0x38},rA1[]={0x00},rA2[]={0x03},rA3[]={0x02};
    static const uint8_t rA4[]={0xDB},rA5[]={0x00},rA6[]={0x00},rA7[]={0x00};
    lcd_write_cmd(0xA0,rA0,1); lcd_write_cmd(0xA1,rA1,1); lcd_write_cmd(0xA2,rA2,1);
    lcd_write_cmd(0xA3,rA3,1); lcd_write_cmd(0xA4,rA4,1); lcd_write_cmd(0xA5,rA5,1);
    lcd_write_cmd(0xA6,rA6,1); lcd_write_cmd(0xA7,rA7,1);
    static const uint8_t rA8[]={0x38},rA9[]={0x00},rAA[]={0x05},rAB[]={0x02};
    static const uint8_t rAC[]={0xDD},rAD[]={0x00},rAE[]={0x00},rAF[]={0x00};
    lcd_write_cmd(0xA8,rA8,1); lcd_write_cmd(0xA9,rA9,1); lcd_write_cmd(0xAA,rAA,1);
    lcd_write_cmd(0xAB,rAB,1); lcd_write_cmd(0xAC,rAC,1); lcd_write_cmd(0xAD,rAD,1);
    lcd_write_cmd(0xAE,rAE,1); lcd_write_cmd(0xAF,rAF,1);
    static const uint8_t rB0[]={0x38},rB1[]={0x00},rB2[]={0x07},rB3[]={0x02};
    static const uint8_t rB4[]={0xDF},rB5[]={0x00},rB6[]={0x00},rB7[]={0x00};
    lcd_write_cmd(0xB0,rB0,1); lcd_write_cmd(0xB1,rB1,1); lcd_write_cmd(0xB2,rB2,1);
    lcd_write_cmd(0xB3,rB3,1); lcd_write_cmd(0xB4,rB4,1); lcd_write_cmd(0xB5,rB5,1);
    lcd_write_cmd(0xB6,rB6,1); lcd_write_cmd(0xB7,rB7,1);
    static const uint8_t rB8[]={0x38},rB9[]={0x00},rBA[]={0x09},rBB[]={0x02};
    static const uint8_t rBC[]={0xE1},rBD[]={0x00},rBE[]={0x00},rBF[]={0x00};
    lcd_write_cmd(0xB8,rB8,1); lcd_write_cmd(0xB9,rB9,1); lcd_write_cmd(0xBA,rBA,1);
    lcd_write_cmd(0xBB,rBB,1); lcd_write_cmd(0xBC,rBC,1); lcd_write_cmd(0xBD,rBD,1);
    lcd_write_cmd(0xBE,rBE,1); lcd_write_cmd(0xBF,rBF,1);
    // ── GOA VGSP / VGSN ──────────────────────────────────────────────────
    static const uint8_t rC0[]={0x22},rC1[]={0xAA},rC2[]={0x65},rC3[]={0x74};
    static const uint8_t rC4[]={0x47},rC5[]={0x56},rC6[]={0x00},rC7[]={0x88};
    static const uint8_t rC8[]={0x99},rC9[]={0x33};
    lcd_write_cmd(0xC0,rC0,1); lcd_write_cmd(0xC1,rC1,1); lcd_write_cmd(0xC2,rC2,1);
    lcd_write_cmd(0xC3,rC3,1); lcd_write_cmd(0xC4,rC4,1); lcd_write_cmd(0xC5,rC5,1);
    lcd_write_cmd(0xC6,rC6,1); lcd_write_cmd(0xC7,rC7,1); lcd_write_cmd(0xC8,rC8,1);
    lcd_write_cmd(0xC9,rC9,1);
    static const uint8_t rD0[]={0x11},rD1[]={0xAA},rD2[]={0x65},rD3[]={0x74};
    static const uint8_t rD4[]={0x47},rD5[]={0x56},rD6[]={0x00},rD7[]={0x88};
    static const uint8_t rD8[]={0x99},rD9[]={0x33};
    lcd_write_cmd(0xD0,rD0,1); lcd_write_cmd(0xD1,rD1,1); lcd_write_cmd(0xD2,rD2,1);
    lcd_write_cmd(0xD3,rD3,1); lcd_write_cmd(0xD4,rD4,1); lcd_write_cmd(0xD5,rD5,1);
    lcd_write_cmd(0xD6,rD6,1); lcd_write_cmd(0xD7,rD7,1); lcd_write_cmd(0xD8,rD8,1);
    lcd_write_cmd(0xD9,rD9,1);
    // ── Page switch + calibration ─────────────────────────────────────────
    static const uint8_t f3_01[]={0x01};
    lcd_write_cmd(0xF3,f3_01,1);
    lcd_write_cmd(0xF0,f0_00,1);
    lcd_write_cmd(0xF0,f0_01,1);
    lcd_write_cmd(0xF1,f1_01,1);
    static const uint8_t a0_0B[]={0x0B};
    lcd_write_cmd(0xA0,a0_0B,1);
    static const uint8_t a5_C3[]={0xC3};
    static const uint8_t a3_seq[]={0x2A,0x2B,0x2C,0x2D,0x2E,0x2F,0x30,0x31,0x32,0x33};
    for (int i = 0; i < 10; i++) {
        lcd_write_cmd(0xA3, &a3_seq[i], 1);
        lcd_write_cmd(0xA5, a5_C3, 1);
        delay(1);
    }
    static const uint8_t a0_09[]={0x09};
    lcd_write_cmd(0xA0,a0_09,1);
    lcd_write_cmd(0xF1,f1_10,1);
    lcd_write_cmd(0xF0,f0_00,1);
    // ── Initial window (calib) + VCOM tune ────────────────────────────────
    static const uint8_t caset_360[]={0x00,0x00,0x01,0x67};  // 0 ~ 359
    static const uint8_t raset_tmp[]={0x01,0x68,0x01,0x68};  // 360 ~ 360 (temp)
    lcd_write_cmd(0x2A,caset_360,4);
    lcd_write_cmd(0x2B,raset_tmp,4);
    static const uint8_t r4D[]={0x00},r4E[]={0x00},r4F[]={0x00};
    lcd_write_cmd(0x4D,r4D,1); lcd_write_cmd(0x4E,r4E,1); lcd_write_cmd(0x4F,r4F,1);
    static const uint8_t r4C_on[]={0x01};
    lcd_write_cmd(0x4C,r4C_on,1);
    delay(10);
    static const uint8_t r4C_off[]={0x00};
    lcd_write_cmd(0x4C,r4C_off,1);
    // ── Final display window (0,0)~(359,359) ──────────────────────────────
    static const uint8_t raset_360[]={0x00,0x00,0x01,0x67};  // 0 ~ 359
    lcd_write_cmd(0x2A,caset_360,4);
    lcd_write_cmd(0x2B,raset_360,4);
    // ── MADCTL + COLMOD (RGB565) ───────────────────────────────────────────
    static const uint8_t madctl[]={0x00};
    static const uint8_t colmod[]={0x55};
    lcd_write_cmd(0x36,madctl,1);
    lcd_write_cmd(0x3A,colmod,1);
    // ── Display Inversion ON ───────────────────────────────────────────────
    lcd_write_cmd(0x21, nullptr, 0);
    // ── Sleep Out + wait ──────────────────────────────────────────────────
    lcd_write_cmd(0x11, nullptr, 0);
    delay(120);
    // ── Display ON ────────────────────────────────────────────────────────
    lcd_write_cmd(0x29, nullptr, 0);
    delay(20);    // ── Tearing Effect ON（VSYNC 方式，觸發於幀掃描起始之前的空白期）────
    static const uint8_t te_vsync[] = {0x00};  // 0x00 = V-blanking only
    lcd_write_cmd(0x35, te_vsync, 1);}

// =============================================================================
// 初始化顯示器
// 呼叫順序：先呼叫 TCA9554 resetLCD()，再呼叫此函式
// =============================================================================
bool display_init() {
    // ── 初始化 QSPI 匯流排 ────────────────────────────────────────────
    spi_bus_config_t buscfg = {};
    buscfg.mosi_io_num      = LCD_SDA0;   // D0
    buscfg.miso_io_num      = LCD_SDA1;   // D1 (quad data line 1)
    buscfg.sclk_io_num      = LCD_SCK;
    buscfg.quadwp_io_num    = LCD_SDA2;   // D2
    buscfg.quadhd_io_num    = LCD_SDA3;   // D3
    buscfg.max_transfer_sz  = 131072;
    buscfg.flags            = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_QUAD;

    esp_err_t ret = spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        Serial.printf("[Display] SPI bus init failed: 0x%x\n", ret);
        return false;
    }

    // ── 新增 SPI 裝置 ───────────────────────────────────────────────
    spi_device_interface_config_t devcfg = {};
    devcfg.command_bits     = 0;    // 由 transaction 動態指定
    devcfg.address_bits     = 0;    // 由 transaction 動態指定
    devcfg.dummy_bits       = 0;
    devcfg.mode             = 0;    // SPI mode 0 (CPOL=0, CPHA=0)
    devcfg.clock_speed_hz   = 80 * 1000 * 1000;
    devcfg.spics_io_num     = LCD_CS;
    devcfg.queue_size       = 7;
    devcfg.flags            = SPI_DEVICE_HALFDUPLEX;

    ret = spi_bus_add_device(LCD_SPI_HOST, &devcfg, &g_lcd_spi);
    if (ret != ESP_OK) {
        Serial.printf("[Display] SPI device add failed: 0x%x\n", ret);
        return false;
    }

    // ── 執行 ST77916 完整初始化 ─────────────────────────────────────
    st77916_init_regs();
    // 配置 TE GPIO 為輸入（該腳底沒有外部拉高电阻）
    pinMode(LCD_TE, INPUT);
    Serial.println("[Display] ST77916 初始化成功");
    return true;
}
