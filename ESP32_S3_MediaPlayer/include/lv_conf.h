/**
 * lv_conf.h — LVGL v8.3.x 設定檔
 * 放置在 Arduino sketch 資料夾中，並在 .ino 最前面加上：
 *   #define LV_CONF_INCLUDE_SIMPLE 1
 *   #include <lvgl.h>
 */
#if 1  /* 設為 0 可停用整個設定檔 */

#ifndef LV_CONF_H
#define LV_CONF_H

#include <stdint.h>

/* ── 顏色設定 ─────────────────────────────────────────────────────────── */
#define LV_COLOR_DEPTH     16   /* RGB565 */
#define LV_COLOR_16_SWAP    1   /* ESP32 SPI 傳輸需要高低位元組對調 */
#define LV_COLOR_SCREEN_TRANSP 0

/* ── 記憶體：使用 PSRAM ─────────────────────────────────────────────── */
#define LV_MEM_CUSTOM 1
#if LV_MEM_CUSTOM
  #define LV_MEM_CUSTOM_INCLUDE           "esp_heap_caps.h"
  #define LV_MEM_CUSTOM_ALLOC(s)          heap_caps_malloc(s, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
  #define LV_MEM_CUSTOM_FREE(p)           heap_caps_free(p)
  #define LV_MEM_CUSTOM_REALLOC(p, n)     heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#endif

/* ── HAL 時鐘：使用 Arduino millis() ────────────────────────────────── */
#define LV_TICK_CUSTOM 1
#if LV_TICK_CUSTOM
  #define LV_TICK_CUSTOM_INCLUDE          "Arduino.h"
  #define LV_TICK_CUSTOM_SYS_TIME_EXPR    (millis())
#endif

/* ── 記錄輸出 ────────────────────────────────────────────────────────── */
#define LV_USE_LOG 1
#if LV_USE_LOG
  #define LV_LOG_LEVEL    LV_LOG_LEVEL_WARN
  #define LV_LOG_PRINTF   1
#endif

/* ── 斷言 ────────────────────────────────────────────────────────────── */
#define LV_USE_ASSERT_NULL          1
#define LV_USE_ASSERT_MALLOC        1
#define LV_USE_ASSERT_STYLE         0
#define LV_USE_ASSERT_MEM_INTEGRITY 0
#define LV_USE_ASSERT_OBJ           0

/* ── 效能監控 ────────────────────────────────────────────────────────── */
#define LV_USE_PERF_MONITOR 0
#define LV_USE_MEM_MONITOR  0

/* ── 繪圖 ────────────────────────────────────────────────────────────── */
#define LV_DRAW_COMPLEX 1
#if LV_DRAW_COMPLEX
  #define LV_SHADOW_CACHE_SIZE 0
  #define LV_CIRCLE_CACHE_SIZE 4
#endif
#define LV_IMG_CACHE_DEF_SIZE 0
#define LV_GRADIENT_MAX_STOPS 2
#define LV_GRAD_CACHE_DEF_SIZE 0
#define LV_DITHER_GRADIENT    0
#define LV_DISP_ROT_MAX_BUF   (10*1024)

/* ── GPU — 不使用 ────────────────────────────────────────────────────── */
#define LV_USE_GPU_STM32_DMA2D  0
#define LV_USE_GPU_SWM341_DMA   0
#define LV_USE_GPU_NXP_PXP      0
#define LV_USE_GPU_NXP_VG_LITE  0
#define LV_USE_GPU_SDL          0

/* ── 對齊 ────────────────────────────────────────────────────────────── */
#define LV_ATTRIBUTE_MEM_ALIGN_SIZE   16
#define LV_ATTRIBUTE_MEM_ALIGN        __attribute__((aligned(LV_ATTRIBUTE_MEM_ALIGN_SIZE)))
#define LV_ATTRIBUTE_LARGE_CONST
#define LV_ATTRIBUTE_LARGE_RAM_ARRAY
#define LV_ATTRIBUTE_FAST_MEM
#define LV_ATTRIBUTE_DMA
#define LV_EXPORT_CONST_INT(int_value) struct _silence_gcc_warning

/* ── 解析度上限（實際由驅動程式設定）──────────────────────────────── */
#define LV_HOR_RES_MAX 360
#define LV_VER_RES_MAX 360

/* ── 字型 ────────────────────────────────────────────────────────────── */
#define LV_FONT_MONTSERRAT_8   0
#define LV_FONT_MONTSERRAT_10  0
#define LV_FONT_MONTSERRAT_12  1
#define LV_FONT_MONTSERRAT_14  1
#define LV_FONT_MONTSERRAT_16  1
#define LV_FONT_MONTSERRAT_18  1
#define LV_FONT_MONTSERRAT_20  1
#define LV_FONT_MONTSERRAT_22  0
#define LV_FONT_MONTSERRAT_24  1
#define LV_FONT_MONTSERRAT_26  0
#define LV_FONT_MONTSERRAT_28  1
#define LV_FONT_MONTSERRAT_30  0
#define LV_FONT_MONTSERRAT_32  0
#define LV_FONT_MONTSERRAT_34  0
#define LV_FONT_MONTSERRAT_36  0
#define LV_FONT_MONTSERRAT_38  0
#define LV_FONT_MONTSERRAT_40  0
#define LV_FONT_MONTSERRAT_42  0
#define LV_FONT_MONTSERRAT_44  0
#define LV_FONT_MONTSERRAT_46  0
#define LV_FONT_MONTSERRAT_48  0
#define LV_FONT_MONTSERRAT_SUBPX 0
#define LV_FONT_UNSCII_8    0
#define LV_FONT_UNSCII_16   0
#define LV_FONT_CUSTOM_DECLARE
#define LV_FONT_DEFAULT &lv_font_montserrat_16

/* ── 文字格式 ────────────────────────────────────────────────────────── */
#define LV_TXT_ENC LV_TXT_ENC_UTF8
#define LV_TXT_BREAK_CHARS " "
#define LV_TXT_LINE_BREAK_LONG_LEN 0
#define LV_TXT_LINE_BREAK_LONG_PRE_MIN_LEN 3
#define LV_TXT_LINE_BREAK_LONG_POST_MIN_LEN 3
#define LV_TXT_COLOR_CMD "#"
#define LV_USE_BIDI     0
#define LV_USE_ARABIC_PERSIAN_CHARS 0

/* ── 小工具（Widgets）─────────────────────────────────────────────── */
#define LV_USE_ARC          1
#define LV_USE_BAR          1
#define LV_USE_BTN          1
#define LV_USE_BTNMATRIX    1
#define LV_USE_CANVAS       0
#define LV_USE_CHECKBOX     1
#define LV_USE_DROPDOWN     1
#define LV_USE_IMG          1
#define LV_USE_LABEL        1
#if LV_USE_LABEL
  #define LV_LABEL_TEXT_SELECTION 1
  #define LV_LABEL_LONG_TXT_HINT  1
#endif
#define LV_USE_LINE         1
#define LV_USE_ROLLER       1
#if LV_USE_ROLLER
  #define LV_ROLLER_INF_PAGES 7
#endif
#define LV_USE_SLIDER       1
#define LV_USE_SWITCH       1
#define LV_USE_TEXTAREA     0
#define LV_USE_TABLE        0

/* ── 額外元件 ────────────────────────────────────────────────────────── */
#define LV_USE_ANIMIMG      1
#define LV_USE_CALENDAR     0
#define LV_USE_CHART        0
#define LV_USE_COLORWHEEL   0
#define LV_USE_IMGBTN       1
#define LV_USE_KEYBOARD     0
#define LV_USE_LED          1
#define LV_USE_LIST         1
#define LV_USE_MENU         1
#define LV_USE_METER        0
#define LV_USE_MSGBOX       1
#define LV_USE_SPINBOX      0
#define LV_USE_SPINNER      1
#define LV_USE_TABVIEW      1
#define LV_USE_TILEVIEW     0
#define LV_USE_WIN          0

/* ── 佈景主題 ────────────────────────────────────────────────────────── */
#define LV_USE_THEME_DEFAULT 1
#if LV_USE_THEME_DEFAULT
  #define LV_THEME_DEFAULT_DARK       1
  #define LV_THEME_DEFAULT_GROW       1
  #define LV_THEME_DEFAULT_TRANSITION_TIME 80
#endif
#define LV_USE_THEME_SIMPLE   0
#define LV_USE_THEME_MONO     0

/* ── 版面 ────────────────────────────────────────────────────────────── */
#define LV_USE_FLEX  1
#define LV_USE_GRID  1

/* ── 作業系統 ────────────────────────────────────────────────────────── */
#define LV_USE_OS LV_OS_NONE

#endif  /* LV_CONF_H */
#endif  /* End of "if 1" */
