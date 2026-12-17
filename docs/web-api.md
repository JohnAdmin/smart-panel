# Web API & Portal

[← Docs index](README.md)

Reachable at `http://smartpanel.local` (mDNS) or the panel's IP. HTTP Basic
Auth, default `admin` / `admin`.

## Endpoints

| Method | Endpoint | Purpose |
|--------|----------|---------|
| GET | `/` | Serves the embedded SPA (`src/web_page.cpp`) |
| GET | `/api/health` | Lightweight unauthenticated health check (`{"ok":true,"fw":"..."}`) for reboot reconnect detection |
| GET | `/api/config` | Current WiFi/MQTT/Display/Screensaver/Haptic settings + devices (with live `status` and `brightness`) |
| POST | `/api/save` | Save settings and/or devices (`no_restart: true` applies display/device changes live; `allow_empty_devices: true` permits deleting last device) |
| POST | `/api/restart` | Restart the panel |
| POST | `/api/device/test` | Toggle a configured device live (`{"index": i}`) |
| POST | `/api/device/timer` | Set/cancel device sleep timer in minutes (`{"index": i, "minutes": 30}`) |
| GET/POST | `/api/rooms` | Room icon + climate topic (matched by name; subscribes live without reboot) |
| GET/POST | `/api/scenes` | Scene list + save (refreshes panel live) |
| POST | `/api/scene/run` | Execute a scene live (`{"index": i}`) |
| GET/POST | `/api/schedules` | Schedule list + save (refreshes panel live) |
| GET/POST | `/api/stock-config` | Stock ticker symbols + API key (NVS-backed) |
| POST | `/api/ss-timeout` | Update screensaver timeout in seconds (`0` = Never, or `30–600`) |
| GET | `/api/sysinfo` | Uptime, heap, PSRAM, storage, RSSI, IP, MAC, firmware version, MQTT status, chip temperature |
| GET | `/api/lang` | Active language translation dictionary |
| POST | `/api/lang/set` | Switch panel + portal language (`{"code": "en"|"th"}`) |
| POST | `/api/lang/upload` | Upload `/lang_<code>.json` to LittleFS (authenticated) |
| POST | `/api/update` | OTA firmware `.bin` upload (returns HTTP `200 OK` or `500 FAIL`) |
| GET | `/api/wallpaper-status` | Check wallpaper existence and size |
| POST | `/api/wallpaper-upload` | Custom wallpaper upload (JPEG/PNG/BMP) |
| POST | `/api/wallpaper-preset` | Apply built-in preset wallpaper (`{"id": 1..3}`) |
| POST | `/api/wallpaper-delete` | Remove custom wallpaper |
| GET | `/wallpaper.jpg` | Serve active wallpaper |
| GET | `/default[1-3].jpg` | Built-in preset wallpapers |

## Editing the Portal

`src/web_page.cpp` is the entire single-page app as one `PROGMEM` string
literal, ~2000 lines. Editing the portal means editing that string.
`src/web_server.cpp` serves it and implements the REST API above.

`src/patch_ui_and_web.py` is a spent one-off migration script, not part of the
build.

Async handlers run on Core 0 and must never touch LVGL directly — see
[Architecture → Dual-core](architecture.md#dual-core-freertos).
