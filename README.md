# NOTE4 Bus Display (note4-bus)

Quote/0-style live bus arrival card for a **configurable DSAT stop + route** on
a ZECTRIX NOTE4 4.2" 400x300 black-and-white e-paper dev board (ESP32-S3 N16R8).

The device connects to Wi-Fi, fetches live bus positions from the DSAT API
(bis.dsat.gov.mo) plus Cotai weather from Open-Meteo every **5 minutes**, and
repaints the e-paper screen.

![ZECTRIX NOTE4 next to the Quote/0 showing matching 51A @ T394 output](docs/zectrix-and-quote0.jpeg)

*The NOTE4 (top) and the Quote/0 (bottom) side by side — same stop, same data,
matching layout. Photo taken minutes apart (17:10 vs 17:11).*

## Screen layout (mirrors the Quote/0 image output)

- Black header bar: hero route (large), stop code, clock (SNTP, UTC+8)
- Hero ETA in minutes (very large), unit MIN; sub-line "N stops - X km"
- Weather block top-right: temperature, condition, RH (Open-Meteo, Cotai)
- Divider, then footer: "NEXT n STOPS - X KM - nM" (following bus) and
  "ALSO: <other routes at the stop>" (from the embedded stop database)
- If the configured route does not serve the stop, the firmware probes the
  stop's other routes and displays the first live one.

## On-device settings (three keys: UP / DOWN / OK)

Hold **OK** on the normal card to open the settings menu (UP/DOWN to pick,
OK to open, hold OK to back out one level):

![All settings pages: menu, update speed, stop form, stop list, route list, wifi, password keyboard](docs/screenshots/settings-ui-all.png)

- **WIFI SETUP** — scans and lists networks by signal strength; each row
  shows a 4-bar signal glyph on the right (Chinese and long SSIDs render in
  full via the embedded 12px CJK font). The password is typed on an
  on-screen keyboard (qwerty + abc/ABC/symbol pages) with a live input
  field above the keys: UP/DOWN move the highlighted key, OK presses it,
  hold OK submits. OK and CANCEL sit on the keyboard nav row (SPC / OK /
  CAN); CANCEL returns to the network list at any point.
- **BUS STOP** — a form with two bordered field cards (caption + current
  value + dropdown caret) plus OK/CANCEL pill buttons:
  - **STOP** opens a scrollable list of all 451 stops, sorted by code, with
    an `n/total` position counter in the header. Each 16px row shows the
    code, English name and Chinese name on one line (e.g.
    `T394  AV. NOVA / VENETIAN  新城大馬路／威尼斯人`); the current stop is
    preselected and `<BACK>` is the first row.
  - **ROUTE** lists every route serving the chosen stop (queried from DSAT),
    with `AT <stop>` in the header; `<BACK>` returns without changing.
  - Pick STOP → ROUTE → **OK** saves and reboots; **CANCEL** backs out with
    nothing saved. The bilingual stop name is shown on the form as you go.
- **FLIP DISPLAY** — toggles 180° panel rotation (UP/DOWN swap to match).
- **CARD** — picks the arrivals-card renderer: **LVGL** (the modern gray
  4-level card, the default) or **CANVAS** (the fast 1-bit path). The choice
  is saved and used on the next boot.
- **UPDATE SPEED** — sets how often the board re-fetches arrivals and
  repaints the card: 1, 2, 5, 10, 15 or 30 minutes. Saved to NVS and applied
  immediately — the next scheduled refresh uses the new interval.
- **REBOOT** — two-step restart: OK once arms it (the row shows
  "OK=REBOOT?"), OK again restarts the board; any other key disarms.
- **EXIT** — back to the arrivals card (repaints immediately).

### The settings UI runs on LVGL 9

Since v2.11.0 the interactive screens (menu, wifi list, password keyboard,
stop form, stop list, route list, update speed, messages) are **LVGL 9.6
screens built from styled widgets** — they replaced the hand-rolled canvas
painting of earlier versions.

The arrivals card now has **two renderers**, chosen from the **CARD** menu
item and persisted across boots:

- **LVGL card** (the default) — the same information architecture drawn with
  the LVGL UI kit and Noto fonts in **gray4** (4-level grayscale): the large
  hero/route fonts are anti-aliased for smooth curves while the 12/16/24 px
  text stays crisp. A full repaint takes ~2 s.
- **Canvas card** — the original fast 1-bit path, kept for the quickest
  repaints.

Long-press OK on the LVGL card flips to the canvas card as a quick
side-by-side comparison; the **CARD** menu item is the persistent switch (and
what the next boot uses). Each card carries a small, unobtrusive renderer
badge ("LVGL" / "CANVAS") in its lower-right corner so you can always tell
which one is on screen.

<img src="docs/screenshots/lvgl_card.png" width="380"> <img src="docs/screenshots/canvas_card.png" width="380">

*The two arrivals-card renderers — LVGL gray4 (left) and canvas 1-bit
(right) — each carrying its small renderer badge in the lower-right corner.*

- **Direct 1bpp rendering**: LVGL renders natively into the SSD1683 panel
  format (`LV_COLOR_FORMAT_I1`, full-screen render mode, stride 50 B/row =
  panel layout 1:1). A flush pushes one full e-paper refresh (~1.25 s);
  an OTP refresh every 12 flushes clears residual ghosting. The 180° flip
  is applied at the display boundary, so widgets never rotate themselves.
- **One UI task** owns every widget mutation and `lv_timer_handler()`;
  the main loop and the USB console post key events to a queue (LVGL is
  not thread-safe — this keeps painting collision-free).
- **New fonts**: `font_ui12/16/24` are generated from **Noto Sans SC**
  (variable font at weight 400, rasterized by `tools/gen_lvgl_font.py`) —
  a clean modern sans for headers, labels, values and keys, replacing the
  old bitmap-scaled pixel fonts. Chinese stop names keep the compact 12px
  u8g2-subset font; UI symbols (· • › ← ▼) ship with the ASCII set.
- **Modern monochrome design language**: white pages, light header with a
  2px rule and right-aligned context, inset hairline separators, bordered
  field cards with dropdown carets, pill buttons, full-width black
  selection bars with white text, toast-style message cards.

Individual pages (actual framebuffer captures from the device):

<img src="docs/screenshots/menu.png" width="380"> <img src="docs/screenshots/form.png" width="380">

<img src="docs/screenshots/stoplist.png" width="380"> <img src="docs/screenshots/route.png" width="380">

<img src="docs/screenshots/wifi.png" width="380"> <img src="docs/screenshots/pass.png" width="380">

Saved settings survive in NVS. The USB console commands still work.

## Configure (over USB serial)

```
bus-set stop T394        # any DSAT stop code (all 451 stops embedded)
bus-set route 51A        # hero route for the header/hero ETA
bus-set ssid <ssid>      # multi-word SSIDs: quote them
bus-set pass <password>
bus-set flip on|off      # 180deg rotation + UP/DOWN swap
bus-set fast on|off      # fast e-paper waveform: UI paints 3x snappier
bus-save
bus-reboot
```

Other console commands: `bus-show`, `bus-now` (refresh immediately),
`bus-reboot`. Everything is stored in NVS. Current setup: **T394
(新城大馬路／威尼斯人), route 51A**.

## Web portal

Once the board is on Wi-Fi, a settings portal is served at
`http://<board-ip>/` (the IP is shown in the top status strip of the card).
It shows IP, time, battery state and current settings, and lets you change
stop, route, Wi-Fi, flip, update interval and fast-refresh from any browser.
Saving reboots the board to apply. `GET /status` returns the same data as JSON.

### Firmware updates (OTA)

`http://<board-ip>/firmware` lists the GitHub releases with their notes;
pick one and the board downloads `note4_bus.bin` from the release assets,
flashes the inactive OTA slot and reboots into it (~1 min, don't power off).
When a release newer than the running firmware exists, the settings page
shows an update banner. Releases are published automatically by CI when a
`v*` tag is pushed. Updating from the web requires the board to be online;
a failed update leaves the old firmware running.

### Fast refresh mode

`bus-set fast on` drives the SSD2683 with a custom external waveform instead
of the factory OTP waveform: full paints drop from ~1.25 s to ~0.36 s and UI
scroll bands from ~1 s to ~0.45 s, at the cost of some residual ghosting.
The scheduled background refresh (interval set by **UPDATE SPEED**) always
uses the slow OTP waveform, which flashes every pixel and clears the
accumulated ghosting.

## Build

Requires ESP-IDF 6.1 (installed at `~/.espressif/frameworks/espressif-idf-v6.1.0`).
NOTE: the system python3 is 3.14; IDF's venv is pinned to 3.12 — always
source `idf-env.sh` (it exports `IDF_PYTHON_ENV_PATH` for you).

```bash
source idf-env.sh
idf.py -p /dev/ttyACM0 build flash monitor
```

`main/bus_stops_data.h` is generated from the macau-bus repo's
`data/stops.json` (all 451 DSAT stops with coordinates + route lists).

## Behavior

- Boot: splash -> Wi-Fi connect -> SNTP (CST-8, ntp.aliyun.com first) -> first
  fetch+paint.
- Update cycle: 2 HTTPS GETs to DSAT (hero route, both directions) + 1 to
  Open-Meteo, cJSON parse, direction chosen where the stop appears earliest
  (same rule as the macau-bus host pipeline), nearest + next bus counted per
  bus (not per station). ETA = straight-line km / flat 25 km/h — identical
  math to the Quote/0 display, so both devices agree at the same instant.
- Wi-Fi down: retries every 30 s, screen keeps last data with status footer.
- Wi-Fi config missing: shows on-screen instructions and waits for NVS save.

## Layout / project map

- `main/bus_main.cc`      — app flow, Quote/0-style card rendering, update loop
- `main/bus_ui.cc/.h`     — LVGL 9 settings UI: 8 screens (menu, wifi list,
  password keyboard, stop form, stop list, route list, update speed,
  messages), the LVGL
  gray4 arrivals card, and the key-event queue
- `main/bus_api.cc/.h`    — DSAT HTTP + cJSON parsing, ETA math, weather
- `main/bus_config.cc/.h` — NVS config (ssid/pass/stop/route) + console commands
- `main/bus_wifi.cc/.h`   — Wi-Fi STA bring-up
- `main/bus_stops_data.h` — generated stop database: all 451 DSAT stops with
  English + Chinese names (do not edit by hand)
- `main/font_asc16/32/48.c`, `main/font_cjk12.c` — generated fonts: pixel-family
  ASCII (zectrix 8x16 art at 1x/2x/3x) + u8g2-format WenQuanYi 12px CJK subset
- `main/font_ui12/16/24.c`, `main/lvgl_fonts.h` — generated Noto Sans SC UI
  fonts (weight 400) + symbols · • › ← ▼; full-line-box metric contract
- `tools/gen_lvgl_font.py` — regenerates all LVGL fonts (pixel art, u8g2 blob,
  TTF via Pillow) with round-trip + coverage validation
- `main/u8g2_font.cc/.h`, `main/u8g2_font_macau.c/.h` — compact u8g2-format
  WenQuanYi 12px CJK font (15 KB) + decoder; canvas-path Chinese text
- `components/epd_lvgl`   — LVGL↔SSD1683 glue: I1 FULL-render framebuffer for
  the settings UI plus an L8/gray4 path (quantize + pack) for the card, with
  flip rotation and OTP ghost-net in flush_cb
- `components/zectrix_epd`— SSD2683 e-paper driver (ZECTRIX, MIT)
- `components/hearth_gfx` — 400x300 1bpp canvas + ASCII font (from Hearth)
- `docs/screenshots/`     — framebuffer captures: both arrivals cards (LVGL
  gray4 + canvas 1-bit) and the settings UI screens
- `tools/gen_stop_assets.py` — regenerates the font subset + stop database
  from `~/macau-bus/data/stops.json` (needs bdfconv from the u8g2 repo and
  `wenquanyi_9pt.bdf`; see the script header)
- `partitions.csv`, `sdkconfig.defaults` — 16MB flash, octal PSRAM, USB console

## Firmware backup

Original factory firmware backed up before first flash:
`../../firmware-backup/firmware_backup_16MB.bin` (SHA256
`05c6fee12192b14cfc2f10489fb4c83c32b6c8890d90175c271a56780093cc4c`).
Restore with: `esptool --port /dev/ttyACM0 write-flash 0x0 <file>`.
