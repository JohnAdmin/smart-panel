// ─── Premium Ambient Screensaver ──────────────────────────────────────────────
// Style 0: Flip Clock (Ambient Smart Desk Clock) — machined split-flap HH:MM
//          with metallic hinges, pulsing amber colon, optional stock ticker,
//          and a 3-card glanceable Ambient Info Dock (Weather, AQI/Indoor,
//          Home Devices + Sleep Timer / Next Schedule).
// Style 1: Minimal (StandBy Big Clock) — hero 120px typography, pulsing amber
//          colon, 2 sleek glanceable Weather/AQI & Home/Schedule pills, plus
//          optional stock ticker.
// Style 2: Screen Off — pure black, backlight off, wake-on-touch.
// Style 3: Weather — clock, localized date, live US AQI pill, current
//          conditions, 8-hour rain strip, and 5-day forecast cards.

#include <Arduino.h>
#include <lvgl.h>
#include <math.h>
#include "../../include/scene.h"
#include "../../include/schedule.h"
#include "../wifi_manager.h"
#include "../hal.h"
#include "../lang.h"
#include "../stock.h"
#include "ui_dimmer_modal.h"
#include "ui_helpers.h"
#include "ui_screens.h"
#include <WiFi.h>

// ── Screensaver layout constants ────────────────────────
// All coordinates sit inside ss_content_wrap (500 x 336 at -10, -8), so the
// visible screen window at zero shift is x: 10..490, y: 8..328.
// SS_SIDE_PAD (24) lands 14 px inside the glass on both sides -> inner_w = 452.
#define SS_WRAP_W         (SCREEN_WIDTH + 20)   // 500
#define SS_WRAP_H         (SCREEN_HEIGHT + 16)  // 336
#define SS_SIDE_PAD       24
#define SS_INNER_W        (SS_WRAP_W - SS_SIDE_PAD * 2) // 452

#define SS_FLAP_W         88
#define SS_FLAP_H_NORMAL  134
#define SS_FLAP_H_STOCK   118
#define SS_FLAP_X1        157   // outer digit offset from centre
#define SS_FLAP_X2        61    // inner digit offset from centre

#define SS_STOCK_UP_COLOR   "34D399"
#define SS_STOCK_DOWN_COLOR "F87171"
#define SS_STOCK_FLAT_COLOR "9C9CA8"
#define SS_STOCK_NA_COLOR   "9C9CA8"

// --- Screensaver UI element pointers (extern-visible) ---
lv_obj_t *ss_label_date;
lv_obj_t *flip_hour_tens_lbl;
lv_obj_t *flip_hour_ones_lbl;
lv_obj_t *flip_min_tens_lbl;
lv_obj_t *flip_min_ones_lbl;
lv_obj_t *flip_sec_tens_lbl;
lv_obj_t *flip_sec_ones_lbl;
lv_obj_t *ss_label_sysinfo;
lv_obj_t *ss_label_mqtt_wifi;

// --- Internal state ---
static char last_h1 = 0, last_h2 = 0, last_m1 = 0, last_m2 = 0,
            last_s1 = 0, last_s2 = 0;
static uint32_t last_ss_activation_ms = 0;
static int last_built_style = -1;
static int s_active_flap_h = SS_FLAP_H_NORMAL;
static int s_active_clock_y = -40;

static lv_obj_t *ss_min_hh_lbl = NULL;
static lv_obj_t *ss_min_mm_lbl = NULL;
static lv_obj_t *ss_min_clock_row = NULL;
static lv_obj_t *ss_colon_lbl = NULL;
static lv_obj_t *ss_meridiem_lbl = NULL;     // AM/PM flag, 12-hour mode only
static lv_obj_t *ss_content_wrap = NULL;     // wrapper for pixel-shift anti burn-in
static lv_obj_t *ss_stock_lbl[STOCK_MAX_SYMBOLS] = {NULL, NULL, NULL};

// Ambient dock widgets (shared between Style 0 Flip & Style 1 Minimal)
static lv_obj_t *ss_dock_wx_icon = NULL;
static lv_obj_t *ss_dock_wx_temp = NULL;
static lv_obj_t *ss_dock_wx_hilo = NULL;
static lv_obj_t *ss_dock_wx_cond = NULL;
static lv_obj_t *ss_dock_wx_sub  = NULL;

static lv_obj_t *ss_dock_env_title = NULL;
static lv_obj_t *ss_dock_env_val   = NULL;
static lv_obj_t *ss_dock_env_badge = NULL;
static lv_obj_t *ss_dock_env_sub   = NULL;

static lv_obj_t *ss_dock_home_dot   = NULL;
static lv_obj_t *ss_dock_home_val   = NULL;
static lv_obj_t *ss_dock_home_sub   = NULL;
static lv_obj_t *ss_dock_home_extra = NULL;

static lv_obj_t *ss_footer_hint = NULL;

// Called from web_server POST handler when stock/style config changes.
// Forces a full rebuild on the next show_screensaver() call.
void invalidate_screensaver_build() { last_built_style = -1; }

static int ss_pixel_shift_x = 0;
static int ss_pixel_shift_y = 0;
static unsigned long ss_last_shift_ms = 0;

// ── UTF-8 & label helpers ───────────────────────────────
// snprintf truncates by bytes, so an overflow can stop halfway through a UTF-8
// sequence and the leftover bytes render as a missing-glyph box.
static void trim_partial_utf8(char *s) {
  size_t len = strlen(s);
  if (!len) return;
  size_t i = len - 1;
  while (i > 0 && ((uint8_t)s[i] & 0xC0) == 0x80) i--;
  uint8_t lead = (uint8_t)s[i];
  size_t need = lead < 0x80             ? 1
                : (lead & 0xE0) == 0xC0 ? 2
                : (lead & 0xF0) == 0xE0 ? 3
                : (lead & 0xF8) == 0xF0 ? 4
                                        : 1;
  if (i + need > len) s[i] = '\0';
}

// Avoid redundant LVGL redraws every 1 s tick when text hasn't changed.
static void ss_set_text(lv_obj_t *lbl, const char *txt) {
  if (!lbl || !txt) return;
  const char *cur = lv_label_get_text(lbl);
  if (!cur || strcmp(cur, txt) != 0)
    lv_label_set_text(lbl, txt);
}

static bool ss_is_ascii_only(const char *s) {
  for (; s && *s; s++)
    if ((unsigned char)*s >= 0x80) return false;
  return true;
}

// ── Smart ambient data helpers ──────────────────────────

// Localized date: "พฤหัส 17 ธ.ค." in Thai, "Thu, 17 Dec" in English.
static void format_ss_date(char *out, size_t sz) {
  time_t now_ts;
  time(&now_ts);
  struct tm ti;
  localtime_r(&now_ts, &ti);
  if (ti.tm_year <= 100) {
    snprintf(out, sz, "%s", currentDate);
    trim_partial_utf8(out);
    return;
  }
  static const LangKey day_keys[7] = {
    L_DAYL_SU, L_DAYL_MO, L_DAYL_TU, L_DAYL_WE, L_DAYL_TH, L_DAYL_FR, L_DAYL_SA
  };
  if (strcmp(lang_current(), "th") == 0) {
    static const char *th_months[12] = {
      "\xE0\xB8\xA1.\xE0\xB8\x84.", "\xE0\xB8\x81.\xE0\xB8\x9E.",
      "\xE0\xB8\xA1\xE0\xB8\xB5.\xE0\xB8\x84.", "\xE0\xB9\x80\xE0\xB8\xA1.\xE0\xB8\xA2.",
      "\xE0\xB8\x9E.\xE0\xB8\x84.", "\xE0\xB8\xA1\xE0\xB8\xB4.\xE0\xB8\xA2.",
      "\xE0\xB8\x81.\xE0\xB8\x84.", "\xE0\xB8\xAA.\xE0\xB8\x84.",
      "\xE0\xB8\x81.\xE0\xB8\xA2.", "\xE0\xB8\x95.\xE0\xB8\x84.",
      "\xE0\xB8\x9E.\xE0\xB8\xA2.", "\xE0\xB8\x98.\xE0\xB8\x84."
    };
    snprintf(out, sz, "%s %d %s", L(day_keys[ti.tm_wday % 7]),
             ti.tm_mday, th_months[ti.tm_mon % 12]);
  } else {
    static const char *en_days[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *en_months[12] = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    snprintf(out, sz, "%s, %d %s", en_days[ti.tm_wday % 7],
             ti.tm_mday, en_months[ti.tm_mon % 12]);
  }
  trim_partial_utf8(out);
}

// US AQI band label + semantic color (matches Sensors tab in ui_main_screen.cpp).
static const char *ss_aqi_info(int aqi, uint32_t *hex_out, const char **hex_str_out) {
  if (aqi <= 50) {
    if (hex_out) *hex_out = CLR_HEX_OK;
    if (hex_str_out) *hex_str_out = "34D399";
    return L(L_AQI_GOOD);
  }
  if (aqi <= 100) {
    if (hex_out) *hex_out = CLR_HEX_ACCENT_HI;
    if (hex_str_out) *hex_str_out = "FBBF24";
    return L(L_AQI_MODERATE);
  }
  if (aqi <= 150) {
    if (hex_out) *hex_out = CLR_HEX_ACCENT;
    if (hex_str_out) *hex_str_out = "F59E0B";
    return L(L_AQI_SENSITIVE);
  }
  if (aqi <= 200) {
    if (hex_out) *hex_out = CLR_HEX_DANGER_HI;
    if (hex_str_out) *hex_str_out = "FCA5A5";
    return L(L_AQI_UNHEALTHY);
  }
  if (hex_out) *hex_out = CLR_HEX_DANGER;
  if (hex_str_out) *hex_str_out = "EF4444";
  return L(L_AQI_HAZARDOUS);
}

// Average indoor temperature & humidity across all rooms with valid sensors.
static bool compute_indoor_climate(float *avg_t, int *avg_h) {
  float sum_t = 0.0f, sum_h = 0.0f;
  int n_t = 0, n_h = 0;
  for (int i = 0; i < roomCount && i < MAX_ROOMS; i++) {
    if (!rooms[i].climateValid) continue;
    if (!isnan(rooms[i].temp)) { sum_t += rooms[i].temp; n_t++; }
    if (!isnan(rooms[i].hum))  { sum_h += rooms[i].hum;  n_h++; }
  }
  if (n_t == 0) return false;
  if (avg_t) *avg_t = sum_t / n_t;
  if (avg_h) *avg_h = (n_h > 0) ? (int)(sum_h / n_h + 0.5f) : -1;
  return true;
}

// Soonest expiring active device Sleep Timer. Returns count of active timers.
static int find_soonest_sleep_timer(char *dev_name, size_t name_sz, int *rem_sec_out) {
  int best_sec = 0;
  int best_idx = -1;
  int count = 0;
  for (int i = 0; i < deviceCount && i < MAX_DEVICES; i++) {
    int rem = get_device_sleep_remaining_sec(i);
    if (rem > 0) {
      count++;
      if (best_idx < 0 || rem < best_sec) {
        best_sec = rem;
        best_idx = i;
      }
    }
  }
  if (best_idx >= 0) {
    if (rem_sec_out) *rem_sec_out = best_sec;
    if (dev_name && name_sz > 0) {
      strncpy(dev_name, devices[best_idx].name, name_sz - 1);
      dev_name[name_sz - 1] = '\0';
      trim_partial_utf8(dev_name);
    }
  }
  return count;
}

// Next upcoming enabled Schedule over the next 7 days.
static bool find_next_schedule(char *out, size_t sz) {
  time_t now_ts;
  time(&now_ts);
  struct tm ti;
  localtime_r(&now_ts, &ti);
  if (ti.tm_year <= 100 || scheduleCount <= 0) return false;

  int cur_min = ti.tm_hour * 60 + ti.tm_min;
  int best_delta = 7 * 1440 + 1;
  int best_idx = -1;

  for (int i = 0; i < scheduleCount && i < MAX_SCHEDULES; i++) {
    const Schedule &s = schedules[i];
    if (!s.enabled || s.days == 0) continue;
    if (s.scene_index < 0 || s.scene_index >= sceneCount) continue;
    int sched_min = s.hour * 60 + s.minute;
    for (int d = 0; d < 7; d++) {
      int wday = (ti.tm_wday + d) % 7;
      if (!(s.days & (1 << wday))) continue;
      int delta = d * 1440 + (sched_min - cur_min);
      if (delta <= 0) continue;
      if (delta < best_delta) {
        best_delta = delta;
        best_idx = i;
      }
      break;
    }
  }
  if (best_idx < 0) return false;
  const Schedule &s = schedules[best_idx];
  const char *sname = scenes[s.scene_index].name;
  if (use24HourFormat) {
    snprintf(out, sz, "%02d:%02d %s", s.hour, s.minute, sname);
  } else {
    int h = s.hour % 12;
    if (h == 0) h = 12;
    snprintf(out, sz, "%d:%02d%s %s", h, s.minute, s.hour < 12 ? "a" : "p", sname);
  }
  trim_partial_utf8(out);
  return true;
}

// Format a compact connectivity pill for the top-right corner of Style 0 & 1.
static void format_top_status(char *out, size_t sz) {
  if (is_night_mode_active()) {
    snprintf(out, sz, "#F59E0B %s#   #%s " LV_SYMBOL_WIFI "#  #%s " LV_SYMBOL_UPLOAD "#",
             L(L_NIGHT_MODE),
             isWifiConnected ? "34D399" : "EF4444",
             isMqttConnected ? "34D399" : "EF4444");
  } else {
    snprintf(out, sz, "#%s " LV_SYMBOL_WIFI "#   #%s " LV_SYMBOL_UPLOAD "#",
             isWifiConnected ? "34D399" : "EF4444",
             isMqttConnected ? "34D399" : "EF4444");
  }
  trim_partial_utf8(out);
}

// ── Weather style (3) constants & pointers ──────────────
#define SS_WX_COL_W      196   // right-hand "now" column
#define SS_WX_TOP_Y      30    // top of the upper band
#define SS_WX_NOW_ICON   40
#define SS_WX_HR_Y       128   // hourly strip
#define SS_WX_HR_H       64
#define SS_WX_HR_CAP_W   44    // caption column at the strip's left
#define SS_WX_BAR_W      20    // rain-chance bar
#define SS_WX_BAR_H      10
#define SS_WX_CARD_Y     200   // forecast cards
#define SS_WX_CARD_H     100
#define SS_WX_CARD_GAP   6
#define SS_WX_FC_ICON    28
// Warm amber tint for today's card (G well under R to prevent olive cast).
#define SS_WX_TODAY_TINT 0x2A1A0A

static lv_obj_t *ss_wx_time_lbl = NULL;
static lv_obj_t *ss_wx_now_icon = NULL;
static lv_obj_t *ss_wx_temp_lbl = NULL;
static lv_obj_t *ss_wx_hilo = NULL;
static lv_obj_t *ss_wx_hi_lbl = NULL;
static lv_obj_t *ss_wx_lo_lbl = NULL;
static lv_obj_t *ss_wx_cond_lbl = NULL;
static lv_obj_t *ss_wx_place_lbl = NULL;
static lv_obj_t *ss_wx_detail_lbl = NULL;
static lv_obj_t *ss_wx_aqi_pill = NULL;
static lv_obj_t *ss_wx_aqi_dot = NULL;
static lv_obj_t *ss_wx_aqi_lbl = NULL;
static lv_obj_t *ss_wx_top_right_lbl = NULL;
static lv_obj_t *ss_wx_hr_panel = NULL;
static lv_obj_t *ss_wx_hr_time[WEATHER_HOURLY_SLOTS] = {};
static lv_obj_t *ss_wx_hr_temp[WEATHER_HOURLY_SLOTS] = {};
static lv_obj_t *ss_wx_hr_bar[WEATHER_HOURLY_SLOTS] = {};
static lv_obj_t *ss_wx_hr_pct[WEATHER_HOURLY_SLOTS] = {};
static lv_obj_t *ss_wx_card[WEATHER_FORECAST_DAYS] = {};
static lv_obj_t *ss_wx_day_lbl[WEATHER_FORECAST_DAYS] = {};
static lv_obj_t *ss_wx_fc_icon[WEATHER_FORECAST_DAYS] = {};
static lv_obj_t *ss_wx_temp_rng[WEATHER_FORECAST_DAYS] = {};
static lv_obj_t *ss_wx_rain_lbl[WEATHER_FORECAST_DAYS] = {};

// Generation last rendered: weather icon trees are only rebuilt when a new
// fetch arrives (not on every 1 s clock tick).
static uint32_t ss_wx_gen_shown = 0;
static bool ss_wx_dirty = true;

static void reset_all_ss_pointers() {
  ss_label_date = NULL;
  flip_hour_tens_lbl = flip_hour_ones_lbl = NULL;
  flip_min_tens_lbl = flip_min_ones_lbl = NULL;
  flip_sec_tens_lbl = flip_sec_ones_lbl = NULL;
  ss_label_sysinfo = NULL;
  ss_label_mqtt_wifi = NULL;
  ss_min_hh_lbl = ss_min_mm_lbl = ss_min_clock_row = NULL;
  ss_colon_lbl = NULL;
  ss_meridiem_lbl = NULL;
  ss_content_wrap = NULL;
  for (int i = 0; i < STOCK_MAX_SYMBOLS; i++) ss_stock_lbl[i] = NULL;

  ss_dock_wx_icon = ss_dock_wx_temp = ss_dock_wx_hilo = NULL;
  ss_dock_wx_cond = ss_dock_wx_sub = NULL;
  ss_dock_env_title = ss_dock_env_val = ss_dock_env_badge = ss_dock_env_sub = NULL;
  ss_dock_home_dot = ss_dock_home_val = ss_dock_home_sub = ss_dock_home_extra = NULL;
  ss_footer_hint = NULL;

  ss_wx_time_lbl = ss_wx_now_icon = ss_wx_temp_lbl = NULL;
  ss_wx_hilo = ss_wx_hi_lbl = ss_wx_lo_lbl = NULL;
  ss_wx_cond_lbl = ss_wx_place_lbl = ss_wx_detail_lbl = NULL;
  ss_wx_aqi_pill = ss_wx_aqi_dot = ss_wx_aqi_lbl = ss_wx_top_right_lbl = NULL;
  ss_wx_hr_panel = NULL;
  for (int i = 0; i < WEATHER_HOURLY_SLOTS; i++)
    ss_wx_hr_time[i] = ss_wx_hr_temp[i] = ss_wx_hr_bar[i] = ss_wx_hr_pct[i] = NULL;
  for (int i = 0; i < WEATHER_FORECAST_DAYS; i++)
    ss_wx_card[i] = ss_wx_day_lbl[i] = ss_wx_fc_icon[i] = ss_wx_temp_rng[i] =
        ss_wx_rain_lbl[i] = NULL;
  ss_wx_dirty = true;
}

// ── Thai tone marks ─────────────────────────────────────
// LVGL 8 does no OpenType shaping, so a tone mark after an upper vowel (นี้,
// ชื้น, เพื่อ) is drawn at its resting height — on top of the vowel. These
// font copies lift stacked tones clear of the vowel with TH_HEADROOM headroom.
#define TH_HEADROOM 5

static bool th_upper_vowel(uint32_t c) {
  return c == 0x0E31 || (c >= 0x0E34 && c <= 0x0E37) || c == 0x0E47 ||
         c == 0x0E4D;
}
static bool th_tone(uint32_t c) { return c >= 0x0E48 && c <= 0x0E4C; }

static lv_coord_t s_th_vowel_top = 0;

static bool th_glyph_dsc(const lv_font_t *f, lv_font_glyph_dsc_t *g,
                         uint32_t c, uint32_t next) {
  if (!lv_font_get_glyph_dsc_fmt_txt(f, g, c, next)) return false;
  if (th_upper_vowel(c))
    s_th_vowel_top = g->ofs_y + g->box_h;
  else if (th_tone(c)) {
    if (s_th_vowel_top && g->ofs_y <= s_th_vowel_top) g->ofs_y = s_th_vowel_top + 1;
  } else
    s_th_vowel_top = 0;
  return true;
}

static lv_font_t s_th_font12, s_th_font14;
static const lv_font_t *th_font(int size) {
  static bool ready = false;
  if (!ready) {
    s_th_font12 = lv_font_montserrat_12;
    s_th_font14 = lv_font_montserrat_14;
    for (lv_font_t *f : {&s_th_font12, &s_th_font14}) {
      f->get_glyph_dsc = th_glyph_dsc;
      f->line_height += TH_HEADROOM;
    }
    ready = true;
  }
  return size == 14 ? &s_th_font14 : &s_th_font12;
}

// ── Weather icons (flat vector shapes, zero gradients) ──
enum WxKind { WX_SUN, WX_PARTLY, WX_CLOUD, WX_FOG, WX_RAIN, WX_SNOW, WX_STORM };

static WxKind wmo_kind(int code) {
  if (code <= 1)  return WX_SUN;
  if (code == 2)  return WX_PARTLY;
  if (code == 3)  return WX_CLOUD;
  if (code <= 48) return WX_FOG;
  if (code <= 67) return WX_RAIN;
  if (code <= 77) return WX_SNOW;
  if (code <= 82) return WX_RAIN;
  if (code <= 86) return WX_SNOW;
  return WX_STORM;
}

static lv_obj_t *wx_shape(lv_obj_t *p, int x, int y, int w, int h, int radius,
                          uint32_t hex) {
  lv_obj_t *o = lv_obj_create(p);
  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, w, h);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_style_radius(o, radius, 0);
  lv_obj_set_style_bg_color(o, lv_color_hex(hex), 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
  return o;
}

static void wx_cloud(lv_obj_t *box, int s, int dy, float k, int dx) {
  const uint32_t c = CLR_HEX_TEXT_MID;
  int bw = (int)(s * 0.80f * k), bh = (int)(s * 0.30f * k);
  int bx = dx + (s - bw) / 2, by = dy + (int)(s * 0.46f);
  int d1 = (int)(s * 0.36f * k), d2 = (int)(s * 0.48f * k);
  wx_shape(box, bx + bw / 8, by - d1 / 2, d1, d1, LV_RADIUS_CIRCLE, c);
  wx_shape(box, bx + bw / 2 - d2 / 3, by - d2 * 2 / 3, d2, d2,
           LV_RADIUS_CIRCLE, c);
  wx_shape(box, bx, by, bw, bh, bh / 2, c);
}

// Persistent point storage for lightning bolts: slot 0 = main icon, 1..N = forecast cards.
static lv_point_t s_bolt_pts[1 + WEATHER_FORECAST_DAYS][4];

static void wx_draw_icon(lv_obj_t *box, int s, int code, int slot) {
  if (!box) return;
  lv_obj_clean(box);
  const WxKind k = wmo_kind(code);
  const bool precip = (k == WX_RAIN || k == WX_SNOW || k == WX_STORM);
  const int lift = precip ? -(int)(s * 0.14f) : 0;

  switch (k) {
  case WX_SUN: {
    int d = (int)(s * 0.56f);
    lv_obj_t *sun = wx_shape(box, (s - d) / 2, (s - d) / 2, d, d,
                             LV_RADIUS_CIRCLE, CLR_HEX_ACCENT);
    lv_obj_set_style_shadow_color(sun, lv_color_hex(CLR_HEX_ACCENT), 0);
    lv_obj_set_style_shadow_width(sun, s / 4, 0);
    lv_obj_set_style_shadow_opa(sun, LV_OPA_30, 0);
    break;
  }
  case WX_PARTLY: {
    int d = (int)(s * 0.42f);
    wx_shape(box, (int)(s * 0.08f), (int)(s * 0.10f), d, d, LV_RADIUS_CIRCLE,
             CLR_HEX_ACCENT);
    wx_cloud(box, s, (int)(s * 0.10f), 0.85f, (int)(s * 0.08f));
    break;
  }
  case WX_FOG: {
    int h = s / 11 < 2 ? 2 : s / 11;
    for (int i = 0; i < 3; i++)
      wx_shape(box, (int)(s * (i == 1 ? 0.10f : 0.20f)),
               (int)(s * (0.28f + 0.20f * i)), (int)(s * (i == 1 ? 0.80f : 0.60f)),
               h, h / 2, CLR_HEX_TEXT_LOW);
    break;
  }
  default:
    wx_cloud(box, s, lift, 1.0f, 0);
    break;
  }

  const int fall_y = (int)(s * 0.70f);
  if (k == WX_RAIN) {
    int w = s / 14 < 2 ? 2 : s / 14, h = (int)(s * 0.20f);
    for (int i = 0; i < 3; i++)
      wx_shape(box, (int)(s * (0.28f + 0.22f * i)) - w / 2, fall_y, w, h, w / 2,
               CLR_HEX_COOL);
  } else if (k == WX_SNOW) {
    int d = s / 8 < 3 ? 3 : s / 8;
    for (int i = 0; i < 3; i++)
      wx_shape(box, (int)(s * (0.28f + 0.22f * i)) - d / 2,
               fall_y + (i == 1 ? d : 0), d, d, LV_RADIUS_CIRCLE, CLR_HEX_TEXT_HI);
  } else if (k == WX_STORM) {
    lv_point_t *p = s_bolt_pts[slot];
    p[0] = {(lv_coord_t)(s * 0.56f), (lv_coord_t)(s * 0.58f)};
    p[1] = {(lv_coord_t)(s * 0.42f), (lv_coord_t)(s * 0.78f)};
    p[2] = {(lv_coord_t)(s * 0.58f), (lv_coord_t)(s * 0.78f)};
    p[3] = {(lv_coord_t)(s * 0.44f), (lv_coord_t)(s * 0.98f)};
    lv_obj_t *bolt = lv_line_create(box);
    lv_line_set_points(bolt, p, 4);
    lv_obj_set_style_line_color(bolt, lv_color_hex(CLR_HEX_ACCENT), 0);
    lv_obj_set_style_line_width(bolt, s / 14 < 2 ? 2 : s / 14, 0);
    lv_obj_set_style_line_rounded(bolt, true, 0);
    lv_obj_clear_flag(bolt, LV_OBJ_FLAG_CLICKABLE);
  }
}

// ── Shared flat container & label primitives ────────────
// All children are non-clickable so tapping anywhere wakes the panel.
static lv_obj_t *wx_box(lv_obj_t *p, int w, int h) {
  lv_obj_t *o = lv_obj_create(p);
  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, w, h);
  lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
  return o;
}

static lv_obj_t *wx_icon_box(lv_obj_t *p, int s) { return wx_box(p, s, s); }

static lv_obj_t *wx_label(lv_obj_t *p, const lv_font_t *font, uint32_t hex) {
  lv_obj_t *l = lv_label_create(p);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(hex), 0);
  lv_label_set_text(l, "");
  lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
  return l;
}

// Flat ambient surface card (zero gradient — RGB565 ST7796 safe).
static lv_obj_t *ss_ambient_card(lv_obj_t *p, int w, int h, int radius, bool accent_tint = false) {
  lv_obj_t *c = wx_box(p, w, h);
  lv_obj_set_style_bg_color(
      c, lv_color_hex(accent_tint ? SS_WX_TODAY_TINT : CLR_HEX_SURFACE_0), 0);
  lv_obj_set_style_bg_grad_dir(c, LV_GRAD_DIR_NONE, 0);
  lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(
      c, lv_color_hex(accent_tint ? CLR_HEX_ACCENT : CLR_HEX_HAIRLINE), 0);
  lv_obj_set_style_border_width(c, 1, 0);
  lv_obj_set_style_border_opa(c, accent_tint ? LV_OPA_60 : LV_OPA_60, 0);
  lv_obj_set_style_radius(c, radius, 0);
  return c;
}

// Compact stock ticker strip (reused by both Style 0 Flip & Style 1 Minimal).
// Each active slot gets a fixed width box with hairline dividers between slots
// and single-line clipping, so neighbouring symbols can never overlap.
static void build_stock_strip(lv_obj_t *wrap, int y_pos, int height) {
  lv_obj_t *bar = ss_ambient_card(wrap, SS_INNER_W, height, 8);
  lv_obj_set_pos(bar, SS_SIDE_PAD, y_pos);
  lv_obj_set_style_pad_hor(bar, 6, 0);
  lv_obj_set_style_pad_column(bar, 4, 0);
  lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

  int active_cnt = 0;
  for (int i = 0; i < STOCK_MAX_SYMBOLS; i++) {
    if (stockSymbols[i][0] != '\0') active_cnt++;
  }
  const bool show_all = (active_cnt == 0);
  const int slots = show_all ? STOCK_MAX_SYMBOLS : active_cnt;
  // Available width = 452 - 12 (hor pad) - (slots - 1) * (4 + 1 + 4) (dividers + gaps)
  const int slot_w = (SS_INNER_W - 12 - (slots - 1) * 9) / slots;

  int created = 0;
  for (int i = 0; i < STOCK_MAX_SYMBOLS; i++) {
    if (!show_all && stockSymbols[i][0] == '\0') {
      ss_stock_lbl[i] = NULL;
      continue;
    }
    if (created > 0) {
      lv_obj_t *sep = wx_box(bar, 1, 10);
      lv_obj_set_style_bg_color(sep, lv_color_hex(CLR_HEX_HAIRLINE), 0);
      lv_obj_set_style_bg_opa(sep, LV_OPA_70, 0);
    }
    ss_stock_lbl[i] = wx_label(bar, &lv_font_montserrat_12, CLR_HEX_TEXT_HI);
    lv_label_set_recolor(ss_stock_lbl[i], true);
    lv_label_set_long_mode(ss_stock_lbl[i], LV_LABEL_LONG_CLIP);
    lv_obj_set_size(ss_stock_lbl[i], slot_w, 14);
    lv_obj_set_style_text_align(ss_stock_lbl[i], LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(ss_stock_lbl[i], "--");
    created++;
  }
}

static void refresh_stock_strip() {
  if (!stockEnabled) return;
  for (int i = 0; i < STOCK_MAX_SYMBOLS; i++) {
    if (!ss_stock_lbl[i]) continue;
    if (!stockData[i].is_valid) {
      char no_data_buf[36];
      if (stockSymbols[i][0]) {
        char disp_sym[12] = {};
        strncpy(disp_sym, stockSymbols[i], sizeof(disp_sym) - 1);
        char *dot = strchr(disp_sym, '.');
        if (dot) *dot = '\0';
        snprintf(no_data_buf, sizeof(no_data_buf),
                 "%s #" SS_STOCK_NA_COLOR " N/A#", disp_sym);
      } else {
        snprintf(no_data_buf, sizeof(no_data_buf), "--");
      }
      lv_obj_set_style_text_opa(ss_stock_lbl[i], LV_OPA_COVER, 0);
      ss_set_text(ss_stock_lbl[i], no_data_buf);
      continue;
    }
    char disp[12] = {};
    strncpy(disp, stockData[i].symbol, sizeof(disp) - 1);
    char *dot = strchr(disp, '.');
    if (dot) *dot = '\0';

    // Adaptive decimals keep high-value symbols (e.g. XAU/USD, BTC) compact.
    char pBuf[16];
    float price = stockData[i].price;
    if (price >= 1000.0f)      snprintf(pBuf, sizeof(pBuf), "%.0f", price);
    else if (price >= 100.0f)  snprintf(pBuf, sizeof(pBuf), "%.1f", price);
    else                       snprintf(pBuf, sizeof(pBuf), "%.2f", price);

    const float pct = stockData[i].percent_change;
    const bool is_up = pct > 0.001f;
    const bool is_down = pct < -0.001f;
    const char *color = is_up ? SS_STOCK_UP_COLOR
                              : (is_down ? SS_STOCK_DOWN_COLOR : SS_STOCK_FLAT_COLOR);
    const char *trend = is_up ? LV_SYMBOL_UP : (is_down ? LV_SYMBOL_DOWN : "");
    char buf[72];
    if (is_up || is_down) {
      snprintf(buf, sizeof(buf), "%s %s #%s %s%.1f%%#",
               disp, pBuf, color, trend, fabsf(pct));
    } else {
      snprintf(buf, sizeof(buf), "%s %s #" SS_STOCK_FLAT_COLOR " 0.0%%#",
               disp, pBuf);
    }
    lv_obj_set_style_text_opa(ss_stock_lbl[i], LV_OPA_COVER, 0);
    ss_set_text(ss_stock_lbl[i], buf);
  }
}

// ── Arrows for Weather style ────────────────────────────
static const lv_point_t s_arrow_up[5] = {{0, 3}, {3, 0}, {3, 10}, {3, 0}, {6, 3}};
static const lv_point_t s_arrow_dn[5] = {{0, 7}, {3, 10}, {3, 0}, {3, 10}, {6, 7}};

static lv_obj_t *wx_arrow(lv_obj_t *p, const lv_point_t *pts) {
  lv_obj_t *l = lv_line_create(p);
  lv_line_set_points(l, pts, 5);
  lv_obj_set_style_line_color(l, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
  lv_obj_set_style_line_width(l, 1, 0);
  lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
  return l;
}

static uint32_t wx_rain_hex(int pct) {
  return pct >= 60 ? CLR_HEX_COOL : CLR_HEX_TEXT_LOW;
}

// ── Style 3: Weather Forecast ───────────────────────────
static void build_weather_style(lv_obj_t *wrap) {
  const lv_font_t *th12 = th_font(12), *th14 = th_font(14);
  const int inner_w = SS_INNER_W;

  // Top row: connectivity+on-count left, forecast age center, timer/sched right.
  ss_label_mqtt_wifi = wx_label(wrap, th14, CLR_HEX_TEXT_LOW);
  lv_label_set_recolor(ss_label_mqtt_wifi, true);
  lv_obj_set_pos(ss_label_mqtt_wifi, SS_SIDE_PAD, 12 - TH_HEADROOM);

  ss_label_sysinfo = wx_label(wrap, th12, CLR_HEX_TEXT_LOW);
  lv_obj_align(ss_label_sysinfo, LV_ALIGN_TOP_MID, 0, 12 - TH_HEADROOM);

  ss_wx_top_right_lbl = wx_label(wrap, th12, CLR_HEX_ACCENT_HI);
  lv_label_set_long_mode(ss_wx_top_right_lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_wx_top_right_lbl, 146);
  lv_obj_set_style_text_align(ss_wx_top_right_lbl, LV_TEXT_ALIGN_RIGHT, 0);
  lv_obj_align(ss_wx_top_right_lbl, LV_ALIGN_TOP_RIGHT, -SS_SIDE_PAD, 12 - TH_HEADROOM);

  // Upper-left: clock, localized date, and compact live US AQI pill
  ss_wx_time_lbl = wx_label(wrap, &lv_font_montserrat_48, CLR_HEX_TEXT_HI);
  lv_obj_set_style_text_letter_space(ss_wx_time_lbl, 3, 0);
  lv_label_set_text(ss_wx_time_lbl, currentTime);
  lv_obj_align(ss_wx_time_lbl, LV_ALIGN_TOP_LEFT, SS_SIDE_PAD, SS_WX_TOP_Y);

  ss_meridiem_lbl = wx_label(wrap, &lv_font_montserrat_14, CLR_HEX_TEXT_LOW);
  lv_label_set_text(ss_meridiem_lbl, currentMeridiem);
  lv_obj_align_to(ss_meridiem_lbl, ss_wx_time_lbl, LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -8);

  ss_label_date = wx_label(wrap, th14, CLR_HEX_TEXT_MID);
  lv_label_set_long_mode(ss_label_date, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_label_date, inner_w - SS_WX_COL_W - 22);
  lv_obj_align(ss_label_date, LV_ALIGN_TOP_LEFT, SS_SIDE_PAD, SS_WX_TOP_Y + 48);

  // Compact US AQI badge tucked neatly below date (y = 102..122, clear of hourly y=128)
  ss_wx_aqi_pill = ss_ambient_card(wrap, LV_SIZE_CONTENT, 21, 10);
  lv_obj_set_pos(ss_wx_aqi_pill, SS_SIDE_PAD, SS_WX_TOP_Y + 72);
  lv_obj_set_style_pad_hor(ss_wx_aqi_pill, 8, 0);
  lv_obj_set_style_pad_ver(ss_wx_aqi_pill, 0, 0);
  lv_obj_set_flex_flow(ss_wx_aqi_pill, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(ss_wx_aqi_pill, LV_FLEX_ALIGN_START,
                        LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(ss_wx_aqi_pill, 6, 0);
  lv_obj_add_flag(ss_wx_aqi_pill, LV_OBJ_FLAG_HIDDEN);

  ss_wx_aqi_dot = wx_shape(ss_wx_aqi_pill, 0, 0, 6, 6, LV_RADIUS_CIRCLE, CLR_HEX_OK);
  ss_wx_aqi_lbl = wx_label(ss_wx_aqi_pill, th12, CLR_HEX_TEXT_HI);

  // Vertical hairline between left clock/date and right conditions
  lv_obj_t *vrule = wx_box(wrap, 1, 88);
  lv_obj_set_style_bg_color(vrule, lv_color_hex(CLR_HEX_HAIRLINE), 0);
  lv_obj_set_style_bg_opa(vrule, LV_OPA_70, 0);
  lv_obj_align(vrule, LV_ALIGN_TOP_RIGHT, -(SS_SIDE_PAD + SS_WX_COL_W + 10),
               SS_WX_TOP_Y + 4);

  // Upper-right: today's conditions
  lv_obj_t *col = wx_box(wrap, SS_WX_COL_W, 94);
  lv_obj_align(col, LV_ALIGN_TOP_RIGHT, -SS_SIDE_PAD, SS_WX_TOP_Y);

  ss_wx_now_icon = wx_icon_box(col, SS_WX_NOW_ICON);
  lv_obj_set_pos(ss_wx_now_icon, 0, 2);

  const int tx = SS_WX_NOW_ICON + 10;
  ss_wx_temp_lbl = wx_label(col, &lv_font_montserrat_24, CLR_HEX_TEXT_HI);
  lv_obj_set_pos(ss_wx_temp_lbl, tx, 0);

  ss_wx_hilo = wx_box(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(ss_wx_hilo, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(ss_wx_hilo, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(ss_wx_hilo, 3, 0);
  lv_obj_set_y(ss_wx_hilo, 9);
  wx_arrow(ss_wx_hilo, s_arrow_up);
  ss_wx_hi_lbl = wx_label(ss_wx_hilo, &lv_font_montserrat_12, CLR_HEX_TEXT_MID);
  wx_arrow(ss_wx_hilo, s_arrow_dn);
  ss_wx_lo_lbl = wx_label(ss_wx_hilo, &lv_font_montserrat_12, CLR_HEX_TEXT_LOW);

  ss_wx_cond_lbl = wx_label(col, th14, CLR_HEX_TEXT_HI);
  lv_label_set_long_mode(ss_wx_cond_lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_wx_cond_lbl, SS_WX_COL_W - tx);
  lv_obj_set_pos(ss_wx_cond_lbl, tx, 24);

  ss_wx_place_lbl = wx_label(col, th12, CLR_HEX_TEXT_MID);
  lv_label_set_long_mode(ss_wx_place_lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_wx_place_lbl, SS_WX_COL_W);
  lv_obj_set_pos(ss_wx_place_lbl, 0, 48);

  ss_wx_detail_lbl = wx_label(col, th12, CLR_HEX_TEXT_LOW);
  lv_label_set_long_mode(ss_wx_detail_lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_wx_detail_lbl, SS_WX_COL_W);
  lv_obj_set_pos(ss_wx_detail_lbl, 0, 68);

  // Hourly rain strip
  ss_wx_hr_panel = ss_ambient_card(wrap, inner_w, SS_WX_HR_H, 10, false);
  lv_obj_set_pos(ss_wx_hr_panel, SS_SIDE_PAD, SS_WX_HR_Y);
  lv_obj_add_flag(ss_wx_hr_panel, LV_OBJ_FLAG_HIDDEN);

  lv_obj_t *cap = wx_label(ss_wx_hr_panel, th12, CLR_HEX_TEXT_LOW);
  lv_label_set_text(cap, L(L_WX_HOURLY));
  lv_label_set_long_mode(cap, LV_LABEL_LONG_CLIP);
  lv_obj_set_width(cap, SS_WX_HR_CAP_W - 6);
  lv_obj_set_pos(cap, 4, 2);
  lv_obj_t *cap_rain = wx_label(ss_wx_hr_panel, &lv_font_montserrat_12, CLR_HEX_COOL);
  lv_label_set_text(cap_rain, LV_SYMBOL_TINT " %");
  lv_obj_set_pos(cap_rain, 6, 46);

  const int slot_w = (inner_w - SS_WX_HR_CAP_W - 4) / WEATHER_HOURLY_SLOTS;
  for (int i = 0; i < WEATHER_HOURLY_SLOTS; i++) {
    lv_obj_t *slot = wx_box(ss_wx_hr_panel, slot_w, SS_WX_HR_H - 2);
    lv_obj_set_pos(slot, SS_WX_HR_CAP_W + i * slot_w, 0);

    ss_wx_hr_time[i] = wx_label(slot, &lv_font_montserrat_12,
                                i == 0 ? CLR_HEX_ACCENT_HI : CLR_HEX_TEXT_LOW);
    lv_obj_align(ss_wx_hr_time[i], LV_ALIGN_TOP_MID, 0, 4);

    ss_wx_hr_temp[i] = wx_label(slot, &lv_font_montserrat_14, CLR_HEX_TEXT_HI);
    lv_obj_align(ss_wx_hr_temp[i], LV_ALIGN_TOP_MID, 0, 18);

    lv_obj_t *track = wx_box(slot, SS_WX_BAR_W, SS_WX_BAR_H);
    lv_obj_set_style_bg_color(track, lv_color_hex(CLR_HEX_HAIRLINE), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_50, 0);
    lv_obj_set_style_radius(track, 2, 0);
    lv_obj_align(track, LV_ALIGN_TOP_MID, 0, 37);
    ss_wx_hr_bar[i] = wx_box(track, SS_WX_BAR_W, 0);
    lv_obj_set_style_bg_opa(ss_wx_hr_bar[i], LV_OPA_COVER, 0);
    lv_obj_set_style_radius(ss_wx_hr_bar[i], 2, 0);
    lv_obj_align(ss_wx_hr_bar[i], LV_ALIGN_BOTTOM_MID, 0, 0);

    ss_wx_hr_pct[i] = wx_label(slot, &lv_font_montserrat_12, CLR_HEX_TEXT_LOW);
    lv_obj_align(ss_wx_hr_pct[i], LV_ALIGN_TOP_MID, 0, 46);
  }

  // 5-Day Forecast cards
  const int card_w =
      (inner_w - SS_WX_CARD_GAP * (WEATHER_FORECAST_DAYS - 1)) / WEATHER_FORECAST_DAYS;
  for (int i = 0; i < WEATHER_FORECAST_DAYS; i++) {
    lv_obj_t *c = ss_ambient_card(wrap, card_w, SS_WX_CARD_H, 10, i == 0);
    lv_obj_set_pos(c, SS_SIDE_PAD + i * (card_w + SS_WX_CARD_GAP), SS_WX_CARD_Y);
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
    ss_wx_card[i] = c;

    ss_wx_day_lbl[i] =
        wx_label(c, th12, i == 0 ? CLR_HEX_ACCENT_HI : CLR_HEX_TEXT_MID);
    lv_obj_align(ss_wx_day_lbl[i], LV_ALIGN_TOP_MID, 0, 3);

    ss_wx_fc_icon[i] = wx_icon_box(c, SS_WX_FC_ICON);
    lv_obj_align(ss_wx_fc_icon[i], LV_ALIGN_TOP_MID, 0, 28);

    ss_wx_temp_rng[i] = wx_label(c, &lv_font_montserrat_14, CLR_HEX_TEXT_HI);
    lv_label_set_recolor(ss_wx_temp_rng[i], true);
    lv_obj_align(ss_wx_temp_rng[i], LV_ALIGN_TOP_MID, 0, 58);

    ss_wx_rain_lbl[i] = wx_label(c, &lv_font_montserrat_12, CLR_HEX_TEXT_LOW);
    lv_obj_align(ss_wx_rain_lbl[i], LV_ALIGN_TOP_MID, 0, 76);
  }
}

static void refresh_weather_style() {
  char buf[96];
  if (!ss_wx_temp_lbl) return;

  if (weatherValid) {
    snprintf(buf, sizeof(buf), "%.0f\xC2\xB0", weatherTemp);
    lv_label_set_text(ss_wx_temp_lbl, buf);
    lv_label_set_text(ss_wx_cond_lbl, wmoToDesc(weatherCode));
    wx_draw_icon(ss_wx_now_icon, SS_WX_NOW_ICON, weatherCode, 0);
  } else {
    lv_label_set_text(ss_wx_temp_lbl, "--\xC2\xB0");
    lv_label_set_text(ss_wx_cond_lbl, "");
    lv_obj_clean(ss_wx_now_icon);
  }

  if (weatherValid && weatherForecastDays > 0) {
    snprintf(buf, sizeof(buf), "%d\xC2\xB0 ", weatherForecast[0].hi);
    lv_label_set_text(ss_wx_hi_lbl, buf);
    snprintf(buf, sizeof(buf), "%d\xC2\xB0", weatherForecast[0].lo);
    lv_label_set_text(ss_wx_lo_lbl, buf);
    lv_obj_clear_flag(ss_wx_hilo, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(ss_wx_hilo, LV_OBJ_FLAG_HIDDEN);
  }
  lv_obj_update_layout(ss_wx_temp_lbl);
  lv_obj_set_x(ss_wx_hilo,
               lv_obj_get_x(ss_wx_temp_lbl) + lv_obj_get_width(ss_wx_temp_lbl) + 8);

  const char *place = weatherCityName[0] ? weatherCityName : weatherCity;
  snprintf(buf, sizeof(buf), LV_SYMBOL_GPS " %s", place);
  trim_partial_utf8(buf);
  lv_label_set_text(ss_wx_place_lbl, buf);

  // Compact detail row so feels-like, humidity, and wind all fit inside 196 px.
  if (weatherValid) {
    snprintf(buf, sizeof(buf), "%s %.0f\xC2\xB0 \xC2\xB7 %d%% \xC2\xB7 %.0f %s",
             L(L_WX_FEELS), weatherFeels, weatherHumidity,
             weatherWind, L(L_WX_KMH));
    trim_partial_utf8(buf);
    lv_label_set_text(ss_wx_detail_lbl, buf);
  } else {
    lv_label_set_text(ss_wx_detail_lbl, "");
  }

  // US AQI pill under the date
  if (ss_wx_aqi_pill) {
    if (airQualityValid) {
      uint32_t aqi_hex = CLR_HEX_OK;
      const char *band = ss_aqi_info(airQualityAqi, &aqi_hex, NULL);
      lv_obj_set_style_bg_color(ss_wx_aqi_dot, lv_color_hex(aqi_hex), 0);
      lv_obj_set_style_border_color(ss_wx_aqi_pill, lv_color_hex(aqi_hex), 0);
      lv_obj_set_style_border_opa(ss_wx_aqi_pill, LV_OPA_50, 0);
      lv_obj_set_style_text_color(ss_wx_aqi_lbl, lv_color_hex(aqi_hex), 0);
      snprintf(buf, sizeof(buf), "AQI %d \xC2\xB7 %s", airQualityAqi, band);
      trim_partial_utf8(buf);
      lv_label_set_text(ss_wx_aqi_lbl, buf);
      lv_obj_clear_flag(ss_wx_aqi_pill, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(ss_wx_aqi_pill, LV_OBJ_FLAG_HIDDEN);
    }
  }

  // Hourly strip
  const bool have_hours = weatherValid && weatherHourlyCount > 0;
  if (have_hours) lv_obj_clear_flag(ss_wx_hr_panel, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(ss_wx_hr_panel, LV_OBJ_FLAG_HIDDEN);
  for (int i = 0; have_hours && i < WEATHER_HOURLY_SLOTS; i++) {
    lv_obj_t *slot = lv_obj_get_parent(ss_wx_hr_time[i]);
    if (i >= weatherHourlyCount) {
      lv_obj_add_flag(slot, LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    lv_obj_clear_flag(slot, LV_OBJ_FLAG_HIDDEN);
    const WeatherHour &h = weatherHourly[i];
    if (use24HourFormat)
      snprintf(buf, sizeof(buf), "%02d:00", h.hour);
    else
      snprintf(buf, sizeof(buf), "%d%s", h.hour % 12 ? h.hour % 12 : 12,
               h.hour < 12 ? "am" : "pm");
    lv_label_set_text(ss_wx_hr_time[i], buf);
    snprintf(buf, sizeof(buf), "%d\xC2\xB0", h.temp);
    lv_label_set_text(ss_wx_hr_temp[i], buf);

    if (h.rainPct >= 0) {
      snprintf(buf, sizeof(buf), "%d%%", h.rainPct);
      lv_obj_set_style_text_color(ss_wx_hr_pct[i], lv_color_hex(wx_rain_hex(h.rainPct)), 0);
      int bh = h.rainPct * SS_WX_BAR_H / 100;
      lv_obj_set_height(ss_wx_hr_bar[i], bh < 2 ? 2 : bh);
      lv_obj_set_style_bg_color(ss_wx_hr_bar[i], lv_color_hex(wx_rain_hex(h.rainPct)), 0);
      lv_obj_clear_flag(ss_wx_hr_bar[i], LV_OBJ_FLAG_HIDDEN);
    } else {
      snprintf(buf, sizeof(buf), "-");
      lv_obj_add_flag(ss_wx_hr_bar[i], LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(ss_wx_hr_pct[i], buf);
  }

  static const LangKey day_keys[7] = {L_DAYL_SU, L_DAYL_MO, L_DAYL_TU, L_DAYL_WE,
                                      L_DAYL_TH, L_DAYL_FR, L_DAYL_SA};
  for (int i = 0; i < WEATHER_FORECAST_DAYS; i++) {
    if (!ss_wx_card[i]) continue;
    if (!weatherValid || i >= weatherForecastDays) {
      lv_obj_add_flag(ss_wx_card[i], LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    const WeatherDay &d = weatherForecast[i];
    lv_obj_clear_flag(ss_wx_card[i], LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(ss_wx_day_lbl[i],
                      i == 0 ? L(L_TODAY) : L(day_keys[d.wday % 7]));
    wx_draw_icon(ss_wx_fc_icon[i], SS_WX_FC_ICON, d.code, 1 + i);
    snprintf(buf, sizeof(buf), "%d\xC2\xB0 #9C9CA8 %d\xC2\xB0#", d.hi, d.lo);
    lv_label_set_text(ss_wx_temp_rng[i], buf);
    if (d.rainPct >= 0) {
      snprintf(buf, sizeof(buf), LV_SYMBOL_TINT " %d%%", d.rainPct);
      lv_label_set_text(ss_wx_rain_lbl[i], buf);
      lv_obj_set_style_text_color(ss_wx_rain_lbl[i],
                                  lv_color_hex(wx_rain_hex(d.rainPct)), 0);
    } else {
      lv_label_set_text(ss_wx_rain_lbl[i], "");
    }
  }

  if (weatherUpdatedAt[0])
    snprintf(buf, sizeof(buf), "%s %s", L(L_WX_UPDATED), weatherUpdatedAt);
  else
    snprintf(buf, sizeof(buf), "Open-Meteo");
  trim_partial_utf8(buf);
  lv_label_set_text(ss_label_sysinfo, buf);

  ss_wx_gen_shown = weatherGeneration;
  ss_wx_dirty = false;
}

// ── Animations ──────────────────────────────────────────
static void colon_opa_anim_cb(void *obj, int32_t v) {
  lv_obj_set_style_text_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

static void start_colon_pulse(lv_obj_t *colon) {
  if (!colon) return;
  lv_anim_t pulse;
  lv_anim_init(&pulse);
  lv_anim_set_var(&pulse, colon);
  lv_anim_set_values(&pulse, LV_OPA_COVER, LV_OPA_20);
  lv_anim_set_time(&pulse, 850);
  lv_anim_set_playback_time(&pulse, 850);
  lv_anim_set_repeat_count(&pulse, LV_ANIM_REPEAT_INFINITE);
  lv_anim_set_path_cb(&pulse, lv_anim_path_ease_in_out);
  lv_anim_set_exec_cb(&pulse, colon_opa_anim_cb);
  lv_anim_start(&pulse);
}

// Height + opacity flip animation (avoid lv_obj_set_style_transform_angle — crashes).
static void flap_h_anim_cb(void *obj, int32_t v) {
  lv_obj_set_height((lv_obj_t *)obj, v);
}
static void flap_opa_anim_cb(void *obj, int32_t v) {
  lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

// ── Dismiss & Touch ─────────────────────────────────────
void dismiss_screensaver() {
  if (!screensaverActive) return;
  screensaverActive = false;
  lastTouchTime = millis();
  if (ui_ScreenMain)
    lv_scr_load_anim(ui_ScreenMain, LV_SCR_LOAD_ANIM_FADE_ON, 250, 0, true);
  ui_ScreenSaver = NULL;
  last_built_style = -1;
  reset_all_ss_pointers();
}

void screensaver_touch_cb(lv_event_t *e) {
  if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
    if (millis() - last_ss_activation_ms < 500)
      return;
    dismiss_screensaver();
  }
}

// ── Split-Flap Digit Card (Style 0) ─────────────────────
// Machined flat neutral slab (R=G RGB565 safe), crisp 120px digit, center
// mechanical split seam, and left/right metallic side hinges.
lv_obj_t *create_flip_flap(lv_obj_t *parent, int x_offset) {
  lv_obj_t *flap = lv_obj_create(parent);
  lv_obj_set_size(flap, SS_FLAP_W, s_active_flap_h);
  lv_obj_align(flap, LV_ALIGN_CENTER, x_offset, s_active_clock_y);

  lv_obj_set_style_bg_color(flap, lv_color_hex(CLR_HEX_SURFACE_1), 0);
  lv_obj_set_style_bg_grad_dir(flap, LV_GRAD_DIR_NONE, 0);
  lv_obj_set_style_bg_opa(flap, LV_OPA_COVER, 0);

  lv_obj_set_style_border_color(flap, lv_color_hex(CLR_HEX_HAIRLINE), 0);
  lv_obj_set_style_border_width(flap, 1, 0);
  lv_obj_set_style_border_opa(flap, LV_OPA_70, 0);
  lv_obj_set_style_radius(flap, 12, 0);

  lv_obj_set_style_shadow_color(flap, lv_color_black(), 0);
  lv_obj_set_style_shadow_width(flap, 20, 0);
  lv_obj_set_style_shadow_ofs_y(flap, 5, 0);
  lv_obj_set_style_shadow_opa(flap, LV_OPA_50, 0);
  lv_obj_set_style_pad_all(flap, 0, 0);
  lv_obj_clear_flag(flap, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(flap, LV_OBJ_FLAG_CLICKABLE);

  // Subtle top glass edge highlight
  lv_obj_t *highlight = wx_box(flap, SS_FLAP_W - 24, 1);
  lv_obj_align(highlight, LV_ALIGN_TOP_MID, 0, 4);
  lv_obj_set_style_bg_color(highlight, lv_color_white(), 0);
  lv_obj_set_style_bg_opa(highlight, LV_OPA_20, 0);

  // Large 120px digit
  lv_obj_t *lbl = lv_label_create(flap);
  lv_obj_set_style_text_font(lbl, &lv_font_arial_120, 0);
  lv_obj_set_style_text_color(lbl, lv_color_hex(CLR_HEX_TEXT_HI), 0);
  lv_label_set_text(lbl, "0");
  lv_obj_center(lbl);
  lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

  // Mechanical center seam: dark split + faint lit bottom lip
  lv_obj_t *seam = wx_box(flap, SS_FLAP_W, 2);
  lv_obj_align(seam, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_color(seam, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(seam, LV_OPA_80, 0);

  lv_obj_t *seam_lip = wx_box(flap, SS_FLAP_W, 1);
  lv_obj_align(seam_lip, LV_ALIGN_CENTER, 0, 2);
  lv_obj_set_style_bg_color(seam_lip, lv_color_white(), 0);
  lv_obj_set_style_bg_opa(seam_lip, LV_OPA_10, 0);

  // Machined metallic side-hinge pins on the center seam
  for (int side = 0; side < 2; side++) {
    lv_obj_t *hinge = wx_box(flap, 4, 12);
    lv_obj_align(hinge, side == 0 ? LV_ALIGN_LEFT_MID : LV_ALIGN_RIGHT_MID,
                 side == 0 ? 1 : -1, 0);
    lv_obj_set_style_bg_color(hinge, lv_color_hex(CLR_HEX_SURFACE_2), 0);
    lv_obj_set_style_bg_opa(hinge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(hinge, lv_color_black(), 0);
    lv_obj_set_style_border_width(hinge, 1, 0);
    lv_obj_set_style_radius(hinge, 2, 0);
  }

  return lbl;
}

// ── Ambient Info Dock Refresh (Style 0 Flip & Style 1 Minimal) ──
static void refresh_ambient_dock(int on_count, int total_count) {
  char buf[128];

  // --- Weather slot (icon only redrawn when weatherGeneration changes) ---
  if (ss_dock_wx_icon && (ss_wx_dirty || ss_wx_gen_shown != weatherGeneration)) {
    int icon_sz = (screensaverStyle == 1) ? 36 : 34;
    if (weatherValid)
      wx_draw_icon(ss_dock_wx_icon, icon_sz, weatherCode, 0);
    else
      lv_obj_clean(ss_dock_wx_icon);
    ss_wx_gen_shown = weatherGeneration;
    ss_wx_dirty = false;
  }

  if (ss_dock_wx_temp) {
    if (weatherValid)
      snprintf(buf, sizeof(buf), "%.0f\xC2\xB0", weatherTemp);
    else
      snprintf(buf, sizeof(buf), "--\xC2\xB0");
    ss_set_text(ss_dock_wx_temp, buf);
  }

  if (ss_dock_wx_hilo) {
    if (weatherValid && weatherForecastDays > 0) {
      if (weatherForecast[0].rainPct >= 20)
        snprintf(buf, sizeof(buf), "%d\xC2\xB0/%d\xC2\xB0  #5EC9F5 " LV_SYMBOL_TINT "%d%%#",
                 weatherForecast[0].hi, weatherForecast[0].lo,
                 weatherForecast[0].rainPct);
      else
        snprintf(buf, sizeof(buf), "%d\xC2\xB0 / %d\xC2\xB0",
                 weatherForecast[0].hi, weatherForecast[0].lo);
    } else if (weatherValid) {
      snprintf(buf, sizeof(buf), "%s %.0f\xC2\xB0", L(L_WX_FEELS), weatherFeels);
    } else {
      buf[0] = '\0';
    }
    trim_partial_utf8(buf);
    ss_set_text(ss_dock_wx_hilo, buf);
  }

  const char *place = weatherCityName[0] ? weatherCityName : weatherCity;
  if (ss_dock_wx_cond) {
    if (weatherValid) {
      if (screensaverStyle == 1 && place[0])
        snprintf(buf, sizeof(buf), "%s \xC2\xB7 %s", wmoToDesc(weatherCode), place);
      else
        snprintf(buf, sizeof(buf), "%s", wmoToDesc(weatherCode));
    } else {
      snprintf(buf, sizeof(buf), "%s", place[0] ? place : L(L_OUTDOOR));
    }
    trim_partial_utf8(buf);
    ss_set_text(ss_dock_wx_cond, buf);
  }

  float in_t = 0.0f;
  int in_h = -1;
  bool has_indoor = compute_indoor_climate(&in_t, &in_h);

  // Style 0 Weather card bottom line / Style 1 Weather pill bottom line
  if (ss_dock_wx_sub) {
    if (screensaverStyle == 1) {
      // Minimal pill 1 bottom strip: AQI + Indoor (or Outdoor Feels/Hum)
      if (airQualityValid) {
        const char *aqi_hex_s = "34D399";
        const char *band = ss_aqi_info(airQualityAqi, NULL, &aqi_hex_s);
        if (has_indoor) {
          snprintf(buf, sizeof(buf), "#%s AQI %d %s# \xC2\xB7 %s %.1f\xC2\xB0",
                   aqi_hex_s, airQualityAqi, band, L(L_INDOOR), in_t);
        } else if (weatherValid) {
          snprintf(buf, sizeof(buf), "#%s AQI %d %s# \xC2\xB7 %s %.0f\xC2\xB0",
                   aqi_hex_s, airQualityAqi, band, L(L_WX_FEELS), weatherFeels);
        } else {
          snprintf(buf, sizeof(buf), "#%s AQI %d %s#", aqi_hex_s, airQualityAqi, band);
        }
      } else if (has_indoor) {
        if (in_h >= 0)
          snprintf(buf, sizeof(buf), "%s %.1f\xC2\xB0 \xC2\xB7 %d%%", L(L_INDOOR), in_t, in_h);
        else
          snprintf(buf, sizeof(buf), "%s %.1f\xC2\xB0", L(L_INDOOR), in_t);
      } else if (weatherValid) {
        snprintf(buf, sizeof(buf), "%s %.0f\xC2\xB0 \xC2\xB7 %s %d%%",
                 L(L_WX_FEELS), weatherFeels, L(L_WX_HUM), weatherHumidity);
      } else {
        buf[0] = '\0';
      }
    } else {
      // Style 0 Card 1 bottom line: city name with GPS glyph
      if (place[0])
        snprintf(buf, sizeof(buf), LV_SYMBOL_GPS " %s", place);
      else
        buf[0] = '\0';
    }
    trim_partial_utf8(buf);
    ss_set_text(ss_dock_wx_sub, buf);
  }

  // --- Style 0 Card 2: Air Quality / Indoor Climate ---
  if (ss_dock_env_title && ss_dock_env_val && ss_dock_env_badge && ss_dock_env_sub) {
    if (airQualityValid) {
      uint32_t aqi_hex = CLR_HEX_OK;
      const char *band = ss_aqi_info(airQualityAqi, &aqi_hex, NULL);
      ss_set_text(ss_dock_env_title, L(L_AIR_QUALITY));
      snprintf(buf, sizeof(buf), "%d", airQualityAqi);
      ss_set_text(ss_dock_env_val, buf);
      lv_obj_set_style_text_color(ss_dock_env_val, lv_color_hex(aqi_hex), 0);
      ss_set_text(ss_dock_env_badge, band);
      lv_obj_set_style_text_color(ss_dock_env_badge, lv_color_hex(aqi_hex), 0);

      if (has_indoor) {
        if (in_h >= 0)
          snprintf(buf, sizeof(buf), "%s %.1f\xC2\xB0 \xC2\xB7 %d%%", L(L_INDOOR), in_t, in_h);
        else
          snprintf(buf, sizeof(buf), "%s %.1f\xC2\xB0", L(L_INDOOR), in_t);
      } else if (homePower.valid && (millis() - homePower.updatedAt) < 600000UL) {
        if (fabsf(homePower.homeW) >= 1000.0f)
          snprintf(buf, sizeof(buf), "%s %.2fkW", L(L_HOME_POWER), homePower.homeW / 1000.0f);
        else
          snprintf(buf, sizeof(buf), "%s %.0fW", L(L_HOME_POWER), homePower.homeW);
      } else if (weatherValid) {
        snprintf(buf, sizeof(buf), "%s %.0f\xC2\xB0 \xC2\xB7 %d%%",
                 L(L_WX_FEELS), weatherFeels, weatherHumidity);
      } else {
        buf[0] = '\0';
      }
      trim_partial_utf8(buf);
      ss_set_text(ss_dock_env_sub, buf);
    } else if (has_indoor) {
      ss_set_text(ss_dock_env_title, L(L_INDOOR));
      snprintf(buf, sizeof(buf), "%.1f\xC2\xB0", in_t);
      ss_set_text(ss_dock_env_val, buf);
      lv_obj_set_style_text_color(ss_dock_env_val, lv_color_hex(CLR_HEX_COOL), 0);
      if (in_h >= 0) snprintf(buf, sizeof(buf), "%d%%", in_h);
      else buf[0] = '\0';
      ss_set_text(ss_dock_env_badge, buf);
      lv_obj_set_style_text_color(ss_dock_env_badge, lv_color_hex(CLR_HEX_TEXT_MID), 0);
      if (weatherValid)
        snprintf(buf, sizeof(buf), "%s %.0f\xC2\xB0 \xC2\xB7 %.0f %s",
                 L(L_WX_FEELS), weatherFeels, weatherWind, L(L_WX_KMH));
      else
        buf[0] = '\0';
      trim_partial_utf8(buf);
      ss_set_text(ss_dock_env_sub, buf);
    } else {
      ss_set_text(ss_dock_env_title, L(L_OUTDOOR));
      if (weatherValid) {
        snprintf(buf, sizeof(buf), "%d%%", weatherHumidity);
        ss_set_text(ss_dock_env_val, buf);
        lv_obj_set_style_text_color(ss_dock_env_val, lv_color_hex(CLR_HEX_COOL), 0);
        ss_set_text(ss_dock_env_badge, L(L_WX_HUM));
        lv_obj_set_style_text_color(ss_dock_env_badge, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
        snprintf(buf, sizeof(buf), "%s %.0f\xC2\xB0 \xC2\xB7 %.0f %s",
                 L(L_WX_FEELS), weatherFeels, weatherWind, L(L_WX_KMH));
        trim_partial_utf8(buf);
        ss_set_text(ss_dock_env_sub, buf);
      } else {
        ss_set_text(ss_dock_env_val, "--");
        lv_obj_set_style_text_color(ss_dock_env_val, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
        ss_set_text(ss_dock_env_badge, "");
        ss_set_text(ss_dock_env_sub, "");
      }
    }
  }

  // --- Home & Next Automation slot (Style 0 Card 3 & Style 1 Pill 2) ---
  if (ss_dock_home_dot) {
    lv_obj_set_style_bg_color(
        ss_dock_home_dot,
        lv_color_hex(on_count > 0 ? CLR_HEX_ACCENT : CLR_HEX_OK), 0);
  }
  if (ss_dock_home_val) {
    if (on_count > 0) {
      snprintf(buf, sizeof(buf), L(L_ON_COUNT), on_count);
      lv_obj_set_style_text_color(ss_dock_home_val, lv_color_hex(CLR_HEX_ACCENT_HI), 0);
    } else {
      snprintf(buf, sizeof(buf), "%s", L(L_NONE_ON));
      lv_obj_set_style_text_color(ss_dock_home_val, lv_color_hex(CLR_HEX_TEXT_HI), 0);
    }
    trim_partial_utf8(buf);
    ss_set_text(ss_dock_home_val, buf);
  }

  char timer_dev[32] = "";
  int timer_rem_sec = 0;
  int timer_cnt = find_soonest_sleep_timer(timer_dev, sizeof(timer_dev), &timer_rem_sec);

  char sched_buf[64] = "";
  bool has_sched = find_next_schedule(sched_buf, sizeof(sched_buf));

  if (ss_dock_home_sub) {
    if (timer_cnt > 0) {
      int rem_min = (timer_rem_sec + 59) / 60;
      snprintf(buf, sizeof(buf), LV_SYMBOL_LOOP " %dm \xC2\xB7 %s", rem_min, timer_dev);
      lv_obj_set_style_text_color(ss_dock_home_sub, lv_color_hex(CLR_HEX_ACCENT_HI), 0);
    } else if (has_sched) {
      snprintf(buf, sizeof(buf), LV_SYMBOL_RIGHT " %s", sched_buf);
      lv_obj_set_style_text_color(ss_dock_home_sub, lv_color_hex(CLR_HEX_TEXT_MID), 0);
    } else if (is_night_mode_active()) {
      snprintf(buf, sizeof(buf), "%s", L(L_NIGHT_MODE));
      lv_obj_set_style_text_color(ss_dock_home_sub, lv_color_hex(CLR_HEX_ACCENT_HI), 0);
    } else {
      snprintf(buf, sizeof(buf), "%d %s", total_count, L(L_DEVICES));
      lv_obj_set_style_text_color(ss_dock_home_sub, lv_color_hex(CLR_HEX_TEXT_LOW), 0);
    }
    trim_partial_utf8(buf);
    ss_set_text(ss_dock_home_sub, buf);
  }

  if (ss_dock_home_extra) {
    if (timer_cnt > 0 && has_sched) {
      snprintf(buf, sizeof(buf), LV_SYMBOL_RIGHT " %s", sched_buf);
    } else if (screensaverStyle == 1 && has_indoor && !airQualityValid) {
      snprintf(buf, sizeof(buf), "%d %s", total_count, L(L_DEVICES));
    } else if (is_night_mode_active() && (timer_cnt > 0 || has_sched)) {
      snprintf(buf, sizeof(buf), "%s", L(L_NIGHT_MODE));
    } else if (total_count > 0 && (timer_cnt > 0 || has_sched || is_night_mode_active())) {
      snprintf(buf, sizeof(buf), "%d %s", total_count, L(L_DEVICES));
    } else {
      snprintf(buf, sizeof(buf), "%s",
               isMqttConnected ? L(L_CONNECTED) : L(L_DISCONNECTED));
    }
    trim_partial_utf8(buf);
    ss_set_text(ss_dock_home_extra, buf);
  }

  // Quiet bottom caption on Style 1 when stock ticker is off
  if (ss_footer_hint) {
    if (is_night_mode_active()) {
      snprintf(buf, sizeof(buf), "%s  \xC2\xB7  %s", L(L_NIGHT_MODE),
               L(L_TAP_TO_WAKE));
    } else {
      snprintf(buf, sizeof(buf), "%s", L(L_TAP_TO_WAKE));
    }
    trim_partial_utf8(buf);
    ss_set_text(ss_footer_hint, buf);
  }
}

// ── Build Screensaver ───────────────────────────────────
void build_screensaver() {
  if (ui_ScreenSaver && last_built_style == screensaverStyle)
    return;

  if (ui_ScreenSaver)
    lv_obj_del(ui_ScreenSaver);
  ui_ScreenSaver = lv_obj_create(NULL);
  last_built_style = screensaverStyle;

  // Pitch black background
  lv_obj_set_style_bg_color(ui_ScreenSaver, lv_color_make(0, 0, 0), 0);
  lv_obj_set_style_bg_opa(ui_ScreenSaver, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(ui_ScreenSaver, 0, 0);
  lv_obj_set_style_outline_width(ui_ScreenSaver, 0, 0);
  lv_obj_set_style_outline_opa(ui_ScreenSaver, LV_OPA_TRANSP, 0);
  lv_obj_clear_flag(ui_ScreenSaver, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(ui_ScreenSaver, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(ui_ScreenSaver, screensaver_touch_cb, LV_EVENT_ALL, NULL);

  reset_all_ss_pointers();
  last_h1 = last_h2 = last_m1 = last_m2 = last_s1 = last_s2 = 0;

  // ====== STYLE 2: SCREEN OFF ======
  if (screensaverStyle == 2)
    return;

  // Oversized wrapper container for anti burn-in pixel shift
  ss_content_wrap = lv_obj_create(ui_ScreenSaver);
  lv_obj_set_size(ss_content_wrap, SS_WRAP_W, SS_WRAP_H);
  lv_obj_set_pos(ss_content_wrap, -10, -8);
  lv_obj_set_style_bg_color(ss_content_wrap, lv_color_make(0, 0, 0), 0);
  lv_obj_set_style_bg_opa(ss_content_wrap, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(ss_content_wrap, 0, 0);
  lv_obj_set_style_pad_all(ss_content_wrap, 0, 0);
  lv_obj_set_style_radius(ss_content_wrap, 0, 0);
  lv_obj_set_style_clip_corner(ss_content_wrap, true, 0);
  lv_obj_clear_flag(ss_content_wrap, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(ss_content_wrap, LV_OBJ_FLAG_CLICKABLE);

  // ====== STYLE 3: WEATHER ======
  if (screensaverStyle == 3) {
    build_weather_style(ss_content_wrap);
    return;
  }

  const lv_font_t *th12 = th_font(12);
  const lv_font_t *th14 = th_font(14);
  const char *title_txt = (panelTitle[0] != '\0') ? panelTitle : L(L_SMART_HOME);

  // Shared minimalist top bar for Style 0 & Style 1:
  // Quiet panel title on left, Wi-Fi / MQTT / Night status on right.
  lv_obj_t *top_title = wx_label(ss_content_wrap, th12, CLR_HEX_TEXT_LOW);
  lv_label_set_long_mode(top_title, LV_LABEL_LONG_DOT);
  lv_obj_set_width(top_title, 150);
  lv_label_set_text(top_title, title_txt);
  if (ss_is_ascii_only(title_txt))
    lv_obj_set_style_text_letter_space(top_title, 2, 0);
  lv_obj_set_pos(top_title, SS_SIDE_PAD, 16 - TH_HEADROOM);

  ss_label_mqtt_wifi = wx_label(ss_content_wrap, th12, CLR_HEX_TEXT_LOW);
  lv_label_set_recolor(ss_label_mqtt_wifi, true);
  lv_obj_set_style_text_align(ss_label_mqtt_wifi, LV_TEXT_ALIGN_RIGHT, 0);
  lv_obj_align(ss_label_mqtt_wifi, LV_ALIGN_TOP_RIGHT, -SS_SIDE_PAD, 16 - TH_HEADROOM);

  // ====== STYLE 1: PREMIUM MINIMAL (STANDBY BIG CLOCK) ======
  if (screensaverStyle == 1) {
    const int y_shift = stockEnabled ? -6 : 0;

    // Localized date eyebrow above hero clock
    ss_label_date = wx_label(ss_content_wrap, th14, CLR_HEX_TEXT_MID);
    lv_obj_align(ss_label_date, LV_ALIGN_TOP_MID, 0, 38 + y_shift - TH_HEADROOM);

    // Hero 120px clock row: HH : MM (centered, zero wasted space)
    ss_min_clock_row = wx_box(ss_content_wrap, LV_SIZE_CONTENT, 92);
    lv_obj_set_flex_flow(ss_min_clock_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ss_min_clock_row, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ss_min_clock_row, 2, 0);
    lv_obj_align(ss_min_clock_row, LV_ALIGN_TOP_MID, 0, 66 + y_shift);

    ss_min_hh_lbl = wx_label(ss_min_clock_row, &lv_font_arial_120, CLR_HEX_TEXT_HI);
    lv_label_set_text(ss_min_hh_lbl, "00");

    ss_colon_lbl = wx_label(ss_min_clock_row, &lv_font_arial_120, CLR_HEX_ACCENT);
    lv_label_set_text(ss_colon_lbl, ":");
    start_colon_pulse(ss_colon_lbl);

    ss_min_mm_lbl = wx_label(ss_min_clock_row, &lv_font_arial_120, CLR_HEX_TEXT_HI);
    lv_label_set_text(ss_min_mm_lbl, "00");

    // AM/PM flag tucked at baseline right of the 120px digits (hidden in 24h)
    ss_meridiem_lbl = wx_label(ss_content_wrap, &lv_font_montserrat_14, CLR_HEX_TEXT_LOW);
    lv_label_set_text(ss_meridiem_lbl, currentMeridiem);
    lv_obj_align_to(ss_meridiem_lbl, ss_min_clock_row,
                    LV_ALIGN_OUT_RIGHT_BOTTOM, 6, -8);

    // Warm amber accent anchor rule
    lv_obj_t *accent = wx_box(ss_content_wrap, 48, 2);
    lv_obj_set_style_bg_color(accent, lv_color_hex(CLR_HEX_ACCENT), 0);
    lv_obj_set_style_bg_opa(accent, LV_OPA_90, 0);
    lv_obj_set_style_radius(accent, 1, 0);
    lv_obj_align(accent, LV_ALIGN_TOP_MID, 0, 168 + y_shift);

    // 2 Glanceable Ambient Pills (Weather+AQI left, Home+Schedule right)
    const int pill_w = (SS_INNER_W - 12) / 2; // 220 px each
    const int pill_h = stockEnabled ? 80 : 86;
    const int pill_y = stockEnabled ? 182 : 186;

    // Pill 1: Weather + AQI
    lv_obj_t *p_wx = ss_ambient_card(ss_content_wrap, pill_w, pill_h, 14);
    lv_obj_set_pos(p_wx, SS_SIDE_PAD, pill_y);

    ss_dock_wx_icon = wx_icon_box(p_wx, 36);
    lv_obj_set_pos(ss_dock_wx_icon, 12, 10);

    ss_dock_wx_temp = wx_label(p_wx, &lv_font_montserrat_24, CLR_HEX_TEXT_HI);
    lv_obj_set_pos(ss_dock_wx_temp, 56, 6);

    ss_dock_wx_hilo = wx_label(p_wx, &lv_font_montserrat_12, CLR_HEX_TEXT_LOW);
    lv_label_set_recolor(ss_dock_wx_hilo, true);
    lv_label_set_long_mode(ss_dock_wx_hilo, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(ss_dock_wx_hilo, pill_w - 116);
    lv_obj_set_pos(ss_dock_wx_hilo, 112, 14);

    ss_dock_wx_cond = wx_label(p_wx, th12, CLR_HEX_TEXT_MID);
    lv_label_set_long_mode(ss_dock_wx_cond, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ss_dock_wx_cond, pill_w - 66);
    lv_obj_set_pos(ss_dock_wx_cond, 56, 33 - TH_HEADROOM);

    ss_dock_wx_sub = wx_label(p_wx, th12, CLR_HEX_TEXT_LOW);
    lv_label_set_recolor(ss_dock_wx_sub, true);
    lv_label_set_long_mode(ss_dock_wx_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ss_dock_wx_sub, pill_w - 24);
    lv_obj_set_pos(ss_dock_wx_sub, 12, (stockEnabled ? 56 : 60) - TH_HEADROOM);

    // Pill 2: Home Status + Sleep Timer / Next Schedule
    lv_obj_t *p_home = ss_ambient_card(ss_content_wrap, pill_w, pill_h, 14);
    lv_obj_set_pos(p_home, SS_SIDE_PAD + pill_w + 12, pill_y);

    lv_obj_t *h_top = wx_box(p_home, pill_w - 28, 22);
    lv_obj_set_pos(h_top, 14, 10);
    lv_obj_set_flex_flow(h_top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(h_top, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(h_top, 8, 0);

    ss_dock_home_dot = wx_shape(h_top, 0, 0, 8, 8, LV_RADIUS_CIRCLE, CLR_HEX_OK);
    ss_dock_home_val = wx_label(h_top, th14, CLR_HEX_TEXT_HI);

    ss_dock_home_sub = wx_label(p_home, th12, CLR_HEX_TEXT_MID);
    lv_label_set_long_mode(ss_dock_home_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ss_dock_home_sub, pill_w - 28);
    lv_obj_set_pos(ss_dock_home_sub, 14, 37 - TH_HEADROOM);

    ss_dock_home_extra = wx_label(p_home, th12, CLR_HEX_TEXT_LOW);
    lv_label_set_long_mode(ss_dock_home_extra, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ss_dock_home_extra, pill_w - 28);
    lv_obj_set_pos(ss_dock_home_extra, 14, (stockEnabled ? 56 : 60) - TH_HEADROOM);

    // Bottom: Stock Ticker (if enabled) OR ultra-quiet wake/night caption
    if (stockEnabled) {
      build_stock_strip(ss_content_wrap, 272, 24);
    } else {
      ss_footer_hint = wx_label(ss_content_wrap, th12, CLR_HEX_TEXT_LOW);
      lv_obj_set_style_text_opa(ss_footer_hint, LV_OPA_50, 0);
      lv_obj_align(ss_footer_hint, LV_ALIGN_TOP_MID, 0, 286 - TH_HEADROOM);
    }
    return;
  }

  // ====== STYLE 0: PREMIUM FLIP CLOCK (AMBIENT SMART CLOCK) ======
  s_active_flap_h  = stockEnabled ? SS_FLAP_H_STOCK : SS_FLAP_H_NORMAL;
  s_active_clock_y = stockEnabled ? -54 : -42;

  // Localized date centered in the top bar
  ss_label_date = wx_label(ss_content_wrap, th14, CLR_HEX_TEXT_MID);
  lv_obj_align(ss_label_date, LV_ALIGN_TOP_MID, 0, 15 - TH_HEADROOM);

  // 4 split-flap digit cards: HH : MM
  flip_hour_tens_lbl = create_flip_flap(ss_content_wrap, -SS_FLAP_X1);
  flip_hour_ones_lbl = create_flip_flap(ss_content_wrap, -SS_FLAP_X2);
  flip_min_tens_lbl  = create_flip_flap(ss_content_wrap,  SS_FLAP_X2);
  flip_min_ones_lbl  = create_flip_flap(ss_content_wrap,  SS_FLAP_X1);

  // Warm pulsing amber colon between HH and MM
  ss_colon_lbl = wx_label(ss_content_wrap, &lv_font_montserrat_48, CLR_HEX_ACCENT);
  lv_label_set_text(ss_colon_lbl, ":");
  lv_obj_align(ss_colon_lbl, LV_ALIGN_CENTER, 0, s_active_clock_y - 6);
  start_colon_pulse(ss_colon_lbl);

  // AM/PM flag in the center channel below colon (empty in 24-hour mode)
  ss_meridiem_lbl = wx_label(ss_content_wrap, &lv_font_montserrat_12, CLR_HEX_TEXT_LOW);
  lv_label_set_text(ss_meridiem_lbl, currentMeridiem);
  lv_obj_align(ss_meridiem_lbl, LV_ALIGN_CENTER, 0, s_active_clock_y + 34);

  // Optional Stock Ticker Strip neatly tucked between flaps and Ambient Dock
  if (stockEnabled) {
    build_stock_strip(ss_content_wrap, 184, 22);
  }

  // === 3-Card Ambient Info Dock ===
  // 3 cards x 144 px + 2 x 10 px gap = 452 px (= SS_INNER_W exact fit)
  const int dock_y = stockEnabled ? 216 : 210;
  const int dock_h = stockEnabled ? 88 : 94;
  const int card_w = (SS_INNER_W - 20) / 3; // 144 px
  const int card_gap = 10;
  const int line2_y = stockEnabled ? 64 : 69;

  // Card 1: Weather (Icon + Temp + Hi/Lo + Condition + City)
  lv_obj_t *c_wx = ss_ambient_card(ss_content_wrap, card_w, dock_h, 12);
  lv_obj_set_pos(c_wx, SS_SIDE_PAD, dock_y);

  ss_dock_wx_icon = wx_icon_box(c_wx, 34);
  lv_obj_set_pos(ss_dock_wx_icon, 8, 8);

  ss_dock_wx_temp = wx_label(c_wx, &lv_font_montserrat_24, CLR_HEX_TEXT_HI);
  lv_obj_set_pos(ss_dock_wx_temp, 46, 5);

  ss_dock_wx_hilo = wx_label(c_wx, &lv_font_montserrat_12, CLR_HEX_TEXT_LOW);
  lv_label_set_recolor(ss_dock_wx_hilo, true);
  lv_label_set_long_mode(ss_dock_wx_hilo, LV_LABEL_LONG_CLIP);
  lv_obj_set_width(ss_dock_wx_hilo, card_w - 50);
  lv_obj_set_pos(ss_dock_wx_hilo, 46, 30);

  ss_dock_wx_cond = wx_label(c_wx, th12, CLR_HEX_TEXT_MID);
  lv_label_set_long_mode(ss_dock_wx_cond, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_dock_wx_cond, card_w - 20);
  lv_obj_set_pos(ss_dock_wx_cond, 10, 48 - TH_HEADROOM);

  ss_dock_wx_sub = wx_label(c_wx, th12, CLR_HEX_TEXT_LOW);
  lv_label_set_long_mode(ss_dock_wx_sub, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_dock_wx_sub, card_w - 20);
  lv_obj_set_pos(ss_dock_wx_sub, 10, line2_y - TH_HEADROOM);

  // Card 2: Environment (US AQI + Band + Indoor/Feels-like)
  lv_obj_t *c_env = ss_ambient_card(ss_content_wrap, card_w, dock_h, 12);
  lv_obj_set_pos(c_env, SS_SIDE_PAD + card_w + card_gap, dock_y);

  ss_dock_env_title = wx_label(c_env, th12, CLR_HEX_TEXT_LOW);
  lv_label_set_long_mode(ss_dock_env_title, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_dock_env_title, card_w - 20);
  lv_obj_set_pos(ss_dock_env_title, 10, 8 - TH_HEADROOM);

  lv_obj_t *env_row = wx_box(c_env, card_w - 20, 30);
  lv_obj_set_pos(env_row, 10, 27);
  lv_obj_set_flex_flow(env_row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(env_row, LV_FLEX_ALIGN_START,
                        LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(env_row, 6, 0);

  ss_dock_env_val = wx_label(env_row, &lv_font_montserrat_24, CLR_HEX_OK);
  ss_dock_env_badge = wx_label(env_row, th12, CLR_HEX_OK);
  lv_label_set_long_mode(ss_dock_env_badge, LV_LABEL_LONG_DOT);
  lv_obj_set_flex_grow(ss_dock_env_badge, 1);

  ss_dock_env_sub = wx_label(c_env, th12, CLR_HEX_TEXT_MID);
  lv_label_set_long_mode(ss_dock_env_sub, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_dock_env_sub, card_w - 20);
  lv_obj_set_pos(ss_dock_env_sub, 10, line2_y - TH_HEADROOM);

  // Card 3: Home & Next (Active devices + Sleep Timer / Next Schedule)
  lv_obj_t *c_home = ss_ambient_card(ss_content_wrap, card_w, dock_h, 12);
  lv_obj_set_pos(c_home, SS_SIDE_PAD + (card_w + card_gap) * 2, dock_y);

  lv_obj_t *c_home_hdr = wx_label(c_home, th12, CLR_HEX_TEXT_LOW);
  lv_label_set_text(c_home_hdr, L(L_DEVICES));
  lv_obj_set_pos(c_home_hdr, 10, 8 - TH_HEADROOM);

  lv_obj_t *home_row = wx_box(c_home, card_w - 20, 22);
  lv_obj_set_pos(home_row, 10, 26);
  lv_obj_set_flex_flow(home_row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(home_row, LV_FLEX_ALIGN_START,
                        LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(home_row, 7, 0);

  ss_dock_home_dot = wx_shape(home_row, 0, 0, 8, 8, LV_RADIUS_CIRCLE, CLR_HEX_OK);
  ss_dock_home_val = wx_label(home_row, th14, CLR_HEX_TEXT_HI);

  ss_dock_home_sub = wx_label(c_home, th12, CLR_HEX_TEXT_MID);
  lv_label_set_long_mode(ss_dock_home_sub, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_dock_home_sub, card_w - 20);
  lv_obj_set_pos(ss_dock_home_sub, 10, 50 - TH_HEADROOM);

  ss_dock_home_extra = wx_label(c_home, th12, CLR_HEX_TEXT_LOW);
  lv_label_set_long_mode(ss_dock_home_extra, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ss_dock_home_extra, card_w - 20);
  lv_obj_set_pos(ss_dock_home_extra, 10, line2_y - TH_HEADROOM);
}

// ── Show Screensaver ────────────────────────────────────
void show_screensaver() {
  hide_dimmer_modal();
  hide_sleep_timer_modal();
  hide_ac_modal();
  hide_shutter_modal();
  hide_guest_wifi_qr_modal();
  screensaverActive = true;
  last_ss_activation_ms = millis();
  if (screensaverStyle == 2) {
    hal_lcd_set_brightness(0);
  } else {
    int eff = get_effective_brightness();
    int dim = eff < 80 ? eff : 80;
    if (dim < 10) dim = 10;
    hal_lcd_set_brightness(dim);
  }
  build_screensaver();
  update_screensaver();
  lv_scr_load_anim(ui_ScreenSaver, LV_SCR_LOAD_ANIM_FADE_ON, 250, 0, false);
}

// ── 1-Second Live Update ────────────────────────────────
void update_screensaver() {
  if (!screensaverActive || !ui_ScreenSaver)
    return;

  if (screensaverStyle == 2)
    return; // Screen Off — nothing to update

  // --- Anti burn-in pixel shift (±8 / ±6 px every 60s) ---
  if (ss_content_wrap && millis() - ss_last_shift_ms > 60000) {
    ss_last_shift_ms = millis();
    ss_pixel_shift_x = (int)(esp_random() % 17) - 8;
    ss_pixel_shift_y = (int)(esp_random() % 13) - 6;
    lv_obj_set_pos(ss_content_wrap, -10 + ss_pixel_shift_x, -8 + ss_pixel_shift_y);
  }

  // Localized date string
  char dateBuf[64];
  format_ss_date(dateBuf, sizeof(dateBuf));

  // Visible device counts
  int on_count = 0, total_count = 0;
  ui_count_visible_devices(&on_count, &total_count);

  // AM/PM flag (all clock styles; empty in 24-hour mode)
  if (ss_meridiem_lbl) {
    ss_set_text(ss_meridiem_lbl, currentMeridiem);
    if (currentMeridiem[0] == '\0')
      lv_obj_add_flag(ss_meridiem_lbl, LV_OBJ_FLAG_HIDDEN);
    else
      lv_obj_clear_flag(ss_meridiem_lbl, LV_OBJ_FLAG_HIDDEN);
  }

  // --- Style 3: Weather Forecast ---
  if (screensaverStyle == 3) {
    if (ss_wx_time_lbl &&
        strcmp(lv_label_get_text(ss_wx_time_lbl), currentTime) != 0) {
      lv_label_set_text(ss_wx_time_lbl, currentTime);
      if (ss_meridiem_lbl)
        lv_obj_align_to(ss_meridiem_lbl, ss_wx_time_lbl,
                        LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -8);
    }
    ss_set_text(ss_label_date, dateBuf);

    if (ss_wx_dirty || ss_wx_gen_shown != weatherGeneration)
      refresh_weather_style();

    // Top-left: Wi-Fi + MQTT + live active devices
    char onBuf[48];
    if (on_count > 0) snprintf(onBuf, sizeof(onBuf), L(L_ON_COUNT), on_count);
    else snprintf(onBuf, sizeof(onBuf), "%s", L(L_NONE_ON));
    trim_partial_utf8(onBuf);

    char netBuf[128];
    snprintf(netBuf, sizeof(netBuf),
             "#%s " LV_SYMBOL_WIFI "#  #%s " LV_SYMBOL_UPLOAD "#  #%s %s#",
             isWifiConnected ? "34D399" : "EF4444",
             isMqttConnected ? "34D399" : "EF4444",
             on_count > 0 ? "F59E0B" : "9C9CA8", onBuf);
    ss_set_text(ss_label_mqtt_wifi, netBuf);

    // Top-right: soonest Sleep Timer -> Next Schedule -> Indoor Temp -> Night Mode
    if (ss_wx_top_right_lbl) {
      char trBuf[64] = "";
      char tdev[28] = "";
      char schedTmp[56] = "";
      int trem = 0;
      float in_t = 0.0f;
      int in_h = -1;
      if (find_soonest_sleep_timer(tdev, sizeof(tdev), &trem) > 0) {
        snprintf(trBuf, sizeof(trBuf), LV_SYMBOL_LOOP " %dm \xC2\xB7 %s",
                 (trem + 59) / 60, tdev);
        lv_obj_set_style_text_color(ss_wx_top_right_lbl, lv_color_hex(CLR_HEX_ACCENT_HI), 0);
      } else if (find_next_schedule(schedTmp, sizeof(schedTmp))) {
        snprintf(trBuf, sizeof(trBuf), LV_SYMBOL_RIGHT " %s", schedTmp);
        lv_obj_set_style_text_color(ss_wx_top_right_lbl, lv_color_hex(CLR_HEX_TEXT_MID), 0);
      } else if (compute_indoor_climate(&in_t, &in_h)) {
        if (in_h >= 0)
          snprintf(trBuf, sizeof(trBuf), "%s %.1f\xC2\xB0 \xC2\xB7 %d%%",
                   L(L_INDOOR), in_t, in_h);
        else
          snprintf(trBuf, sizeof(trBuf), "%s %.1f\xC2\xB0", L(L_INDOOR), in_t);
        lv_obj_set_style_text_color(ss_wx_top_right_lbl, lv_color_hex(CLR_HEX_COOL), 0);
      } else if (is_night_mode_active()) {
        snprintf(trBuf, sizeof(trBuf), "%s", L(L_NIGHT_MODE));
        lv_obj_set_style_text_color(ss_wx_top_right_lbl, lv_color_hex(CLR_HEX_ACCENT_HI), 0);
      }
      trim_partial_utf8(trBuf);
      ss_set_text(ss_wx_top_right_lbl, trBuf);
    }
    return;
  }

  // Top-right connectivity/night status for Style 0 & Style 1
  char topNet[96];
  format_top_status(topNet, sizeof(topNet));
  ss_set_text(ss_label_mqtt_wifi, topNet);
  ss_set_text(ss_label_date, dateBuf);

  // --- Style 1: Minimal (StandBy Big Clock) ---
  if (screensaverStyle == 1) {
    if (strlen(currentTime) >= 5 && ss_min_hh_lbl && ss_min_mm_lbl) {
      char hh[3] = {currentTime[0], currentTime[1], '\0'};
      char mm[3] = {currentTime[3], currentTime[4], '\0'};
      bool changed = (strcmp(lv_label_get_text(ss_min_hh_lbl), hh) != 0) ||
                     (strcmp(lv_label_get_text(ss_min_mm_lbl), mm) != 0);
      if (changed) {
        lv_label_set_text(ss_min_hh_lbl, hh);
        lv_label_set_text(ss_min_mm_lbl, mm);
        if (ss_meridiem_lbl && ss_min_clock_row && currentMeridiem[0]) {
          lv_obj_update_layout(ss_min_clock_row);
          lv_obj_align_to(ss_meridiem_lbl, ss_min_clock_row,
                          LV_ALIGN_OUT_RIGHT_BOTTOM, 6, -8);
        }
      }
    }
    refresh_ambient_dock(on_count, total_count);
    refresh_stock_strip();
    return;
  }

  // --- Style 0: Flip Clock (Ambient Smart Desk Clock) ---
  if (strlen(currentTime) >= 5) {
    char h1 = currentTime[0], h2 = currentTime[1];
    char m1 = currentTime[3], m2 = currentTime[4];

    auto update_flap = [](lv_obj_t *lbl, char new_val, char &last_val) {
      if (new_val == last_val) return;
      last_val = new_val;
      lv_obj_t *flap = lv_obj_get_parent(lbl);
      lv_label_set_text_fmt(lbl, "%c", new_val);

      lv_anim_del(flap, flap_h_anim_cb);
      lv_anim_del(flap, flap_opa_anim_cb);

      lv_anim_t a;
      lv_anim_init(&a);
      lv_anim_set_var(&a, flap);
      lv_anim_set_time(&a, 450);
      lv_anim_set_path_cb(&a, lv_anim_path_ease_out);

      lv_anim_set_values(&a, 0, s_active_flap_h);
      lv_anim_set_exec_cb(&a, flap_h_anim_cb);
      lv_anim_start(&a);

      lv_anim_set_values(&a, LV_OPA_20, LV_OPA_COVER);
      lv_anim_set_exec_cb(&a, flap_opa_anim_cb);
      lv_anim_start(&a);
    };

    if (flip_hour_tens_lbl) update_flap(flip_hour_tens_lbl, h1, last_h1);
    if (flip_hour_ones_lbl) update_flap(flip_hour_ones_lbl, h2, last_h2);
    if (flip_min_tens_lbl)  update_flap(flip_min_tens_lbl, m1, last_m1);
    if (flip_min_ones_lbl)  update_flap(flip_min_ones_lbl, m2, last_m2);
  }

  refresh_ambient_dock(on_count, total_count);
  refresh_stock_strip();
}
