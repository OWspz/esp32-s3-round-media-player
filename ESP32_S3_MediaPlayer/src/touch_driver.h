// =============================================================================
// touch_driver.h — CST816 觸控晶片 I2C 驅動 + LVGL 輸入回呼
//
// 設計說明：CST816 的 INT 腳預設為「脈衝模式」，觸控時僅拉低約 2ms。
// 若用 LVGL 的輪詢週期 (~5ms) 很容易錯過。
// 解法：在 INT 的下降沿掛 ISR 設旗標；LVGL callback 根據旗標讀取 I2C。
// 接觸中持續輪詢（旗標或上次狀態為 pressed）確保能捕捉放開事件。
// =============================================================================
#pragma once
#include <Wire.h>
#include "hal_config.h"

// Wire1 用於觸控專屬 I2C（IO1=SDA, IO3=SCL）
// Wire  用於共用 I2C（IO10/IO11）接 TCA9554/IMU/RTC
#define TOUCH_WIRE  Wire1

// CST816 手勢代碼
enum class Gesture : uint8_t {
    None       = 0x00,
    SlideUp    = 0x01,
    SlideDown  = 0x02,
    SlideLeft  = 0x03,
    SlideRight = 0x04,
    Click      = 0x05,
    DoubleClick= 0x0B,
    LongPress  = 0x0C
};

struct TouchPoint {
    bool     pressed = false;
    uint16_t x = 0;
    uint16_t y = 0;
    uint16_t raw_chip_x = 0;  // 除錯/校正用
    uint16_t raw_chip_y = 0;
    Gesture  gesture = Gesture::None;
};

static TouchPoint g_touch;
static lv_indev_drv_t lvgl_indev_drv;

// ISR 旗標（volatile，ISR 與主迴圈共用）
static volatile bool s_touch_isr_fired = false;

// ISR：INT 下降沿觸發，僅設旗標，不做 I2C
static void IRAM_ATTR touch_isr_handler() {
    s_touch_isr_fired = true;
}

// =============================================================================
// 讀取一次觸控資料（非阻塞，需在主 task 呼叫，不可在 ISR 內）
// CST816 寄存器佈局（從 0x00 開始連續讀取 6 Bytes）：
//   [0] 0x00 = GestureID
//   [1] 0x01 = FingerNum
//   [2] 0x02 = XposH [3:0] = X[11:8]
//   [3] 0x03 = XposL
//   [4] 0x04 = YposH [3:0] = Y[11:8]
//   [5] 0x05 = YposL
// =============================================================================
static void touch_read_raw(TouchPoint &tp) {
    TOUCH_WIRE.beginTransmission(TP_I2C_ADDR);
    TOUCH_WIRE.write(0x01);  // GestureID
    if (TOUCH_WIRE.endTransmission(false) != 0) {
        tp.pressed = false;
        return;
    }
    // 讀取 6 bytes: reg 0x01~0x06
    //   0x01 GestureID
    //   0x02 FingerNum
    //   0x03 XposH [3:0]=X[11:8]
    //   0x04 XposL = X[7:0]
    //   0x05 YposH [3:0]=Y[11:8]
    //   0x06 YposL = Y[7:0]   ← 以前從 0x00 讀會漏掉這一個!
    TOUCH_WIRE.requestFrom((uint8_t)TP_I2C_ADDR, (uint8_t)6);
    if (TOUCH_WIRE.available() < 6) {
        tp.pressed = false;
        return;
    }
    uint8_t gesture = TOUCH_WIRE.read();  // 0x01 GestureID
    uint8_t fingers  = TOUCH_WIRE.read(); // 0x02 FingerNum
    uint8_t xh       = TOUCH_WIRE.read(); // 0x03 XposH
    uint8_t xl       = TOUCH_WIRE.read(); // 0x04 XposL
    uint8_t yh       = TOUCH_WIRE.read(); // 0x05 YposH
    uint8_t yl       = TOUCH_WIRE.read(); // 0x06 YposL

    tp.pressed = (fingers > 0);
    tp.gesture = static_cast<Gesture>(gesture);
    tp.raw_chip_x = (uint16_t)((xh & 0x0F) << 8) | xl;
    tp.raw_chip_y = (uint16_t)((yh & 0x0F) << 8) | yl;
    // 直接映射：chip X→screen X，chip Y→screen Y
    tp.x = (uint16_t)((uint32_t)tp.raw_chip_x * SCREEN_WIDTH  / TOUCH_RAW_X_MAX);
    tp.y = (uint16_t)((uint32_t)tp.raw_chip_y * SCREEN_HEIGHT / TOUCH_RAW_Y_MAX);
    if (tp.x >= SCREEN_WIDTH)  tp.x = SCREEN_WIDTH  - 1;
    if (tp.y >= SCREEN_HEIGHT) tp.y = SCREEN_HEIGHT - 1;
}

// =============================================================================
// LVGL 輸入驅動回呼（直接輪詢，移除 ISR 依賴）
// =============================================================================
static void lvgl_touch_cb(lv_indev_drv_t *drv, lv_indev_data_t *data) {
    touch_read_raw(g_touch);

    static bool last_pressed = false;
    if (g_touch.pressed != last_pressed) {
        last_pressed = g_touch.pressed;
        if (g_touch.pressed)
            Serial.printf("[Touch] PRESS raw_x=%d raw_y=%d sx=%d sy=%d\n",
                g_touch.raw_chip_x, g_touch.raw_chip_y, g_touch.x, g_touch.y);
        else
            Serial.println("[Touch] RELEASE");
    }

    if (g_touch.pressed) {
        data->state   = LV_INDEV_STATE_PR;
        data->point.x = (int16_t)g_touch.x;
        data->point.y = (int16_t)g_touch.y;
    } else {
        data->state = LV_INDEV_STATE_REL;
    }
}

// =============================================================================
// 初始化觸控
// =============================================================================
static bool cst816_write_reg(uint8_t reg, uint8_t val) {
    TOUCH_WIRE.beginTransmission(TP_I2C_ADDR);
    TOUCH_WIRE.write(reg);
    TOUCH_WIRE.write(val);
    return TOUCH_WIRE.endTransmission() == 0;
}

bool touch_init() {
    pinMode(TP_INT, INPUT_PULLUP);

    // 初始化觸控專用 I2C 匯流排（IO1=SDA, IO3=SCL）
    TOUCH_WIRE.begin(TP_SDA, TP_SCL, 400000UL);

    // 確認觸控晶片回應
    TOUCH_WIRE.beginTransmission(TP_I2C_ADDR);
    if (TOUCH_WIRE.endTransmission() != 0) {
        Serial.println("[Touch] CST816 未回應，請確認觸控接線");
        return false;
    }

    // 讀取晶片 ID
    uint8_t chip_id = 0;
    TOUCH_WIRE.beginTransmission(TP_I2C_ADDR);
    TOUCH_WIRE.write(0xA7);
    if (TOUCH_WIRE.endTransmission(false) == 0) {
        TOUCH_WIRE.requestFrom((uint8_t)TP_I2C_ADDR, (uint8_t)1);
        if (TOUCH_WIRE.available()) chip_id = TOUCH_WIRE.read();
    }
    Serial.printf("[Touch] CST816 ChipID = 0x%02X\n", chip_id);

    // 停用自動睡眠
    bool ok = cst816_write_reg(0xE8, 0x00);
    Serial.printf("[Touch] AutoSleep disable %s\n", ok ? "OK" : "FAIL");
    delay(5);
    // IrqCtl: EnTouch | EnChange | EnMotion | OnceWLP
    ok = cst816_write_reg(0xEA, 0x71);
    Serial.printf("[Touch] IrqCtl %s\n", ok ? "OK" : "FAIL");
    delay(5);

    attachInterrupt(digitalPinToInterrupt(TP_INT), touch_isr_handler, FALLING);

    Serial.println("[Touch] CST816 初始化成功");
    return true;
}

// =============================================================================
// 向 LVGL 登錄觸控輸入裝置
// =============================================================================
void touch_lvgl_init() {
    lv_indev_drv_init(&lvgl_indev_drv);
    lvgl_indev_drv.type    = LV_INDEV_TYPE_POINTER;
    lvgl_indev_drv.read_cb = lvgl_touch_cb;
    lv_indev_drv_register(&lvgl_indev_drv);
    Serial.println("[LVGL] 觸控輸入裝置登錄完成");
}

// =============================================================================
// 輔助：等待觸控放開（防止誤觸）
// =============================================================================
void touch_wait_release() {
    TouchPoint tp;
    do {
        touch_read_raw(tp);
        delay(10);
    } while (tp.pressed);
}
