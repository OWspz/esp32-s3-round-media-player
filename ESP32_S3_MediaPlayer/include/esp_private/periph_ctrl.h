/**
 * esp_private/periph_ctrl.h — 相容性 shim
 *
 * 此路徑在較舊版本的 ESP-IDF（Arduino ESP32 core 2.x/early 3.x）不存在，
 * 實際的 periph_ctrl.h 位在 driver/periph_ctrl.h。
 * 此 shim 轉發到正確的位置，讓 GFX Library 在各 ESP-IDF 版本下都能編譯。
 */
#pragma once
#include "driver/periph_ctrl.h"
