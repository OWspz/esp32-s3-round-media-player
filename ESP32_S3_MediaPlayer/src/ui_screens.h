// =============================================================================
// ui_screens.h — LVGL v8 媒體播放器 UI
//   · 首頁：音樂 / 照片 / 影片 三個頁籤
//   · 音樂頁：檔案列表 + 播放控制列
//   · 照片頁：檔案列表 + 全螢幕顯示（BMP/JPEG）
//   · 影片頁：檔案列表 + MJPEG 播放
// =============================================================================
#pragma once
#include <lvgl.h>
#include <JPEGDEC.h>        // JPEG 解碼（需安裝 JPEGDEC 函式庫）
#include <SD.h>
#include "sd_manager.h"
#include "audio_driver.h"
#include "display_driver.h"

// =============================================================================
// ── 前向宣告 ──────────────────────────────────────────────────────────────
// =============================================================================
static void ui_build_music_tab(lv_obj_t *parent);
static void ui_build_photo_tab(lv_obj_t *parent);
static void ui_build_video_tab(lv_obj_t *parent);
static void photo_show_full(const char *path);

// =============================================================================
// ── 全域 UI 物件 ─────────────────────────────────────────────────────────
// =============================================================================
// 頁面管理（圓形螢幕使用底部導覽列，取代頂部 tabview）
static lv_obj_t *g_pages[3]    = {nullptr, nullptr, nullptr};
static int        g_current_page = 0;

// 音樂 Tab
static lv_obj_t *g_music_list    = nullptr;
static lv_obj_t *g_music_title   = nullptr;
static lv_obj_t *g_music_progress= nullptr;
static lv_obj_t *g_music_btn_pp  = nullptr;   // Play / Pause
static lv_obj_t *g_music_vol_lbl = nullptr;

// 照片 Tab
static lv_obj_t *g_photo_list    = nullptr;
static lv_obj_t *g_photo_full    = nullptr;   // 全螢幕容器
static lv_obj_t *g_photo_canvas  = nullptr;

// 影片 Tab
static lv_obj_t *g_video_list    = nullptr;
static lv_obj_t *g_video_area    = nullptr;

// JPEG 解碼器
static JPEGDEC g_jpeg;
static int16_t g_jpeg_x_ofs = 0, g_jpeg_y_ofs = 0;

// 影片播放狀態（MJPEG）
static volatile bool g_video_playing = false;
static File          g_mjpeg_file;

// =============================================================================
// ── UI 回呼：從 audio_driver 通知 track 結束 ─────────────────────────────
// =============================================================================
void ui_on_track_end() {
    // 自動播放下一首
    extern FileList g_music_files;
    extern int g_current_index;
    if (g_current_index >= 0 && g_current_index + 1 < g_music_files.count) {
        int next = g_current_index + 1;
        audio_play(g_music_files.paths[next], next);
        ui_update_song_title(sd_basename(g_music_files.paths[next]));
    } else {
        audio_stop();
        if (g_music_btn_pp) lv_label_set_text(lv_obj_get_child(g_music_btn_pp, 0), LV_SYMBOL_PLAY);
        if (g_music_title)  lv_label_set_text(g_music_title, "— 播放結束 —");
    }
}

void ui_update_song_title(const char *name) {
    if (g_music_title) lv_label_set_text(g_music_title, name);
    if (g_music_btn_pp) lv_label_set_text(lv_obj_get_child(g_music_btn_pp, 0), LV_SYMBOL_PAUSE);
}

// =============================================================================
// ── JPEG 解碼回呼（像素繪到螢幕）─────────────────────────────────────────
// =============================================================================
static int jpeg_draw_callback(JPEGDRAW *pDraw) {
    display_push_image(
        pDraw->x + g_jpeg_x_ofs,
        pDraw->y + g_jpeg_y_ofs,
        pDraw->iWidth,
        pDraw->iHeight,
        (const uint16_t *)pDraw->pPixels
    );
    return 1;
}

// =============================================================================
// ── 照片顯示（全螢幕）────────────────────────────────────────────────────
// =============================================================================
static void photo_show_full(const char *path) {
    lv_obj_clear_flag(g_photo_full, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_photo_list,   LV_OBJ_FLAG_HIDDEN);
    lv_task_handler();

    display_fill_screen(TFT_BLACK);

    // JPEGDEC 1.8.x API: open(File&, callback)
    File f = SD.open(path);
    if (f && g_jpeg.open(f, jpeg_draw_callback)) {
        int iw = g_jpeg.getWidth();
        int ih = g_jpeg.getHeight();
        // 選擇縮放比例：0=全尺寸, 1=1/2, 2=1/4
        int scale = 0;
        if (iw > SCREEN_WIDTH  || ih > SCREEN_HEIGHT) scale = 1;
        if ((iw >> 1) > SCREEN_WIDTH || (ih >> 1) > SCREEN_HEIGHT) scale = 2;
        int dw = iw >> scale;
        int dh = ih >> scale;
        g_jpeg_x_ofs = (int16_t)((SCREEN_WIDTH  - dw) / 2);
        g_jpeg_y_ofs = (int16_t)((SCREEN_HEIGHT - dh) / 2);
        if (g_jpeg_x_ofs < 0) g_jpeg_x_ofs = 0;
        if (g_jpeg_y_ofs < 0) g_jpeg_y_ofs = 0;
        g_jpeg.decode(0, 0, scale);   // 0=full, JPEG_SCALE_HALF=1, JPEG_SCALE_QUARTER=2
        f.close();
    } else if (f) {
        f.close();
    }
}

// =============================================================================
// ── 音樂 Tab 回呼 ─────────────────────────────────────────────────────────
// =============================================================================
static void music_list_cb(lv_event_t *e) {
    lv_obj_t *list  = (lv_obj_t *)lv_event_get_target(e);
    lv_obj_t *btn   = (lv_obj_t *)lv_event_get_param(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (idx < 0 || idx >= g_music_files.count) return;

    audio_play(g_music_files.paths[idx], idx);
    ui_update_song_title(sd_basename(g_music_files.paths[idx]));
}

static void music_pp_cb(lv_event_t *e) {
    if (!audio_has_track()) return;
    audio_pause_resume();
    const char *sym = audio_is_paused() ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE;
    lv_label_set_text(lv_obj_get_child(g_music_btn_pp, 0), sym);
}

static void music_prev_cb(lv_event_t *e) {
    if (g_current_index <= 0) return;
    int prev = g_current_index - 1;
    audio_play(g_music_files.paths[prev], prev);
    ui_update_song_title(sd_basename(g_music_files.paths[prev]));
}

static void music_next_cb(lv_event_t *e) {
    if (g_current_index < 0 || g_current_index + 1 >= g_music_files.count) return;
    int next = g_current_index + 1;
    audio_play(g_music_files.paths[next], next);
    ui_update_song_title(sd_basename(g_music_files.paths[next]));
}

static void music_vol_down_cb(lv_event_t *e) {
    audio_set_volume(audio_get_volume() - 2);
    if (g_music_vol_lbl) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", audio_get_volume());
        lv_label_set_text(g_music_vol_lbl, buf);
    }
}

static void music_vol_up_cb(lv_event_t *e) {
    audio_set_volume(audio_get_volume() + 2);
    if (g_music_vol_lbl) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", audio_get_volume());
        lv_label_set_text(g_music_vol_lbl, buf);
    }
}

// =============================================================================
// ── 照片 Tab 回呼 ─────────────────────────────────────────────────────────
// =============================================================================
static void photo_list_cb(lv_event_t *e) {
    lv_obj_t *btn = (lv_obj_t *)lv_event_get_param(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (idx < 0 || idx >= g_image_files.count) return;
    photo_show_full(g_image_files.paths[idx]);
}

static void photo_full_click_cb(lv_event_t *e) {
    // 點擊全螢幕照片 → 返回列表
    lv_obj_add_flag(g_photo_full,  LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(g_photo_list, LV_OBJ_FLAG_HIDDEN);
}

// =============================================================================
// ── 影片 Tab 回呼 ─────────────────────────────────────────────────────────
// =============================================================================
static void video_list_cb(lv_event_t *e) {
    lv_obj_t *btn = (lv_obj_t *)lv_event_get_param(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (idx < 0 || idx >= g_video_files.count) return;

    // 開始播放 MJPEG（在 loop() 裡逐格繪製）
    if (g_mjpeg_file) g_mjpeg_file.close();
    g_mjpeg_file = SD.open(g_video_files.paths[idx]);
    if (g_mjpeg_file) {
        g_video_playing = true;
        audio_stop();   // 播影片時先停止音樂
        lv_obj_clear_flag(g_video_area, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_video_list,   LV_OBJ_FLAG_HIDDEN);
    }
}

static void video_area_click_cb(lv_event_t *e) {
    // 點擊影片畫面 → 停止並返回列表
    g_video_playing = false;
    if (g_mjpeg_file) g_mjpeg_file.close();
    lv_obj_add_flag(g_video_area,    LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(g_video_list,  LV_OBJ_FLAG_HIDDEN);
}

// =============================================================================
// ── 建立音樂 Tab 內容 ─────────────────────────────────────────────────────
// =============================================================================
static void ui_build_music_tab(lv_obj_t *parent) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(parent, 4, 0);
    lv_obj_set_style_pad_row(parent, 4, 0);

    // 歌曲名稱標題
    g_music_title = lv_label_create(parent);
    lv_label_set_text(g_music_title, "— 選擇一首歌 —");
    lv_obj_set_style_text_font(g_music_title, &lv_font_montserrat_16, 0);
    lv_label_set_long_mode(g_music_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(g_music_title, SCREEN_WIDTH - 8);

    // 進度弧形
    g_music_progress = lv_arc_create(parent);
    lv_arc_set_range(g_music_progress, 0, 100);
    lv_arc_set_value(g_music_progress, 0);
    lv_obj_set_size(g_music_progress, 70, 70);
    lv_obj_set_style_arc_width(g_music_progress, 6, LV_PART_INDICATOR);
    lv_obj_clear_flag(g_music_progress, LV_OBJ_FLAG_CLICKABLE);

    // 控制列（Prev / Play-Pause / Next）
    lv_obj_t *ctrl_row = lv_obj_create(parent);
    lv_obj_set_size(ctrl_row, SCREEN_WIDTH - 8, 50);
    lv_obj_set_flex_flow(ctrl_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ctrl_row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(ctrl_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(ctrl_row, 2, 0);

    // Prev
    lv_obj_t *btn_prev = lv_btn_create(ctrl_row);
    lv_obj_set_size(btn_prev, 50, 40);
    lv_label_set_text(lv_label_create(btn_prev), LV_SYMBOL_PREV);
    lv_obj_add_event_cb(btn_prev, music_prev_cb, LV_EVENT_CLICKED, nullptr);

    // Play / Pause
    g_music_btn_pp = lv_btn_create(ctrl_row);
    lv_obj_set_size(g_music_btn_pp, 60, 40);
    lv_label_set_text(lv_label_create(g_music_btn_pp), LV_SYMBOL_PLAY);
    lv_obj_add_event_cb(g_music_btn_pp, music_pp_cb, LV_EVENT_CLICKED, nullptr);

    // Next
    lv_obj_t *btn_next = lv_btn_create(ctrl_row);
    lv_obj_set_size(btn_next, 50, 40);
    lv_label_set_text(lv_label_create(btn_next), LV_SYMBOL_NEXT);
    lv_obj_add_event_cb(btn_next, music_next_cb, LV_EVENT_CLICKED, nullptr);

    // 音量列
    lv_obj_t *vol_row = lv_obj_create(parent);
    lv_obj_set_size(vol_row, SCREEN_WIDTH - 8, 40);
    lv_obj_set_flex_flow(vol_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(vol_row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(vol_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(vol_row, 2, 0);

    lv_obj_t *vol_dn = lv_btn_create(vol_row);
    lv_obj_set_size(vol_dn, 40, 32);
    lv_label_set_text(lv_label_create(vol_dn), LV_SYMBOL_MINUS);
    lv_obj_add_event_cb(vol_dn, music_vol_down_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *vol_icon = lv_label_create(vol_row);
    lv_label_set_text(vol_icon, LV_SYMBOL_VOLUME_MID);

    g_music_vol_lbl = lv_label_create(vol_row);
    char vbuf[8]; snprintf(vbuf, sizeof(vbuf), "%d", audio_get_volume());
    lv_label_set_text(g_music_vol_lbl, vbuf);

    lv_obj_t *vol_up = lv_btn_create(vol_row);
    lv_obj_set_size(vol_up, 40, 32);
    lv_label_set_text(lv_label_create(vol_up), LV_SYMBOL_PLUS);
    lv_obj_add_event_cb(vol_up, music_vol_up_cb, LV_EVENT_CLICKED, nullptr);

    // 分隔線
    lv_obj_t *line = lv_obj_create(parent);
    lv_obj_set_size(line, SCREEN_WIDTH - 8, 2);

    // 音樂列表
    g_music_list = lv_list_create(parent);
    lv_obj_set_size(g_music_list, SCREEN_WIDTH - 8, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(g_music_list, 1);

    for (int i = 0; i < g_music_files.count; i++) {
        lv_obj_t *btn = lv_list_add_btn(g_music_list,
                                         LV_SYMBOL_AUDIO,
                                         sd_basename(g_music_files.paths[i]));
        lv_obj_set_user_data(btn, (void*)(intptr_t)i);
        lv_obj_add_event_cb(g_music_list, music_list_cb, LV_EVENT_CLICKED, nullptr);
    }

    if (g_music_files.count == 0) {
        lv_obj_t *empty = lv_label_create(parent);
        lv_label_set_text(empty, "SD 卡上沒有音樂檔案\n(.mp3 / .wav)");
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    }
}

// =============================================================================
// ── 建立照片 Tab 內容 ─────────────────────────────────────────────────────
// =============================================================================
static void ui_build_photo_tab(lv_obj_t *parent) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(parent, 4, 0);

    // 照片列表（可滾動）
    g_photo_list = lv_list_create(parent);
    lv_obj_set_size(g_photo_list, SCREEN_WIDTH - 8, lv_pct(100));
    lv_obj_set_flex_grow(g_photo_list, 1);

    for (int i = 0; i < g_image_files.count; i++) {
        lv_obj_t *btn = lv_list_add_btn(g_photo_list,
                                         LV_SYMBOL_IMAGE,
                                         sd_basename(g_image_files.paths[i]));
        lv_obj_set_user_data(btn, (void*)(intptr_t)i);
        lv_obj_add_event_cb(g_photo_list, photo_list_cb, LV_EVENT_CLICKED, nullptr);
    }

    if (g_image_files.count == 0) {
        lv_obj_t *empty = lv_label_create(parent);
        lv_label_set_text(empty, "SD 卡上沒有圖片\n(.jpg / .bmp)");
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    }

    // 全螢幕覆蓋層（初始隱藏）
    g_photo_full = lv_obj_create(parent);
    lv_obj_set_size(g_photo_full, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(g_photo_full, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(g_photo_full, LV_OPA_COVER, 0);
    lv_obj_align(g_photo_full, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_add_flag(g_photo_full, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(g_photo_full, photo_full_click_cb, LV_EVENT_CLICKED, nullptr);

    // 提示標籤（點擊返回）
    lv_obj_t *hint = lv_label_create(g_photo_full);
    lv_label_set_text(hint, "點擊返回");
    lv_obj_set_style_text_color(hint, lv_color_white(), 0);
    lv_obj_set_style_text_opa(hint, LV_OPA_50, 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);
}

// =============================================================================
// ── 建立影片 Tab 內容 ─────────────────────────────────────────────────────
// =============================================================================
static void ui_build_video_tab(lv_obj_t *parent) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(parent, 4, 0);

    // 影片列表
    g_video_list = lv_list_create(parent);
    lv_obj_set_size(g_video_list, SCREEN_WIDTH - 8, lv_pct(100));
    lv_obj_set_flex_grow(g_video_list, 1);

    for (int i = 0; i < g_video_files.count; i++) {
        lv_obj_t *btn = lv_list_add_btn(g_video_list,
                                         LV_SYMBOL_VIDEO,
                                         sd_basename(g_video_files.paths[i]));
        lv_obj_set_user_data(btn, (void*)(intptr_t)i);
        lv_obj_add_event_cb(g_video_list, video_list_cb, LV_EVENT_CLICKED, nullptr);
    }

    if (g_video_files.count == 0) {
        lv_obj_t *empty = lv_label_create(parent);
        lv_label_set_text(empty, "SD 卡上沒有影片\n(.mjpeg / .avi)");
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    }

    // 影片播放區域（初始隱藏）
    g_video_area = lv_obj_create(parent);
    lv_obj_set_size(g_video_area, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(g_video_area, lv_color_black(), 0);
    lv_obj_align(g_video_area, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_add_flag(g_video_area, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(g_video_area, video_area_click_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *hint = lv_label_create(g_video_area);
    lv_label_set_text(hint, LV_SYMBOL_STOP " 點擊停止");
    lv_obj_set_style_text_color(hint, lv_color_white(), 0);
    lv_obj_set_style_text_opa(hint, LV_OPA_50, 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);
}

// =============================================================================
// ── 頁面切換與底部導覽列（圓形螢幕專用）──────────────────────────────────
// =============================================================================
static void ui_show_page(int idx) {
    for (int i = 0; i < 3; i++) {
        if (!g_pages[i]) continue;
        if (i == idx) lv_obj_clear_flag(g_pages[i], LV_OBJ_FLAG_HIDDEN);
        else          lv_obj_add_flag  (g_pages[i], LV_OBJ_FLAG_HIDDEN);
    }
    g_current_page = idx;
}

static void nav_btn_cb(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    ui_show_page(idx);
}

// =============================================================================
// ── 主 UI 建立入口 ────────────────────────────────────────────────────────
// =============================================================================
void ui_create() {
    lv_theme_t *th = lv_theme_default_init(
        lv_disp_get_default(),
        lv_palette_main(LV_PALETTE_BLUE),
        lv_palette_main(LV_PALETTE_CYAN),
        true, &lv_font_montserrat_14
    );
    lv_disp_set_theme(lv_disp_get_default(), th);

    lv_obj_t *scr = lv_scr_act();

    // ── 3 個頁面容器（全部隱藏，ui_show_page 控制顯示）─────────────────────
    for (int i = 0; i < 3; i++) {
        g_pages[i] = lv_obj_create(scr);
        lv_obj_set_size(g_pages[i], SCREEN_WIDTH, PAGE_H);
        lv_obj_set_pos (g_pages[i], 0, 0);
        lv_obj_set_style_pad_all     (g_pages[i], 0, 0);
        lv_obj_set_style_border_width(g_pages[i], 0, 0);
        lv_obj_set_style_radius      (g_pages[i], 0, 0);
        lv_obj_add_flag(g_pages[i], LV_OBJ_FLAG_HIDDEN);
    }

    ui_build_music_tab(g_pages[0]);
    ui_build_photo_tab(g_pages[1]);
    ui_build_video_tab(g_pages[2]);

    // ── 底部導覽列（置中，200px 寬，圓形螢幕可見範圍內）─────────────────────
    lv_obj_t *nav = lv_obj_create(scr);
    lv_obj_set_size(nav, 200, 50);
    lv_obj_align(nav, LV_ALIGN_BOTTOM_MID, 0, -13);  // y=297-347，圓內可見
    lv_obj_set_flex_flow(nav, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(nav, LV_FLEX_ALIGN_SPACE_EVENLY,
                               LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(nav, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(nav, 4, 0);
    lv_obj_set_style_radius (nav, 25, 0);

    static const char *nav_sym[3] = {
        LV_SYMBOL_AUDIO, LV_SYMBOL_IMAGE, LV_SYMBOL_VIDEO
    };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_btn_create(nav);
        lv_obj_set_size(b, 54, 40);
        lv_label_set_text(lv_label_create(b), nav_sym[i]);
        lv_obj_add_event_cb(b, nav_btn_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
    }

    ui_show_page(0);  // 預設開啟音樂頁
}

// =============================================================================
// ── 定期更新（在 loop() 中呼叫）─────────────────────────────────────────
// =============================================================================
void ui_update() {
    // 更新音樂進度條
    if (g_music_progress && audio_has_track()) {
        uint32_t dur = audio_duration();
        uint32_t pos = audio_position();
        if (dur > 0) {
            int pct = (int)((pos * 100UL) / dur);
            lv_arc_set_value(g_music_progress, pct);
        }
        // 更新播放/暫停按鈕圖示
        if (g_music_btn_pp) {
            const char *sym = audio_is_playing() ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
            lv_label_set_text(lv_obj_get_child(g_music_btn_pp, 0), sym);
        }
    }

    // 播放 MJPEG 下一格（簡單逐格讀取 JPEG）
    if (g_video_playing && g_mjpeg_file) {
        // 讀取 MJPEG 格式中每個 JPEG 幀（以 0xFF 0xD8 開頭偵測）
        uint8_t buf[2];
        bool found = false;
        while (g_mjpeg_file.available() >= 2) {
            g_mjpeg_file.read(buf, 2);
            if (buf[0] == 0xFF && buf[1] == 0xD8) {
                // 找到 JPEG SOI；向前退 2 byte
                g_mjpeg_file.seek(g_mjpeg_file.position() - 2);
                found = true;
                break;
            }
        }
        if (!found) {
            // 影片結束
            g_video_playing = false;
            g_mjpeg_file.close();
            lv_obj_add_flag(g_video_area,   LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(g_video_list, LV_OBJ_FLAG_HIDDEN);
        }
    }
}
