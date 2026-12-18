// ESP32-S3 SC01 Plus Smart Panel
// Serial output goes to hardware UART0 via CH343 (COM4)

#include "config.h"
#include "lang.h"
#include "mem_probe.h"
#include "mqtt_manager.h"
#include "scene.h"
#include "schedule.h"
#include "ui.h"
#include "ui/ui_dimmer_modal.h"
#include "ui/ui_screens.h"
#include "wifi_manager.h"
#include <Arduino.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_heap_caps.h>
#include <lvgl.h>
#include <time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>


#include "hal.h"

// ── Wallpaper JPEG decode helper
// ────────────────────────────────────────────── Called from ui_wallpaper.cpp.
// Must live here because LGFX class is local. Uses lcd as Sprite parent so
// drawJpg() is properly initialised.
bool image_decode_path_to_buf(const char *path, lv_color_t *buf, int w, int h);
bool wallpaper_decode_to_buf(lv_color_t *buf, int w, int h) {
  return image_decode_path_to_buf(FS_WALLPAPER, buf, w, h);
}

// Generic JPEG/PNG/BMP -> LVGL RGB565 buffer decoder. Used for the active
// wallpaper and for the small thumbnails on the Settings wallpaper preset
// picker.
bool image_decode_path_to_buf(const char *path, lv_color_t *buf, int w, int h) {
  if (!LittleFS.exists(path)) {
    Serial.printf("[WP] File not found: %s\n", path);
    return false;
  }

  File fhdr = LittleFS.open(path, "r");
  if (!fhdr) {
    Serial.printf("[WP] Cannot open: %s\n", path);
    return false;
  }
  uint8_t magic[8] = {0};
  fhdr.read(magic, 8);
  fhdr.close();

  bool isJpeg = (magic[0] == 0xFF && magic[1] == 0xD8 && magic[2] == 0xFF);
  bool isPng = (magic[0] == 0x89 && magic[1] == 0x50 && magic[2] == 0x4E &&
                magic[3] == 0x47);
  bool isBmp = (magic[0] == 0x42 && magic[1] == 0x4D);
  if (!isJpeg && !isPng && !isBmp) {
    Serial.printf("[WP] Unknown format: %s\n", path);
    return false;
  }

  lgfx::LGFX_Sprite spr(hal_get_lcd());
  spr.setPsram(true);
  spr.setColorDepth(16);
  if (!spr.createSprite(w, h)) {
    Serial.println("[WP] Sprite alloc failed");
    return false;
  }
  spr.fillScreen(TFT_BLACK);

  bool ok = false;
  if (isPng) {
    File fimg = LittleFS.open(path, "r");
    uint8_t ihdr[24] = {0};
    if (fimg) { fimg.read(ihdr, 24); fimg.close(); }
    uint32_t img_w = ((uint32_t)ihdr[16] << 24) | ((uint32_t)ihdr[17] << 16) |
                     ((uint32_t)ihdr[18] << 8) | ihdr[19];
    uint32_t img_h = ((uint32_t)ihdr[20] << 24) | ((uint32_t)ihdr[21] << 16) |
                     ((uint32_t)ihdr[22] << 8) | ihdr[23];
    float sx = (img_w > 0) ? (float)w / img_w : 1.0f;
    float sy = (img_h > 0) ? (float)h / img_h : 1.0f;
    ok = spr.drawPngFile(LittleFS, path, 0, 0, 0, 0, 0, 0, sx, sy);
  } else if (isJpeg) {
    ok = spr.drawJpgFile(LittleFS, path, 0, 0, w, h);
  } else if (isBmp) {
    ok = spr.drawBmpFile(LittleFS, path, 0, 0, w, h);
  }

  if (ok) {
    uint16_t *src = (uint16_t *)spr.getBuffer();
    for (int i = 0; i < w * h; i++) {
      buf[i].full = __builtin_bswap16(src[i]);
    }
  }
  spr.deleteSprite();
  return ok;
}

/* =========================
   LVGL
   ========================= */

static lv_disp_draw_buf_t draw_buf;
// Allocate LVGL line buffers in PSRAM at runtime to free ~76KB of
// internal SRAM for WiFi/MQTT/HTTP heap. Falls back to internal RAM
// if PSRAM is unavailable.
static lv_color_t *buf1 = nullptr;
static lv_color_t *buf2 = nullptr;

#include "globals.h"

// Safe Watchdog Reset Wrapper.
// Feeds the task watchdog from inside long-running sections (saving devices,
// building 100 tiles) that would otherwise overrun the 5 s timeout. The status
// check makes it a no-op on tasks that were never subscribed, so it is safe to
// call from anywhere — including before esp_task_wdt_init() runs in setup().
void safe_wdt_reset() {
  if (esp_task_wdt_status(NULL) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

// Memory instrumentation for the panel-stuck investigation. Prints, for the
// CALLING task:
//   heap     — total free heap now (matches the boot "free heap=" figure)
//   min      — lowest free heap since boot (esp_get_minimum_free_heap_size);
//              a monotonic decline across identical load = a real leak
//   largest  — biggest contiguous internal 8-bit block; shrinking while `heap`
//              holds steady = fragmentation (TLS/socket allocs fail on this)
//   psram    — free SPIRAM (LVGL buffers live here)
//   stackHW  — bytes of head-room ever left on THIS task's stack; call from
//              network_task (network_loop / reconnect_mqtt) to watch the
//              8 KB network stack under HTTP+TLS+JSON load
void log_mem(const char *tag) {
  // `internal` is the number that actually matters — WiFi / LWIP / mbedTLS /
  // sockets allocate from internal 8-bit DRAM, not PSRAM. `heap` and `min` are
  // whole-pool (internal + PSRAM) so they look huge; watch `internal`,
  // `intMin` and `largest` for a leak or fragmentation.
  Serial.printf(
      "[MEM %s] internal=%u intMin=%u largest=%u heap=%u min=%u psram=%u "
      "stackHW=%u\n",
      tag,
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
      (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL |
                                                MALLOC_CAP_8BIT),
      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                                 MALLOC_CAP_8BIT),
      (unsigned)esp_get_free_heap_size(),
      (unsigned)esp_get_minimum_free_heap_size(),
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
      (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

volatile bool otaActive = false;
volatile int  otaProgressPct = 0;

bool pending_ota_reboot = false;
unsigned long ota_reboot_time = 0;

// =============================================
// Factory Reset — hold touch 3s during boot
// =============================================
#define FACTORY_RESET_HOLD_MS 3000

// Wipes stored configuration. Shared by the boot-time hold and the Settings
// button so the two can never drift apart on what "factory reset" means.
static void factory_reset_wipe() {
  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, false);
  prefs.clear();
  prefs.end();
  Serial.println("[RESET] NVS cleared.");

  if (LittleFS.begin(true)) {
    if (LittleFS.exists(FS_DEVICES_JSON))   LittleFS.remove(FS_DEVICES_JSON);
    if (LittleFS.exists(FS_DEVICES_BIN))    LittleFS.remove(FS_DEVICES_BIN);
    if (LittleFS.exists(FS_ROOMS_JSON))     LittleFS.remove(FS_ROOMS_JSON);
    if (LittleFS.exists(FS_SCENES_JSON))    LittleFS.remove(FS_SCENES_JSON);
    if (LittleFS.exists(FS_SCHEDULES_JSON)) LittleFS.remove(FS_SCHEDULES_JSON);
    if (LittleFS.exists(FS_WALLPAPER))      LittleFS.remove(FS_WALLPAPER);
    LittleFS.end();
    Serial.println("[RESET] LittleFS data files deleted.");
  }
}

// Entry point for the Settings button. No LCD drawing here: the caller is on
// the LVGL task with a screen already up.
void factory_reset_now() {
  Serial.println("[RESET] Factory reset requested from Settings");
  factory_reset_wipe();
  Serial.flush();
  delay(400);
  ESP.restart();
}

void check_factory_reset() {
  lgfx::LGFX_Device *lcd = hal_get_lcd();

  // Show instruction on LCD (raw LovyanGFX, no LVGL yet)
  lcd->fillScreen(0x0000);
  lcd->setTextColor(0xFFFF, 0x0000);
  lcd->setTextDatum(lgfx::middle_center);
  lcd->setFont(&lgfx::fonts::DejaVu18);
  lcd->drawString("Touch & hold 3s to Factory Reset", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2 - 20);
  lcd->setFont(&lgfx::fonts::DejaVu12);
  lcd->setTextColor(0x7BEF, 0x0000); // gray
  lcd->drawString("Release or wait to boot normally...", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2 + 15);

  // Wait up to 1s for initial touch
  unsigned long waitStart = millis();
  uint16_t tx, ty;
  bool touched = false;
  while (millis() - waitStart < 1000) {
    if (lcd->getTouch(&tx, &ty)) { touched = true; break; }
    delay(20);
  }

  if (!touched) {
    lcd->fillScreen(0x0000);
    return; // No touch — normal boot
  }

  // Touch detected — show progress bar
  Serial.println("[RESET] Touch detected — hold 3s to factory reset...");
  lcd->fillScreen(0x0000);
  lcd->setTextColor(0xF800, 0x0000); // red
  lcd->setFont(&lgfx::fonts::DejaVu18);
  lcd->drawString("!! FACTORY RESET !!", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2 - 40);
  lcd->setTextColor(0xFFFF, 0x0000);
  lcd->setFont(&lgfx::fonts::DejaVu12);
  lcd->drawString("Keep holding to erase all settings...", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2 - 10);

  int barX = 90, barY = SCREEN_HEIGHT / 2 + 20, barW = 300, barH = 20;
  lcd->drawRect(barX, barY, barW, barH, 0xFFFF);

  unsigned long holdStart = millis();
  while (millis() - holdStart < FACTORY_RESET_HOLD_MS) {
    if (!lcd->getTouch(&tx, &ty)) {
      // Released early — cancel
      Serial.println("[RESET] Touch released — cancelled.");
      lcd->fillScreen(0x0000);
      lcd->setTextColor(0x07E0, 0x0000); // green
      lcd->setFont(&lgfx::fonts::DejaVu18);
      lcd->drawString("Cancelled. Booting normally...", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2);
      delay(800);
      lcd->fillScreen(0x0000);
      return;
    }
    // Update progress bar
    float progress = (float)(millis() - holdStart) / FACTORY_RESET_HOLD_MS;
    int fillW = (int)(progress * (barW - 4));
    lcd->fillRect(barX + 2, barY + 2, fillW, barH - 4, 0xF800);
    delay(30);
  }

  // === FACTORY RESET ===
  Serial.println("[RESET] Factory reset triggered!");
  lcd->fillScreen(0x0000);
  lcd->setTextColor(0xF800, 0x0000);
  lcd->setFont(&lgfx::fonts::DejaVu18);
  lcd->drawString("Erasing all data...", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2);

  factory_reset_wipe();

  lcd->fillScreen(0x0000);
  lcd->setTextColor(0x07E0, 0x0000); // green
  lcd->drawString("Factory Reset Complete!", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2 - 10);
  lcd->setFont(&lgfx::fonts::DejaVu12);
  lcd->setTextColor(0xFFFF, 0x0000);
  lcd->drawString("Rebooting...", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2 + 15);
  delay(2000);
  ESP.restart();
}

SemaphoreHandle_t lvgl_mux = NULL;
SemaphoreHandle_t devices_mux = NULL;
volatile bool uiGridRefreshPending = false;
volatile bool uiLangRefreshPending = false;
volatile bool mqttRoomSubPending = false;
volatile bool uiToastPending = false;
char uiToastMsg[64] = "";
unsigned long deviceSleepDeadline[MAX_DEVICES] = {0};

bool is_night_mode_active() {
  if (!nightModeEnabled) return false;
  time_t now_ts;
  time(&now_ts);
  struct tm ti;
  localtime_r(&now_ts, &ti);
  if (ti.tm_year < 100) return false; // NTP not synced yet
  int h = ti.tm_hour;
  if (nightStartHour == nightEndHour) return false;
  if (nightStartHour < nightEndHour)
    return (h >= nightStartHour && h < nightEndHour);
  return (h >= nightStartHour || h < nightEndHour); // wraps past midnight
}

int get_effective_brightness() {
  int b = is_night_mode_active() ? nightBrightness : displayBrightness;
  if (b < 10) b = 10;
  if (b > 255) b = 255;
  return b;
}

void set_device_sleep_timer(int index, int minutes) {
  if (index < 0 || index >= MAX_DEVICES) return;
  if (minutes <= 0) {
    deviceSleepDeadline[index] = 0;
  } else {
    unsigned long dl = millis() + (unsigned long)minutes * 60000UL;
    if (dl == 0) dl = 1; // 0 is sentinel for "no timer"
    deviceSleepDeadline[index] = dl;
  }
}

int get_device_sleep_remaining_sec(int index) {
  if (index < 0 || index >= MAX_DEVICES) return 0;
  unsigned long dl = deviceSleepDeadline[index];
  if (dl == 0) return 0;
  long diff = (long)(dl - millis());
  if (diff <= 0) return 0;
  return (int)((diff + 999) / 1000);
}

int count_active_sleep_timers() {
  int cnt = 0;
  for (int i = 0; i < deviceCount && i < MAX_DEVICES; i++) {
    if (deviceSleepDeadline[i] != 0) cnt++;
  }
  return cnt;
}

// Network Task (Core 0)
void network_task(void *pvParameters) {
  // Re-enable watchdog for this task
  esp_task_wdt_add(NULL);
  
  while (1) {
    network_loop();
    
    // Handle pending OTA reboot here so it's not blocked by UI
    if (pending_ota_reboot && millis() - ota_reboot_time > 1000) {
      Serial.println("[MAIN] Rebooting for OTA update...");
      vTaskDelay(pdMS_TO_TICKS(100)); // give serial time to flush
      ESP.restart();
    }
    
    esp_task_wdt_reset();
    vTaskDelay(pdMS_TO_TICKS(10)); // Yield to other tasks on Core 0
  }
}

void setup() {
  Serial.begin(115200);
  // ARDUINO_USB_MODE=1 makes Serial an HWCDC (USB-Serial/JTAG). Its write()
  // blocks up to tx_timeout_ms per call whenever the peripheral sees an
  // enumerated host that is not draining the FIFO — which is the normal state
  // after a cold power-on, before the monitor re-attaches. That silently
  // stalls whichever task is printing, including the watchdog-supervised
  // network_task. 0 = drop output instead of blocking.
  Serial.setTxTimeoutMs(0);
  delay(100);

  // SURGICAL WDT DISABLE
  // We temporarily disable it during Boot/WiFi connect, but we will re-enable it 
  // for the specific tasks later.
  esp_task_wdt_deinit();
  esp_log_level_set("task_wdt", ESP_LOG_NONE);

  Serial.println("\n--- SC01 Plus Booting [VER: FRTOS_V1] ---");

  // The ROM line reads RTC_SW_CPU_RST for both a deliberate ESP.restart() and
  // a panic/watchdog reboot, and the task_wdt log is silenced above — so this
  // is the only place a crash shows up as a crash.
  static const char *const RESET_NAMES[] = {
      "UNKNOWN", "POWERON", "EXT",      "SW",       "PANIC",   "INT_WDT",
      "TASK_WDT", "WDT",    "DEEPSLEEP", "BROWNOUT", "SDIO"};
  esp_reset_reason_t rr = esp_reset_reason();
  Serial.printf("[BOOT] Reset reason: %s (%d)\n",
                (unsigned)rr < sizeof(RESET_NAMES) / sizeof(RESET_NAMES[0])
                    ? RESET_NAMES[rr] : "?",
                (int)rr);

  lvgl_mux = xSemaphoreCreateMutex();
  devices_mux = xSemaphoreCreateMutex();
  
  network_load_persistence(); // MUST load devices before UI init
  loadScenes();               // Load scene configurations from LittleFS
  loadSchedules();            // Load schedule configurations from LittleFS

  // Rooms are discovered from the devices just loaded, so this has to follow
  // network_load_persistence(). A panel upgrading from a build without
  // rooms.json takes this path and writes one on first boot.
  loadRooms();
  if (room_sync_from_devices())
    saveRooms();

  // Load language translations from LittleFS (uses currentLang from NVS)
  lang_load(currentLang);

  hal_init();
  hal_haptic_init();

  // Factory Reset check — touch & hold screen for 3s during boot
  check_factory_reset();

  lv_init();
  size_t lv_buf_bytes = SCREEN_WIDTH * 20 * sizeof(lv_color_t);
  buf1 = (lv_color_t *)heap_caps_malloc(lv_buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  buf2 = (lv_color_t *)heap_caps_malloc(lv_buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf1 || !buf2) {
    Serial.println("[LVGL] PSRAM alloc failed, falling back to internal heap");
    if (!buf1) buf1 = (lv_color_t *)heap_caps_malloc(lv_buf_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf2) buf2 = (lv_color_t *)heap_caps_malloc(lv_buf_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }
  Serial.printf("[LVGL] Draw buffers allocated (%u bytes each), free heap=%u\n", lv_buf_bytes, ESP.getFreeHeap());
  lv_disp_draw_buf_init(&draw_buf, buf1, buf2, SCREEN_WIDTH * 20);

  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = SCREEN_WIDTH;
  disp_drv.ver_res = SCREEN_HEIGHT;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = my_touchpad_read;
  lv_indev_drv_register(&indev_drv);

  ui_init(); // Init UI first so objects exist for network callbacks
  network_setup();

  // Re-initialize WDT with a 5 second timeout (ESP-IDF v5 compatible)
  esp_task_wdt_config_t twdt_config = {
      .timeout_ms = 5000,
      .idle_core_mask = (1 << portNUM_PROCESSORS) - 1,
      .trigger_panic = true,
  };
  esp_task_wdt_init(&twdt_config);
  
  // Register the loop task (UI task) to WDT
  esp_task_wdt_add(NULL);

  // Start Network Task on Core 0
  xTaskCreatePinnedToCore(
      network_task,
      "network_task",
      8192,
      NULL,
      1,
      NULL,
      0); // Core 0

  mem_probe_start(); // no-op unless build defines MEM_PROBE=1
}

/* =========================
   Loop (UI Task - Core 1)
   ========================= */

void loop() {

  static uint32_t last_tick = millis();
  uint32_t now = millis();

  if (now - last_tick >= 10) { // Relaxed to 10ms to allow other tasks more air
    lv_tick_inc(now - last_tick);
    last_tick = now;
    
    // Protect LVGL rendering with mutex
    if (xSemaphoreTake(lvgl_mux, pdMS_TO_TICKS(10)) == pdTRUE) {
      lv_timer_handler();
      xSemaphoreGive(lvgl_mux);
    }
  }

  // Network loop moved to Core 0

  // Bridge async web activity to LVGL safely on the UI loop thread.
  if (webActivityDetected) {
    webActivityDetected = false;
    lv_disp_trig_activity(NULL);
  }

  // Consume cross-core UI refresh flags safely on Core 1 inside lvgl_mux.
  if (uiLangRefreshPending || uiGridRefreshPending || uiToastPending ||
      panelNotify.dirty || remoteCmdWake || remoteCmdSleep ||
      remoteCmdBrightness >= 0 || remoteCmdScene >= 0 ||
      homePower.dirty || homeEnv.dirty) {
    if (xSemaphoreTake(lvgl_mux, pdMS_TO_TICKS(20)) == pdTRUE) {
      if (uiLangRefreshPending) {
        uiLangRefreshPending = false;
        lang_load(currentLang);
        ui_refresh_lang();
        if (lv_scr_act() == ui_ScreenSettings)
          build_settings_screen();
      }
      if (uiGridRefreshPending) {
        uiGridRefreshPending = false;
        rebuild_grid();
      }
      if (uiToastPending) {
        uiToastPending = false;
        ui_show_toast(uiToastMsg);
      }
      if (remoteCmdWake) {
        remoteCmdWake = false;
        lv_disp_trig_activity(NULL);
        lastTouchTime = millis();
        if (screensaverActive) dismiss_screensaver();
        hal_lcd_set_brightness(get_effective_brightness());
      }
      if (remoteCmdSleep) {
        remoteCmdSleep = false;
        if (!screensaverActive) show_screensaver();
      }
      if (remoteCmdBrightness >= 0) {
        int b = remoteCmdBrightness;
        remoteCmdBrightness = -1;
        displayBrightness = b;
        hal_lcd_set_brightness(b);
      }
      if (remoteCmdScene >= 0) {
        int s = remoteCmdScene;
        remoteCmdScene = -1;
        executeScene(s, true);
      }
      if (panelNotify.dirty) {
        panelNotify.dirty = false;
        if (panelNotify.active) {
          if (panelNotify.wake) {
            lv_disp_trig_activity(NULL);
            lastTouchTime = millis();
            hal_lcd_set_brightness(get_effective_brightness());
          }
          hal_haptic_buzz();
          show_notify_modal();
        } else {
          hide_notify_modal();
        }
      }
      if (homePower.dirty || homeEnv.dirty) {
        homePower.dirty = false;
        homeEnv.dirty = false;
        if (!screensaverActive && lv_scr_act() == ui_ScreenMain &&
            (ui_current_main_view() == UI_VIEW_SENSORS ||
             ui_current_main_view() == UI_VIEW_HOME)) {
          rebuild_grid();
        }
      }
      xSemaphoreGive(lvgl_mux);
    }
  }

  // Auto-dismiss expired MQTT notifications
  if (panelNotify.active && panelNotify.expiresAt > 0 &&
      (long)(now - panelNotify.expiresAt) >= 0) {
    panelNotify.active = false;
    if (xSemaphoreTake(lvgl_mux, pdMS_TO_TICKS(20)) == pdTRUE) {
      hide_notify_modal();
      xSemaphoreGive(lvgl_mux);
    }
  }

  // Screensaver: only activate when STA is connected.
  // This avoids the panel going dark during captive-portal WiFi setup.
  uint32_t inactive_time = lv_disp_get_inactive_time(NULL);
  bool allowScreensaver = WiFi.status() == WL_CONNECTED;
  if (!screensaverActive && allowScreensaver && screensaverTimeoutMs > 0 &&
      (inactive_time > screensaverTimeoutMs)) {
    Serial.println("[SCREENSAVER] Activating!");
    if (xSemaphoreTake(lvgl_mux, pdMS_TO_TICKS(20)) == pdTRUE) {
      show_screensaver();
      xSemaphoreGive(lvgl_mux);
    }
  }

  // Global Time/Date Update (runs every second — uses the global lastTimeUpdate
  // from wifi_manager.cpp; do NOT declare a static local here)
  if (now - lastTimeUpdate > 1000) {
    lastTimeUpdate = now;
    time_t now_ts;
    time(&now_ts);
    struct tm timeinfo;
    localtime_r(&now_ts, &timeinfo);

    if (timeinfo.tm_year > 100) { // Valid time received (after year 2000)
      if (use24HourFormat) {
        snprintf(currentTime, sizeof(currentTime), "%02d:%02d", timeinfo.tm_hour,
                 timeinfo.tm_min);
        currentMeridiem[0] = '\0';
      } else {
        int h = timeinfo.tm_hour % 12;
        if (h == 0)
          h = 12;
        // We use %02d to keep the string length at 5 for the flip clock's digit
        // extraction. AM/PM rides along in currentMeridiem instead of being
        // appended here — without it, 12-hour mode can't tell 09:30 morning
        // from 09:30 evening.
        snprintf(currentTime, sizeof(currentTime), "%02d:%02d", h,
                 timeinfo.tm_min);
        strcpy(currentMeridiem, timeinfo.tm_hour < 12 ? "AM" : "PM");
      }
      strftime(currentDate, sizeof(currentDate), "%a, %d %b %Y", &timeinfo);
    }

    // 1. Check expired Sleep Timers BEFORE taking lvgl_mux so set_device_power()
    // acquires devices_mux cleanly without ABBA lock inversion against Core 0.
    // Never silently drop a deadline on transient MQTT flickers or mutex busy —
    // keep retrying every second until OFF is actually queued!
    int expiredIdx[4];
    int expiredCnt = 0;
    for (int i = 0; i < deviceCount && i < MAX_DEVICES; i++) {
      if (deviceSleepDeadline[i] == 0) continue;
      if ((long)(millis() - deviceSleepDeadline[i]) >= 0) {
        if (set_device_power(i, false, false)) {
          deviceSleepDeadline[i] = 0;
          if (expiredCnt < 4) expiredIdx[expiredCnt++] = i;
          Serial.printf("[TIMER] Expired -> sent OFF to '%s' (idx=%d)\n",
                        devices[i].name, i);
        } else {
          Serial.printf("[TIMER] devices_mux busy for '%s', retrying next tick\n",
                        devices[i].name);
        }
      }
    }

    // 2. Always update time/wifi/mqtt indicator in the header, and run schedule /
    // sleep-timer UI updates / night-mode checks under lvgl_mux.
    if (xSemaphoreTake(lvgl_mux, pdMS_TO_TICKS(20)) == pdTRUE) {
      checkSchedules();

      // Night Mode transition check (auto-dim at night, restore in morning)
      static bool s_prev_night = false;
      bool night_now = is_night_mode_active();
      if (night_now != s_prev_night) {
        s_prev_night = night_now;
        if (!screensaverActive) {
          hal_lcd_set_brightness(get_effective_brightness());
        } else if (screensaverStyle != 2) {
          int eff = get_effective_brightness();
          hal_lcd_set_brightness(eff < 80 ? eff : 80);
        }
      }

      // Repaint any devices whose sleep timer just fired + periodic countdown refresh
      for (int e = 0; e < expiredCnt; e++) {
        int i = expiredIdx[e];
        ui_update_device_status(i, false);
        char tbuf[64];
        snprintf(tbuf, sizeof(tbuf), "%s %s", devices[i].name, L(L_OFF));
        ui_show_toast(tbuf);
      }

      static uint8_t s_timer_tick = 0;
      s_timer_tick++;
      if ((s_timer_tick % 10) == 0) {
        for (int i = 0; i < deviceCount && i < MAX_DEVICES; i++) {
          if (deviceSleepDeadline[i] != 0) {
            ui_update_device_status(i, devices[i].status);
          }
        }
      }

      ui_update_header();

      // Update active screens
      if (screensaverActive) {
        update_screensaver();
      } else if (lv_scr_act() == ui_ScreenSettings) {
        ui_refresh_system_info();
      }
      xSemaphoreGive(lvgl_mux);
    }
  }

  // Restore effective brightness (respecting Night Mode) on wake
  static bool wasSS = false;
  if (wasSS && !screensaverActive) {
    hal_lcd_set_brightness(get_effective_brightness());
    request_network_state_sync(); // Let the network task do MQTT resubscribe work
    wasSS = false;
  }
  if (screensaverActive)
    wasSS = true;

  esp_task_wdt_reset(); // Feed WDT for UI Task
  vTaskDelay(pdMS_TO_TICKS(5)); // Yield
}