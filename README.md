# Smart Home Control Panel (ESP32-S3-Touch-LCD-7)

An intelligent smart home control panel based on **ESPHome** and **LVGL**. This project is optimized for the 7-inch high-definition touchscreen, providing a smooth user interface and deep integration with Home Assistant.

![Smart Home Control Panel](esp32-s3-touch-lcd-7b.jpg)

## 📸 Screenshots

**Panel screen** — taken from the device itself (`http://<panel-ip>/screenshot.bmp`): air-alarm card, chart cards drawn behind their values, status bar with the battery indicator.

![Panel screen](docs/screenshots/panel-home.png)

**Web editor** — opened from the panel's IP address (shown here with demo data from `tools/configurator_preview.html`).

| | |
|---|---|
| ![Pages and cards](docs/screenshots/admin-overview.png) Pages and cards | ![Icon picker](docs/screenshots/admin-icons.png) Icon picker (520 icons, search) |
| ![Entity search](docs/screenshots/admin-entity-search.png) Home Assistant entity search | ![Chart card](docs/screenshots/admin-chart-card.png) Chart card with period |
| ![Panel settings](docs/screenshots/admin-settings.png) Panel settings: screen, status bar, air alarm, device | |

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

*   `panel-s3.yaml` — hardware (display, touch, CH32V003 expander, backlight, battery, antiburn).
*   `simulator.yaml` — the same UI on a PC via SDL.
*   `base_logic.yaml` — fonts and icons.
*   `gui.yaml` — LVGL styles; the only page is `page_runtime`, plus the boot screen overlay.
*   `config/panel/top_layer.yaml` — status bar, generated bottom menu, boot screen.
*   `config/panel/system.yaml` — brightness, sleep timeout, clock and status icons (shared).
*   `config/panel/runtime_cards.yaml` — text entities that store pages and cards (shared).
*   `config/panel/panel_cards.h` — renders pages/cards/menu, subscribes to HA, calls HA actions.
*   `config/panel/configurator.js` / `.css` — the web editor.

## 💡 Implementation Details (Knowledge Base)

### Pages and cards from the web page

Open the panel's IP address in a browser — the page is the panel editor:

* **Pages** — up to 8. Each has a title, an icon and a "show in bottom menu" switch; hidden pages are reached through "go to page" cards. The first page is the start page. Pages can be reordered and deleted (their cards go with them).
* **Cards** — up to 24 in total, on any page. Types:
  * **Перемикач** — toggles `light.*`, `switch.*`, `fan.*`, `input_boolean.*`, `cover.*`, `lock.*`; highlighted when on.
  * **Датчик** — shows the state with its unit.
  * **Дія** — runs a `scene`, `script`, `automation`, `button` or `input_button`.
  * **Перехід на сторінку** — opens another page; the back button returns.
  * **Повітряна тривога** — Ukraine Alarm status: green «НЕБО ЧИСТЕ», yellow for drones only (Air (yellow)), red for ballistics (Air (red)), a general air alarm or other threats; lists the active threats.
  * **Погода** — поточна погода для домашньої громади і 3 дні (airmon). Великий розмір — із прогнозом по днях.
  * **Відключення** — полоса графіка на сьогодні (і на завтра, якщо опубліковано), поточний стан, найближче вікно. Група береться з «Панель airmon».
  * **Інфо** — Wi-Fi і давність даних тривог, погоди та відключень.
  * **Годинник** — time and date (Ukrainian weekday and month) on a transparent card; the digits use the largest size that fits (56/110/200 px), so «На всю сторінку» makes a big wall clock. Time comes from SNTP; `--:--` until synced.
* **Sizes** — 1×1, 2×1, 2×2, full width or the whole page (all columns × visible rows). The grid adapts to the screen: 4 columns on wide displays (3 or 2 on narrower ones), 3 rows visible, scrolls if there are more.
* **Налаштування панелі** — brightness, sleep timeout, anti-burn-in now, status-bar sensor, air-alarm sensor, Wi‑Fi / battery info, restart.

### Air alarm

Set the region's Ukraine Alarm **Air** sensor (`binary_sensor.<region>_air`) in *Налаштування панелі → Повітряна тривога*. The other sensors of the region (`_air_red`, `_air_yellow`, `_artillery`, `_urban_fights`, `_chemical`, `_nuclear`, `_unknown`) are derived from it. If some of them have a different entity_id in HA (for example, HA added an area prefix: `binary_sensor.<area>_<region>_air_yellow`), the editor finds them by name when you press *Зберегти* (needs the HA address and token in the editor) and stores them in the setting too. While any of them is on, the page background turns red (dark yellow if only drones), the screen wakes up and the anti-burn-in snow stops. To test, set e.g. `binary_sensor.<region>_air_yellow` to `on` in HA *Developer tools → States*.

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

**Required once in Home Assistant:** *Settings → Devices & services → ESPHome → (this panel) → Configure →* enable **Allow the device to perform Home Assistant actions**. Without it toggles and actions are ignored.

Entity fields in the web editor search Home Assistant entities by name or entity ID, filtered by card type. Open "Home Assistant (пошук сутностей)" in the editor and enter the HA address and a long-lived access token (HA → Profile → Security). The browser fetches the entity list straight from the HA WebSocket API; the token stays in that browser's localStorage and is never stored on the panel. `tools/configurator_preview.html` opens the editor offline with a fake device and fake HA.

Icons are picked visually in the web editor (grouped grid with search). The set of icons available on the panel is listed in `config/panel/icons.txt` (MDI names, `## Group` lines start a picker group). After editing it run:

```
pip install fonttools
python3 tools/gen_icons.py
```

It regenerates `config/panel/icon_glyphs.yaml` (glyphs of the `mdi_36` font), `config/panel/panel_icons.h` (name → glyph table for the firmware), the icon list in `configurator.js` and the preview font embedded in `configurator.css`. Each icon costs ~0.5 KB of flash. `font_viewer.html` can still be used to browse every glyph in the font files.

The web server uses plain local HTTP without auth. Keep the panel on a trusted LAN.

The simulator has no web server (not supported on the host platform); set its text entities through Home Assistant.

### Alert map by hromada

A **Карта тривог** card draws the whole country, coloured per hromada: green
peaceful, yellow threat, red alert, grey for Crimea and Sevastopol (the feed has
no data for them). The home hromada carries a marker. A tap opens the same map
full page (1024x500, one raster pixel per screen pixel) with a legend and a close
button; tapping a hromada highlights it and shows its card — name, oblast, level
and how long the level has lasted. A tap outside Ukraine clears the card, the
next one closes the map.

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
`Screen Brightness` and `Screen Sleep Timeout` number entities (web page / HA) replace the old settings page. After the timeout the backlight dims to 3%; the touch that wakes the screen is swallowed so it does not press a card. The power button at the right of the bottom menu dims the screen immediately.

## 🚀 Build and Flash

`panel-s3.yaml` is the **public firmware**: it contains no secrets (no Wi-Fi password, no API key, no OTA password), so GitHub Actions can build it and publish it in releases.

| What | Where it lives |
|---|---|
| Wi-Fi network | on the device — set via the fallback AP **Controll Panel Fallback** (captive portal) or Improv over USB ([web.esphome.io](https://web.esphome.io)) |
| API encryption key | on the device — provisioned by Home Assistant when the panel is added |
| LAN OTA password | = the API key (base64, as shown in HA), applied at runtime |
| Firmware version | the git tag (`-s firmware_version v1.2.0`), `dev` for local builds |

Wi-Fi and the API key can only be provisioned during the first **15 minutes after power-up** (`provisioning:`); to change them later, power-cycle the panel.

**Builds from your computer** use `panel-local.yaml` (git-ignored; copy `panel-local.example.yaml`). It adds what the CLI needs: the API key from `secrets.yaml` (`api_key`) for logs and uploads, and the upload address.
```bash
esphome run panel-local.yaml --device OTA   # build + upload over Wi-Fi
esphome logs panel-local.yaml           # logs
esphome run simulator.yaml              # simulator (needs SDL2)
```

**A new panel:** flash `panel-s3.factory.bin` from a release (USB, [web.esphome.io](https://web.esphome.io)), connect to the **Controll Panel Fallback** Wi-Fi and enter your network (or use Improv in web.esphome.io), then add the device in Home Assistant — HA generates and provisions the API key. Enable *Allow the device to perform Home Assistant actions*.

#### OTA API (`POST /api/update`)

After this firmware is flashed once (USB/cable or the GitHub-release update), further updates can be uploaded over the LAN with a single HTTP request:

```bash
curl -u "admin:<API_KEY_BASE64>" \
  -H "Content-Type: application/octet-stream" \
  --data-binary @panel-s3.ota.bin \
  http://<panel-ip>/api/update
```

`<API_KEY_BASE64>` is the API encryption key as shown in Home Assistant (the same value used as the native ESPHome OTA password). The handler streams the raw binary body straight into the next OTA partition, checks the image, switches the boot partition, replies `{"ok":true,"message":"Firmware updated. Rebooting..."}` and reboots ~1.5 s later. `Content-Type` must be `application/octet-stream` (no multipart wrapper), and a `Content-Length` header is required. The endpoint is compiled only with a provisioned API key and speaks plain HTTP: use it only on a trusted LAN/VPN or behind a TLS reverse proxy, never expose the panel directly to the internet. Before this firmware is installed, use the USB cable, native ESPHome OTA (`esphome upload`) or the GitHub-release update entity in HA.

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
