// =============================================================================
// touch_input.h — CST816 電容觸控（獨立版，不依賴 LVGL）
//
//   接線（Waveshare ESP32-S3-Touch-LCD-1.85）：觸控專屬 I2C，SDA=GPIO1、SCL=GPIO3，
//   位址 0x15；重置腳在 IO 擴充晶片上（ioExpander.resetTouch()）。
//   用 Wire1（第二組 I2C），和陀螺儀 / IO 擴充晶片用的 Wire 分開，不會互搶。
//
//   回報的是「面板實體座標」（0–359，左上角為原點）。畫面會跟著陀螺儀轉正，
//   所以要對應到「看到的畫面」時，呼叫端要再依目前的旋轉角換算（見 main.cpp）。
//
//   這顆晶片閒置幾秒就會自己睡著，睡著時不回應 I2C（讀取失敗），手指碰到才醒。
//   所以：讀取失敗一律當作「沒有觸碰」；開機時若沒抓到晶片也照常運作，
//   第一次讀成功時再補做設定（停用自動睡眠）。
// =============================================================================
#pragma once
#include <Arduino.h>
#include <Wire.h>
#include "hal_config.h"

struct TouchSample {
    bool    down;      // 有手指按著
    int16_t x, y;      // 面板實體座標
    uint8_t gest, fingers;   // 晶片回報的手勢碼、手指數（除錯用）
};

static bool    g_touch_ok      = false;   // I2C 已初始化（可以開始讀）
static bool    g_touch_seen    = false;   // 晶片曾經回應過
static bool    g_touch_cfg     = false;   // 已寫入「停用自動睡眠」
static uint8_t g_touch_chip_id = 0;

static bool touch_write_reg(uint8_t reg, uint8_t val) {
    Wire1.beginTransmission(TP_I2C_ADDR);
    Wire1.write(reg);
    Wire1.write(val);
    return Wire1.endTransmission() == 0;
}

// 晶片醒著時做一次設定：讀晶片 ID、停用自動睡眠
//   （不同版本的 CST816 暫存器不同，兩個都寫；寫失敗也沒關係，碰到就會醒）
static void touch_configure() {
    Wire1.beginTransmission(TP_I2C_ADDR);
    Wire1.write(0xA7);                                   // 晶片 ID
    if (Wire1.endTransmission(false) == 0 &&
        Wire1.requestFrom((uint8_t)TP_I2C_ADDR, (uint8_t)1) == 1) g_touch_chip_id = Wire1.read();
    bool a = touch_write_reg(0xFE, 0x01);
    bool b = touch_write_reg(0xE8, 0x00);
    g_touch_cfg = a || b;
}

// 初始化。呼叫前請先重置晶片（ioExpander.resetTouch()），重置後它會醒著幾秒。
//   回傳晶片當下有沒有回應；就算沒有（睡著了），之後手指碰到也會醒來，
//   touch_read() 第一次讀成功時會補做設定。
static bool touch_begin() {
    pinMode(TP_INT, INPUT_PULLUP);
    Wire1.begin(TP_SDA, TP_SCL, 400000UL);
    Wire1.setTimeOut(20);
    g_touch_ok = true;

    for (int i = 0; i < 10 && !g_touch_seen; i++) {
        Wire1.beginTransmission(TP_I2C_ADDR);
        g_touch_seen = Wire1.endTransmission() == 0;
        if (!g_touch_seen) delay(30);
    }
    if (g_touch_seen) touch_configure();
    Serial.printf("[觸控] CST816 %s（晶片 ID 0x%02X，停用自動睡眠 %s）\n",
                  g_touch_seen ? "有回應" : "開機時沒有回應（可能睡著了，碰一下螢幕會醒）",
                  g_touch_chip_id, g_touch_cfg ? "OK" : "尚未設定");
    return g_touch_seen;
}

// 讀一次觸控狀態；讀取失敗（晶片睡著）回傳 false 且 s.down = false
//   暫存器 0x01 起連續 6 個：手勢、手指數、X 高位、X 低位、Y 高位、Y 低位
static bool touch_read(TouchSample &s) {
    s.down = false; s.x = s.y = 0; s.gest = s.fingers = 0;
    if (!g_touch_ok) return false;
    Wire1.beginTransmission(TP_I2C_ADDR);
    Wire1.write(0x01);
    if (Wire1.endTransmission(false) != 0) return false;
    if (Wire1.requestFrom((uint8_t)TP_I2C_ADDR, (uint8_t)6) != 6) return false;
    uint8_t b[6];
    for (int i = 0; i < 6; i++) b[i] = Wire1.read();
    g_touch_seen = true;
    if (!g_touch_cfg) touch_configure();     // 開機時睡著沒設定到 → 醒來後補做
    const int rx = ((b[2] & 0x0F) << 8) | b[3];
    const int ry = ((b[4] & 0x0F) << 8) | b[5];
    s.down = b[1] > 0;
    s.gest = b[0]; s.fingers = b[1];
    s.x = (int16_t)(rx * SCREEN_WIDTH  / TOUCH_RAW_X_MAX);
    s.y = (int16_t)(ry * SCREEN_HEIGHT / TOUCH_RAW_Y_MAX);
    if (s.x >= SCREEN_WIDTH)  s.x = SCREEN_WIDTH  - 1;
    if (s.y >= SCREEN_HEIGHT) s.y = SCREEN_HEIGHT - 1;
    return true;
}
