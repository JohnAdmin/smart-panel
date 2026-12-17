#include "../../include/schedule.h"
#include "../../include/scene.h"
#include "../../include/globals.h"
#include "../lang.h"
#include "ui_helpers.h"
#include "ui_screens.h"
#include <stdio.h>
#include <string.h>

// Schedules used to own a full screen reached from its own rail slot. They are
// now the second tab of the Scenes destination and render into whatever
// container the caller hands over — scenes and schedules answer the same
// question ("what runs, and when"), and the split cost a rail slot for a list
// most panels open rarely.

static const char *get_day_label(int d) {
  static const LangKey day_keys[] = {L_DAY_SU, L_DAY_MO, L_DAY_TU,
                                     L_DAY_WE, L_DAY_TH, L_DAY_FR, L_DAY_SA};
  return L(day_keys[d]);
}

static void rerender_schedule_async(void *unused);

static void toggle_schedule_cb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED) return;
  int idx = (int)(ptrdiff_t)lv_event_get_user_data(e);
  if (idx < 0 || idx >= scheduleCount) return;
  schedules[idx].enabled =
      lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
  saveSchedules();
  lv_async_call(rerender_schedule_async, NULL);
}

// Deleting a schedule can't be undone, and the row it lives on also carries a
// switch — so a mis-tap is easy. Confirm first, the same as device deletion
// and the room-wide off sweep.
static int s_pending_delete = -1;

// Re-rendering tears down main_body_container, and the rows being destroyed are
// siblings of the widget currently dispatching this event — so it has to happen
// after LVGL finishes the dispatch, not inside it.
static void rerender_schedule_async(void *unused) {
  (void)unused;
  ui_show_main_view(UI_VIEW_SCHEDULE);
}

static void delete_msgbox_cb(lv_event_t *e) {
  lv_obj_t *mbox = lv_event_get_current_target(e);
  const bool yes = (lv_msgbox_get_active_btn(mbox) == 0);
  if (yes && s_pending_delete >= 0) {
    deleteSchedule(s_pending_delete);
    lv_async_call(rerender_schedule_async, NULL);
  }
  s_pending_delete = -1;
  lv_msgbox_close(mbox);
}

static void delete_schedule_cb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
  int idx = (int)(ptrdiff_t)lv_event_get_user_data(e);
  if (idx < 0 || idx >= scheduleCount) return;
  s_pending_delete = idx;

  // The button map must outlive this call — lv_msgbox keeps the pointer.
  static const char *btns[3];
  btns[0] = L(L_YES);
  btns[1] = L(L_NO);
  btns[2] = "";

  lv_obj_t *mbox = lv_msgbox_create(lv_scr_act(), L(L_CONFIRM_DELETE),
                                    L(L_CONFIRM_DELETE_SCHED), btns, false);
  ui_style_msgbox(mbox);
  lv_obj_center(mbox);
  lv_obj_add_event_cb(mbox, delete_msgbox_cb, LV_EVENT_VALUE_CHANGED, NULL);
}

static void edit_schedule_row_cb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
  int idx = (int)(ptrdiff_t)lv_event_get_user_data(e);
  open_schedule_editor(idx);
}

void build_schedule_view(lv_obj_t *parent) {
  lv_obj_t *list = lv_obj_create(parent);
  lv_obj_set_size(list, LV_PCT(100), LV_PCT(100));
  lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(list, 0, 0);
  lv_obj_set_style_pad_all(list, 0, 0);
  lv_obj_set_style_pad_left(list, UI_CONTENT_PAD, 0);
  lv_obj_set_style_pad_right(list, UI_CONTENT_PAD, 0);
  lv_obj_set_style_pad_bottom(list, 8, 0);
  lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(list, 6, 0);
  lv_obj_set_scroll_dir(list, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
  ui_style_scrollbar(list);

  if (scheduleCount == 0) {
    lv_obj_t *empty = lv_label_create(list);
    lv_label_set_text(empty, L(L_NO_SCHEDULES));
    lv_obj_set_style_text_color(empty, lv_color_hex(CLR_HEX_TEXT_MID), 0);
    lv_obj_set_style_text_font(empty, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(empty, LV_PCT(100));
    lv_obj_set_style_pad_top(empty, 50, 0);
    return;
  }

  for (int i = 0; i < scheduleCount; i++) {
    Schedule &sc = schedules[i];

    // Rows are LV_PCT(100) rather than a fixed width: the old screen hard-coded
    // 460 px, which overflowed once the nav rail took the content area down to
    // 428.
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_set_size(row, LV_PCT(100), 50);
    lv_obj_set_style_bg_color(row, lv_color_hex(CLR_HEX_SURFACE_1), 0);
    lv_obj_set_style_bg_grad_dir(row, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_90, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_opa(row, LV_OPA_COVER, 0);
    // An enabled schedule carries the accent on its outline
    lv_obj_set_style_border_color(row, sc.enabled
                                           ? lv_color_hex(CLR_HEX_ACCENT)
                                           : lv_color_hex(CLR_HEX_HAIRLINE), 0);
    lv_obj_set_style_radius(row, 10, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 10, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, edit_schedule_row_cb, LV_EVENT_CLICKED,
                        (void *)(ptrdiff_t)i);

    // Time — respects 12h/24h setting
    char time_buf[16];
    if (use24HourFormat) {
      snprintf(time_buf, sizeof(time_buf), "%02d:%02d", sc.hour, sc.minute);
    } else {
      int h12 = sc.hour % 12;
      if (h12 == 0) h12 = 12;
      snprintf(time_buf, sizeof(time_buf), "%d:%02d%s", h12, sc.minute,
               sc.hour < 12 ? "a" : "p");
    }
    lv_obj_t *time_lbl = lv_label_create(row);
    lv_label_set_text(time_lbl, time_buf);
    lv_obj_set_style_text_font(time_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(time_lbl,
                                sc.enabled ? lv_color_hex(CLR_HEX_ACCENT_HI)
                                           : lv_color_hex(CLR_HEX_TEXT_LOW), 0);
    lv_obj_align(time_lbl, LV_ALIGN_LEFT_MID, 0, 0);

    // Scene name
    const char *scene_name =
        (sc.scene_index >= 0 && sc.scene_index < sceneCount)
            ? scenes[sc.scene_index].name
            : L(L_UNKNOWN);
    lv_obj_t *scene_lbl = lv_label_create(row);
    lv_label_set_text(scene_lbl, scene_name);
    lv_obj_set_style_text_font(scene_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(scene_lbl, lv_color_hex(CLR_HEX_TEXT_HI), 0);
    lv_label_set_long_mode(scene_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(scene_lbl, 150);
    lv_obj_align(scene_lbl, LV_ALIGN_LEFT_MID, 66, -8);

    // Days
    char days_buf[32] = "";
    if (sc.days == DAY_ALL) {
      strncpy(days_buf, L(L_EVERY_DAY), sizeof(days_buf) - 1);
    } else {
      for (int d = 0; d < 7; d++) {
        if (!(sc.days & (1 << d))) continue;
        if (days_buf[0]) strncat(days_buf, " ",
                                 sizeof(days_buf) - strlen(days_buf) - 1);
        strncat(days_buf, get_day_label(d),
                sizeof(days_buf) - strlen(days_buf) - 1);
      }
    }
    lv_obj_t *days_lbl = lv_label_create(row);
    lv_label_set_text(days_lbl, days_buf);
    lv_obj_set_style_text_font(days_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(days_lbl, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
    lv_label_set_long_mode(days_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(days_lbl, 150);
    lv_obj_align(days_lbl, LV_ALIGN_LEFT_MID, 66, 9);

    // Delete — 30x30 target separated cleanly from the enable switch
    lv_obj_t *btn_del = lv_btn_create(row);
    lv_obj_set_size(btn_del, 30, 30);
    lv_obj_align(btn_del, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_opa(btn_del, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(btn_del, lv_color_hex(CLR_HEX_HAIRLINE), 0);
    lv_obj_set_style_border_width(btn_del, 1, 0);
    lv_obj_set_style_radius(btn_del, 8, 0);
    lv_obj_set_style_shadow_width(btn_del, 0, 0);
    lv_obj_set_style_bg_color(btn_del, lv_color_hex(CLR_HEX_DANGER),
                              LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn_del, LV_OPA_40, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn_del, delete_schedule_cb, LV_EVENT_CLICKED,
                        (void *)(ptrdiff_t)i);
    lv_obj_t *lbl_del = lv_label_create(btn_del);
    lv_label_set_text(lbl_del, LV_SYMBOL_CLOSE);
    lv_obj_set_style_text_font(lbl_del, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl_del, lv_color_hex(CLR_HEX_DANGER_HI), 0);
    lv_obj_center(lbl_del);

    // Enable / disable — 44x24 switch with 16 px clear gap before delete
    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_size(sw, 44, 24);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -46, 0);
    ui_style_switch(sw);
    if (sc.enabled) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, toggle_schedule_cb, LV_EVENT_VALUE_CHANGED,
                        (void *)(ptrdiff_t)i);
  }
}

// ========================================================
//  ON-PANEL SCHEDULE EDITOR MODAL (Add / Edit)
// ========================================================
static lv_obj_t *s_sched_modal = NULL;
static int s_edit_sched_idx = -1;
static int s_ed_hour = 7;
static int s_ed_min = 0;
static uint8_t s_ed_days = DAY_ALL;
static lv_obj_t *s_ed_dd_scene = NULL;
static lv_obj_t *s_ed_lbl_hour = NULL;
static lv_obj_t *s_ed_lbl_min = NULL;
static lv_obj_t *s_ed_day_btns[7] = {NULL};

static void close_schedule_editor() {
  if (s_sched_modal) {
    lv_obj_del(s_sched_modal);
    s_sched_modal = NULL;
    s_ed_dd_scene = NULL;
    s_ed_lbl_hour = s_ed_lbl_min = NULL;
    for (int i = 0; i < 7; i++) s_ed_day_btns[i] = NULL;
  }
}

static void sched_ed_refresh_time() {
  if (s_ed_lbl_hour) lv_label_set_text_fmt(s_ed_lbl_hour, "%02d", s_ed_hour);
  if (s_ed_lbl_min)  lv_label_set_text_fmt(s_ed_lbl_min, "%02d", s_ed_min);
}

static void sched_ed_refresh_days() {
  for (int d = 0; d < 7; d++) {
    if (!s_ed_day_btns[d]) continue;
    bool on = (s_ed_days & (1 << d)) != 0;
    lv_obj_set_style_bg_color(s_ed_day_btns[d],
                              lv_color_hex(on ? CLR_HEX_ACCENT : CLR_HEX_PILL_BG), 0);
    lv_obj_set_style_bg_opa(s_ed_day_btns[d], on ? LV_OPA_30 : LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_ed_day_btns[d],
                                  lv_color_hex(on ? CLR_HEX_ACCENT : CLR_HEX_HAIRLINE), 0);
    lv_obj_t *l = lv_obj_get_child(s_ed_day_btns[d], 0);
    if (l) lv_obj_set_style_text_color(l, lv_color_hex(on ? CLR_HEX_ACCENT_HI : CLR_HEX_TEXT_MID), 0);
  }
}

void open_schedule_editor(int sched_index) {
  if (sceneCount == 0) {
    ui_show_toast(L(L_NO_SCENES));
    return;
  }
  if (sched_index < 0 && scheduleCount >= MAX_SCHEDULES) {
    ui_show_toast("Max 16 schedules");
    return;
  }
  close_schedule_editor();

  s_edit_sched_idx = sched_index;
  int init_scene = 0;
  if (sched_index >= 0 && sched_index < scheduleCount) {
    s_ed_hour = schedules[sched_index].hour;
    s_ed_min  = schedules[sched_index].minute;
    s_ed_days = schedules[sched_index].days;
    init_scene = schedules[sched_index].scene_index;
    if (init_scene < 0 || init_scene >= sceneCount) init_scene = 0;
  } else {
    s_ed_hour = 7;
    s_ed_min  = 0;
    s_ed_days = DAY_ALL;
  }

  s_sched_modal = lv_obj_create(lv_layer_top());
  lv_obj_set_size(s_sched_modal, SCREEN_WIDTH, SCREEN_HEIGHT);
  lv_obj_set_style_bg_color(s_sched_modal, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_sched_modal, LV_OPA_70, 0);
  lv_obj_set_style_border_width(s_sched_modal, 0, 0);
  lv_obj_set_style_radius(s_sched_modal, 0, 0);
  lv_obj_set_style_pad_all(s_sched_modal, 0, 0);
  lv_obj_clear_flag(s_sched_modal, LV_OBJ_FLAG_SCROLLABLE);

  const int card_w = 420, card_h = 286;
  lv_obj_t *card = lv_obj_create(s_sched_modal);
  lv_obj_set_size(card, card_w, card_h);
  lv_obj_center(card);
  lv_obj_set_style_bg_color(card, lv_color_hex(CLR_HEX_SURFACE_1), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(card, lv_color_hex(CLR_HEX_HAIRLINE), 0);
  lv_obj_set_style_border_width(card, 1, 0);
  lv_obj_set_style_radius(card, UI_CARD_RADIUS, 0);
  lv_obj_set_style_shadow_color(card, lv_color_black(), 0);
  lv_obj_set_style_shadow_width(card, 36, 0);
  lv_obj_set_style_shadow_opa(card, LV_OPA_60, 0);
  lv_obj_set_style_pad_all(card, 16, 0);
  lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

  // Header
  lv_obj_t *title = lv_label_create(card);
  lv_label_set_text(title, sched_index >= 0 ? L(L_EDIT_SCHEDULE) : L(L_NEW_SCHEDULE));
  lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(title, lv_color_hex(CLR_HEX_TEXT_HI), 0);
  lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 2);

  lv_obj_t *btn_x = ui_create_pill_btn(
      card, 32, 30, LV_SYMBOL_CLOSE, lv_color_hex(CLR_HEX_TEXT_MID),
      [](lv_event_t *e) {
        if (lv_event_get_code(e) == LV_EVENT_CLICKED) close_schedule_editor();
      },
      NULL, LV_EVENT_CLICKED);
  lv_obj_align(btn_x, LV_ALIGN_TOP_RIGHT, 0, -2);

  // Scene dropdown
  s_ed_dd_scene = lv_dropdown_create(card);
  String opts = "";
  for (int i = 0; i < sceneCount; i++) {
    if (i > 0) opts += "\n";
    opts += scenes[i].name;
  }
  lv_dropdown_set_options(s_ed_dd_scene, opts.c_str());
  lv_dropdown_set_selected(s_ed_dd_scene, init_scene);
  lv_obj_set_size(s_ed_dd_scene, card_w - 32, 36);
  lv_obj_align(s_ed_dd_scene, LV_ALIGN_TOP_MID, 0, 36);
  ui_style_dropdown(s_ed_dd_scene);

  // Time stepper row: [ - ] HH [ + ]  :  [ - ] MM [ + ]
  lv_obj_t *trow = lv_obj_create(card);
  lv_obj_set_size(trow, card_w - 32, 46);
  lv_obj_align(trow, LV_ALIGN_TOP_MID, 0, 82);
  lv_obj_set_style_bg_color(trow, lv_color_hex(CLR_HEX_SURFACE_0), 0);
  lv_obj_set_style_bg_opa(trow, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(trow, lv_color_hex(CLR_HEX_HAIRLINE), 0);
  lv_obj_set_style_border_width(trow, 1, 0);
  lv_obj_set_style_radius(trow, 10, 0);
  lv_obj_set_style_pad_hor(trow, 12, 0);
  lv_obj_clear_flag(trow, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_flex_flow(trow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(trow, LV_FLEX_ALIGN_SPACE_BETWEEN,
                        LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

  auto mk_step = [&](const char *sym, int delta) {
    lv_obj_t *b = ui_create_pill_btn(
        trow, 42, 34, sym, lv_color_hex(CLR_HEX_TEXT_HI),
        [](lv_event_t *e) {
          if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
          int d = (int)(ptrdiff_t)lv_event_get_user_data(e);
          if (d == -100) s_ed_hour = (s_ed_hour + 23) % 24;
          else if (d == 100) s_ed_hour = (s_ed_hour + 1) % 24;
          else if (d == -5) s_ed_min = (s_ed_min + 55) % 60;
          else if (d == 5)  s_ed_min = (s_ed_min + 5) % 60;
          sched_ed_refresh_time();
        },
        (void *)(ptrdiff_t)delta, LV_EVENT_CLICKED);
    return b;
  };

  mk_step(LV_SYMBOL_MINUS, -100);
  s_ed_lbl_hour = lv_label_create(trow);
  lv_obj_set_style_text_font(s_ed_lbl_hour, &lv_font_montserrat_24, 0);
  lv_obj_set_style_text_color(s_ed_lbl_hour, lv_color_hex(CLR_HEX_ACCENT_HI), 0);
  mk_step(LV_SYMBOL_PLUS, 100);

  lv_obj_t *colon = lv_label_create(trow);
  lv_label_set_text(colon, ":");
  lv_obj_set_style_text_font(colon, &lv_font_montserrat_24, 0);
  lv_obj_set_style_text_color(colon, lv_color_hex(CLR_HEX_TEXT_LOW), 0);

  mk_step(LV_SYMBOL_MINUS, -5);
  s_ed_lbl_min = lv_label_create(trow);
  lv_obj_set_style_text_font(s_ed_lbl_min, &lv_font_montserrat_24, 0);
  lv_obj_set_style_text_color(s_ed_lbl_min, lv_color_hex(CLR_HEX_ACCENT_HI), 0);
  mk_step(LV_SYMBOL_PLUS, 5);
  sched_ed_refresh_time();

  // Day-of-week row
  lv_obj_t *drow = lv_obj_create(card);
  lv_obj_set_size(drow, card_w - 32, 36);
  lv_obj_align(drow, LV_ALIGN_TOP_MID, 0, 140);
  lv_obj_set_style_bg_opa(drow, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(drow, 0, 0);
  lv_obj_set_style_pad_all(drow, 0, 0);
  lv_obj_set_flex_flow(drow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(drow, LV_FLEX_ALIGN_SPACE_BETWEEN,
                        LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_clear_flag(drow, LV_OBJ_FLAG_SCROLLABLE);

  for (int d = 0; d < 7; d++) {
    lv_obj_t *db = lv_btn_create(drow);
    lv_obj_set_size(db, 50, 32);
    lv_obj_set_style_radius(db, 8, 0);
    lv_obj_set_style_border_width(db, 1, 0);
    lv_obj_set_style_shadow_width(db, 0, 0);
    lv_obj_set_style_pad_all(db, 0, 0);
    lv_obj_add_event_cb(
        db,
        [](lv_event_t *e) {
          if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
          int day = (int)(ptrdiff_t)lv_event_get_user_data(e);
          s_ed_days ^= (uint8_t)(1 << day);
          if (s_ed_days == 0) s_ed_days = (uint8_t)(1 << day); // keep at least 1 day
          sched_ed_refresh_days();
        },
        LV_EVENT_CLICKED, (void *)(ptrdiff_t)d);
    lv_obj_t *dl = lv_label_create(db);
    lv_label_set_text(dl, get_day_label(d));
    lv_obj_set_style_text_font(dl, &lv_font_montserrat_12, 0);
    lv_obj_center(dl);
    s_ed_day_btns[d] = db;
  }
  sched_ed_refresh_days();

  // Quick day presets: Every day / Mon-Fri / Sat-Sun
  lv_obj_t *prow = lv_obj_create(card);
  lv_obj_set_size(prow, card_w - 32, 28);
  lv_obj_align(prow, LV_ALIGN_TOP_MID, 0, 182);
  lv_obj_set_style_bg_opa(prow, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(prow, 0, 0);
  lv_obj_set_style_pad_all(prow, 0, 0);
  lv_obj_set_flex_flow(prow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(prow, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(prow, 8, 0);
  lv_obj_clear_flag(prow, LV_OBJ_FLAG_SCROLLABLE);

  static const uint8_t MASKS[3] = {DAY_ALL, 62, 65};
  const char *PLBLS[3] = {L(L_EVERY_DAY), "Mon-Fri", "Sat-Sun"};
  for (int p = 0; p < 3; p++) {
    lv_obj_t *pb = ui_create_pill_btn(
        prow, 96, 26, PLBLS[p], lv_color_hex(CLR_HEX_TEXT_MID),
        [](lv_event_t *e) {
          if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
          s_ed_days = (uint8_t)(ptrdiff_t)lv_event_get_user_data(e);
          sched_ed_refresh_days();
        },
        (void *)(ptrdiff_t)MASKS[p], LV_EVENT_CLICKED);
    lv_obj_set_style_text_font(lv_obj_get_child(pb, 0), &lv_font_montserrat_12, 0);
  }

  // Footer: Cancel + Save
  lv_obj_t *btn_cancel = ui_create_pill_btn(
      card, 110, 34, L(L_CANCEL), lv_color_hex(CLR_HEX_TEXT_MID),
      [](lv_event_t *e) {
        if (lv_event_get_code(e) == LV_EVENT_CLICKED) close_schedule_editor();
      },
      NULL, LV_EVENT_CLICKED);
  lv_obj_align(btn_cancel, LV_ALIGN_BOTTOM_LEFT, 0, 0);

  lv_obj_t *btn_save = ui_create_accent_btn(
      card, 130, 34, "",
      [](lv_event_t *e) {
        if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
        int si = s_ed_dd_scene ? (int)lv_dropdown_get_selected(s_ed_dd_scene) : 0;
        if (s_edit_sched_idx >= 0 && s_edit_sched_idx < scheduleCount) {
          schedules[s_edit_sched_idx].scene_index = si;
          schedules[s_edit_sched_idx].hour = (uint8_t)s_ed_hour;
          schedules[s_edit_sched_idx].minute = (uint8_t)s_ed_min;
          schedules[s_edit_sched_idx].days = s_ed_days;
          saveSchedules();
        } else {
          addSchedule(si, (uint8_t)s_ed_hour, (uint8_t)s_ed_min, s_ed_days);
        }
        close_schedule_editor();
        ui_show_toast(L(L_SAVED));
        lv_async_call(rerender_schedule_async, NULL);
      },
      NULL, LV_EVENT_CLICKED);
  lv_obj_align(btn_save, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
  lv_label_set_text_fmt(lv_obj_get_child(btn_save, 0), LV_SYMBOL_OK " %s", L(L_SAVE));
}
