#include "web_server.h"
#include <lvgl.h>
#include "config.h"
#include "config_json.h"
#include "globals.h"

// Forward declaration — implemented in ui/ui_screensaver.cpp
void invalidate_screensaver_build();
#include "lang.h"
#include "hal.h"
#include "mqtt_manager.h"
#include "scene.h"
#include "schedule.h"
#include "web_page.h"
#include "wifi_manager.h"
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_heap_caps.h>

// PSRAM allocator for ArduinoJson 7. Routes JsonDocument storage to
// external SPIRAM so building large JSON payloads does not exhaust the
// limited internal heap (which on this build idles around ~11 KB free).
struct PsramAllocator : ArduinoJson::Allocator {
  void *allocate(size_t size) override {
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(size); // fallback to internal heap
    return p;
  }
  void deallocate(void *p) override { free(p); }
  void *reallocate(void *p, size_t size) override {
    void *np = heap_caps_realloc(p, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!np) np = realloc(p, size);
    return np;
  }
};
static PsramAllocator psramAllocator;

// Define the AsyncWebServer on port 80
AsyncWebServer server(80);

// ========================================================
//  ROUTE HELPERS
// ========================================================

// Credential check for a request handler. On failure the 401 challenge is
// sent here, so callers only need `if (!web_require_auth(req)) return;`.
static bool web_require_auth(AsyncWebServerRequest *request) {
  if (request->authenticate(web_user.c_str(), web_pass.c_str()))
    return true;
  request->requestAuthentication();
  return false;
}

// Credential check without sending a challenge. Body and upload callbacks use
// this: the paired request handler has already issued the 401, and answering
// twice on one request corrupts the response.
static bool web_authed(AsyncWebServerRequest *request) {
  return request->authenticate(web_user.c_str(), web_pass.c_str());
}

// Allocate from PSRAM, falling back to internal heap. The panel idles with
// only ~11 KB of internal heap free, so request bodies must not land there
// while PSRAM is available.
static void *web_alloc(size_t bytes) {
#ifdef BOARD_HAS_PSRAM
  void *p = ps_malloc(bytes);
  if (p)
    return p;
#endif
  return malloc(bytes);
}

// Accumulates a chunked request body, then hands the parsed JSON to
// `onComplete`. Chunks arrive one per call on the async server task, so the
// scratch buffer is parked on request->_tempObject until the last one lands.
//
// The request is answered here and `onComplete` is skipped on overflow, OOM,
// or malformed JSON. Freeing the buffer before `onComplete` runs is safe:
// deserializeJson() is given a `const char *`, so ArduinoJson copies every
// string into the document rather than aliasing the buffer.
template <typename Fn>
static void web_collect_json_body(AsyncWebServerRequest *request, uint8_t *data,
                                  size_t len, size_t index, size_t total,
                                  size_t maxBytes, const char *tag,
                                  Fn onComplete) {
  if (index == 0) {
    if (total > maxBytes) {
      Serial.printf("[WEB] %s: payload %u B exceeds %u B cap\n", tag,
                    (unsigned)total, (unsigned)maxBytes);
      request->send(413, "text/plain", "Payload Too Large");
      return;
    }
    request->_tempObject = web_alloc(total + 1);
    if (!request->_tempObject) {
      Serial.printf("[WEB] %s: allocation failed for %u B\n", tag,
                    (unsigned)total);
      request->send(500, "text/plain", "Server OOM");
      return;
    }
  }

  // Earlier chunk already failed and answered the request — drop the rest.
  if (!request->_tempObject)
    return;

  memcpy((uint8_t *)request->_tempObject + index, data, len);
  if (index + len != total)
    return;

  ((uint8_t *)request->_tempObject)[total] = '\0';

  JsonDocument doc(&psramAllocator);
  DeserializationError error =
      deserializeJson(doc, (const char *)request->_tempObject);
  free(request->_tempObject);
  request->_tempObject = NULL;

  if (error) {
    Serial.printf("[WEB] %s: JSON error: %s\n", tag, error.c_str());
    request->send(400, "text/plain", "Invalid JSON");
    return;
  }

  Serial.printf("[WEB] %s: %u B body parsed, heap=%u\n", tag, (unsigned)total,
                ESP.getFreeHeap());
  onComplete(doc);
}

// ========================================================
//  SERVER INITIALIZATION
// ========================================================
void web_server_init() {

  // 1. Serve the Frontend HTML
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    webActivityDetected = true;
    Serial.printf("[WEB] GET / from %s, heap=%u\n", request->client()->remoteIP().toString().c_str(), ESP.getFreeHeap());
    if (!web_require_auth(request)) {
      Serial.println("[WEB] / -> 401 auth required");
      return;
    }
    AsyncWebServerResponse *response =
        request->beginResponse(200, "text/html; charset=UTF-8", index_html);
    response->addHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    response->addHeader("Pragma", "no-cache");
    response->addHeader("Expires", "-1");
    request->send(response);
    Serial.printf("[WEB] / sent, heap_after=%u\n", ESP.getFreeHeap());
  });

  // Ignore favicon to prevent 500 errors in browser console
  server.on("/favicon.ico", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send(204);
  });

  // Serve the wallpaper image
  server.on("/wallpaper.jpg", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (LittleFS.exists("/wallpaper.jpg")) {
      request->send(LittleFS, "/wallpaper.jpg", "image/jpeg");
    } else {
      request->send(404, "text/plain", "Not Found");
    }
  });

  // Serve default wallpapers — no auth needed (public presets), cached by browser
  static const char *const kWallpaperPresets[] = {
      "/default1.jpg", "/default2.jpg", "/default3.jpg"};
  for (const char *preset : kWallpaperPresets) {
    server.on(preset, HTTP_GET, [preset](AsyncWebServerRequest *request) {
      if (!LittleFS.exists(preset)) {
        request->send(404, "text/plain", "Not Found");
        return;
      }
      AsyncWebServerResponse *r =
          request->beginResponse(LittleFS, preset, "image/jpeg");
      r->addHeader("Cache-Control", "public, max-age=86400");
      request->send(r);
    });
  }

  // 2. API endpoint to fetch current configuration
  server.on("/api/config", HTTP_GET, [](AsyncWebServerRequest *request) {
    webActivityDetected = true;
    Serial.printf("[WEB] GET /api/config, heap=%u, devCount=%d\n", ESP.getFreeHeap(), deviceCount);
    if (!web_require_auth(request)) {
      Serial.println("[WEB] /api/config -> 401");
      return;
    }
    // Stream JSON directly to client to avoid double-buffering
    // (JsonDocument + String) which exhausts heap on this MCU.
    AsyncResponseStream *response = request->beginResponseStream("application/json");
    response->addHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    response->addHeader("Pragma", "no-cache");
    response->addHeader("Expires", "-1");

    JsonDocument doc(&psramAllocator);
    doc["wifi_ssid"] = wifi_ssid;
    doc["wifi_pass"] = "********";
    doc["mqtt_srv"] = mqtt_server_ip;
    doc["mqtt_port"] = mqtt_port;
    doc["mqtt_usr"] = mqtt_username;
    doc["mqtt_pwd"] = "********";
    doc["weather_city"] = weatherCity;
    // Zero means the city was typed rather than picked, and the panel will
    // geocode it. The portal uses that to decide whether to show "pinned".
    doc["weather_lat"] = weatherLat;
    doc["weather_lon"] = weatherLon;
    doc["panel_title"] = panelTitle;
    doc["theme_dark"] = themeDark;
    doc["large_tiles"] = useLargeTiles;
    doc["home_layout"] = homeLayoutStyle;
    doc["haptic"] = hapticEnabled;
    doc["night_mode"] = nightModeEnabled;
    doc["night_start"] = nightStartHour;
    doc["night_end"] = nightEndHour;
    doc["night_brightness"] = nightBrightness;
    doc["guest_wifi_ssid"] = guest_wifi_ssid;
    doc["guest_wifi_pass"] = guest_wifi_pass.length() > 0 ? "********" : "";
    doc["time_24h"] = use24HourFormat;
    doc["brightness"] = displayBrightness;
    doc["gmt_offset"] = gmtOffsetHours;
    doc["web_user"] = web_user;
    doc["web_pass"] = "********";
    doc["ss_timeout"] = (int)(screensaverTimeoutMs / 1000);
    doc["ss_style"] = screensaverStyle;
    doc["lang"] = lang_current();
    doc["fw_version"] = FW_VERSION;
    doc["mqtt_connected"] = (bool)isMqttConnected;

    JsonArray devs = doc["devices"].to<JsonArray>();
    for (int i = 0; i < deviceCount; i++) {
      JsonObject dev = devs.add<JsonObject>();
      dev["name"] = devices[i].name;
      dev["room"] = devices[i].room;
      dev["state_topic"] = devices[i].state_topic;
      dev["cmnd_topic"] = devices[i].cmnd_topic;
      dev["dimmer_topic"] = devices[i].dimmer_topic;
      dev["dev_type"] = devices[i].dev_type;
      dev["icon_type"] = devices[i].icon_type;
      dev["is_favorite"] = devices[i].is_favorite;
      dev["status"] = devices[i].status;
      dev["brightness"] = devices[i].brightness;
      dev["sleep_rem_sec"] = get_device_sleep_remaining_sec(i);
    }

    size_t written = serializeJson(doc, *response);
    Serial.printf("[WEB] /api/config -> %u bytes streamed, heap_after=%u\n", written, ESP.getFreeHeap());
    request->send(response);
  });

  // 3. API endpoint to receive and save new configuration
  server.on(
      "/api/save", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;

        if (index == 0) {
          webActivityDetected = true;
          Serial.printf("[WEB] Save started. Total Body: %u bytes, Free Heap: %u\n", total, ESP.getFreeHeap());
        }

        // Safety cap: no reason for a settings payload to exceed 128 KB.
        web_collect_json_body(
            request, data, len, index, total, 128000, "/api/save",
            [request](JsonDocument &doc) {
          // Save Devices FIRST (Batch-optimized). Allow empty array only when
          // explicitly confirmed via allow_empty_devices so settings-only
          // payloads cannot accidentally wipe devices, while deleting the last
          // device from the portal still works.
          bool allowEmpty = doc["allow_empty_devices"] | false;
          if (doc["devices"].is<JsonArray>() &&
              (doc["devices"].as<JsonArray>().size() > 0 || allowEmpty)) {
            JsonArray devs = doc["devices"];
            Serial.printf("[WEB] Batch updating %d devices\n", devs.size());

            // Clear memory first (mutex-protected)
            if (xSemaphoreTake(devices_mux, pdMS_TO_TICKS(500)) != pdTRUE) {
              request->send(503, "text/plain", "Device lock busy");
              return;
            }
            deviceCount = 0;
            bool success = true;

            for (JsonObject dev : devs) {
              String n = dev["name"] | "Unknown";
              String r = dev["room"] | "Living Room";
              String s = dev["state_topic"] | "";
              String c = dev["cmnd_topic"] | "";
              String d = dev["dimmer_topic"] | "";
              n.trim();
              r.trim();
              s.trim();
              c.trim();
              d.trim();
              if (!addDevice(n.c_str(), r.c_str(), s.c_str(), c.c_str(),
                             d.c_str(), dev["icon_type"] | 0,
                             dev["is_favorite"] | false, false)) {
                success = false;
                break;
              }
              // Control type. A payload from an older portal build has no
              // dev_type, so fall back to the same rule loadDevices() uses:
              // a level topic means a dimmer, anything else a plain switch.
              {
                Device &nd = devices[deviceCount - 1];
                int t = dev["dev_type"] | -1;
                nd.dev_type = (t >= 0 && t < DEV_TYPE_COUNT)
                                  ? (uint8_t)t
                                  : (nd.dimmer_topic[0] ? DEV_DIMMER : DEV_TOGGLE);
              }
            }

            if (!success || !saveDevices()) {
              xSemaphoreGive(devices_mux);
              request->send(507, "text/plain", "Storage Error");
              return;
            }
            if (room_sync_from_devices()) saveRooms();
            xSemaphoreGive(devices_mux);
            uiGridRefreshPending = true;
          }

          bool noRestart = doc["no_restart"] | false;

          // Save Network/Panel settings (optional wifi_pass so restores work)
          if (doc["wifi_ssid"].is<const char *>() &&
              doc["mqtt_srv"].is<const char *>()) {

            // Preserve existing secrets when the masked placeholder OR an
            // empty value is sent back by the portal.
            const char *save_wifi_pass = doc["wifi_pass"] | "";
            if (strcmp(save_wifi_pass, "********") == 0 || strlen(save_wifi_pass) == 0) {
              save_wifi_pass = wifi_pass.c_str();
            }
            const char *save_mqtt_pwd = doc["mqtt_pwd"] | "";
            if (strcmp(save_mqtt_pwd, "********") == 0) {
              save_mqtt_pwd = mqtt_password.c_str();
            } else if (strlen(save_mqtt_pwd) == 0 && !(doc["mqtt_usr"].is<const char *>() && strlen(doc["mqtt_usr"] | "") == 0)) {
              save_mqtt_pwd = mqtt_password.c_str();
            }
            const char *save_web_pass = doc["web_pass"] | "admin";
            if (strcmp(save_web_pass, "********") == 0 || strlen(save_web_pass) == 0) {
              save_web_pass = web_pass.c_str();
            }

            String save_wifi_ssid = doc["wifi_ssid"] | "";
            save_wifi_ssid.trim();
            if (save_wifi_ssid.length() == 0) save_wifi_ssid = wifi_ssid;
            String save_wifi_pass_str = save_wifi_pass;
            save_wifi_pass_str.trim();

            bool hasRealSsid = save_wifi_ssid.length() > 0 &&
                               save_wifi_ssid != DEFAULT_WIFI_SSID;
            bool hasRealPass = save_wifi_pass_str.length() > 0 &&
                               save_wifi_pass_str != DEFAULT_WIFI_PASS;
            if (hasRealSsid && !hasRealPass) {
              request->send(400, "text/plain",
                            "WiFi password is required before reconnect/restart");
              return;
            }

            String save_mqtt_srv = doc["mqtt_srv"] | "";
            save_mqtt_srv.trim();
            if (save_mqtt_srv.length() == 0) save_mqtt_srv = mqtt_server_ip;
            // Allow clearing MQTT username to empty string for anonymous brokers
            String save_mqtt_user = doc["mqtt_usr"].is<const char *>()
                                        ? String(doc["mqtt_usr"].as<const char *>())
                                        : mqtt_username;
            save_mqtt_user.trim();
            String save_web_user = doc["web_user"] | web_user.c_str();
            save_web_user.trim();
            if (save_web_user.length() == 0) save_web_user = "admin";

            int save_brightness = doc["brightness"] | displayBrightness;
            if (save_brightness < 10) save_brightness = 10;
            if (save_brightness > 255) save_brightness = 255;

            applySettings(save_wifi_ssid.c_str(), save_wifi_pass_str.c_str(),
                          save_mqtt_srv.c_str(), save_mqtt_user.c_str(),
                          save_mqtt_pwd, doc["weather_city"] | weatherCity,
                          doc["panel_title"] | panelTitle,
                          doc["theme_dark"] | themeDark,
                          doc["large_tiles"] | useLargeTiles,
                          save_brightness, doc["time_24h"] | use24HourFormat,
                          save_web_user.c_str(), save_web_pass,
                          doc["gmt_offset"] | gmtOffsetHours);
            mqtt_port = doc["mqtt_port"] | mqtt_port;
            preferences.begin(NVS_NAMESPACE, false);
            preferences.putInt("mqtt_port", mqtt_port);

            if (doc["ss_style"].is<int>()) {
              int st = doc["ss_style"].as<int>();
              if (st >= 0 && st <= 3) {
                screensaverStyle = st;
                preferences.putInt("ss_style", screensaverStyle);
                invalidate_screensaver_build();
              }
            }
            if (doc["home_layout"].is<int>()) {
              int hl = doc["home_layout"].as<int>();
              if (hl == 0 || hl == 1) {
                homeLayoutStyle = hl;
                preferences.putInt("home_layout", homeLayoutStyle);
              }
            }
            if (doc["haptic"].is<bool>()) {
              hapticEnabled = doc["haptic"].as<bool>();
              preferences.putBool("haptic", hapticEnabled);
            }
            if (doc["night_mode"].is<bool>()) {
              nightModeEnabled = doc["night_mode"].as<bool>();
              preferences.putBool("night_en", nightModeEnabled);
            }
            if (doc["night_start"].is<int>()) {
              nightStartHour = constrain(doc["night_start"].as<int>(), 0, 23);
              preferences.putInt("night_start", nightStartHour);
            }
            if (doc["night_end"].is<int>()) {
              nightEndHour = constrain(doc["night_end"].as<int>(), 0, 23);
              preferences.putInt("night_end", nightEndHour);
            }
            if (doc["night_brightness"].is<int>()) {
              nightBrightness = constrain(doc["night_brightness"].as<int>(), 10, 255);
              preferences.putInt("night_br", nightBrightness);
            }
            if (doc["guest_wifi_ssid"].is<const char *>()) {
              guest_wifi_ssid = doc["guest_wifi_ssid"].as<const char *>();
              guest_wifi_ssid.trim();
              preferences.putString("guest_ssid", guest_wifi_ssid);
            }
            if (doc["guest_wifi_pass"].is<const char *>()) {
              extern String encrypt_password(const String &plain_text);
              String gp = doc["guest_wifi_pass"].as<const char *>();
              if (gp != "********") {
                guest_wifi_pass = gp;
                preferences.putString("guest_pass",
                                      gp.length() > 0 ? encrypt_password(gp) : "");
              }
            }
            if (doc["ss_timeout"].is<int>()) {
              int secs = doc["ss_timeout"].as<int>();
              if (secs <= 0) secs = 0;
              else if (secs < 30) secs = 30;
              else if (secs > 600) secs = 600;
              screensaverTimeoutMs = (unsigned long)secs * 1000UL;
              preferences.putULong("ss_timeout", screensaverTimeoutMs);
            }

            if (doc["weather_lat"].is<float>() || doc["weather_lon"].is<float>()) {
              float w_lat = doc["weather_lat"] | 0.0f;
              float w_lon = doc["weather_lon"] | 0.0f;
              if (w_lat < -90.0f || w_lat > 90.0f || w_lon < -180.0f ||
                  w_lon > 180.0f) {
                w_lat = w_lon = 0.0f;
              }
              weatherLat = w_lat;
              weatherLon = w_lon;
              preferences.putFloat("w_lat", w_lat);
              preferences.putFloat("w_lon", w_lon);
            } else {
              Serial.println("[WEB] No coordinates in payload — keeping stored pin");
            }
            preferences.end();

            if (!screensaverActive) {
              hal_lcd_set_brightness(get_effective_brightness());
            }
            uiGridRefreshPending = true;

            request->send(200, "text/plain", "OK");
            if (!noRestart) {
              Serial.println("[WEB] Settings saved — scheduling restart...");
              pending_ota_reboot = true;
              ota_reboot_time = millis();
            } else {
              Serial.println("[WEB] Settings saved (no restart)");
            }
          } else {
            request->send(200, "text/plain", "OK");
            if (!noRestart) {
              pending_ota_reboot = true;
              ota_reboot_time = millis();
              Serial.println("[WEB] Generic save path — scheduling restart...");
            }
          }
        });
      });

  // 4. Wallpaper status
  server.on("/api/wallpaper-status", HTTP_GET,
            [](AsyncWebServerRequest *request) {
              if (!web_require_auth(request))
                return;
              JsonDocument doc(&psramAllocator);
              bool exists = LittleFS.exists("/wallpaper.jpg");
              doc["exists"] = exists;
              if (exists) {
                File f = LittleFS.open("/wallpaper.jpg", "r");
                doc["size"] = f ? (int)f.size() : 0;
                if (f)
                  f.close();
              }
              String resp;
              serializeJson(doc, resp);
              request->send(200, "application/json", resp);
            });

  // 5. Wallpaper upload (multipart)
  server.on(
      "/api/wallpaper-upload", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
        // Send OK, then restart to apply wallpaper
        request->send(200, "text/plain", "RESTART");
        delay(800);
        ESP.restart();
      },
      [](AsyncWebServerRequest *request, const String &filename, size_t index,
         uint8_t *data, size_t len, bool final) {
        if (!web_authed(request))
          return;

        if (!index) {
          Serial.printf("[WEB] Wallpaper Upload Start: %s\n", filename.c_str());
          request->_tempFile = LittleFS.open("/wallpaper.jpg", "w");
        }
        if (request->_tempFile) {
          request->_tempFile.write(data, len);
        }
        if (final) {
          if (request->_tempFile)
            request->_tempFile.close();
          Serial.printf("[WEB] Wallpaper Upload Complete: %s, %u B\n",
                        filename.c_str(), index + len);
        }
      });

  // 6. Web OTA Update (multipart)
  server.on(
      "/api/update", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
        bool shouldReboot = !Update.hasError();
        AsyncWebServerResponse *response = request->beginResponse(
            shouldReboot ? 200 : 500, "text/plain", shouldReboot ? "OK" : "FAIL");
        response->addHeader("Connection", "close");
        request->send(response);
        
        if (shouldReboot) {
          pending_ota_reboot = true;
          ota_reboot_time = millis();
        }
      },
      [](AsyncWebServerRequest *request, const String &filename, size_t index,
         uint8_t *data, size_t len, bool final) {
        if (!web_authed(request))
          return;

        if (!index) {
          Serial.printf("[OTA] Update Start: %s\n", filename.c_str());
          // If we don't know the size, UPDATE_SIZE_UNKNOWN is used.
          // Command is U_FLASH for firmware.
          if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
            Update.printError(Serial);
          }
          // Surfaced on Settings → System, so an upload started from a laptop
          // is visible on the panel being replaced.
          otaActive = true;
          otaProgressPct = 0;
        }

        if (!Update.hasError()) {
          if (Update.write(data, len) != len) {
            Update.printError(Serial);
          }
        }

        // Update.begin() ran with UPDATE_SIZE_UNKNOWN, so the request's own
        // content length is the only total available.
        {
          const size_t total_len = request->contentLength();
          if (total_len > 0) {
            int pct = (int)(((uint64_t)(index + len) * 100) / total_len);
            otaProgressPct = pct > 100 ? 100 : pct;
          }
        }

        if (final) {
          if (!Update.hasError()) otaProgressPct = 100;
          else                    otaActive = false;
          if (Update.end(true)) {
            Serial.printf("[OTA] Update Success: %uB\n", index + len);
          } else {
            Update.printError(Serial);
          }
        }
      });

  // 6. Wallpaper delete
  server.on("/api/wallpaper-delete", HTTP_POST,
            [](AsyncWebServerRequest *request) {
              if (!web_require_auth(request))
                return;
              if (LittleFS.exists("/wallpaper.jpg"))
                LittleFS.remove("/wallpaper.jpg");
              request->send(200, "text/plain", "RESTART");
              delay(800);
              ESP.restart();
            });

  // 7. Screensaver timeout
  server.on(
      "/api/ss-timeout", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;
        JsonDocument doc(&psramAllocator);
        if (deserializeJson(doc, data, len)) {
          request->send(400, "text/plain", "Bad JSON");
          return;
        }
        int secs = doc["ss_timeout"] | 120;
        if (secs <= 0)
          secs = 0; // Never
        else if (secs < 30)
          secs = 30;
        else if (secs > 600)
          secs = 600;
        screensaverTimeoutMs = (unsigned long)secs * 1000UL;
        preferences.begin(NVS_NAMESPACE, false);
        preferences.putULong("ss_timeout", screensaverTimeoutMs);
        preferences.end();
        request->send(200, "text/plain", "OK");
      });

  // 7b. Apply Wallpaper Preset
  server.on(
      "/api/wallpaper-preset", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;
        JsonDocument doc(&psramAllocator);
        if (deserializeJson(doc, data, len)) {
          request->send(400, "text/plain", "Bad JSON");
          return;
        }
        int id = doc["id"] | 1;
        char presetName[20];
        snprintf(presetName, sizeof(presetName), "/default%d.jpg", id);

        if (LittleFS.exists(presetName)) {
          if (LittleFS.exists("/wallpaper.jpg"))
            LittleFS.remove("/wallpaper.jpg");

          // We use a simple copy by reading and writing
          File src = LittleFS.open(presetName, "r");
          File dst = LittleFS.open("/wallpaper.jpg", "w");
          if (src && dst) {
            uint8_t buf[512];
            while (src.available()) {
              size_t n = src.read(buf, sizeof(buf));
              dst.write(buf, n);
            }
            dst.close();
            src.close();
            Serial.printf("[FS] Preset %d applied to /wallpaper.jpg\n", id);
            request->send(200, "text/plain", "OK");
            delay(500);
            ESP.restart();
          } else {
            if (src) src.close();
            if (dst) dst.close();
            request->send(500, "text/plain", "File Error");
          }
        } else {
          request->send(404, "text/plain", "Preset Not Found");
        }
      });

  // 8. Commercial Diagnostic Logging (SysInfo)
  server.on("/api/sysinfo", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_require_auth(request))
      return;
    JsonDocument doc(&psramAllocator);
    doc["uptime_sec"] = millis() / 1000;
    doc["free_heap"] = ESP.getFreeHeap();
    doc["heap_total"] = ESP.getHeapSize();
    doc["free_psram"] = ESP.getFreePsram();
    doc["psram_total"] = ESP.getPsramSize();
    doc["wifi_rssi"] = WiFi.RSSI();
    doc["ip"] = WiFi.localIP().toString();
    doc["mac"] = WiFi.macAddress();
    doc["fw_version"] = FW_VERSION;
    doc["mqtt_connected"] = (bool)isMqttConnected;
    doc["mqtt_server"] = mqtt_server_ip;
    doc["chip_temp"] = temperatureRead();

    // Calculate littleFS usage
    doc["fs_total"] = LittleFS.totalBytes();
    doc["fs_used"] = LittleFS.usedBytes();

    AsyncResponseStream *response = request->beginResponseStream("application/json");
    serializeJson(doc, *response);
    request->send(response);
  });

  // 8b. Rooms API — GET
  // Rooms are discovered from devices, so this only ever reports what already
  // exists; the POST below edits the two fields a room owns on top of that.
  server.on("/api/rooms", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_require_auth(request))
      return;

    JsonDocument doc(&psramAllocator);
    JsonArray arr = doc["rooms"].to<JsonArray>();
    for (int i = 0; i < roomCount; i++) {
      JsonObject r = arr.add<JsonObject>();
      r["name"] = rooms[i].name;
      r["icon_type"] = rooms[i].icon_type;
      r["climate_topic"] = rooms[i].climate_topic;
      int on = 0, total = 0;
      room_count_devices(i, &on, &total);
      r["devices"] = total;
      r["climate_valid"] = rooms[i].climateValid;
      if (rooms[i].climateValid) {
        r["temp"] = rooms[i].temp;
        r["hum"] = rooms[i].hum;
      }
    }

    AsyncResponseStream *response = request->beginResponseStream("application/json");
    serializeJson(doc, *response);
    request->send(response);
  });

  // 8c. Rooms API — POST (save icon + climate topic)
  server.on(
      "/api/rooms", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;

        web_collect_json_body(
            request, data, len, index, total, 8192, "/api/rooms",
            [request](JsonDocument &doc) {
          if (!doc["rooms"].is<JsonArray>()) {
            request->send(400, "text/plain", "Missing rooms array");
            return;
          }
          // Matched by name, never by position: the room list is rebuilt from
          // devices on every boot, so an index from the browser could point at
          // a different room by the time it arrives.
          int updated = 0;
          for (JsonObject r : doc["rooms"].as<JsonArray>()) {
            const char *name = r["name"] | "";
            int idx = room_find(name);
            if (idx < 0) continue;
            if (r["icon_type"].is<int>()) {
              int t = r["icon_type"].as<int>();
              rooms[idx].icon_type = (t >= -1 && t <= 9) ? t : ROOM_ICON_AUTO;
            }
            if (r["climate_topic"].is<const char *>()) {
              String ct = r["climate_topic"].as<const char *>();
              ct.trim();
              strncpy(rooms[idx].climate_topic, ct.c_str(),
                      sizeof(rooms[idx].climate_topic) - 1);
              rooms[idx].climate_topic[sizeof(rooms[idx].climate_topic) - 1] = '\0';
              if (!rooms[idx].climate_topic[0]) rooms[idx].climateValid = false;
            }
            updated++;
          }
          if (!saveRooms()) {
            request->send(507, "text/plain", "Storage Error");
            return;
          }
          mqttRoomSubPending = true;
          uiGridRefreshPending = true;
          Serial.printf("[WEB] %d rooms saved — subscribing live\n", updated);
          request->send(200, "text/plain", "OK");
        });
      });

  // 9. Scenes API — GET
  server.on("/api/scenes", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_require_auth(request))
      return;

    JsonDocument doc(&psramAllocator);
    scenesToJson(doc["scenes"].to<JsonArray>());

    AsyncResponseStream *response = request->beginResponseStream("application/json");
    serializeJson(doc, *response);
    request->send(response);
  });

  // 10. Scenes API — POST (save)
  server.on(
      "/api/scenes", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;

        web_collect_json_body(
            request, data, len, index, total, 16384, "/api/scenes",
            [request](JsonDocument &doc) {
          if (!doc["scenes"].is<JsonArray>()) {
            request->send(400, "text/plain", "Missing scenes array");
            return;
          }
          int n = scenesFromJson(doc["scenes"]);
          saveScenes();
          uiGridRefreshPending = true;
          Serial.printf("[WEB] %d scenes saved\n", n);
          request->send(200, "text/plain", "OK");
        });
      });

  // 11. Schedules API — GET
  server.on("/api/schedules", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_require_auth(request))
      return;

    JsonDocument doc(&psramAllocator);
    schedulesToJson(doc["schedules"].to<JsonArray>());

    AsyncResponseStream *response = request->beginResponseStream("application/json");
    serializeJson(doc, *response);
    request->send(response);
  });

  // 12. Schedules API — POST (save)
  server.on(
      "/api/schedules", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;

        web_collect_json_body(
            request, data, len, index, total, 4096, "/api/schedules",
            [request](JsonDocument &doc) {
          if (!doc["schedules"].is<JsonArray>()) {
            request->send(400, "text/plain", "Missing schedules array");
            return;
          }
          int n = schedulesFromJson(doc["schedules"]);
          saveSchedules();
          uiGridRefreshPending = true;
          Serial.printf("[WEB] %d schedules saved\n", n);
          request->send(200, "text/plain", "OK");
        });
      });

  // Language API — serve translations as JSON for web portal i18n
  // Does not set webActivityDetected so leaving a browser tab open does not
  // block the panel screensaver.
  server.on("/api/lang", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_require_auth(request))
      return;
    // Try to serve the JSON file directly from LittleFS
    const char *lang = lang_current();
    if (strcmp(lang, "en") != 0) {
      char path[24];
      snprintf(path, sizeof(path), "/lang_%s.json", lang);
      if (LittleFS.exists(path)) {
        request->send(LittleFS, path, "application/json");
        return;
      }
    }
    // English default — send empty object (JS uses built-in defaults)
    request->send(200, "application/json", "{\"_lang\":\"en\"}");
  });

  // Set language preference - POST /api/lang/set with {code: "th"} or {code: "en"}
  server.on(
      "/api/lang/set", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;
        web_collect_json_body(
            request, data, len, index, total, 256, "/api/lang/set",
            [request](JsonDocument &doc) {
          const char *code = doc["code"] | "";
          if (strcmp(code, "th") == 0 || strcmp(code, "en") == 0) {
            strncpy(currentLang, code, sizeof(currentLang) - 1);
            currentLang[sizeof(currentLang) - 1] = '\0';
            Preferences prefs;
            prefs.begin(NVS_NAMESPACE, false);
            prefs.putString("lang", String(code));
            prefs.end();
            // Let Core 1 reload translations & refresh LVGL safely
            uiLangRefreshPending = true;
            request->send(200, "application/json", "{\"ok\":true}");
            return;
          }
          request->send(400, "application/json", "{\"error\":\"Invalid language code\"}");
        });
      });

  // Language file upload — POST /api/lang/upload?code=th
  // Allows uploading lang_xx.json without reflashing LittleFS
  server.on(
      "/api/lang/upload", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
        request->send(200, "text/plain", "OK");
      },
      [](AsyncWebServerRequest *request, const String &filename, size_t index,
         uint8_t *data, size_t len, bool final) {
        if (!web_authed(request))
          return;
        static File langFile;
        if (index == 0) {
          String code = request->hasParam("code") ? request->getParam("code")->value() : "th";
          // Sanitize: only allow 2-3 lowercase letters
          if (code.length() < 2 || code.length() > 3) code = "th";
          for (unsigned i = 0; i < code.length(); i++) {
            if (code[i] < 'a' || code[i] > 'z') { code = "th"; break; }
          }
          char path[24];
          snprintf(path, sizeof(path), "/lang_%s.json", code.c_str());
          langFile = LittleFS.open(path, "w");
          Serial.printf("[LANG] Uploading %s (%u bytes)\n", path, request->contentLength());
        }
        if (langFile && len > 0) langFile.write(data, len);
        if (final && langFile) {
          langFile.close();
          Serial.printf("[LANG] Upload complete (%u bytes)\n", index + len);
        }
      });

  // Stock Ticker Config — GET
  server.on("/api/stock-config", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_require_auth(request))
      return;
    JsonDocument doc(&psramAllocator);
    doc["enabled"] = stockEnabled;
    doc["symbol0"] = stockSymbols[0];
    doc["symbol1"] = stockSymbols[1];
    doc["symbol2"] = stockSymbols[2];
    doc["api_key"] = (strlen(stockApiKey) > 0) ? "********" : "";
    AsyncResponseStream *resp = request->beginResponseStream("application/json");
    serializeJson(doc, *resp);
    request->send(resp);
  });

  // Stock Ticker Config — POST (save to NVS)
  server.on(
      "/api/stock-config", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;
        web_collect_json_body(
            request, data, len, index, total, 512, "/api/stock-config",
            [request](JsonDocument &doc) {
          stockEnabled = doc["enabled"] | false;
          // Allow explicitly clearing a symbol to empty string.
          auto copyStr = [](JsonVariantConst v, char *dst, size_t dsz) {
            if (v.is<const char *>()) {
              String s = v.as<const char *>();
              s.trim();
              strncpy(dst, s.c_str(), dsz - 1);
              dst[dsz - 1] = '\0';
            }
          };
          copyStr(doc["symbol0"], stockSymbols[0], sizeof(stockSymbols[0]));
          copyStr(doc["symbol1"], stockSymbols[1], sizeof(stockSymbols[1]));
          copyStr(doc["symbol2"], stockSymbols[2], sizeof(stockSymbols[2]));
          const char *newKey = doc["api_key"] | "";
          if (newKey && strlen(newKey) > 0 && strcmp(newKey, "********") != 0) {
            strncpy(stockApiKey, newKey, sizeof(stockApiKey) - 1);
            stockApiKey[sizeof(stockApiKey) - 1] = '\0';
          }
          saveStockConfig();
          // Force screensaver rebuild so stock bar appears/disappears correctly
          invalidate_screensaver_build();
          // Force immediate fetch on next network_loop() tick
          lastStockUpdate = millis() - STOCK_UPDATE_MS - 1;
          Serial.printf("[WEB] Stock config saved: enabled=%d s0=%s\n",
                        stockEnabled, stockSymbols[0]);
          request->send(200, "text/plain", "OK");
        });
      });

  // Lightweight health check (unauthenticated, no sensitive data) so the portal
  // can detect reconnect after a reboot even if web_user/web_pass changed.
  server.on("/api/health", HTTP_GET, [](AsyncWebServerRequest *request) {
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"fw\":\"%s\"}", FW_VERSION);
    AsyncWebServerResponse *r = request->beginResponse(200, "application/json", buf);
    r->addHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    request->send(r);
  });

  // Standalone restart endpoint
  server.on("/api/restart", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!web_require_auth(request))
      return;
    request->send(200, "text/plain", "OK");
    pending_ota_reboot = true;
    ota_reboot_time = millis();
    Serial.println("[WEB] Manual restart requested");
  });

  // Test / Toggle a device directly from the Web Portal (thread-safe on Core 0)
  server.on(
      "/api/device/test", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;
        web_collect_json_body(
            request, data, len, index, total, 256, "/api/device/test",
            [request](JsonDocument &doc) {
          int idx = doc["index"] | -1;
          if (idx < 0 || idx >= deviceCount) {
            request->send(404, "application/json", "{\"error\":\"Device not found\"}");
            return;
          }
          if (xSemaphoreTake(devices_mux, pdMS_TO_TICKS(300)) != pdTRUE) {
            request->send(503, "application/json", "{\"error\":\"Busy\"}");
            return;
          }
          Device &d = devices[idx];
          bool newState = doc["state"].is<bool>() ? doc["state"].as<bool>() : !d.status;
          d.updateState(newState);
          d.markToggled();
          deviceStatesDirty = true;
          const char *payload = newState ? "ON" : "OFF";
          if (d.cmnd_topic[0]) mqtt_publish_string(d.cmnd_topic, payload);
          if (d.state_topic[0]) mqtt_publish_string(d.state_topic, payload);
          if (d.dev_type == DEV_FAN) {
            int spd = newState ? (d.brightness > 0 ? d.brightness : 1) : 0;
            d.brightness = spd;
            char sb[8];
            snprintf(sb, sizeof(sb), "%d", spd);
            if (d.dimmer_topic[0]) mqtt_publish_string(d.dimmer_topic, sb);
          }
          bool st = d.status;
          int br = d.brightness;
          xSemaphoreGive(devices_mux);

          uiGridRefreshPending = true;
          char resp[96];
          snprintf(resp, sizeof(resp), "{\"ok\":true,\"status\":%s,\"brightness\":%d}",
                   st ? "true" : "false", br);
          request->send(200, "application/json", resp);
        });
      });

  // Set or cancel a device sleep timer (auto-off countdown in minutes)
  server.on(
      "/api/device/timer", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;
        web_collect_json_body(
            request, data, len, index, total, 256, "/api/device/timer",
            [request](JsonDocument &doc) {
          int idx = doc["index"] | -1;
          int mins = doc["minutes"] | 0;
          if (idx < 0 || idx >= deviceCount) {
            request->send(404, "application/json", "{\"error\":\"Device not found\"}");
            return;
          }
          if (mins < 0) mins = 0;
          if (mins > 480) mins = 480;
          if (xSemaphoreTake(devices_mux, pdMS_TO_TICKS(300)) != pdTRUE) {
            request->send(503, "application/json", "{\"error\":\"Busy\"}");
            return;
          }
          Device &d = devices[idx];
          if (mins > 0 && !d.status) {
            d.updateState(true);
            d.markToggled();
            deviceStatesDirty = true;
            if (d.cmnd_topic[0]) mqtt_publish_string(d.cmnd_topic, "ON");
            if (d.state_topic[0]) mqtt_publish_string(d.state_topic, "ON");
            if (d.dev_type == DEV_FAN) {
              int spd = d.brightness > 0 ? d.brightness : 1;
              d.brightness = spd;
              char sb[8];
              snprintf(sb, sizeof(sb), "%d", spd);
              if (d.dimmer_topic[0]) mqtt_publish_string(d.dimmer_topic, sb);
            }
          }
          set_device_sleep_timer(idx, mins);
          int rem = get_device_sleep_remaining_sec(idx);
          bool st = d.status;
          xSemaphoreGive(devices_mux);

          uiGridRefreshPending = true;
          char resp[96];
          snprintf(resp, sizeof(resp), "{\"ok\":true,\"status\":%s,\"sleep_rem_sec\":%d}",
                   st ? "true" : "false", rem);
          request->send(200, "application/json", resp);
        });
      });

  // Execute a scene directly from the Web Portal
  server.on(
      "/api/scene/run", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;
        web_collect_json_body(
            request, data, len, index, total, 256, "/api/scene/run",
            [request](JsonDocument &doc) {
          int idx = doc["index"] | -1;
          if (idx < 0 || idx >= sceneCount) {
            request->send(404, "application/json", "{\"error\":\"Scene not found\"}");
            return;
          }
          executeScene(idx, false);
          request->send(200, "application/json", "{\"ok\":true}");
        });
      });

  // Trigger a live notification banner on the panel (also great for HA webhook testing)
  server.on(
      "/api/notify/test", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
      },
      NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!web_authed(request))
          return;
        web_collect_json_body(
            request, data, len, index, total, 512, "/api/notify/test",
            [request](JsonDocument &doc) {
          const char *title = doc["title"] | "Home Assistant";
          const char *text = doc["text"] | "Test notification from Web Portal";
          const char *lvl = doc["level"] | "info";
          int dur = doc["duration"] | 10;
          strncpy(panelNotify.title, title, sizeof(panelNotify.title) - 1);
          panelNotify.title[sizeof(panelNotify.title) - 1] = '\0';
          strncpy(panelNotify.text, text, sizeof(panelNotify.text) - 1);
          panelNotify.text[sizeof(panelNotify.text) - 1] = '\0';
          if (strcasecmp(lvl, "ok") == 0) panelNotify.level = 1;
          else if (strcasecmp(lvl, "warn") == 0) panelNotify.level = 2;
          else if (strcasecmp(lvl, "alert") == 0) panelNotify.level = 3;
          else panelNotify.level = 0;
          panelNotify.expiresAt = (dur > 0) ? (millis() + (uint32_t)dur * 1000UL) : 0;
          panelNotify.wake = true;
          panelNotify.active = true;
          panelNotify.dirty = true;
          request->send(200, "application/json", "{\"ok\":true}");
        });
      });

  // Push demo Power & Environment sparkline series (mirrors HA MQTT sc01/power & sc01/env)
  server.on(
      "/api/telemetry/test", HTTP_POST,
      [](AsyncWebServerRequest *request) {
        if (!web_require_auth(request))
          return;
        static const float p_seq[12] = {310, 340, 420, 680, 610, 520, 470, 445, 460, 415, 425, 435};
        static const float c_seq[12] = {1.55f, 1.72f, 2.10f, 3.25f, 2.95f, 2.60f, 2.40f, 2.30f, 2.45f, 2.20f, 2.28f, 2.34f};
        static const float v_seq[12] = {232, 235, 231, 236, 233, 232, 235, 237, 234, 233, 235, 234};
        static const float e_seq[12] = {6.2f, 6.6f, 7.1f, 7.7f, 8.2f, 8.6f, 9.0f, 9.3f, 9.6f, 9.85f, 10.1f, 10.32f};
        static const float co2_seq[12] = {610, 625, 640, 690, 720, 745, 780, 815, 860, 790, 765, 753};
        static const float t_seq[12] = {30.8f, 31.2f, 31.8f, 32.5f, 33.1f, 33.4f, 33.2f, 33.0f, 32.8f, 32.6f, 32.5f, 32.4f};
        static const float h_seq[12] = {64.5f, 63.0f, 61.5f, 59.0f, 58.2f, 59.5f, 60.4f, 61.0f, 61.8f, 62.1f, 61.5f, 61.2f};
        static const float t2_seq[12] = {28.9f, 29.2f, 29.6f, 30.1f, 30.4f, 30.6f, 30.3f, 29.9f, 29.7f, 29.6f, 29.7f, 29.8f};
        homePower.histPower.count = homePower.histPower.head = 0;
        homePower.histCurrent.count = homePower.histCurrent.head = 0;
        homePower.histVoltage.count = homePower.histVoltage.head = 0;
        homePower.histEnergy.count = homePower.histEnergy.head = 0;
        homeEnv.histCo2.count = homeEnv.histCo2.head = 0;
        homeEnv.histTemp.count = homeEnv.histTemp.head = 0;
        homeEnv.histHum.count = homeEnv.histHum.head = 0;
        homeEnv.histTemp2.count = homeEnv.histTemp2.head = 0;
        for (int i = 0; i < 12; i++) {
          homePower.histPower.push(p_seq[i]);
          homePower.histCurrent.push(c_seq[i]);
          homePower.histVoltage.push(v_seq[i]);
          homePower.histEnergy.push(e_seq[i]);
          homeEnv.histCo2.push(co2_seq[i]);
          homeEnv.histTemp.push(t_seq[i]);
          homeEnv.histHum.push(h_seq[i]);
          homeEnv.histTemp2.push(t2_seq[i]);
        }
        homePower.homeW = 435; homePower.currentA = 2.34f; homePower.voltageV = 234; homePower.energyDayKwh = 10.32f; homePower.energyMonthKwh = 248.5f;
        homePower.valid = homePower.hasCurrent = homePower.hasVoltage = homePower.hasEnergyDay = homePower.hasEnergyMonth = true;
        homePower.updatedAt = millis(); homePower.dirty = true;
        homeEnv.co2Ppm = 753; homeEnv.tempC = 32.4f; homeEnv.humPct = 61.2f; homeEnv.temp2C = 29.8f; homeEnv.hum2Pct = 73.0f;
        homeEnv.valid = homeEnv.hasCo2 = homeEnv.hasTemp = homeEnv.hasHum = homeEnv.hasTemp2 = homeEnv.hasHum2 = true;
        homeEnv.updatedAt = millis(); homeEnv.dirty = true;
        request->send(200, "application/json", "{\"ok\":true}");
      });

  // Catch any unmatched routes for diagnostics
  server.onNotFound([](AsyncWebServerRequest *request) {
    webActivityDetected = true;
    Serial.printf("[WEB] 404 %s %s from %s\n",
                  request->methodToString(),
                  request->url().c_str(),
                  request->client()->remoteIP().toString().c_str());
    request->send(404, "text/plain", "Not Found");
  });

  // Start the server
  server.begin();
  Serial.println("Async Web Server started on port 80");
}
