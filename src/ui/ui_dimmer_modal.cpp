#include "ui_dimmer_modal.h"
#include "../config.h"
#include "../mqtt_manager.h"
#include "../wifi_manager.h" // For mqtt publishing
#include "ui_helpers.h"
#include "ui_screens.h"
#include "../lang.h"
#include <Arduino.h>
#include <lvgl.h>

lv_obj_t *ui_DimmerModal = NULL;
lv_obj_t *dimmer_slider = NULL;
lv_obj_t *dimmer_pct_label = NULL;
int current_dimmer_device_index = -1;

// --- Callbacks ---

// Fade-in driver — animate overall opacity so the card and its controls fade
// together rather than children popping in ahead of the background.
static void modal_fade_anim_cb(void *obj, int32_t v) {
  lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

static void modal_close_cb(lv_event_t *e) {
  if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
    hide_dimmer_modal();
  }
}

static void apply_dimmer_value(int val) {
  if (current_dimmer_device_index < 0 ||
      current_dimmer_device_index >= deviceCount)
    return;
  if (val < 0) val = 0;
  if (val > 100) val = 100;
  if (dimmer_slider)
    lv_slider_set_value(dimmer_slider, val, LV_ANIM_OFF);
  if (dimmer_pct_label) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%d%%", val);
    lv_label_set_text(dimmer_pct_label, buf);
  }
  set_device_level(current_dimmer_device_index, val);
}

static void dimmer_preset_cb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
  int val = (int)(ptrdiff_t)lv_event_get_user_data(e);
  apply_dimmer_value(val);
}

static void slider_event_cb(lv_event_t *e) {
  lv_event_code_t code = lv_event_get_code(e);
  lv_obj_t *slider = lv_event_get_target(e);

  // Update percentage label in real-time
  if (code == LV_EVENT_VALUE_CHANGED) {
    int val = lv_slider_get_value(slider);
    char buf[16];
    snprintf(buf, sizeof(buf), "%d%%", val);
    lv_label_set_text(dimmer_pct_label, buf);
  }

  // Publish via set_device_level() on release so local state, power ON/OFF,
  // pending indicator, and the dashboard tile bar all stay in sync.
  if (code == LV_EVENT_RELEASED) {
    apply_dimmer_value(lv_slider_get_value(slider));
  }
}

// --- UI Builders ---

void hide_dimmer_modal() {
  if (ui_DimmerModal) {
    lv_obj_del(ui_DimmerModal);
    ui_DimmerModal = NULL;
    dimmer_slider = NULL;
    dimmer_pct_label = NULL;
    current_dimmer_device_index = -1;
  }
}

void update_dimmer_modal_value(int device_index, int brightness) {
  if (ui_DimmerModal && current_dimmer_device_index == device_index &&
      dimmer_slider) {
    lv_slider_set_value(dimmer_slider, brightness, LV_ANIM_OFF);
    if (dimmer_pct_label) {
      char buf[16];
      snprintf(buf, sizeof(buf), "%d%%", brightness);
      lv_label_set_text(dimmer_pct_label, buf);
    }
  }
}

void build_dimmer_modal(int device_index) {
  if (device_index < 0 || device_index >= deviceCount)
    return;

  // If already open, close it first to recreate
  if (ui_DimmerModal) {
    hide_dimmer_modal();
  }

  current_dimmer_device_index = device_index;

  // 1. Full-screen overlay on lv_layer_top() blocks touches to background
  ui_DimmerModal = lv_obj_create(lv_layer_top());
  lv_obj_set_size(ui_DimmerModal, SCREEN_WIDTH, SCREEN_HEIGHT);
  lv_obj_set_style_bg_color(ui_DimmerModal, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(ui_DimmerModal, LV_OPA_70, 0);
  lv_obj_set_style_border_width(ui_DimmerModal, 0, 0);
  lv_obj_set_style_radius(ui_DimmerModal, 0, 0);
  lv_obj_set_style_pad_all(ui_DimmerModal, 0, 0);
  lv_obj_clear_flag(ui_DimmerModal, LV_OBJ_FLAG_SCROLLABLE);

  // Click overlay to close
  lv_obj_add_event_cb(ui_DimmerModal, modal_close_cb, LV_EVENT_CLICKED, NULL);

  // 2. Modal card — elevated surface with room for header, slider, presets & sleep timer
  const int card_w = UI_MODAL_W + 20; // 380 px (340 px inner)
  const int card_h = 274;
  lv_obj_t *panel = lv_obj_create(ui_DimmerModal);
  lv_obj_set_size(panel, card_w, card_h);
  lv_obj_center(panel);
  lv_obj_set_style_bg_color(panel, lv_color_hex(CLR_HEX_SURFACE_1), 0);
  lv_obj_set_style_bg_grad_dir(panel, LV_GRAD_DIR_NONE, 0);
  lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(panel, lv_color_hex(CLR_HEX_HAIRLINE), 0);
  lv_obj_set_style_border_width(panel, 1, 0);
  lv_obj_set_style_border_opa(panel, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(panel, UI_CARD_RADIUS, 0);
  lv_obj_set_style_shadow_color(panel, lv_color_black(), 0);
  lv_obj_set_style_shadow_width(panel, 40, 0);
  lv_obj_set_style_shadow_ofs_y(panel, 10, 0);
  lv_obj_set_style_shadow_opa(panel, LV_OPA_60, 0);
  lv_obj_set_style_pad_all(panel, 20, 0);
  lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);

  // 3. Header — title on left, percentage & explicit close button on right
  lv_obj_t *title = lv_label_create(panel);
  lv_label_set_text(title, devices[device_index].name);
  lv_obj_set_style_text_font(title, &lv_font_montserrat_18, 0);
  lv_obj_set_style_text_color(title, lv_color_hex(CLR_HEX_TEXT_HI), 0);
  lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
  // Reserve 120 px on right for "100%" (72 px) + gap + close button (34 px)
  lv_obj_set_width(title, card_w - 40 - 120);
  lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

  lv_obj_t *subtitle = lv_label_create(panel);
  lv_label_set_text(subtitle, L(L_BRIGHTNESS_CTRL));
  lv_obj_set_style_text_font(subtitle, &lv_font_montserrat_12, 0);
  lv_obj_set_style_text_color(subtitle, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
  lv_obj_align(subtitle, LV_ALIGN_TOP_LEFT, 0, 24);

  // Close button — 34x34 explicit dismiss target
  lv_obj_t *btn_close = lv_btn_create(panel);
  lv_obj_set_size(btn_close, 34, 34);
  lv_obj_align(btn_close, LV_ALIGN_TOP_RIGHT, 0, -2);
  lv_obj_set_style_bg_color(btn_close, lv_color_hex(CLR_HEX_PILL_BG), 0);
  lv_obj_set_style_bg_opa(btn_close, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(btn_close, lv_color_hex(CLR_HEX_HAIRLINE), 0);
  lv_obj_set_style_border_width(btn_close, 1, 0);
  lv_obj_set_style_radius(btn_close, 10, 0);
  lv_obj_set_style_shadow_width(btn_close, 0, 0);
  lv_obj_add_event_cb(btn_close, modal_close_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *lbl_x = lv_label_create(btn_close);
  lv_label_set_text(lbl_x, LV_SYMBOL_CLOSE);
  lv_obj_set_style_text_font(lbl_x, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(lbl_x, lv_color_hex(CLR_HEX_TEXT_MID), 0);
  lv_obj_center(lbl_x);

  // 4. Percentage readout — placed cleanly left of the close button
  dimmer_pct_label = lv_label_create(panel);
  int cur_val = devices[device_index].status ? devices[device_index].brightness : 0;
  char buf[16];
  snprintf(buf, sizeof(buf), "%d%%", cur_val);
  lv_label_set_text(dimmer_pct_label, buf);
  lv_obj_set_style_text_font(dimmer_pct_label, &lv_font_montserrat_24, 0);
  lv_obj_set_style_text_color(dimmer_pct_label, lv_color_hex(CLR_HEX_ACCENT), 0);
  lv_obj_align(dimmer_pct_label, LV_ALIGN_TOP_RIGHT, -42, 0);

  // 5. Slider — thick enough to drive with a thumb
  dimmer_slider = lv_slider_create(panel);
  lv_obj_set_size(dimmer_slider, card_w - 40, 38);
  lv_obj_align(dimmer_slider, LV_ALIGN_TOP_MID, 0, 56);
  lv_slider_set_range(dimmer_slider, 0, 100);
  lv_slider_set_value(dimmer_slider, cur_val, LV_ANIM_OFF);
  ui_style_slider(dimmer_slider);
  lv_obj_set_style_pad_all(dimmer_slider, 4, LV_PART_KNOB); // knob > track
  lv_obj_add_event_cb(dimmer_slider, slider_event_cb, LV_EVENT_ALL, NULL);

  // 6. Quick presets row: OFF, 25%, 50%, 75%, 100%
  lv_obj_t *preset_row = lv_obj_create(panel);
  lv_obj_set_size(preset_row, card_w - 40, 36);
  lv_obj_align(preset_row, LV_ALIGN_TOP_MID, 0, 114);
  lv_obj_set_style_bg_opa(preset_row, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(preset_row, 0, 0);
  lv_obj_set_style_pad_all(preset_row, 0, 0);
  lv_obj_set_flex_flow(preset_row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(preset_row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                        LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_clear_flag(preset_row, LV_OBJ_FLAG_SCROLLABLE);

  static const int PRESETS[5] = {0, 25, 50, 75, 100};
  static const char *PRESET_LBLS[5] = {nullptr, "25%", "50%", "75%", "100%"};
  for (int p = 0; p < 5; p++) {
    lv_obj_t *pb = lv_btn_create(preset_row);
    lv_obj_set_size(pb, 62, 34);
    lv_obj_set_style_radius(pb, 9, 0);
    lv_obj_set_style_shadow_width(pb, 0, 0);
    lv_obj_set_style_border_width(pb, 1, 0);
    if (p == 0) {
      lv_obj_set_style_bg_color(pb, lv_color_hex(CLR_HEX_SURFACE_2), 0);
      lv_obj_set_style_border_color(pb, lv_color_hex(CLR_HEX_DANGER), 0);
    } else {
      lv_obj_set_style_bg_color(pb, lv_color_hex(CLR_HEX_PILL_BG), 0);
      lv_obj_set_style_border_color(pb, lv_color_hex(CLR_HEX_PILL_BORDER), 0);
    }
    lv_obj_set_style_bg_color(pb, lv_color_hex(CLR_HEX_ACCENT), LV_STATE_PRESSED);
    lv_obj_add_event_cb(pb, dimmer_preset_cb, LV_EVENT_CLICKED,
                        (void *)(ptrdiff_t)PRESETS[p]);
    lv_obj_t *pl = lv_label_create(pb);
    lv_label_set_text(pl, p == 0 ? L(L_OFF) : PRESET_LBLS[p]);
    lv_obj_set_style_text_font(pl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(pl, p == 0 ? lv_color_hex(CLR_HEX_DANGER_HI)
                                           : lv_color_hex(CLR_HEX_TEXT_HI), 0);
    lv_obj_center(pl);
  }

  // 7. Sleep timer strip inside dimmer modal
  {
    lv_obj_t *trow = lv_obj_create(panel);
    lv_obj_set_size(trow, card_w - 40, 34);
    lv_obj_align(trow, LV_ALIGN_TOP_MID, 0, 162);
    lv_obj_set_style_bg_opa(trow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(trow, 0, 0);
    lv_obj_set_style_pad_all(trow, 0, 0);
    lv_obj_set_flex_flow(trow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(trow, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(trow, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *tl = lv_label_create(trow);
    int rem = get_device_sleep_remaining_sec(device_index);
    if (rem > 0) {
      lv_label_set_text_fmt(tl, "%dm", (rem + 59) / 60);
      lv_obj_set_style_text_color(tl, lv_color_hex(CLR_HEX_ACCENT_HI), 0);
    } else {
      lv_label_set_text(tl, L(L_SLEEP_TIMER));
      lv_obj_set_style_text_color(tl, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
    }
    lv_obj_set_style_text_font(tl, &lv_font_montserrat_12, 0);

    static const int TMINS[4] = {15, 30, 60, 0};
    static const char *TLBLS[4] = {"15m", "30m", "60m", LV_SYMBOL_CLOSE};
    for (int t = 0; t < 4; t++) {
      if (t == 3 && rem <= 0) continue;
      lv_obj_t *tb = lv_btn_create(trow);
      lv_obj_set_size(tb, t == 3 ? 34 : 52, 28);
      lv_obj_set_style_radius(tb, 8, 0);
      lv_obj_set_style_shadow_width(tb, 0, 0);
      lv_obj_set_style_border_width(tb, 1, 0);
      lv_obj_set_style_bg_color(tb, lv_color_hex(CLR_HEX_SURFACE_2), 0);
      lv_obj_set_style_border_color(tb, t == 3 ? lv_color_hex(CLR_HEX_DANGER)
                                               : lv_color_hex(CLR_HEX_HAIRLINE), 0);
      lv_obj_set_style_bg_color(tb, lv_color_hex(CLR_HEX_ACCENT), LV_STATE_PRESSED);
      lv_obj_add_event_cb(
          tb,
          [](lv_event_t *e) {
            if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
            int mins = (int)(ptrdiff_t)lv_event_get_user_data(e);
            int idx = current_dimmer_device_index;
            if (idx < 0 || idx >= deviceCount) return;
            if (mins > 0 && !devices[idx].status) {
              set_device_level(idx, devices[idx].brightness > 0 ? devices[idx].brightness : 50);
            }
            set_device_sleep_timer(idx, mins);
            ui_update_device_status(idx, devices[idx].status);
            char msg[48];
            if (mins > 0) snprintf(msg, sizeof(msg), L(L_AUTO_OFF_IN), mins);
            else          snprintf(msg, sizeof(msg), "%s", L(L_CANCEL_TIMER));
            ui_show_toast(msg);
            hide_dimmer_modal();
          },
          LV_EVENT_CLICKED, (void *)(ptrdiff_t)TMINS[t]);
      lv_obj_t *bl = lv_label_create(tb);
      lv_label_set_text(bl, TLBLS[t]);
      lv_obj_set_style_text_font(bl, &lv_font_montserrat_12, 0);
      lv_obj_set_style_text_color(bl, t == 3 ? lv_color_hex(CLR_HEX_DANGER_HI)
                                             : lv_color_hex(CLR_HEX_TEXT_MID), 0);
      lv_obj_center(bl);
    }
  }

  // 8. Dismiss hint
  lv_obj_t *hint = lv_label_create(panel);
  lv_label_set_text(hint, L(L_TAP_OUTSIDE_CLOSE));
  lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
  lv_obj_set_style_text_color(hint, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
  lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, 0);

  // Smooth Fade-in animation for the whole card
  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, panel);
  lv_anim_set_values(&a, 0, LV_OPA_COVER);
  lv_anim_set_time(&a, 180);
  lv_anim_set_exec_cb(&a, modal_fade_anim_cb);
  lv_anim_start(&a);
}

// ========================================================
//  SLEEP TIMER MODAL (Long-press on Toggle / Fan / AC tiles)
// ========================================================
static lv_obj_t *s_sleep_modal = NULL;
static int s_sleep_dev_idx = -1;

void hide_sleep_timer_modal() {
  if (s_sleep_modal) {
    lv_obj_del(s_sleep_modal);
    s_sleep_modal = NULL;
    s_sleep_dev_idx = -1;
  }
}

static void sleep_modal_close_cb(lv_event_t *e) {
  if (lv_event_get_code(e) == LV_EVENT_CLICKED) hide_sleep_timer_modal();
}

static void sleep_timer_pick_cb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
  int mins = (int)(ptrdiff_t)lv_event_get_user_data(e);
  int idx = s_sleep_dev_idx;
  hide_sleep_timer_modal();
  if (idx < 0 || idx >= deviceCount) return;

  if (mins > 0 && !devices[idx].status) {
    if (devices[idx].dev_type == DEV_FAN)
      set_device_level(idx, devices[idx].brightness > 0 ? devices[idx].brightness : 1);
    else
      toggle_device(idx);
  }
  set_device_sleep_timer(idx, mins);
  ui_update_device_status(idx, devices[idx].status);

  char msg[48];
  if (mins > 0) snprintf(msg, sizeof(msg), L(L_AUTO_OFF_IN), mins);
  else          snprintf(msg, sizeof(msg), "%s", L(L_CANCEL_TIMER));
  ui_show_toast(msg);
}

void build_sleep_timer_modal(int device_index) {
  if (device_index < 0 || device_index >= deviceCount) return;
  hide_dimmer_modal();
  hide_sleep_timer_modal();

  s_sleep_dev_idx = device_index;
  s_sleep_modal = lv_obj_create(lv_layer_top());
  lv_obj_set_size(s_sleep_modal, SCREEN_WIDTH, SCREEN_HEIGHT);
  lv_obj_set_style_bg_color(s_sleep_modal, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_sleep_modal, LV_OPA_70, 0);
  lv_obj_set_style_border_width(s_sleep_modal, 0, 0);
  lv_obj_set_style_radius(s_sleep_modal, 0, 0);
  lv_obj_set_style_pad_all(s_sleep_modal, 0, 0);
  lv_obj_clear_flag(s_sleep_modal, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(s_sleep_modal, sleep_modal_close_cb, LV_EVENT_CLICKED, NULL);

  const int card_w = 340, card_h = 204;
  lv_obj_t *panel = lv_obj_create(s_sleep_modal);
  lv_obj_set_size(panel, card_w, card_h);
  lv_obj_center(panel);
  lv_obj_set_style_bg_color(panel, lv_color_hex(CLR_HEX_SURFACE_1), 0);
  lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(panel, lv_color_hex(CLR_HEX_HAIRLINE), 0);
  lv_obj_set_style_border_width(panel, 1, 0);
  lv_obj_set_style_radius(panel, UI_CARD_RADIUS, 0);
  lv_obj_set_style_shadow_color(panel, lv_color_black(), 0);
  lv_obj_set_style_shadow_width(panel, 36, 0);
  lv_obj_set_style_shadow_opa(panel, LV_OPA_60, 0);
  lv_obj_set_style_pad_all(panel, 18, 0);
  lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t *title = lv_label_create(panel);
  lv_label_set_text(title, devices[device_index].name);
  lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(title, lv_color_hex(CLR_HEX_TEXT_HI), 0);
  lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
  lv_obj_set_width(title, card_w - 84);
  lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

  int rem = get_device_sleep_remaining_sec(device_index);
  lv_obj_t *sub = lv_label_create(panel);
  if (rem > 0) {
    lv_label_set_text_fmt(sub, L(L_AUTO_OFF_IN), (rem + 59) / 60);
    lv_obj_set_style_text_color(sub, lv_color_hex(CLR_HEX_ACCENT_HI), 0);
  } else {
    lv_label_set_text(sub, L(L_SLEEP_TIMER));
    lv_obj_set_style_text_color(sub, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
  }
  lv_obj_set_style_text_font(sub, &lv_font_montserrat_12, 0);
  lv_obj_align(sub, LV_ALIGN_TOP_LEFT, 0, 24);

  lv_obj_t *btn_x = lv_btn_create(panel);
  lv_obj_set_size(btn_x, 32, 32);
  lv_obj_align(btn_x, LV_ALIGN_TOP_RIGHT, 0, -2);
  lv_obj_set_style_bg_color(btn_x, lv_color_hex(CLR_HEX_PILL_BG), 0);
  lv_obj_set_style_border_color(btn_x, lv_color_hex(CLR_HEX_HAIRLINE), 0);
  lv_obj_set_style_border_width(btn_x, 1, 0);
  lv_obj_set_style_radius(btn_x, 9, 0);
  lv_obj_set_style_shadow_width(btn_x, 0, 0);
  lv_obj_add_event_cb(btn_x, sleep_modal_close_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *lx = lv_label_create(btn_x);
  lv_label_set_text(lx, LV_SYMBOL_CLOSE);
  lv_obj_set_style_text_font(lx, &lv_font_montserrat_12, 0);
  lv_obj_set_style_text_color(lx, lv_color_hex(CLR_HEX_TEXT_MID), 0);
  lv_obj_center(lx);

  // 4 duration buttons: 15m, 30m, 60m, 2h
  lv_obj_t *row = lv_obj_create(panel);
  lv_obj_set_size(row, card_w - 36, 44);
  lv_obj_align(row, LV_ALIGN_CENTER, 0, 8);
  lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(row, 0, 0);
  lv_obj_set_style_pad_all(row, 0, 0);
  lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                        LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

  static const int MINS[4] = {15, 30, 60, 120};
  static const char *LBLS[4] = {"15m", "30m", "60m", "2h"};
  for (int i = 0; i < 4; i++) {
    lv_obj_t *b = lv_btn_create(row);
    lv_obj_set_size(b, 68, 40);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(CLR_HEX_PILL_BG), 0);
    lv_obj_set_style_border_color(b, lv_color_hex(CLR_HEX_PILL_BORDER), 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(CLR_HEX_ACCENT), LV_STATE_PRESSED);
    lv_obj_add_event_cb(b, sleep_timer_pick_cb, LV_EVENT_CLICKED,
                        (void *)(ptrdiff_t)MINS[i]);
    lv_obj_t *bl = lv_label_create(b);
    lv_label_set_text(bl, LBLS[i]);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(bl, lv_color_hex(CLR_HEX_TEXT_HI), 0);
    lv_obj_center(bl);
  }

  if (rem > 0) {
    lv_obj_t *cb = lv_btn_create(panel);
    lv_obj_set_size(cb, card_w - 36, 34);
    lv_obj_align(cb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_radius(cb, 10, 0);
    lv_obj_set_style_shadow_width(cb, 0, 0);
    lv_obj_set_style_bg_color(cb, lv_color_hex(CLR_HEX_DANGER), 0);
    lv_obj_set_style_bg_opa(cb, LV_OPA_20, 0);
    lv_obj_set_style_border_color(cb, lv_color_hex(CLR_HEX_DANGER), 0);
    lv_obj_set_style_border_width(cb, 1, 0);
    lv_obj_add_event_cb(cb, sleep_timer_pick_cb, LV_EVENT_CLICKED, (void *)0);
    lv_obj_t *cl = lv_label_create(cb);
    lv_label_set_text(cl, L(L_CANCEL_TIMER));
    lv_obj_set_style_text_font(cl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(CLR_HEX_DANGER_HI), 0);
    lv_obj_center(cl);
  } else {
    lv_obj_t *hint = lv_label_create(panel);
    lv_label_set_text(hint, L(L_TAP_OUTSIDE_CLOSE));
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, 0);
  }
}
