# Smart Home Control Panel (ESP32-S3-Touch-LCD-7)

An intelligent smart home control panel based on **ESPHome** with a custom RGB565 canvas UI (no LVGL on the default build) and the warm dark palette of the Prospector admin. This project is optimized for the 7-inch high-definition touchscreen, providing a smooth user interface and deep integration with Home Assistant. The previous LVGL profile is kept as `panel-s3-lvgl.yaml`.

![Smart Home Control Panel](esp32-s3-touch-lcd-7b.jpg)

## 📸 Screenshots

**Panel screen** — taken from the device itself (`http://<panel-ip>/screenshot.bmp`): custom canvas UI in the Prospector admin palette, clock, charts, sensors and status bar.

![Panel screen](docs/screenshots/panel-home.png)

**Web editor** — opened from the panel's IP address (shown here with demo data from `tools/configurator_preview.html`). The **Settings** page is separate (top-right navigation) and grouped into tabs; the **Live screen** preview sits next to the card builder.

| | |
|---|---|
| ![Pages and cards with live screen](docs/screenshots/admin-overview.png) Pages, cards and live screen | ![Icon picker](docs/screenshots/admin-icons.png) Icon picker (520 icons, search) |
| ![Entity search](docs/screenshots/admin-entity-search.png) Home Assistant entity search | ![Chart card](docs/screenshots/admin-chart-card.png) Chart card with period |
| ![Settings tabs](docs/screenshots/admin-settings.png) Settings page with tabs | |

To refresh the editor screenshots: open `tools/configurator_preview.html#icons` (also `#search`, `#chart`, `#settings`) in a browser. To grab the panel screen: `curl -o screen.bmp http://<panel-ip>/screenshot.bmp`.

## 🛠 Technical Specifications

*   **Controller**: ESP32-S3 (Dual-core, 240MHz).
*   **Memory**: 16MB Flash, 8MB Octal PSRAM.
*   **Display**: 7" IPS, 1024x600 resolution, RGB (DPI) interface.
*   **Touch Sensor**: GT911 (Capacitive, I2C).
*   **Peripherals**: Built-in **CH32V003** port expander (manages display reset, touchscreen reset, and backlight brightness).
*   **Power**: Li-ion battery support with voltage monitoring via the expander's built-in ADC.

## 📡 Home Assistant

Nothing about your home is hard-coded in the firmware. Pages, the bottom menu and every card are configured from the panel's web page (espcontrol-style), and the panel talks to Home Assistant directly over the native ESPHome API.

## 📌 Pinout

### Display (RGB DPI)
| Signal | ESP32-S3 Pins |
| :--- | :--- |
| **Red** | GPIO1, 2, 42, 41, 40 |
| **Green** | GPIO39, 0, 45, 48, 47, 21 |
| **Blue** | GPIO14, 38, 18, 17, 10 |
| **Sync/Clock** | HSYNC: 46, VSYNC: 3, PCLK: 7, DE: 5 |

### Touch Sensor & I2C Bus
*   **SDA**: GPIO08
*   **SCL**: GPIO09
*   **INT (Touch)**: GPIO4 (Used to fix the I2C address to 0x5D).
*   **Reset (Touch)**: Pin 1 on the CH32V003 expander.

### CH32V003 Port Expander (I2C)
*   **Pin 1**: Touchscreen Reset.
*   **Pin 3**: Display Reset.
*   **PWM**: Backlight brightness control (inverted).
*   **ADC**: Battery voltage monitoring.

## 🏗 Project Architecture

*   `panel-s3.yaml` — public firmware (hardware: display, touch, CH32V003 expander, backlight, battery, antiburn) with the **custom canvas UI** (default).
*   `panel-s3-lvgl.yaml` — legacy LVGL profile (fallback/reference; same hardware, old UI).
*   `simulator.yaml` — host/SDL build of the legacy LVGL UI.
*   `config/panel/panel_canvas.h` — RGB565 canvas primitives, anti-aliased text renderer and scanout-safe dirty-row framebuffer flush.
*   `config/panel/panel_ui.h` — custom UI: pages/cards/menu, touch handler, charts, HA subscriptions/actions, alarm, map/weather/outages cards and their full-screen overlays.
*   `config/panel/fonts_aa.h` — generated 4-bit anti-aliased fonts (Roboto 14/22/36/60, clock digits 56/110/200, status icons, MDI 36) used by the canvas UI.
*   `config/panel/system_canvas.yaml`, `runtime_cards_canvas.yaml`, `card_config_canvas.yaml` — canvas build: brightness/sleep/status, text entities and card slots.
*   `config/panel/panel_lock.h` — recursive mutex shared by the loop/web/HA callers and the core-0 UI task.
*   `tools/genfont_canvas.py` — regenerates `fonts_aa.h` (Pillow + the TTFs in `font/`).
*   `base_logic.yaml`, `gui.yaml`, `config/panel/top_layer.yaml`, `system.yaml`, `runtime_cards.yaml`, `panel_cards.h` — legacy LVGL profile (`panel-s3-lvgl.yaml` / simulator).
*   `config/panel/configurator.js` / `.css` — the web editor.

## 💡 Implementation Details (Knowledge Base)

### Pages and cards from the web page

Open the panel's IP address in a browser — the page is the panel editor (top navigation switches between **Редактор** and **Налаштування**):

* **Живий екран** — the panel's current screen on the left of the builder (`GET /api/screen`, RLE RGB565). Refreshes every 2/5/10 s while the editor is open and the tab is visible; buttons: pause, refresh now, collapse. Paused automatically on the Settings page and in background tabs.
* **Pages** — up to 8. Page tabs sit above the cards. *Властивості сторінки* (collapsible) edits the title, icon and "show in bottom menu" switch; hidden pages are reached through "go to page" cards. The first page is the start page. Pages can be reordered and deleted (their cards go with them).
* **Cards** — up to 24 in total, on any page. Click *+ Додати картку* or *Змінити* on a tile; the editor opens above the grid and closes with ×/Скасувати. Types:
  * **Перемикач** — toggles `light.*`, `switch.*`, `fan.*`, `input_boolean.*`, `cover.*`, `lock.*`; highlighted when on.
  * **Датчик** — shows the state with its unit.
  * **Дія** — runs a `scene`, `script`, `automation`, `button` or `input_button`.
  * **Перехід на сторінку** — opens another page; the back button returns.
  * **Повітряна тривога** — Ukraine Alarm status: green «НЕБО ЧИСТЕ», yellow for drones only (Air (yellow)), red for ballistics (Air (red)), a general air alarm or other threats; lists the active threats.
  * **Погода** — у стилі Prospector: велика погодна іконка (сонце/місяць/хмара/дощ/сніг/гроза), велика температура, стан, відчувається/вологість/вітер, розділювач і прогноз на 3 дні з іконками. Тап відкриває повноекранні деталі, як в адмінці Airmon: поточні показники, схід/захід сонця, 12 годин почасно з температурою й опадами та прогноз на 4 дні.
  * **Відключення** — у стилі екрана Prospector: `група · регіон`, «Без світла: X год» і поточний час, товста полоса на сьогодні з тонкою смугою на завтра (якщо опубліковано), жовта позначка поточного часу, підписи 00/06/12/18/24, рядок «Світло є» / «Наступне …» / «Зараз …» і «Оновлено …». Група береться з «Панель airmon»; для великої картки 2×2 використовується той самий масштаб шрифту, що й у великих картках панелі. Тап відкриває повноекранні деталі: повідомлення ДТЕК, велика шкала, періоди за день («відключення»/«світло», сьогодні й завтра, з годинами) та 5 останніх змін графіка з `/history`.
  * **Інфо** — Wi-Fi і давність даних тривог, погоди та відключень.
  * **Годинник** — time and date (Ukrainian weekday and month) on a transparent card; the digits use the largest size that fits (56/110/200 px), so «На всю сторінку» makes a big wall clock. Time comes from SNTP; `--:--` until synced.
  * **Налаштування** — on-panel display settings card with four rows and touch `−`/`+` buttons: screen brightness (5–100 %), sleep/dim timer (10–3600 s), dim limit / «межа затемнення» (1–50 %, how dark the backlight goes after the timer), and anti-burn-in on/off. Changes are applied immediately to the same entities as the web admin (`Screen Brightness`, `Screen Sleep Timeout`, `Screen Dim Brightness`, `Antiburn`).
* **Sizes** — 1×1, 2×1, 2×2, full width or the whole page (all columns × visible rows). The grid adapts to the screen: 4 columns on wide displays (3 or 2 on narrower ones), 3 rows visible, scrolls if there are more.
* **Налаштування** — a separate page with a sidebar of tabs:
  * **Екран** — brightness, sleep timeout, dim brightness limit, anti-burn-in now, status-bar sensor;
  * **Тривоги** — the Ukraine Alarm "Air" sensor for the region and the buzzer (pin GPIO6/-1, volume, alarm/clear tunes, threat for drones, quiet hours, test buttons);
  * **Погода та відключення** — airmon server, region/outage group, Kyiv address lookup, weather point, API key, refresh intervals;
  * **Карта** — alert map feed, polling interval, key, home oblast/hromada (or click on the map), marker settings and live map preview;
  * **Вебхуки та No-IP** — airmon webhook subscription and No-IP DDNS status/settings;
  * **Система** — Wi‑Fi/battery, restart, Home Assistant URL/token for entity search.

### Custom canvas UI (default)

The device UI is drawn by `panel_canvas.h` / `panel_ui.h` directly in RGB565 without LVGL. Cards, pages, bottom menu, clock, charts, map, weather and outages use the Prospector admin palette: background `#171717`, cards `#222221`, secondary `#292927`, borders `#373632`/`#302F2B`, text `#F3F1EC`, muted `#A6A198`, accent `#F5A568`, success `#8FBF72`, warning `#FFB65C`, error `#FF9D90`; the alert map keeps the semantic green/yellow/red Prospector map colours; the outage graph uses brighter bars for readability (red `#FF4D4D`, green `#4CE66B`) with slightly rounded slot columns (2 px corners, like `.oslots i { border-radius: 2px }` in the Prospector admin). Rounded corners are 12 px, text uses the generated AA Roboto fonts, and icons come from the generated MDI/status fonts (`mdi36`, `icons20`).

The web editor, Home Assistant subscriptions/actions, text entities, settings and OTA are unchanged. Buzzer notifications mirror Prospector: the first valid alarm state after boot is silent, a transition to red plays the alarm tune, red → clear (or red → yellow) plays the all-clear tune, and an optional short threat signal plays on yellow/drones; quiet hours suppress sound at night. Tunes are generated non-blocking with LEDC PWM on GPIO6 (20 ms tick) and can be tested from the web editor (`POST /api/buzzer?play=alarm|clear|threat|stop`). Tap handling is registered as an ESPHome `TouchListener`; map/weather/outages cards open their detail overlays, the menu switches root pages, back/subpage navigation and vertical grid scrolling work as before.

**Rendering and display sync:** rendering and framebuffer flushing run in a dedicated `panel_ui` FreeRTOS task pinned to **core 0**; the ESPHome loop (touch, Home Assistant, web server, network fetches) stays on **core 1**. Touch/config changes wake the UI task immediately instead of waiting for a frame timer. Shared data between the loop/web/HA callbacks and the UI task is protected by a recursive mutex (`panel_lock.h`); network fetches do their HTTP I/O outside the lock and only take it for the short JSON commit.

Touches are processed with **widget-level dirty flags** (`Dirty`: full frame, content area, top bar, bottom menu, individual card slots, blinking map marker). A tap that changes nothing does not trigger any rendering at all; a changed sensor/toggle/chart/clock redraws only that card (or the 50 px status bar), not the whole screen. All drawing into the PSRAM canvas is paced to at most 4096 pixels (8 KB) per 1 ms (`Canvas::pace`), and the map raster renderer is paced the same way. This prevents PSRAM write bursts from starving the 60 MB/s RGB LCD scanout, which was the cause of sync loss/tearing after touches.

The RGB panel uses **two hardware framebuffers**. Every update is copied from the canvas into the hidden back buffer (only the dirty rectangles, or the whole frame for page/overlay changes), flipped **atomically at the next VSync**, and only after the driver's `on_frame_buf_complete` callback confirms the old front buffer is no longer scanned are the same rectangles mirrored into it (so both hardware buffers stay identical). Writing the old front before that callback was visible as tearing/glitches during redraws. Nothing is ever written into the visible framebuffer directly. A transfer is aborted as soon as new input arrives and the latest state is rendered once (no queue of stale frames). The bounce buffer is 30 scan lines (2 × 60 KB internal RAM); the driver auto-restarts only on a real bounce-buffer underrun — the unconditional `esp_lcd_rgb_panel_restart()` that ESPHome used to call on every loop was removed because it resets DMA at every VSync and causes per-frame jitter/desync (same fix as CircuitPython PR #11522). PCLK is **30 MHz** back to the panel's original ~33 Hz refresh; 20/24 MHz were stable after the frame fence but still showed slight low-refresh flicker, so the 30 MHz clock is combined with the 30-line bounce buffer and frame-complete fencing (the old 30 MHz build lacked those), data cache lines are **64 bytes** (required by RGB bounce-buffer mode in ESP-IDF), and the boot screen is drawn once without redraws/mirroring until the first page appears. The blinking home marker is drawn on top of the cached map instead of re-rendering the ~1 MB map every second. The Guition ESP32-S3 RGB reference in `jtenniswood/espcontrol` uses the same combination: bounce buffers + double framebuffer + `on_frame_buf_complete` fencing + cache line 64B + `CONFIG_LCD_RGB_RESTART_IN_VSYNC=n` + reduced PCLK.

The only extra PSRAM frame is the canvas itself (1.2 MB); there is no per-frame shadow/previous copy. The map cache (~970 KB max), weather/bar scratch buffers live in PSRAM too; the PSRAM free after boot is ~2.5 MB. Internal RAM free is ~84 KB after boot (largest block ~41 KB; it varies with HTTP/JSON activity).

### Air alarm

Set the region's Ukraine Alarm **Air** sensor (`binary_sensor.<region>_air`) in *Налаштування → Тривоги*. The other sensors of the region (`_air_red`, `_air_yellow`, `_artillery`, `_urban_fights`, `_chemical`, `_nuclear`, `_unknown`) are derived from it. If some of them have a different entity_id in HA (for example, HA added an area prefix: `binary_sensor.<area>_<region>_air_yellow`), the editor finds them by name when you press *Зберегти* (needs the HA address and token in the editor) and stores them in the setting too. While any of them is on, the page background turns red (dark yellow if only drones), the screen wakes up and the anti-burn-in snow stops. To test, set e.g. `binary_sensor.<region>_air_yellow` to `on` in HA *Developer tools → States*.

The timezone is not a panel setting: Home Assistant 2026.3+ sends its own timezone to the device; the YAML value is the fallback.

Changes are stored on the device and show up on screen immediately, no reboot.

Storage (all `text` entities, category *config*, hidden in HA by default):
* `Panel Pages` — `title|icon|nav;title|icon|nav;…`
* `Panel Card N` — `type;entity;label;icon;page;size`
* `Panel Header Sensor` — entity id
* `Panel Alarm Sensor` — entity id of the region's Ukraine Alarm "Air" sensor
* `Panel Map` — alert-map settings as JSON: feed URL, poll interval, optional API key, home hromada, marker colour
* `Panel Airmon` — airmon URL/key, home region and outage group, weather point (`wlat`/`wlon`), refresh intervals
* `Panel Airmon Webhook` — `{"enabled":true,"url":""}`; empty `url` uses the panel's LAN IP
* `Panel Airmon Webhook Secret` — internal entity (not exposed in HA/editor) holding the HMAC secret returned by airmon
* `Panel Airmon No-IP` — `{"enabled":false,"host":"","user":"","pass":"","interval":5}`
* `Battery Monitor` switch — toggles internal battery monitoring; off hides the battery icon in the header and skips publishing `Internal Battery Percentage` (useful when no battery is connected). Default ON, restored across reboots.
* `Panel Buzzer` — buzzer settings as JSON: `{"pin":6,"volume":60,"alarm_tune":0,"clear_tune":0,"buzz_yellow":false,"quiet":false,"quiet_from":23,"quiet_to":7}`. `pin` is `-1` (off) or `6` (the free header GP6/GND/3V3); alarm tunes 0=siren/1=three beeps/2=bell, clear tunes 0=C-E-G-C/1=two tones/2=short beep. Connect a passive piezo between GP6 and GND (an active buzzer also works but only produces one tone; use 3V3 for an active module).
* `Panel HA URL` / `Panel HA Token` — Home Assistant address and long-lived token, stored in the panel's flash (restored on boot; the editor also caches them in localStorage). The panel web admin has no password, so keep it on a trusted LAN only.

**Required once in Home Assistant:** *Settings → Devices & services → ESPHome → (this panel) → Configure →* enable **Allow the device to perform Home Assistant actions**. Without it toggles and actions are ignored.

Entity fields in the web editor search Home Assistant entities by name or entity ID, filtered by card type. Open *Налаштування → Система → Home Assistant* and enter the HA address and a long-lived access token (HA → Profile → Security). The browser fetches the entity list straight from the HA WebSocket API; the URL and token are saved in the panel's flash (`Panel HA URL` / `Panel HA Token`; a token already in the browser's localStorage is migrated to the panel on the next editor open) and cached in localStorage for the current browser. The panel web admin has no password, so anyone on the same LAN can read the token via REST — keep the panel on a trusted network. `tools/configurator_preview.html` opens the editor offline with a fake device and fake HA.

Icons are picked visually in the web editor (grouped grid with search). The set of icons available on the panel is listed in `config/panel/icons.txt` (MDI names, `## Group` lines start a picker group). After editing it run:

```
pip install fonttools
python3 tools/gen_icons.py
```

It regenerates `config/panel/icon_glyphs.yaml`, `config/panel/panel_icons.h` (name → glyph table for the firmware), the icon list in `configurator.js` and the preview font embedded in `configurator.css`. After changing icons or UI text, regenerate the canvas fonts too:

```
pip install pillow
python3 tools/genfont_canvas.py
```

`fonts_aa.h` contains Roboto subsets (Latin + Cyrillic + punctuation, including `→`), clock digits and all 520 MDI icons at 36 px. `font_viewer.html` can still be used to browse every glyph in the font files.

The web server uses plain local HTTP without auth. Keep the panel on a trusted LAN.

The simulator has no web server (not supported on the host platform); set its text entities through Home Assistant.

### Alert map by hromada

A **Карта тривог** card draws the whole country like the Prospector map page:
by default the whole raion is coloured by its strongest hromada level (green
peaceful, yellow threat, red alert), with darker raion borders per level,
blue-grey oblast borders, black background and grey Crimea/Sevastopol (the feed
has no data for them). The home hromada blinks with its alert level and carries
the Prospector marker (black ring + coloured centre); the card also shows the
legend (Спокій/Загроза/Тривога) and the «Домашній» home-oblast status block. A
tap opens the same map full page (1024x500, one raster pixel per screen pixel)
with the legend under the map, the home status and a bottom-centre hromada card —
name, oblast, level and how long the level has lasted (shortened to fit, as on
Prospector); tapping a hromada highlights it, a tap outside clears the card and
the next one closes the map. `<Panel Map>` may include `"hromadas": true` to
colour every hromada separately instead of by raion (default `false`).

![Alert map](tools/preview_map_big.png)

The feed is `https://map.megainet.art/api/alerts.php` — the same source the
Prospector display uses — or the Prospector's own `/api/feed` on the LAN (see
below). The panel polls **once a minute**: that costs nothing with the LAN feed,
while a direct megainet feed needs one request per 10 minutes and a Pro key
(«Ключ API», sent as `X-API-Key`) — the anonymous tier allows **300 requests per
day**. The megainet response is ~140 KB: it is read into a PSRAM buffer and
filtered with ArduinoJson, only the level and start time of each hromada are
kept.

Another device on the same LAN can supply the data instead: the **Prospector**
display already spends the quota and maps zones to hromadas, and exposes
`GET http://<prospector>/api/feed` — a ~2 KB JSON with one digit per hromada in
the same order (`{"valid":true,"age":91,"red":235,"yellow":8,"levels":"0002…"}`).
Put that URL into «Адреса фіда» and the panel spends no quota at all; polling can
be as short as a minute, the freshness is then the Prospector's own interval.
The hromada order of both firmwares comes from the same COD-AB file
(`tools/genmap.py` / `tools/gen_map.py`) and is identical — 1769 of 1769
positions were compared. With this feed the panel learns the level changes
itself, so the «скільки триває» in a hromada card starts from the first poll that
saw the change (the direct feed carries real start times). Keep the Prospector's
own *Вхід в адмінку* off: when it is on, `/api/feed` asks for basic auth and the
panel cannot log in.

Everything about the map is in *Налаштування панелі → Карта тривог*: feed URL,
interval, key, the home hromada (click it on the map in the editor), the marker
colour and whether to show the marker. The card itself is added like any other
card: type «Карта тривог»; the entity field is not used.

The source is stored in the device's NVS, so it can be re-pointed at any time —
for example when the Prospector moves to another address — without rebuilding
the firmware: edit «Адреса фіда», press «Зберегти карту» and then «Перевірити
джерело зараз». The check asks the panel to fetch immediately (`POST
/api/map/refresh`) and then shows the HTTP status and the age of the data, so a
typo or an unreachable host is visible right away instead of after the next poll.
The line under the buttons always shows the saved source and interval.

The map is baked into the firmware, not downloaded: `tools/gen_map.py`
rasterises the official OCHA COD-AB boundaries (27 oblasts, 139 raions, 1769
hromadas) into two rasters — 252x168 for the tile and 751x500 with hromada
borders for the full-page view and the editor. Both are RLE-compressed with a
per-row index so the firmware can crop a window and hit-test a point without
decoding the whole map. Regenerate after changing the projection or the aliases:

```bash
python3 tools/gen_map.py            # writes config/panel/map_*.h + previews
```

The editor gets the same data from the device: `GET /api/map.bin` (raster,
hromada table, ~230 KB, streamed from flash) and `GET /api/alerts` (current
levels + feed status). To look at the editor without a panel:

```bash
python3 tools/preview_server.py     # then open .../configurator_preview.html#map
```

### 1. Touchscreen I2C address and start-up (GT911)
The GT911 selects its I2C address (0x5D with INT low) when released from reset. The reset sequence, address selection and retries are handled by the local driver copy in `components/gt911` — see [Touchscreen (GT911) start-up](#touchscreen-gt911-start-up).

### 2. Brightness and sleep
`Screen Brightness`, `Screen Sleep Timeout`, `Screen Dim Brightness` (default 3 %), `Antiburn` and `Panel Buzzer` entities (web page / HA / the on-panel **Налаштування** card) control the display. After the timeout the backlight dims to the configured dim limit (clamped to the normal brightness); the touch that wakes the screen is swallowed so it does not press a card. The power button at the right of the bottom menu dims the screen immediately. The web editor's favicon (`/favicon.ico`, Prospector-style dark tile with orange bars) is generated by `tools/gen_favicon.py`.

## 🚀 Build and Flash

`panel-s3.yaml` is the **public firmware** with the custom canvas UI: it contains no secrets (no Wi-Fi password, no API key, no OTA password), so GitHub Actions can build it and publish it in releases. `panel-s3-lvgl.yaml` is the legacy LVGL profile (still used by `simulator.yaml`).

| What | Where it lives |
|---|---|
| Wi-Fi network | on the device — set via the fallback AP **Controll Panel Fallback** (captive portal) or Improv over USB ([web.esphome.io](https://web.esphome.io)) |
| API encryption key | on the device — provisioned by Home Assistant when the panel is added |
| LAN OTA password | = the API key (base64, as shown in HA), applied at runtime |
| Firmware version | the git tag (`-s firmware_version v1.2.0`), `dev` for local builds |

Wi-Fi and the API key can only be provisioned during the first **15 minutes after power-up** (`provisioning:`); to change them later, power-cycle the panel.

**Builds from your computer** use `panel-local.yaml` (git-ignored; copy `panel-local.example.yaml`). It adds what the CLI needs: the API key from `secrets.yaml` (`api_key`) for logs and uploads, and the upload address.
```bash
esphome run panel-local.yaml --device OTA   # build + upload over Wi-Fi (canvas UI)
esphome logs panel-local.yaml           # logs
esphome run panel-s3-lvgl.yaml --device OTA  # legacy LVGL firmware (optional fallback)
esphome run simulator.yaml              # LVGL simulator (needs SDL2)
```

**A new panel:** flash `panel-s3.factory.bin` from a release (USB, [web.esphome.io](https://web.esphome.io)), connect to the **Controll Panel Fallback** Wi-Fi and enter your network (or use Improv in web.esphome.io), then add the device in Home Assistant — HA generates and provisions the API key. Enable *Allow the device to perform Home Assistant actions*.

#### Live screen API

`GET /api/screen` returns the current panel screen (active page + status bar/bottom menu) as RLE RGB565 pairs `(uint16 count, uint16 RGB565)` with `X-Width`/`X-Height` (512×300) and `X-Screen-Width`/`X-Screen-Height` (1024×600) headers; `GET /screenshot.bmp` returns the same framebuffer as a full 1024×600 16-bit BMP. Both read the RGB panel framebuffer directly (big-endian RGB565, byte-swapped on the fly) in small 2-row chunks with a 1 ms yield, so they never allocate a full screen buffer and never starve the RGB scanout. The editor polls `/api/screen` only while the editor is visible, at 2/5/10 s. Plain HTTP, LAN only.

#### OTA API (`POST /api/update`)

After this firmware is flashed once (USB/cable or the GitHub-release update), further updates can be uploaded over the LAN with a single HTTP request:

```bash
curl -u "admin:<API_KEY_BASE64>" \
  -H "Expect:" \
  -H "Content-Type: application/octet-stream" \
  --data-binary @panel-s3.ota.bin \
  http://<panel-ip>/api/update
```

`<API_KEY_BASE64>` is the API encryption key as shown in Home Assistant (the same value used as the native ESPHome OTA password). The handler streams the raw binary body straight into the next OTA partition, checks the image, switches the boot partition, replies `{"ok":true,"message":"Firmware updated. Rebooting..."}` and reboots ~1.5 s later. `Content-Type` must be `application/octet-stream` (no multipart wrapper), and a `Content-Length` header is required. Pass `-H "Expect:"` so curl does not wait for `100 Continue` (otherwise the upload can stall and the web server responds `408`). The endpoint is compiled only with a provisioned API key and speaks plain HTTP: use it only on a trusted LAN/VPN or behind a TLS reverse proxy, never expose the panel directly to the internet. Before this firmware is installed, use the USB cable, native ESPHome OTA (`esphome upload`) or the GitHub-release update entity in HA.

## Releases and updates over the internet

* **CI** (`.github/workflows/ci.yml`, every push to `main` and every PR): checks that the icon files are generated from `icons.txt`, that the web editor parses, validates `simulator.yaml` and builds `panel-s3.yaml`.
* **Release** (`.github/workflows/release.yml`): push a tag
  ```bash
  git tag v1.2.0 && git push origin v1.2.0
  ```
  GitHub builds the firmware with that version and publishes a release with `panel-s3.ota.bin`, `panel-s3.factory.bin` and `panel-s3.manifest.json`. Tags with a dash (`v1.3.0-rc1`) become pre-releases and are not offered to the panel.
* **The panel** checks `releases/latest/download/panel-s3.manifest.json` every 6 hours (HTTPS, certificate verified). A newer version shows up in Home Assistant as the **Firmware** update entity with an *Install* button; the panel downloads the image from GitHub, checks its MD5 and reboots. Settings, Wi-Fi and the API key are kept.
* Local builds report version `dev-local`, so HA will offer the latest release on top of them — that is expected.

### Web page and security

* The device web page is only the panel editor (`web_server: js_url: ""`): the stock ESPHome UI (entity list, logs, firmware upload through the browser) is not loaded. The REST API the editor uses stays available.
* Firmware upload through the web page is disabled (`web_server: ota: false`); LAN uploads need the API key as password; internet updates come only from this repository's releases.
* The previous API key was committed to this public repository; it has been replaced. Never put keys or passwords into `panel-s3.yaml` — use `secrets.yaml` / `panel-local.yaml` (both git-ignored).

### Touchscreen (GT911) start-up

On this board the GT911 RESET line goes through the CH32V003 I2C IO expander and the first I2C transfer to the controller occasionally fails. The stock ESPHome driver makes a single attempt and then marks the touchscreen FAILED for good (no touch until the next reboot). `components/gt911` is a local copy of the ESPHome 2026.9 driver (enabled in `external_components` of `panel-s3.yaml`) that:

* uses the datasheet reset timing (RESET low 10 ms → RESET high → hold INT 10 ms → release INT → wait 60 ms → first I2C transfer);
* keeps the configured address 0x5D instead of permanently switching to 0x14 after a failed probe;
* retries reset + probe up to 5 times.

The result is printed in the config dump (`esphome logs` → `GT911 Touchscreen: … Setup: OK after N attempt(s)`). When upgrading ESPHome, compare the copy with the new upstream driver.

### airmon: погода, відключення, пошук групи

Дані для карток «Погода», «Відключення» і «Інфо» панель бере з airmon у мережі. Налаштування — у «Налаштування панелі → Погода, відключення та стан (airmon)»: адреса airmon, область/місто (домашній регіон) і група/зона відключень ГПВ зі списків airmon, точка погоди (домашня громада або будь-яка точка з кешу airmon), ключ API (якщо потрібен), інтервали. Для Києва група знаходиться за адресою: оберіть вулицю (від 3 літер), потім будинок. У налаштуваннях карти домашню громаду можна вибрати зі списків області/громади або кліком по карті. Редактор бере списки прямо з airmon (сервер дозволяє читання з браузера для цих публічних шляхів).

Текстова сутність «Panel Airmon» (JSON, до 255 символів): `{"url":"http://<airmon>:8099","key":"","region":"kyiv-region","group":"GPV1.1","weather":900,"outages":300}`; для окремої точки погоди додаються `"wlat":50.45,"wlon":30.52`. Адреса в репозиторій не потрапляє: її задають на пристрої.

### airmon: вебхуки та No-IP

Панель може сама підписатися на миттєві вебхуки airmon (як Prospector): вона реєструється на `POST {airmon}/api/v1/prospector/webhook/subscribe` зі своєю адресою (LAN IP або публічний `url`), зберігає отриманий секрет у внутрішній сутності `Panel Airmon Webhook Secret` і приймає підписаний `POST /api/airmon/webhook` (HMAC-SHA256, timestamp ±5 хв). Кожна валідна подія одразу перезапускає опитування карти тривог, погоди й відключень. Статус підписки та No-IP показує `GET /api/airmon/webhook/status` (редактор також має кнопки «Зберегти вебхук і No-IP» та «Оновити статус»).

`Panel Airmon Webhook`: `{"enabled":true,"url":""}` — порожній `url` означає `http://<LAN-IP панелі>/api/airmon/webhook`. Для публічної адреси (No-IP + reverse-proxy/тунель) спочатку створіть підписку в airmon у `/admin/prospector-webhooks` з тим самим URL, потім вкажіть його тут.

`Panel Airmon No-IP`: `{"enabled":false,"host":"","user":"","pass":"","interval":5}` — клієнт `GET https://dynupdate.no-ip.com/nic/update?hostname=<host>` з Basic Auth; інтервал 5–1440 хв, оновлення на старті/зміні налаштувань і за інтервалом.

**Безпека:** вбудований веб-редактор панелі працює без автентифікації. Не відкривайте порт 80 панелі в інтернет: для публічного вебхука відкривайте лише `/api/airmon/webhook` через reverse-proxy (nginx/Caddy) або тунель. No-IP оновлює лише DNS-ім'я і не захищає редактор. Пароль No-IP не показується в редакторі після збереження, але, як і ключ API, зберігається в сутностях пристрою (доступних у LAN/HA) — не комітьте його в репозиторій.
