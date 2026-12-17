#pragma once
// globals.h
// Q3: Single header that declares ALL mutable global state externs.
// Include this instead of sprinkling extern declarations across .cpp files.
// config.h is now constants-only; this file owns the runtime state externs.

#include "config.h"
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

extern SemaphoreHandle_t lvgl_mux;
extern SemaphoreHandle_t devices_mux; // protects devices[] and mqttClient across cores

// --- Network State ---
extern volatile bool isWifiConnected;
extern volatile bool isMqttConnected;
extern bool isConfigMode;

#include <MQTT.h>
extern MQTTClient mqttClient;

// --- Device State ---
#include "device.h"
extern Device devices[MAX_DEVICES];
extern int deviceCount;

// --- Room State (rooms[] / roomCount declared in room.h) ---
#include "room.h"

// --- Settings (mutable runtime values) ---
extern String wifi_ssid;
extern String wifi_pass;
extern String mqtt_server_ip;
extern int mqtt_port;
extern String mqtt_username;
extern String mqtt_password;
extern int displayBrightness;
extern String web_user;
extern String web_pass;

// --- Time ---
extern char currentTime[10];
extern char currentDate[24];
// "AM" / "PM" in 12-hour mode, empty in 24-hour mode. Kept out of currentTime
// so that stays exactly "HH:MM" for the flip clock's per-digit extraction.
extern char currentMeridiem[4];

// --- Weather ---
extern float weatherTemp;
// WMO weather code. The description is looked up from it at render time
// rather than stored: a Thai condition can run to 42 bytes, which never fit
// the old char[32], and translating late means a language switch shows up
// immediately instead of after the next 30-minute fetch.
extern int weatherCode;
extern char weatherCity[32];
extern char weatherCityName[32];
extern bool weatherValid;
// Coordinates chosen in the portal's city picker. Zero means "never picked" —
// fetchWeather() then geocodes the city name the way it always did.
extern float weatherLat;
extern float weatherLon;

// Detail and daily forecast for the Weather screensaver, from the same
// Open-Meteo request as weatherTemp. Written on Core 0 by fetchWeather(),
// read on Core 1 — there is no lock: every field is written before
// weatherGeneration is bumped, and the screensaver only re-reads when the
// generation changes, so a torn read would need a fetch to land mid-render
// and would cost one cosmetic frame until the next refresh.
struct WeatherDay {
  int  code;     // WMO weather code
  int  hi, lo;   // °C, rounded
  int  rainPct;  // max precipitation probability, -1 if not reported
  int  wday;     // 0=Sunday
};
extern float weatherFeels;        // apparent temperature, °C
extern int   weatherHumidity;     // relative humidity, %
extern float weatherWind;         // wind speed, km/h
extern WeatherDay weatherForecast[WEATHER_FORECAST_DAYS];
extern int   weatherForecastDays; // valid entries in weatherForecast, 0 = none
struct WeatherHour {
  int  hour;     // 0–23, the forecast location's local time
  int  temp;     // °C, rounded
  int  rainPct;  // precipitation probability, -1 if not reported
};
extern WeatherHour weatherHourly[WEATHER_HOURLY_SLOTS]; // from the next full hour
extern int   weatherHourlyCount;  // valid entries in weatherHourly, 0 = none
extern char  weatherUpdatedAt[6]; // "HH:MM" of the last good fetch, local time
extern volatile uint32_t weatherGeneration; // bumped after each good fetch

// --- Air quality (Open-Meteo, same coordinates as the weather fetch) ---
extern int  airQualityAqi;   // US AQI, 0-500
extern bool airQualityValid;

// --- Stock Ticker ---
#include "../src/stock.h"

// --- UI / UX ---
extern char panelTitle[64];
extern bool themeDark;
extern bool useLargeTiles;
extern int  homeLayoutStyle; // 0=Modern (weather+favs), 1=Classic (full-width grid)
extern bool use24HourFormat;
extern unsigned long lastTouchTime;
extern bool screensaverActive;
extern int screensaverStyle; // 0=Flip Clock, 1=Minimal, 2=Screen Off, 3=Weather
extern unsigned long screensaverTimeoutMs; // user-configurable idle timeout
extern volatile bool webActivityDetected; // set by web callbacks, consumed by main loop
extern volatile bool uiGridRefreshPending; // set by web handlers (Core 0), consumed on Core 1
extern volatile bool uiLangRefreshPending; // set by /api/lang/set (Core 0), consumed on Core 1
extern volatile bool mqttRoomSubPending;   // set by /api/rooms (Core 0), consumed by MQTT loop
extern volatile bool uiToastPending;       // thread-safe toast trigger from Core 0
extern char uiToastMsg[64];
extern int gmtOffsetHours; // timezone offset in hours (e.g. 7 for GMT+7)
extern int wifiRssi;       // WiFi signal strength in dBm (updated periodically)
extern char currentLang[8]; // language code: "en", "th", etc.
extern bool hapticEnabled;  // haptic feedback on/off (persisted in NVS)

// --- Night Mode (scheduled auto-dim) ---
extern bool nightModeEnabled;
extern int nightStartHour;   // 0-23, default 22
extern int nightEndHour;     // 0-23, default 6
extern int nightBrightness;  // 10-255, default 25
bool is_night_mode_active();
int  get_effective_brightness();

// --- Sleep Timers (per-device countdown auto-off) ---
extern unsigned long deviceSleepDeadline[MAX_DEVICES];
void set_device_sleep_timer(int index, int minutes);
int  get_device_sleep_remaining_sec(int index);
int  count_active_sleep_timers();

// --- Network loop timers (defined in wifi_manager.cpp) ---
extern unsigned long lastTimeUpdate; // drives 1-second UI clock in main.cpp
extern unsigned long lastWeatherUpdate;
extern unsigned long lastStatusSync;

// --- Device state persistence ---
extern volatile bool deviceStatesDirty;

// --- Global NVS preferences object ---
// Defined once in wifi_manager.cpp, used in device_store.cpp and
// ui_settings.cpp
#include <Preferences.h>
extern Preferences preferences;

// --- Safe Watchdog Wrapper ---
void safe_wdt_reset();

// --- Memory instrumentation (panel-stuck investigation) ---
// Prints heap / min-heap / largest-block / PSRAM / calling-task stack head-room.
void log_mem(const char *tag);

// --- OTA progress (written by the /api/update upload handler on Core 0) ---
extern volatile bool otaActive;
extern volatile int  otaProgressPct;

// --- OTA Reboot Flag ---
extern bool pending_ota_reboot;
extern unsigned long ota_reboot_time;
