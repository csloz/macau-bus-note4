// On-device settings UI: menu, Wi-Fi picker + password editor, stop code
// editor, and route picker, driven by the three NOTE4 keys.
#pragma once

#include "bus_api.h"  // BusView / Weather in the card snapshot
#include "bus_config.h"

// Starts the UI task. The UI paints to the shared display; while a page other
// than the card is open, BusUiActive() is true and the main loop must not
// paint. When the user exits back to the card, `on_exit` fires (from the UI
// task) so the app can repaint immediately.
void BusUiStart(BusConfig* config, void (*on_exit)());

// Programmatically open the settings menu (console `bus-ui` command); does
// nothing if the UI is already active.
void BusUiOpenMenu();

// Inject a synthetic key event (console `bus-key` command) for testing:
// key = 0 up, 1 down, 2 ok; long = press-and-hold instead of click.
void BusUiInjectKey(int key, bool long_press);

// Debug: render the LVGL blend-test screen (console `bus-lvgl-test`).
void BusUiTestScreen();

// Current UI page name + selection state, for headless test assertions.
void BusUiState(char* out, int out_len);

bool BusUiActive();

// ---------- LVGL bus card (review page ahead of the canvas-card swap) ----------

// Everything one render of the LVGL bus card needs. The main task fills
// this after each fetch and pushes it to the UI task through the event
// queue by value — the UI never reads main-task state directly, so there
// is no shared-state tearing.
struct BusCardSnapshot {
    BusView view;         // live arrival data for the configured route/stop
    Weather wx;           // weather block (wx.valid gates it)
    char stop[8];         // configured stop code (header)
    char also[96];        // other routes at the stop (footer "ALSO:" line)
    char updated[16];     // header clock (NowString output)
    char status[40];      // footer status line (g_status)
    char ip[24];          // status strip: Wi-Fi IP or empty = "NO WIFI"
    int rssi;             // status strip: dBm, 0 = unknown
    char batt[16];        // status strip: "95% FULL" / "95% CHG" / "95%"
    char clock[24];       // status strip: "THU 17 DEC" (date only, no time)
};

// Hand the UI task fresh card data. If the LVGL card page is on screen it
// rebuilds + flushes; otherwise the snapshot is kept for when it shows.
void BusUiPushCard(const BusCardSnapshot& snap);

// Switch the display between the canvas bus card (on=false, the production
// default) and the LVGL card page (on=true, a review hatch until the LVGL
// card replaces the canvas one). Must be called with the UI task running.
void BusUiCardMode(bool on);

// True while the LVGL card review mode is active (main loop: feed the card
// via BusUiPushCard instead of painting the canvas card).
bool BusUiCardLvgl();
