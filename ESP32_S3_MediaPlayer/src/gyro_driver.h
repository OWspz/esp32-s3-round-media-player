// =============================================================================
// gyro_driver.h — QMI8658A 加速度計 + 陀螺儀驅動（任意角度追蹤）
//
//  互補濾波器：angle = 0.98*(angle + gz*dt) + 0.02*atan2(ax,ay)
//    陀螺儀負責短期流暢追蹤（採樣每幀），加速度計校正長期漂移
//
//  若旋轉方向反了，將 QMI_Z_SIGN 改為 -1
//  若靜止角度不正確，嘗試 atan2f(-ax, ay) 或 atan2f(ay, -ax)
// =============================================================================
#pragma once
#include <Wire.h>
#include <math.h>

#define QMI8658_ADDR      0x6B
#define QMI8658_ALT_ADDR  0x6A

#define QMI8658_REG_ID    0x00
#define QMI8658_REG_CTRL2 0x03   // Accel: [6:4]=FS [3:0]=ODR
#define QMI8658_REG_CTRL3 0x04   // Gyro:  [6:4]=FS [3:0]=ODR
#define QMI8658_REG_CTRL7 0x08   // Enable: bit0=aEN bit1=gEN
#define QMI8658_REG_AX_L  0x35   // ACC_XOUT_L (AX=0x35,AY=0x37,AZ=0x39)
#define QMI8658_REG_GZ_L  0x3F   // GYRO_ZOUT_L

// ── 方向校正（若旋轉方向反了，改為 -1）──────────────────────────────────────
#define QMI_Z_SIGN  1

static uint8_t  g_qmi_addr    = QMI8658_ADDR;
static bool     g_qmi_ready   = false;
static float    g_angle_rad   = 0.0f;
static uint32_t g_gyro_last_t = 0;

// ── I2C 讀寫 ──────────────────────────────────────────────────────────────────
static uint8_t qmi_read1(uint8_t reg) {
    Wire.beginTransmission(g_qmi_addr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return 0;
    Wire.requestFrom(g_qmi_addr, (uint8_t)1);
    return Wire.available() ? Wire.read() : 0;
}

static void qmi_write1(uint8_t reg, uint8_t val) {
    Wire.beginTransmission(g_qmi_addr);
    Wire.write(reg);
    Wire.write(val);
    Wire.endTransmission();
}

static int16_t qmi_read16(uint8_t reg_l) {
    uint8_t lo = qmi_read1(reg_l);
    uint8_t hi = qmi_read1(reg_l + 1);
    return (int16_t)((uint16_t)hi << 8 | lo);
}

// ── 初始化（啟用加速度計 + 陀螺儀）─────────────────────────────────────────────
static bool qmi8658_init() {
    const uint8_t addrs[] = { QMI8658_ADDR, QMI8658_ALT_ADDR };
    bool found = false;
    for (uint8_t a : addrs) {
        g_qmi_addr = a;
        if (qmi_read1(QMI8658_REG_ID) == 0x05) { found = true; break; }
    }
    if (!found) { Serial.println("[QMI8658] not found"); return false; }
    Serial.printf("[QMI8658] found @ 0x%02X\n", g_qmi_addr);

    qmi_write1(0x60, 0xB0);              // Soft reset
    delay(50);
    qmi_write1(QMI8658_REG_CTRL2, 0x14); // Accel: ±8g, 58.5Hz
    qmi_write1(QMI8658_REG_CTRL3, 0x56); // Gyro:  ±512 deg/s, 58.5Hz → 64 LSB/(deg/s)
    qmi_write1(QMI8658_REG_CTRL7, 0x03); // Enable accel + gyro
    delay(30);

    // 用加速度計初始化角度（避免上電瞬間大角度跳變）
    int16_t ax0 = qmi_read16(QMI8658_REG_AX_L);
    int16_t ay0 = qmi_read16(QMI8658_REG_AX_L + 2);
    g_angle_rad   = atan2f((float)ax0, (float)ay0);
    g_gyro_last_t = millis();

    g_qmi_ready = true;
    Serial.printf("[QMI8658] OK  accel+gyro  init_angle=%.1f deg\n",
                  g_angle_rad * (180.0f / (float)M_PI));
    return true;
}

// ── 互補濾波器：每幀呼叫，回傳目前旋轉角（弧度，[-pi, +pi]）────────────────────
//   陀螺儀追蹤快速旋轉；加速度計 2% 修正漂移
//   採樣 @ ~16Hz（每 GIF 幀 ~60ms），dt 由 millis() 計算
static float gyro_get_angle() {
    if (!g_qmi_ready) return 0.0f;

    uint32_t now = millis();
    float dt = (now - g_gyro_last_t) * 0.001f;
    g_gyro_last_t = now;
    if (dt < 0.001f || dt > 1.0f) dt = 0.05f;  // clamp 異常值

    // ── 陀螺儀 Z 軸（±512 deg/s，64 LSB/deg/s）──────────────────────────
    int16_t gz_raw = qmi_read16(QMI8658_REG_GZ_L);
    float   gz_dps = QMI_Z_SIGN * ((float)gz_raw / 64.0f);
    float   gyro_angle = g_angle_rad + gz_dps * dt * ((float)M_PI / 180.0f);

    // ── 加速度計 XY → 重力方向角（長期漂移基準）───────────────────────────
    int16_t ax = qmi_read16(QMI8658_REG_AX_L);
    int16_t ay = qmi_read16(QMI8658_REG_AX_L + 2);
    float accel_angle = atan2f((float)ax, (float)ay);

    // ── 互補濾波（處理 ±pi 換行不連續）─────────────────────────────────────
    float diff = accel_angle - gyro_angle;
    while (diff >  (float)M_PI) diff -= 2.0f * (float)M_PI;
    while (diff < -(float)M_PI) diff += 2.0f * (float)M_PI;
    g_angle_rad = gyro_angle + 0.02f * diff;

    // 正規化到 [-pi, +pi]
    while (g_angle_rad >  (float)M_PI) g_angle_rad -= 2.0f * (float)M_PI;
    while (g_angle_rad < -(float)M_PI) g_angle_rad += 2.0f * (float)M_PI;

    // 每 2 秒印一次 debug
    static uint32_t t_dbg = 0;
    if (now - t_dbg >= 2000) {
        t_dbg = now;
        Serial.printf("[QMI8658] angle=%.1fdeg  gz=%d(%.1fdps)  ax=%d ay=%d\n",
                      g_angle_rad * (180.0f / (float)M_PI), gz_raw, gz_dps, ax, ay);
    }
    return g_angle_rad;
}
