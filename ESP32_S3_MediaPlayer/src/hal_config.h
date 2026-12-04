// =============================================================================
// hal_config.h — 硬體抽象層：腳位定義 + TCA9554 GPIO擴展晶片驅動
// Waveshare ESP32-S3-Touch-LCD-1.85
// =============================================================================
#pragma once
#include <Wire.h>

// ─── LCD (ST77916 QSPI) ────────────────────────────────────────────────────
#define LCD_SDA0    46
#define LCD_SDA1    45
#define LCD_SDA2    42
#define LCD_SDA3    41
#define LCD_SCK     40
#define LCD_CS      21
#define LCD_TE      18
#define LCD_BL       5    // 背光 PWM

// ─── Touch (CST816 over I2C) ────────────────────────────────────────────────
#define TP_SDA       1    // 觸控專屬 I2C SDA（獨立匯流排）
#define TP_SCL       3    // 觸控專屬 I2C SCL
#define TP_INT       4    // Touch interrupt
#define TP_I2C_ADDR  0x15

// ─── SD Card (SPI — 專屬匯流排) ─────────────────────────────────────────────
#define SD_MISO     16
#define SD_MOSI     17
#define SD_SCLK     14
// SD_CS → TCA9554 EXIO3 (由 ioExpander.sdCSEnable/Disable 控制)
// 以 GPIO8 作為 SD 函式庫的虛擬 CS（不接任何元件，真正 CS 由擴充晶片控制）
#define SD_CS_DUMMY  8

// ─── I2S Speaker (PCM5101) ─────────────────────────────────────────────────
// 使用 #undef 避免 esp32s3box variant 預設值衝突
#undef I2S_DOUT
#define I2S_DOUT    47
#undef I2S_LRC
#define I2S_LRC     38
#undef I2S_BCLK
#define I2S_BCLK    48

// ─── I2C 匯流排（共用於 Touch / TCA9554 / RTC / IMU）─────────────────────
// 使用 #undef 避免 esp32s3box variant 預設值衝突
#undef I2C_SDA
#define I2C_SDA     11
#undef I2C_SCL
#define I2C_SCL     10

// ─── TCA9554PWR GPIO 擴展晶片 ──────────────────────────────────────────────
#define TCA9554_ADDR  0x20   // A2=A1=A0=GND
// 位元遮罩（P0 = bit0, P1 = bit1 …）
#define EXIO_TP_RST   (1 << 1)   // P1 → TP_RST
#define EXIO_LCD_RST  (1 << 2)   // P2 → LCD_RST
#define EXIO_SD_CS    (1 << 3)   // P3 → SD_D3/CS

// ─── 螢幕解析度 ────────────────────────────────────────────────────────────
#define SCREEN_WIDTH   360
#define SCREEN_HEIGHT  360
#define SCREEN_BL_PIN  LCD_BL
// CST816 原生座標範圍
// 從寤官方資料 + 實測：360x360 面板 X/Y 範圍均為 0..359
#define TOUCH_RAW_X_MAX  360
#define TOUCH_RAW_Y_MAX  360

// 圓形螢幕 UI 分版高度
#define NAV_H   76   // 底部導覽列預留高度
#define PAGE_H  (SCREEN_HEIGHT - NAV_H)  // 內容頁高度 = 284
// =============================================================================
// TCA9554 驅動類別
// TCA9554 Register Map:
//   0x00 = Input Port  (read)
//   0x01 = Output Port (write)
//   0x02 = Polarity
//   0x03 = Configuration (0=output, 1=input)
// =============================================================================
class TCA9554Driver {
public:
    uint8_t _outReg = 0xFF;   // 目前輸出暫存器值

    bool begin() {
        // 設定 P1(TP_RST), P2(LCD_RST), P3(SD_CS) 為輸出，其餘為輸入
        uint8_t cfgMask = ~(EXIO_TP_RST | EXIO_LCD_RST | EXIO_SD_CS);
        Wire.beginTransmission(TCA9554_ADDR);
        Wire.write(0x03);   // Configuration register
        Wire.write(cfgMask);
        if (Wire.endTransmission() != 0) return false;
        // 初始狀態：RST 腳高電位，SD_CS 高電位（未選擇）
        return writeOutput(0xFF);
    }

    bool writeOutput(uint8_t val) {
        _outReg = val;
        Wire.beginTransmission(TCA9554_ADDR);
        Wire.write(0x01);   // Output register
        Wire.write(val);
        return Wire.endTransmission() == 0;
    }

    void pinHigh(uint8_t mask) { writeOutput(_outReg | mask); }
    void pinLow(uint8_t mask)  { writeOutput(_outReg & ~mask); }

    // LCD 硬重置
    void resetLCD() {
        pinLow(EXIO_LCD_RST);
        delay(10);
        pinHigh(EXIO_LCD_RST);
        delay(120);
    }

    // Touch 硬重置
    void resetTouch() {
        pinLow(EXIO_TP_RST);
        delay(20);
        pinHigh(EXIO_TP_RST);
        delay(300);   // CST816 需要 ~300ms 啟動時間
    }

    // SD Card CS 控制（低電位 = 選擇）
    void sdCSEnable()  { pinLow(EXIO_SD_CS); }
    void sdCSDisable() { pinHigh(EXIO_SD_CS); }
};

// 全域實例（其他檔案 extern 使用）
TCA9554Driver ioExpander;

// =============================================================================
// 背光初始化與亮度控制
// =============================================================================
inline void backlight_init() {
    ledcSetup(0, 5000, 8);          // channel 0, 5kHz, 8-bit
    ledcAttachPin(SCREEN_BL_PIN, 0);
    ledcWrite(0, 200);              // 預設亮度約 78%
}

inline void backlight_set(uint8_t brightness) {  // 0–255
    ledcWrite(0, brightness);
}
