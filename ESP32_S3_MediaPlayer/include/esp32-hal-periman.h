/**
 * esp32-hal-periman.h — Arduino ESP32 core 3.x 相容性 shim
 *
 * Arduino ESP32 core 3.0+ 已移除公開的 Peripheral Manager API。
 * GFX Library for Arduino v1.x 的 Arduino_ESP32SPI.h/.cpp 仍使用這些符號。
 * 本 shim 提供空操作的 stub，讓函式庫在 core 3.x 下能正常編譯。
 *
 * 注意：本專案使用 QSPI（Arduino_ESP32QSPI），不依賴 Arduino_ESP32SPI，
 * 因此 stub 行為對功能完全無影響。
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 型別定義（還原 core 2.x 定義的列舉）──────────────────────────── */
typedef enum {
    ESP32_BUS_TYPE_INIT         = 0,
    ESP32_BUS_TYPE_GPIO,
    ESP32_BUS_TYPE_UART,
    ESP32_BUS_TYPE_I2C_MASTER,
    ESP32_BUS_TYPE_I2C_SLAVE,
    ESP32_BUS_TYPE_I2S,
    ESP32_BUS_TYPE_SPI,
    ESP32_BUS_TYPE_SDMMC,
    ESP32_BUS_TYPE_LEDC,
    ESP32_BUS_TYPE_RMT,
    ESP32_BUS_TYPE_SIGMADELTA,
    ESP32_BUS_TYPE_ONE_WIRE,
    ESP32_BUS_TYPE_ETHERNET,
    ESP32_BUS_TYPE_USB,
    ESP32_BUS_TYPE_MAX
} peripheral_bus_type_t;

typedef bool (*perimanDeInitHandle_t)(void *bus);

/* ── Stub 函式（inline，連結時不產生重複符號）───────────────────────── */
static inline bool perimanSetPinBus(uint8_t pin, peripheral_bus_type_t bus_type, void *bus_obj) {
    (void)pin; (void)bus_type; (void)bus_obj;
    return true;
}

static inline void *perimanGetPinBus(uint8_t pin, peripheral_bus_type_t bus_type) {
    (void)pin; (void)bus_type;
    return NULL;
}

static inline bool perimanClearPinBus(uint8_t pin) {
    (void)pin;
    return true;
}

static inline bool perimanSetBusDeinit(peripheral_bus_type_t bus_type, perimanDeInitHandle_t handle) {
    (void)bus_type; (void)handle;
    return true;
}

#ifdef __cplusplus
}
#endif
