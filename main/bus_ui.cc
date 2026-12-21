// On-device settings UI for the NOTE4 bus board — LVGL 9 screens.
//
// Pages: card (main loop) -> menu -> wifi list -> password keyboard,
// and stop form (STOP + ROUTE dropdown fields, OK/CANCEL buttons).
// Every page is an LVGL screen of row buttons; selection is managed here
// (UP/DOWN/OK from the key queue) and painted by LVGL in I1 (1bpp). The
// epd_lvgl glue pushes a full-screen refresh on every flush (fast waveform
// plus a periodic OTP safety net — see components/epd_lvgl).
//
// Text: font_ui12/16/24 (Noto Sans SC weight 400, rendered from TTF by
// tools/gen_lvgl_font.py) for the chrome — titles, menu rows and values,
// list labels, keys, buttons; font_cjk12 (WenQuanYi 12px subset) for the
// dense stop list and anything that may contain CJK. Every font uses the
// full-line-box contract (base_line = 0, box_h == line_height, ofs_y = 0),
// so box_top == line_top and manual alignment is predictable.
//
// Look: modern 1-bit settings UI — white pages, light header with a title
// and a 2px rule, inset hairline separators, bordered cards for fields and
// buttons, and a full-width black selection bar with white text.
//
// Threading: LVGL is owned by the UI task. Console entry points
// (BusUiOpenMenu) post key events onto the queue instead of touching
// widgets directly.
#include "bus_ui.h"

#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"  // ESP_ERR_WIFI_STATE (scan retry in StartWifiList)
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "epd_lvgl.h"
#include "lvgl_fonts.h"

#include "bus_api.h"
#include "bus_buttons.h"
#include "bus_config.h"
#include "bus_display.h"
#include "bus_stops_data.h"
#include "bus_wifi.h"

namespace {

constexpr const char* kTag = "bus.ui";
constexpr int kW = 400;
constexpr int kH = 300;
constexpr int kHeaderH = 48;
constexpr int kMargin = 16;   // side padding for all content
constexpr int kRadius = 6;    // corner radius for cards / fields / buttons

// List geometry (scaled for the 400x300 panel: roomy rows, not pixel font).
constexpr int kListY0 = kHeaderH + 2;
constexpr int kHintY = 282;
constexpr int kWifiRowH = 22;
constexpr int kWifiRowsVisible = 10;
constexpr int kStopRowH = 16;
constexpr int kStopRowsVisible = 14;
constexpr int kRouteRowH = 36;
constexpr int kRouteRowsVisible = 6;
constexpr int kRouteY0 = 52;
constexpr int kMenuRowH = 32;  // 7 rows fit above the hint at kHintY=282
constexpr int kMenuY0 = 52;

// ---------- keyboard cell model (unchanged from the canvas UI) ----------
constexpr int kKbCols = 10;
constexpr int kKbRows = 4;          // 3 char rows + nav row
constexpr int kKbCellW = 38;        // pitch (cells are 2px narrower)
constexpr int kKbCellH = 36;
constexpr int kKbPitchY = 40;
constexpr int kKbX0 = (kW - kKbCols * kKbCellW + 2) / 2;  // 11
constexpr int kKbY0 = 114;

constexpr uint8_t kActChar = 0;
constexpr uint8_t kActMode = 1;
constexpr uint8_t kActDel = 2;
constexpr uint8_t kActSpace = 3;
constexpr uint8_t kActOk = 4;
constexpr uint8_t kActCancel = 5;
constexpr uint8_t kActNone = 6;

struct KbCell {
    const char* label;
    char ch;
    uint8_t action;
};

constexpr KbCell None() { return {"", 0, kActNone}; }
constexpr KbCell Key(const char* label, char ch) { return {label, ch, kActChar}; }
constexpr KbCell Mode(const char* label) { return {label, 0, kActMode}; }
constexpr KbCell Del() { return {"DEL", 0, kActDel}; }
constexpr KbCell Act(uint8_t action, const char* label) { return {label, 0, action}; }

enum KbMode { KB_LOWER = 0, KB_UPPER, KB_SYM1, KB_SYM2, KB_MODE_COUNT };

constexpr KbCell kLowerRows[3][kKbCols] = {
    {Key("q", 'q'), Key("w", 'w'), Key("e", 'e'), Key("r", 'r'), Key("t", 't'),
     Key("y", 'y'), Key("u", 'u'), Key("i", 'i'), Key("o", 'o'), Key("p", 'p')},
    {Key("a", 'a'), Key("s", 's'), Key("d", 'd'), Key("f", 'f'), Key("g", 'g'),
     Key("h", 'h'), Key("j", 'j'), Key("k", 'k'), Key("l", 'l'), None()},
    {Mode("ABC"), Key("z", 'z'), Key("x", 'x'), Key("c", 'c'), Key("v", 'v'),
     Key("b", 'b'), Key("n", 'n'), Key("m", 'm'), Del(), None()},
};
constexpr KbCell kUpperRows[3][kKbCols] = {
    {Key("Q", 'Q'), Key("W", 'W'), Key("E", 'E'), Key("R", 'R'), Key("T", 'T'),
     Key("Y", 'Y'), Key("U", 'U'), Key("I", 'I'), Key("O", 'O'), Key("P", 'P')},
    {Key("A", 'A'), Key("S", 'S'), Key("D", 'D'), Key("F", 'F'), Key("G", 'G'),
     Key("H", 'H'), Key("J", 'J'), Key("K", 'K'), Key("L", 'L'), None()},
    {Mode("abc"), Key("Z", 'Z'), Key("X", 'X'), Key("C", 'C'), Key("V", 'V'),
     Key("B", 'B'), Key("N", 'N'), Key("M", 'M'), Del(), None()},
};
constexpr KbCell kSym1Rows[3][kKbCols] = {
    {Key("1", '1'), Key("2", '2'), Key("3", '3'), Key("4", '4'), Key("5", '5'),
     Key("6", '6'), Key("7", '7'), Key("8", '8'), Key("9", '9'), Key("0", '0')},
    {Key("!", '!'), Key("@", '@'), Key("#", '#'), Key("$", '$'), Key("%", '%'),
     Key("^", '^'), Key("&", '&'), Key("*", '*'), Key("(", '('), Key(")", ')')},
    {Mode("S2"), Key("+", '+'), Key("-", '-'), Key("_", '_'), Key(":", ':'),
     Key(";", ';'), Key(".", ','), Key("/", '/'), Del(), None()},
};
constexpr KbCell kSym2Rows[3][kKbCols] = {
    {Key("=", '='), Key("<", '<'), Key(">", '>'), Key("[", '['), Key("]", ']'),
     Key("{", '{'), Key("}", '}'), None(), None(), None()},
    {Key("\\", '\\'), Key("|", '|'), Key("`", '`'), Key("~", '~'), Key("'", '\''),
     Key("\"", '"'), None(), None(), None(), None()},
    {Mode("abc"), None(), None(), None(), None(), None(), None(), None(),
     Del(), None()},
};

// Nav row: [SPC x4] [OK x2] [CAN x2] centered, fillers at the edges.
constexpr KbCell kNavRow[kKbCols] = {
    None(), Act(kActSpace, "SPC"), Act(kActSpace, "SPC"), Act(kActSpace, "SPC"),
    Act(kActSpace, "SPC"), Act(kActOk, "OK"), Act(kActOk, "OK"),
    Act(kActCancel, "CAN"), Act(kActCancel, "CAN"), None(),
};

// ---------- page + state (unchanged surface; BusUiState reads these) ----------

enum class Page {
    Card,        // normal display (owned by the main loop)
    Menu,
    WifiList,
    PassEdit,    // on-screen keyboard
    StopForm,    // STOP + ROUTE dropdown fields with OK / CANCEL buttons
    StopList,    // dropdown: all stops
    RouteList,   // dropdown: routes at the chosen stop
    UpdateList,  // update-speed selector (refresh interval in minutes)
    Message,     // transient status text, then returns to g_msg_back
    BusCard,     // LVGL render of the bus card (review page ahead of swap)
};

Page g_page = Page::Card;
Page g_msg_back = Page::Menu;
TickType_t g_msg_until = 0;
char g_msg[64] = {};

BusConfig* g_config = nullptr;
void (*g_on_exit)() = nullptr;

// Menu
int g_menu_sel = 0;
bool g_reboot_armed = false;  // REBOOT item: first OK arms, second OK confirms
constexpr const char* kMenuItems[] = {"WIFI SETUP", "BUS STOP",
                                      "FLIP DISPLAY", "CARD", "UPDATE SPEED",
                                      "REBOOT", "EXIT"};
constexpr int kMenuCount = 7;
constexpr int kMenuFlip = 2;
constexpr int kMenuCard = 3;
constexpr int kMenuUpdate = 4;
constexpr int kMenuReboot = 5;

// Wifi list
BusWifiAp g_aps[15];
int g_ap_count = 0;
int g_wifi_sel = 0;
char g_chosen_ssid[33] = {};

// Stop form: item order = STOP field, ROUTE field, OK, CANCEL.
int g_form_sel = 0;
constexpr int kFormItemStop = 0;
constexpr int kFormItemRoute = 1;
constexpr int kFormItemOk = 2;
constexpr int kFormItemCancel = 3;
constexpr int kFormItemCount = 4;
char g_form_route[8] = {};  // route chosen in the dropdown, shown in the field

// Stop list (dropdown over all stops, sorted by code).
int g_stop_order[512];
int g_stop_count = 0;
int g_stop_sel = 0;   // 0 = <BACK>, 1.. = g_stop_order[sel-1]

// Route list (dropdown over routes at the chosen stop).
char g_routes[12][8];
int g_route_count = 0;
int g_route_sel = 0;  // 0 = <BACK>, 1.. = g_routes[sel-1]

// Keyboard state
KbMode g_kb_mode = KB_LOWER;
int g_kb_sel = 0;        // linear index over selectable cells (row-major)
char g_kb_text[65] = {};
int g_kb_len = 0;

bool g_active = false;
bool g_open_pending = false;  // BusUiOpenMenu queued an open event
QueueHandle_t g_events = nullptr;

// ---------- LVGL bus card (review page ahead of the canvas-card swap) ----------

// Event queue payload: key events (buttons + console), card data pushed by
// the main task, and card-mode switches. Card events carry the snapshot by
// value — the UI task never reads main-task state directly (no tearing).
enum UiEventKind : uint8_t { kEvKey = 0, kEvCard = 1, kEvCardMode = 2 };

struct BusUiEvent {
    uint8_t kind;
    uint8_t mode_on;      // kEvCardMode: 1 = LVGL card, 0 = canvas card
    BusKeyEvent key;      // kEvKey
    BusCardSnapshot card; // kEvCard
};

BusCardSnapshot g_card_snap = {};
bool g_card_lvgl = false;  // main loop: push card data instead of canvas paint

// ---------- LVGL widget caches (valid while their page is on screen) ----------

lv_obj_t* g_scr = nullptr;

// Menu rows
lv_obj_t* g_menu_rows[kMenuCount] = {};
lv_obj_t* g_menu_labels[kMenuCount] = {};
lv_obj_t* g_menu_values[kMenuCount] = {};
// Wifi rows (signal strength drawn as 4 bars per row)
lv_obj_t* g_wifi_rows[kWifiRowsVisible] = {};
lv_obj_t* g_wifi_ssids[kWifiRowsVisible] = {};
lv_obj_t* g_wifi_bars[kWifiRowsVisible][4] = {};
// Keyboard cells
lv_obj_t* g_kb_cells[kKbRows * kKbCols] = {};
lv_obj_t* g_kb_labels[kKbRows * kKbCols] = {};
lv_obj_t* g_kb_field = nullptr;  // bordered box around the typed text
lv_obj_t* g_kb_typed = nullptr;
// Stop form
lv_obj_t* g_form_stop_btn = nullptr;
lv_obj_t* g_form_stop_cap = nullptr;
lv_obj_t* g_form_stop_lbl = nullptr;
lv_obj_t* g_form_stop_caret = nullptr;
lv_obj_t* g_form_route_btn = nullptr;
lv_obj_t* g_form_route_cap = nullptr;
lv_obj_t* g_form_route_lbl = nullptr;
lv_obj_t* g_form_route_caret = nullptr;
lv_obj_t* g_form_ok_btn = nullptr;
lv_obj_t* g_form_ok_lbl = nullptr;
lv_obj_t* g_form_cancel_btn = nullptr;
lv_obj_t* g_form_cancel_lbl = nullptr;
lv_obj_t* g_form_name = nullptr;
// Stop list rows
lv_obj_t* g_stop_pos = nullptr;  // header-right "n/total" position
lv_obj_t* g_stop_rows[kStopRowsVisible] = {};
lv_obj_t* g_stop_codes[kStopRowsVisible] = {};
lv_obj_t* g_stop_ens[kStopRowsVisible] = {};
lv_obj_t* g_stop_cns[kStopRowsVisible] = {};
// Route list rows
lv_obj_t* g_route_rows[kRouteRowsVisible] = {};
lv_obj_t* g_route_labels[kRouteRowsVisible] = {};

// Update-speed selector (refresh interval options)
constexpr const char* kUpdateOptions[] = {"1 MIN",  "2 MIN",  "5 MIN",
                                          "10 MIN", "15 MIN", "30 MIN"};
constexpr int kUpdateOptionVals[] = {1, 2, 5, 10, 15, 30};
constexpr int kUpdateOptionCount = 6;
int g_update_sel = 0;  // index into kUpdateOptions
lv_obj_t* g_update_rows[kUpdateOptionCount] = {};
lv_obj_t* g_update_labels[kUpdateOptionCount] = {};

// ---------- LVGL helpers ----------

// Selection look: selected = black fill with white text; border_w is the
// outline width kept in both states (0 = bare rows, 1 = keyboard cells,
// 2 = field/button cards). Every text label that flips with the selection
// is passed in `labels`.
void SetSel(lv_obj_t* btn, bool sel, int border_w,
            std::initializer_list<lv_obj_t*> labels) {
    lv_obj_set_style_bg_color(btn,
                              sel ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, border_w, 0);
    lv_obj_set_style_border_color(btn, lv_color_black(), 0);
    const lv_color_t fg = sel ? lv_color_white() : lv_color_black();
    for (lv_obj_t* lbl : labels) {
        lv_obj_set_style_text_color(lbl, fg, 0);
    }
}

lv_obj_t* MakeScreen() {
    lv_obj_t* scr = lv_obj_create(NULL);
    lv_obj_set_size(scr, kW, kH);
    lv_obj_set_style_bg_color(scr, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(scr, 0, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    return scr;
}

void StyleBar(lv_obj_t* obj) {
    lv_obj_set_style_bg_color(obj, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t* MakeLabel(lv_obj_t* parent, const char* text, const lv_font_t* font) {
    lv_obj_t* lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, lv_color_black(), 0);
    return lbl;
}

// Light header: title top-left over a 2px rule at the bottom edge (the
// screen is already white — no bar needed).
lv_obj_t* MakeHeader(lv_obj_t* scr, const char* title) {
    lv_obj_t* lbl = MakeLabel(scr, title, &font_ui24);
    lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, kMargin, 7);
    lv_obj_t* rule = lv_obj_create(scr);
    lv_obj_set_size(rule, kW, 2);
    lv_obj_set_pos(rule, 0, kHeaderH - 2);
    StyleBar(rule);
    return rule;
}

// Optional right-aligned header slot (position counter, "AT <stop>", ...).
lv_obj_t* MakeHeaderRight(lv_obj_t* scr, const char* text) {
    lv_obj_t* lbl = MakeLabel(scr, text, &font_ui16);
    lv_obj_align(lbl, LV_ALIGN_TOP_RIGHT, -kMargin, 13);
    return lbl;
}

lv_obj_t* MakeHint(lv_obj_t* scr, const char* text) {
    lv_obj_t* lbl = MakeLabel(scr, text, &font_ui12);
    lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, kMargin, kHintY);
    return lbl;
}

// Inset hairline separator between list rows.
void MakeSep(lv_obj_t* scr, int y) {
    lv_obj_t* sep = lv_obj_create(scr);
    lv_obj_set_size(sep, kW - 2 * kMargin, 1);
    lv_obj_set_pos(sep, kMargin, y);
    StyleBar(sep);
}

// Bordered card (form fields, message toast): 2px black outline, rounded.
lv_obj_t* MakeBox(lv_obj_t* parent, int x, int y, int w, int h) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_set_size(box, w, h);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_style_bg_color(box, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, lv_color_black(), 0);
    lv_obj_set_style_border_width(box, 2, 0);
    lv_obj_set_style_radius(box, kRadius, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    return box;
}

lv_obj_t* MakeRow(lv_obj_t* parent, int x, int y, int w, int h) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_bg_color(btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    return btn;
}

// ---------- keyboard helpers (selection model unchanged) ----------

const KbCell* ModeRows(KbMode mode) {
    switch (mode) {
        case KB_LOWER: return &kLowerRows[0][0];
        case KB_UPPER: return &kUpperRows[0][0];
        case KB_SYM1: return &kSym1Rows[0][0];
        case KB_SYM2: return &kSym2Rows[0][0];
        default: return &kLowerRows[0][0];
    }
}

const KbCell* CellAt(int row, int col) {
    if (row < 3) {
        return &ModeRows(g_kb_mode)[row * kKbCols + col];
    }
    return &kNavRow[col];
}

bool CellSelectable(const KbCell* cell) {
    return cell->action != kActNone;
}

int SelectableCount() {
    int n = 0;
    for (int r = 0; r < kKbRows; r++) {
        for (int c = 0; c < kKbCols; c++) {
            if (CellSelectable(CellAt(r, c))) {
                n++;
            }
        }
    }
    return n;
}

void SelToCell(int sel, int* row, int* col) {
    int n = 0;
    for (int r = 0; r < kKbRows; r++) {
        for (int c = 0; c < kKbCols; c++) {
            if (CellSelectable(CellAt(r, c))) {
                if (n == sel) {
                    *row = r;
                    *col = c;
                    return;
                }
                n++;
            }
        }
    }
    *row = 0;
    *col = 0;
}

void CycleMode() {
    g_kb_mode = static_cast<KbMode>((g_kb_mode + 1) % KB_MODE_COUNT);
    // Park the cursor on the mode key (row 2, col 0) of the new layout.
    int n = 0;
    for (int r = 0; r < kKbRows; r++) {
        for (int c = 0; c < kKbCols; c++) {
            if (!CellSelectable(CellAt(r, c))) continue;
            if (r == 2 && c == 0) {
                g_kb_sel = n;
            }
            n++;
        }
    }
}

// ---------- page builders + updaters ----------

void ShowPage(Page page);

void BuildMenu() {
    g_reboot_armed = false;  // fresh menu: REBOOT never starts armed
    g_scr = MakeScreen();
    MakeHeader(g_scr, "SETTINGS");
    for (int i = 0; i < kMenuCount; i++) {
        g_menu_rows[i] = MakeRow(g_scr, 0, kMenuY0 + i * kMenuRowH, kW,
                                 kMenuRowH);
        g_menu_labels[i] = MakeLabel(g_menu_rows[i], kMenuItems[i], &font_ui24);
        lv_obj_align(g_menu_labels[i], LV_ALIGN_LEFT_MID, kMargin, 0);
        g_menu_values[i] = MakeLabel(g_menu_rows[i], "", &font_ui16);
        lv_obj_align(g_menu_values[i], LV_ALIGN_RIGHT_MID, -kMargin, 0);
    }
    for (int i = 0; i < kMenuCount - 1; i++) {
        MakeSep(g_scr, kMenuY0 + (i + 1) * kMenuRowH - 1);
    }
    MakeHint(g_scr, "OK=open  HOLD OK=exit");
}

void UpdateMenu() {
    char val[40];
    for (int i = 0; i < kMenuCount; i++) {
        const char* v = "";
        if (i == 0) {
            std::snprintf(val, sizeof(val), "%.28s", g_config->ssid);
            v = val;
        } else if (i == 1) {
            std::snprintf(val, sizeof(val), "%s %s", g_config->stop,
                          g_config->route);
            v = val;
        } else if (i == kMenuFlip) {
            v = BusDisplayGetFlip() ? "ON" : "OFF";
        } else if (i == kMenuCard) {
            v = g_config->card_lvgl ? "LVGL" : "CANVAS";
        } else if (i == kMenuUpdate) {
            std::snprintf(val, sizeof(val), "%d MIN", g_config->update_min);
            v = val;
        } else if (i == kMenuReboot) {
            v = g_reboot_armed ? "OK=REBOOT?" : "";
        }
        lv_label_set_text(g_menu_values[i], v);
        SetSel(g_menu_rows[i], i == g_menu_sel, 0,
               {g_menu_labels[i], g_menu_values[i]});
    }
}

void BuildWifiScanning() {
    g_scr = MakeScreen();
    MakeHeader(g_scr, "WIFI SETUP");
    lv_obj_t* lbl = MakeLabel(g_scr, "SCANNING...", &font_ui24);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
}

void BuildWifiList() {
    g_scr = MakeScreen();
    MakeHeader(g_scr, "WIFI SETUP");
    if (g_ap_count == 0) {
        lv_obj_t* lbl = MakeLabel(g_scr, "NO NETWORKS FOUND", &font_ui24);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
        MakeHint(g_scr, "HOLD OK=back");
        return;
    }
    for (int row = 0; row < kWifiRowsVisible; row++) {
        g_wifi_rows[row] = MakeRow(g_scr, 0, kListY0 + row * kWifiRowH, kW,
                                   kWifiRowH);
        g_wifi_ssids[row] = MakeLabel(g_wifi_rows[row], "", &font_cjk12);
        lv_label_set_long_mode(g_wifi_ssids[row], LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_width(g_wifi_ssids[row], 342);
        lv_obj_align(g_wifi_ssids[row], LV_ALIGN_LEFT_MID, kMargin, 0);
        // Signal strength: 4 bottom-aligned bars pinned right (row-relative).
        for (int b = 0; b < 4; b++) {
            lv_obj_t* bar = lv_obj_create(g_wifi_rows[row]);
            const int bh = 5 + b * 3;  // 5, 8, 11, 14
            lv_obj_set_size(bar, 3, bh);
            lv_obj_set_pos(bar, 366 + b * 5, 18 - bh);
            StyleBar(bar);
            g_wifi_bars[row][b] = bar;
        }
    }
    MakeHint(g_scr, "OK=select  HOLD OK=back");
}

void UpdateWifiList() {
    if (g_ap_count == 0) return;
    int first = 0;
    if (g_ap_count > kWifiRowsVisible) {
        first = g_wifi_sel - (kWifiRowsVisible - 1);
        if (first < 0) first = 0;
        if (first > g_ap_count - kWifiRowsVisible) {
            first = g_ap_count - kWifiRowsVisible;
        }
    }
    for (int row = 0; row < kWifiRowsVisible; row++) {
        const int idx = first + row;
        if (idx >= g_ap_count) {
            lv_obj_add_flag(g_wifi_rows[row], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(g_wifi_rows[row], LV_OBJ_FLAG_HIDDEN);
        const BusWifiAp& ap = g_aps[idx];
        lv_label_set_text(g_wifi_ssids[row], ap.ssid);
        const bool sel = idx == g_wifi_sel;
        const lv_color_t fg = sel ? lv_color_white() : lv_color_black();
        const int bars = ap.rssi >= -55 ? 4 : ap.rssi >= -65 ? 3
                        : ap.rssi >= -75 ? 2 : 1;
        for (int b = 0; b < 4; b++) {
            lv_obj_set_style_bg_color(g_wifi_bars[row][b], fg, 0);
            if (b < bars) {
                lv_obj_clear_flag(g_wifi_bars[row][b], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(g_wifi_bars[row][b], LV_OBJ_FLAG_HIDDEN);
            }
        }
        SetSel(g_wifi_rows[row], sel, 0, {g_wifi_ssids[row]});
    }
}

void BuildPassEdit() {
    g_scr = MakeScreen();
    MakeHeader(g_scr, "WIFI PASSWORD");
    char for_line[48];
    std::snprintf(for_line, sizeof(for_line), "FOR: %.30s", g_chosen_ssid);
    lv_obj_t* for_lbl = MakeLabel(g_scr, for_line, &font_cjk12);
    lv_obj_set_width(for_lbl, kW - 2 * kMargin);
    lv_label_set_long_mode(for_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(for_lbl, LV_ALIGN_TOP_LEFT, kMargin, 52);

    // Typed password in a bordered field above the keys (modern input look).
    g_kb_field = MakeBox(g_scr, kMargin, 70, kW - 2 * kMargin, 36);
    g_kb_typed = MakeLabel(g_kb_field, "", &font_ui24);
    lv_label_set_long_mode(g_kb_typed, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_width(g_kb_typed, kW - 2 * kMargin - 20);
    lv_obj_align(g_kb_typed, LV_ALIGN_LEFT_MID, 10, 0);

    for (int r = 0; r < kKbRows; r++) {
        for (int c = 0; c < kKbCols; c++) {
            const int i = r * kKbCols + c;
            g_kb_cells[i] = MakeRow(g_scr, kKbX0 + c * kKbCellW,
                                    kKbY0 + r * kKbPitchY, kKbCellW - 2,
                                    kKbCellH);
            lv_obj_set_style_radius(g_kb_cells[i], 4, 0);
            g_kb_labels[i] = MakeLabel(g_kb_cells[i], "", &font_ui24);
            lv_obj_align(g_kb_labels[i], LV_ALIGN_CENTER, 0, 0);
        }
    }
    MakeHint(g_scr, "UP/DOWN=move  OK=pick  HOLD OK=done");
}

void UpdatePassEdit() {
    int sr, sc;
    SelToCell(g_kb_sel, &sr, &sc);
    for (int r = 0; r < kKbRows; r++) {
        for (int c = 0; c < kKbCols; c++) {
            const int i = r * kKbCols + c;
            const KbCell* cell = CellAt(r, c);
            if (!CellSelectable(cell)) {
                lv_obj_add_flag(g_kb_cells[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            lv_obj_clear_flag(g_kb_cells[i], LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(g_kb_labels[i], cell->label);
            // Single characters render big; multi-char labels (DEL/SPC/CAN/
            // mode keys) stay small so they fit the 36px cell.
            const bool single = cell->label[0] != '\0' && cell->label[1] == '\0';
            lv_obj_set_style_text_font(g_kb_labels[i],
                                       single ? &font_ui24 : &font_ui12, 0);
            SetSel(g_kb_cells[i], r == sr && c == sc, 1, {g_kb_labels[i]});
        }
    }
    // Typed text: the tail that fits, with a cursor underscore.
    char line[32];
    const int show = 24;
    const int start = g_kb_len > show ? g_kb_len - show : 0;
    std::snprintf(line, sizeof(line), "%.*s_", g_kb_len - start,
                  g_kb_text + start);
    lv_label_set_text(g_kb_typed, line);
}

void BuildStopForm() {
    g_scr = MakeScreen();
    MakeHeader(g_scr, "BUS STOP");

    // STOP field card: small caption, big value, dropdown caret.
    g_form_stop_btn = MakeBox(g_scr, kMargin, 56, kW - 2 * kMargin, 60);
    g_form_stop_cap = MakeLabel(g_form_stop_btn, "STOP", &font_ui12);
    lv_obj_align(g_form_stop_cap, LV_ALIGN_TOP_LEFT, 12, 8);
    g_form_stop_lbl = MakeLabel(g_form_stop_btn, "", &font_ui24);
    lv_obj_set_width(g_form_stop_lbl, kW - 2 * kMargin - 60);
    lv_label_set_long_mode(g_form_stop_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(g_form_stop_lbl, LV_ALIGN_TOP_LEFT, 12, 26);
    g_form_stop_caret = MakeLabel(g_form_stop_btn, "\u25BC", &font_ui24);
    lv_obj_align(g_form_stop_caret, LV_ALIGN_TOP_RIGHT, -12, 14);

    // ROUTE field card.
    g_form_route_btn = MakeBox(g_scr, kMargin, 124, kW - 2 * kMargin, 60);
    g_form_route_cap = MakeLabel(g_form_route_btn, "ROUTE", &font_ui12);
    lv_obj_align(g_form_route_cap, LV_ALIGN_TOP_LEFT, 12, 8);
    g_form_route_lbl = MakeLabel(g_form_route_btn, "", &font_ui24);
    lv_obj_set_width(g_form_route_lbl, kW - 2 * kMargin - 60);
    lv_label_set_long_mode(g_form_route_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(g_form_route_lbl, LV_ALIGN_TOP_LEFT, 12, 26);
    g_form_route_caret = MakeLabel(g_form_route_btn, "\u25BC", &font_ui24);
    lv_obj_align(g_form_route_caret, LV_ALIGN_TOP_RIGHT, -12, 14);

    // Chinese + English name of the configured stop.
    g_form_name = MakeLabel(g_scr, "", &font_cjk12);
    lv_obj_set_width(g_form_name, kW - 2 * kMargin);
    lv_label_set_long_mode(g_form_name, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(g_form_name, LV_ALIGN_TOP_LEFT, kMargin, 192);

    // OK / CANCEL pill buttons, centered as a pair.
    g_form_ok_btn = MakeRow(g_scr, 92, 228, 100, 44);
    lv_obj_set_style_radius(g_form_ok_btn, kRadius, 0);
    g_form_ok_lbl = MakeLabel(g_form_ok_btn, "OK", &font_ui16);
    lv_obj_align(g_form_ok_lbl, LV_ALIGN_CENTER, 0, 0);
    g_form_cancel_btn = MakeRow(g_scr, 208, 228, 100, 44);
    lv_obj_set_style_radius(g_form_cancel_btn, kRadius, 0);
    g_form_cancel_lbl = MakeLabel(g_form_cancel_btn, "CANCEL", &font_ui16);
    lv_obj_align(g_form_cancel_lbl, LV_ALIGN_CENTER, 0, 0);
    MakeHint(g_scr, "UP/DOWN=field  OK=open/act");
}

void UpdateStopForm() {
    lv_label_set_text(g_form_stop_lbl,
                      g_config->stop[0] ? g_config->stop : "--");
    lv_label_set_text(g_form_route_lbl,
                      g_form_route[0] ? g_form_route : "--");
    SetSel(g_form_stop_btn, g_form_sel == kFormItemStop, 2,
           {g_form_stop_cap, g_form_stop_lbl, g_form_stop_caret});
    SetSel(g_form_route_btn, g_form_sel == kFormItemRoute, 2,
           {g_form_route_cap, g_form_route_lbl, g_form_route_caret});
    SetSel(g_form_ok_btn, g_form_sel == kFormItemOk, 2, {g_form_ok_lbl});
    SetSel(g_form_cancel_btn, g_form_sel == kFormItemCancel, 2,
           {g_form_cancel_lbl});
    // Chinese + English name of the chosen stop.
    char line[180] = "";
    for (int i = 0; i < g_stop_count; i++) {
        const auto& st = bus_stops::kStops[g_stop_order[i]];
        if (std::strcmp(st.code, g_config->stop) == 0) {
            std::snprintf(line, sizeof(line), "%s / %s", st.nameEn, st.nameCn);
            break;
        }
    }
    lv_label_set_text(g_form_name, line);
}

void BuildStopList() {
    g_scr = MakeScreen();
    MakeHeader(g_scr, "PICK STOP");
    g_stop_pos = MakeHeaderRight(g_scr, "");
    for (int row = 0; row < kStopRowsVisible; row++) {
        g_stop_rows[row] = MakeRow(g_scr, 0, kListY0 + row * kStopRowH, kW,
                                   kStopRowH);
        g_stop_codes[row] = MakeLabel(g_stop_rows[row], "", &font_cjk12);
        lv_obj_align(g_stop_codes[row], LV_ALIGN_LEFT_MID, 12, 0);
        g_stop_ens[row] = MakeLabel(g_stop_rows[row], "", &font_cjk12);
        lv_label_set_long_mode(g_stop_ens[row], LV_LABEL_LONG_MODE_DOTS);
        lv_obj_align(g_stop_ens[row], LV_ALIGN_LEFT_MID, 52, 0);
        g_stop_cns[row] = MakeLabel(g_stop_rows[row], "", &font_cjk12);
        lv_obj_align(g_stop_cns[row], LV_ALIGN_RIGHT_MID, -8, 0);
    }
    MakeHint(g_scr, "OK=pick  HOLD OK=back");
}

void UpdateStopList() {
    const int total = g_stop_count + 1;  // + <BACK>
    int first = 0;
    if (total > kStopRowsVisible) {
        first = g_stop_sel - (kStopRowsVisible - 1);
        if (first < 0) first = 0;
        if (first > total - kStopRowsVisible) first = total - kStopRowsVisible;
    }
    char pos[24];
    std::snprintf(pos, sizeof(pos), "%d/%d", g_stop_sel + 1, total);
    lv_label_set_text(g_stop_pos, pos);
    for (int row = 0; row < kStopRowsVisible; row++) {
        const int idx = first + row;
        if (idx >= total) {
            lv_obj_add_flag(g_stop_rows[row], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(g_stop_rows[row], LV_OBJ_FLAG_HIDDEN);
        const bool sel = idx == g_stop_sel;
        if (idx == 0) {
            lv_label_set_text(g_stop_codes[row], "<BACK>");
            lv_obj_add_flag(g_stop_ens[row], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(g_stop_cns[row], LV_OBJ_FLAG_HIDDEN);
        } else {
            const auto& st = bus_stops::kStops[g_stop_order[idx - 1]];
            lv_label_set_text(g_stop_codes[row], st.code);
            lv_obj_clear_flag(g_stop_ens[row], LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(g_stop_cns[row], LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(g_stop_ens[row], st.nameEn);
            lv_label_set_text(g_stop_cns[row], st.nameCn);
            // Right-pinned Chinese name; English fills what's left.
            lv_obj_update_layout(g_stop_cns[row]);
            const int cn_w = static_cast<int>(lv_obj_get_width(g_stop_cns[row]));
            const int cn_x = kW - 8 - cn_w;
            lv_obj_set_width(g_stop_ens[row],
                             cn_x > 52 + 8 ? cn_x - 8 - 52 : 0);
        }
        SetSel(g_stop_rows[row], sel, 0,
               {g_stop_codes[row], g_stop_ens[row], g_stop_cns[row]});
    }
}

void BuildRouteList() {
    g_scr = MakeScreen();
    char at[24];
    std::snprintf(at, sizeof(at), "AT %s", g_config->stop);
    MakeHeader(g_scr, "PICK ROUTE");
    MakeHeaderRight(g_scr, at);
    for (int row = 0; row < kRouteRowsVisible; row++) {
        g_route_rows[row] = MakeRow(g_scr, 0, kRouteY0 + row * kRouteRowH, kW,
                                    kRouteRowH);
        g_route_labels[row] = MakeLabel(g_route_rows[row], "", &font_ui24);
        lv_obj_align(g_route_labels[row], LV_ALIGN_LEFT_MID, 20, 0);
    }
    MakeHint(g_scr, "OK=pick  HOLD OK=back");
}

void UpdateRouteList() {
    const int total = g_route_count + 1;  // + <BACK>
    int first = 0;
    if (total > kRouteRowsVisible) {
        first = g_route_sel - (kRouteRowsVisible - 1);
        if (first < 0) first = 0;
        if (first > total - kRouteRowsVisible) {
            first = total - kRouteRowsVisible;
        }
    }
    for (int row = 0; row < kRouteRowsVisible; row++) {
        const int idx = first + row;
        if (idx >= total) {
            lv_obj_add_flag(g_route_rows[row], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(g_route_rows[row], LV_OBJ_FLAG_HIDDEN);
        if (idx == 0) {
            lv_label_set_text(g_route_labels[row], "<BACK>");
        } else {
            lv_label_set_text(g_route_labels[row], g_routes[idx - 1]);
        }
        SetSel(g_route_rows[row], idx == g_route_sel, 0,
               {g_route_labels[row]});
    }
}

void BuildUpdateList() {
    g_scr = MakeScreen();
    MakeHeader(g_scr, "UPDATE SPEED");
    for (int row = 0; row < kUpdateOptionCount; row++) {
        g_update_rows[row] =
            MakeRow(g_scr, 0, kRouteY0 + row * kRouteRowH, kW, kRouteRowH);
        g_update_labels[row] =
            MakeLabel(g_update_rows[row], kUpdateOptions[row], &font_ui24);
        lv_obj_align(g_update_labels[row], LV_ALIGN_LEFT_MID, 20, 0);
    }
    MakeHint(g_scr, "OK=choose  HOLD OK=back");
}

void UpdateUpdateList() {
    for (int row = 0; row < kUpdateOptionCount; row++) {
        SetSel(g_update_rows[row], row == g_update_sel, 0,
               {g_update_labels[row]});
    }
}

void StartUpdateList() {
    // Default the selection to the currently stored interval.
    g_update_sel = 2;  // 5 MIN
    for (int i = 0; i < kUpdateOptionCount; i++) {
        if (kUpdateOptionVals[i] == g_config->update_min) {
            g_update_sel = i;
            break;
        }
    }
    ShowPage(Page::UpdateList);
}

void BuildMessage() {
    g_scr = MakeScreen();
    // Toast-style card (no header): transient status text.
    lv_obj_t* card = MakeBox(g_scr, 40, 100, 320, 100);
    lv_obj_t* lbl = MakeLabel(card, g_msg, &font_ui16);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_width(lbl, 280);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
}

// ---------- LVGL bus card ----------
//
// Review page for the canvas-card swap: same information architecture as
// RenderCard (black header bar, dominant hero ETA, weather block, footer
// rules, status strip) drawn with the modern UI kit and Noto fonts. Data
// comes from g_card_snap, pushed by the main task after each fetch.
// Layout constants (content coords; the 1px screen border shifts every
// child +1/+1 in absolute frame coords — checks must add the offset):
// ui88 hero @ content y70 -> abs ink 93..159 for round digits (baseline
// ~158); ui24 unit @ content y133 -> baseline 158 (flat ink bottom 157).

void BuildCard() {
    g_scr = MakeScreen();
    lv_obj_t* scr = g_scr;
    // Panel frame, like the canvas card's final border Rect (the black
    // header bar covers the top edge, same as the canvas paint order).
    lv_obj_set_style_border_width(scr, 1, 0);
    lv_obj_set_style_border_color(scr, lv_color_black(), 0);

    const BusView& v = g_card_snap.view;

    // --- Header bar: solid black, white text (canvas geometry: 62px) ---
    lv_obj_t* bar = lv_obj_create(scr);
    lv_obj_set_size(bar, kW, 62);
    lv_obj_set_pos(bar, 0, 0);
    StyleBar(bar);
    lv_obj_t* route = MakeLabel(bar, v.route, &font_ui48);
    lv_obj_set_style_text_color(route, lv_color_white(), 0);
    lv_obj_align(route, LV_ALIGN_LEFT_MID, 14, 0);
    lv_obj_t* clock = MakeLabel(bar, g_card_snap.updated, &font_ui24);
    lv_obj_set_style_text_color(clock, lv_color_white(), 0);
    lv_obj_align(clock, LV_ALIGN_RIGHT_MID, -14, 0);
    lv_obj_update_layout(bar);
    lv_obj_t* stop = MakeLabel(bar, g_card_snap.stop, &font_ui16);
    lv_obj_set_style_text_color(stop, lv_color_white(), 0);
    lv_obj_align(stop, LV_ALIGN_LEFT_MID,
                 14 + static_cast<int>(lv_obj_get_width(route)) + 14, 0);

    // --- Hero ETA: same content rules as RenderCard ---
    char num[12] = "--";
    char unit[8] = "";
    char sub[64] = "no live data for this route";
    if (v.has_bus) {
        if (v.stops_away == 0) {
            std::snprintf(num, sizeof(num), "NOW");
            std::snprintf(sub, sizeof(sub), "bus at stop");
        } else if (v.eta_min >= 0) {
            std::snprintf(num, sizeof(num), "%d", v.eta_min);
            std::snprintf(unit, sizeof(unit), "MIN");
            if (v.km >= 0) {
                std::snprintf(sub, sizeof(sub), "%d stops - %.1f km",
                              v.stops_away, v.km);
            } else {
                std::snprintf(sub, sizeof(sub), "%d stops", v.stops_away);
            }
        } else {
            std::snprintf(num, sizeof(num), "%d", v.stops_away);
            std::snprintf(unit, sizeof(unit), "STOPS");
            if (v.km >= 0) {
                std::snprintf(sub, sizeof(sub), "%.1f km", v.km);
            } else {
                std::snprintf(sub, sizeof(sub), "ETA UNAVAILABLE");
            }
        }
    }
    lv_obj_t* hero = MakeLabel(scr, num, &font_ui88);
    lv_obj_set_pos(hero, 16, 70);
    if (unit[0]) {
        // Baseline-align the unit with the number: ui88's baseline sits at
        // abs y158 (content 70 + asc), ui24's ink runs +7..+24 in its box,
        // so content y=133 puts both baselines on the same row. Round
        // glyphs (0,3,5,6,8,9) overshoot ~2px below — typographically
        // correct, flat digits land pixel-exact.
        lv_obj_update_layout(hero);
        lv_obj_t* u = MakeLabel(scr, unit, &font_ui24);
        lv_obj_set_pos(u, 16 + static_cast<int>(lv_obj_get_width(hero)) + 10,
                       133);
    }
    lv_obj_t* subl = MakeLabel(scr, sub, &font_ui24);
    lv_obj_set_pos(subl, 16, 190);

    // --- Weather block (right of the hero area, canvas positions) ---
    if (g_card_snap.wx.valid) {
        char temp[16];
        std::snprintf(temp, sizeof(temp), "%dC", g_card_snap.wx.temp_c);
        lv_obj_t* t = MakeLabel(scr, temp, &font_ui48);
        lv_obj_align(t, LV_ALIGN_TOP_RIGHT, -16, 88);
        lv_obj_t* wt = MakeLabel(scr, g_card_snap.wx.text, &font_ui16);
        lv_obj_align(wt, LV_ALIGN_TOP_RIGHT, -16, 148);
        char rh[16];
        std::snprintf(rh, sizeof(rh), "RH %d%%", g_card_snap.wx.humidity);
        lv_obj_t* r = MakeLabel(scr, rh, &font_ui16);
        lv_obj_align(r, LV_ALIGN_TOP_RIGHT, -16, 168);
    }

    // Renderer badge: small gray mark, right side above the footer rule.
    lv_obj_t* badge = MakeLabel(scr, "LVGL", &font_ui12);
    lv_obj_set_style_text_color(badge, lv_color_hex(0x707070), 0);
    lv_obj_align(badge, LV_ALIGN_TOP_RIGHT, -16, 198);

    // --- Footer: 2px rule, NEXT line, ALSO + status (canvas geometry) ---
    lv_obj_t* rule = lv_obj_create(scr);
    lv_obj_set_size(rule, kW - 20, 2);
    lv_obj_set_pos(rule, 10, 226);
    StyleBar(rule);
    char nextline[64];
    if (v.has_next) {
        if (v.next_eta_min >= 0) {
            std::snprintf(nextline, sizeof(nextline),
                          "NEXT %d STOPS - %.1f KM - %dM",
                          v.next_stops_away, v.next_km, v.next_eta_min);
        } else if (v.next_km >= 0) {
            std::snprintf(nextline, sizeof(nextline),
                          "NEXT %d STOPS - %.1f KM", v.next_stops_away,
                          v.next_km);
        } else {
            std::snprintf(nextline, sizeof(nextline), "NEXT %d STOPS",
                          v.next_stops_away);
        }
    } else if (v.has_stop) {
        std::snprintf(nextline, sizeof(nextline), "NEXT: NO FOLLOWING BUS");
    } else {
        std::snprintf(nextline, sizeof(nextline), "STOP NOT ON ROUTE %s",
                      v.route);
    }
    lv_obj_t* next = MakeLabel(scr, nextline, &font_ui24);
    lv_label_set_long_mode(next, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(next, kW - 24);
    lv_obj_set_pos(next, 12, 230);

    // Footer text rows sit ~10px above the canvas positions: the canvas
    // DrawSmall y is bottom-anchored (ALSO ink ~266..275), while these
    // labels are top-anchored — y=262 puts the ink on the same rows and
    // keeps a clean 6px gap to the strip rule at y281.
    lv_obj_t* stat = MakeLabel(scr, g_card_snap.status, &font_ui12);
    lv_obj_align(stat, LV_ALIGN_TOP_RIGHT, -12, 262);
    // Trim ALSO so it can never collide with the status text (canvas rule).
    lv_obj_update_layout(stat);
    const int sx = kW - 12 - static_cast<int>(lv_obj_get_width(stat));
    char alson[104];  // "ALSO: " + 96 + NUL
    std::snprintf(alson, sizeof(alson), "ALSO: %s", g_card_snap.also);
    lv_obj_t* also = MakeLabel(scr, alson, &font_ui12);
    lv_label_set_long_mode(also, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(also, sx - 24 > 0 ? sx - 24 : 0);
    lv_obj_set_pos(also, 12, 262);

    // --- Status strip: rule + IP/signal, battery, date/time (canvas) ---
    lv_obj_t* strip = lv_obj_create(scr);
    lv_obj_set_size(strip, kW - 12, 1);
    lv_obj_set_pos(strip, 6, 280);
    StyleBar(strip);
    char left[48];
    std::snprintf(left, sizeof(left), "%s",
                  g_card_snap.ip[0] ? g_card_snap.ip : "NO WIFI");
    if (g_card_snap.rssi != 0) {
        const size_t len = std::strlen(left);
        std::snprintf(left + len, sizeof(left) - len, " %ddB",
                      g_card_snap.rssi);
    }
    lv_obj_t* ip = MakeLabel(scr, left, &font_ui12);
    lv_label_set_long_mode(ip, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(ip, 160);
    lv_obj_set_pos(ip, 8, 281);
    if (g_card_snap.batt[0]) {
        lv_obj_t* batt = MakeLabel(scr, g_card_snap.batt, &font_ui12);
        lv_obj_align(batt, LV_ALIGN_TOP_MID, 0, 281);
    }
    lv_obj_t* clk = MakeLabel(scr, g_card_snap.clock, &font_ui12);
    lv_obj_align(clk, LV_ALIGN_TOP_RIGHT, -8, 281);
}

void ShowPage(Page page) {
    g_page = page;
    if (g_scr != nullptr) {
        lv_obj_delete(g_scr);
        g_scr = nullptr;
    }
    // The LVGL bus card renders in 4-level gray (I2 + gray4 waveform); every
    // other page stays 1bpp. Idempotent — the 5-min card refresh re-renders
    // without re-switching. Must run before BuildCard so the render below
    // uses the new format; the flush pushes gray4 or 1bpp accordingly.
    EpdLvglSetGrayMode(page == Page::BusCard);
    switch (page) {
        case Page::Menu:
            BuildMenu();
            UpdateMenu();
            break;
        case Page::WifiList:
            BuildWifiList();
            UpdateWifiList();
            break;
        case Page::PassEdit:
            BuildPassEdit();
            UpdatePassEdit();
            break;
        case Page::StopForm:
            BuildStopForm();
            UpdateStopForm();
            break;
        case Page::StopList:
            BuildStopList();
            UpdateStopList();
            break;
        case Page::RouteList:
            BuildRouteList();
            UpdateRouteList();
            break;
        case Page::UpdateList:
            BuildUpdateList();
            UpdateUpdateList();
            break;
        case Page::BusCard:
            BuildCard();
            break;
        case Page::Message:
            BuildMessage();
            break;
        default:
            BuildMenu();
            UpdateMenu();
            break;
    }
    lv_screen_load(g_scr);
    // Render + push now: transient pages (messages, scans) must be visible
    // before the UI task blocks again, and SaveAndReboot needs the message
    // on the panel before the restart.
    lv_timer_handler();
}

void RestoreAfterMessage() {
    ShowPage(g_msg_back);
}

void ShowMessage(const char* text, Page back, int ms) {
    std::snprintf(g_msg, sizeof(g_msg), "%s", text);
    g_msg_back = back;
    g_msg_until = xTaskGetTickCount() + pdMS_TO_TICKS(ms);
    ShowPage(Page::Message);
}

// ---------- actions ----------

void SaveAndReboot(const char* what) {
    BusConfigSave(*g_config);
    ESP_LOGI(kTag, "%s saved from UI; rebooting", what);
    ShowMessage("SAVED - REBOOTING...", Page::Menu, 10000);
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

// Load the routes serving g_config->stop; default the form's route to the
// configured route when it serves the stop, else the first route.
void LoadRoutesForStop() {
    g_route_count = BusApiStopRoutes(g_config->stop, g_routes, 12);
    if (g_route_count < 0) {
        g_route_count = 0;
    }
    g_form_route[0] = '\0';
    if (g_route_count == 0) {
        return;
    }
    std::snprintf(g_form_route, sizeof(g_form_route), "%.7s", g_routes[0]);
    for (int i = 0; i < g_route_count; i++) {
        if (std::strcmp(g_routes[i], g_config->route) == 0) {
            std::snprintf(g_form_route, sizeof(g_form_route), "%.7s",
                          g_config->route);
            break;
        }
    }
}

void SortStopOrder() {
    g_stop_count = static_cast<int>(bus_stops::kStopCount);
    if (g_stop_count >
        static_cast<int>(sizeof(g_stop_order) / sizeof(g_stop_order[0]))) {
        g_stop_count =
            static_cast<int>(sizeof(g_stop_order) / sizeof(g_stop_order[0]));
    }
    for (int i = 0; i < g_stop_count; i++) {
        g_stop_order[i] = i;
    }
    // Insertion sort by stop code (n=451, done once at boot).
    for (int i = 1; i < g_stop_count; i++) {
        const int key = g_stop_order[i];
        int j = i - 1;
        while (j >= 0 &&
               std::strcmp(bus_stops::kStops[g_stop_order[j]].code,
                           bus_stops::kStops[key].code) > 0) {
            g_stop_order[j + 1] = g_stop_order[j];
            j--;
        }
        g_stop_order[j + 1] = key;
    }
}

void StartWifiList() {
    // Show the scanning page (flushed by ShowPage), then block on the scan.
    g_page = Page::WifiList;
    if (g_scr != nullptr) {
        lv_obj_delete(g_scr);
        g_scr = nullptr;
    }
    BuildWifiScanning();
    lv_screen_load(g_scr);
    lv_timer_handler();
    int count = 0;
    // A connect in flight (flaky Wi-Fi) blocks esp_wifi_scan_start with
    // ESP_ERR_WIFI_STATE; retry a few times before giving up.
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 3; attempt++) {
        err = BusWifiScan(g_aps, 15, &count);
        if (err == ESP_OK) {
            break;
        }
        if (err != ESP_ERR_WIFI_STATE) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(800));
    }
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "scan failed: %s", esp_err_to_name(err));
        ShowMessage("SCAN FAILED - BUSY", Page::Menu, 1800);
        return;
    }
    g_ap_count = count;
    g_wifi_sel = 0;
    for (int i = 0; i < count; i++) {
        if (std::strcmp(g_aps[i].ssid, g_config->ssid) == 0) {
            g_wifi_sel = i;
            break;
        }
    }
    ShowPage(Page::WifiList);
}

void StartPassEdit() {
    std::snprintf(g_chosen_ssid, sizeof(g_chosen_ssid), "%.32s",
                  g_aps[g_wifi_sel].ssid);
    g_kb_len = 0;
    g_kb_text[0] = '\0';
    g_kb_mode = KB_LOWER;
    g_kb_sel = 0;
    ShowPage(Page::PassEdit);
}

void StartStopForm() {
    g_form_sel = kFormItemStop;
    std::snprintf(g_form_route, sizeof(g_form_route), "%.7s", g_config->route);
    ShowPage(Page::StopForm);
}

void ExitToCard() {
    g_page = Page::Card;
    g_active = false;
    ESP_LOGI(kTag, "UI closed");
    // The LVGL screen stays loaded (nothing invalidates it, so nothing
    // flushes); the next ShowPage replaces it. The main loop repaints the
    // card through the canvas, which is independent of the LVGL buffer.
    if (g_on_exit != nullptr) {
        g_on_exit();
    }
}

// ---------- keyboard events ----------

void KbSubmit() {
    // Require at least one non-space character before saving.
    bool has_text = false;
    for (int i = 0; i < g_kb_len; i++) {
        if (g_kb_text[i] != ' ') {
            has_text = true;
            break;
        }
    }
    if (g_kb_len == 0 || !has_text) {
        ShowMessage("EMPTY - TYPE SOMETHING", Page::PassEdit, 1500);
        return;
    }
    g_kb_text[g_kb_len] = '\0';
    std::snprintf(g_config->ssid, sizeof(g_config->ssid), "%.32s",
                  g_chosen_ssid);
    std::snprintf(g_config->password, sizeof(g_config->password), "%.64s",
                  g_kb_text);
    SaveAndReboot("wifi");
}

void KbActivate() {
    int row, col;
    SelToCell(g_kb_sel, &row, &col);
    const KbCell* cell = CellAt(row, col);
    switch (cell->action) {
        case kActChar:
            if (g_kb_len < static_cast<int>(sizeof(g_kb_text) - 1)) {
                g_kb_text[g_kb_len++] = cell->ch;
                g_kb_text[g_kb_len] = '\0';
            }
            break;
        case kActMode:
            CycleMode();
            break;
        case kActDel:
            if (g_kb_len > 0) {
                g_kb_len--;
                g_kb_text[g_kb_len] = '\0';
            }
            break;
        case kActSpace:
            if (g_kb_len < static_cast<int>(sizeof(g_kb_text) - 1)) {
                g_kb_text[g_kb_len++] = ' ';
                g_kb_text[g_kb_len] = '\0';
            }
            break;
        case kActOk:
            KbSubmit();
            return;  // submit may have changed the page
        case kActCancel:
            ShowPage(Page::WifiList);
            return;
        default:
            break;
    }
    UpdatePassEdit();
}

void OpenStopList() {
    g_stop_sel = 0;
    // Preselect the currently configured stop.
    for (int i = 0; i < g_stop_count; i++) {
        if (std::strcmp(bus_stops::kStops[g_stop_order[i]].code,
                        g_config->stop) == 0) {
            g_stop_sel = i + 1;
            break;
        }
    }
    ShowPage(Page::StopList);
}

void OpenRouteList() {
    if (g_route_count <= 0) {
        ShowMessage("NO ROUTES (OFFLINE?)", Page::StopForm, 1800);
        return;
    }
    g_route_sel = 1;  // first route (index 0 is <BACK>)
    for (int i = 0; i < g_route_count; i++) {
        if (std::strcmp(g_routes[i], g_form_route) == 0) {
            g_route_sel = i + 1;
            break;
        }
    }
    ShowPage(Page::RouteList);
}

void StopFormActivate() {
    switch (g_form_sel) {
        case kFormItemStop:
            OpenStopList();
            break;
        case kFormItemRoute:
            LoadRoutesForStop();
            if (g_route_count > 0) {
                OpenRouteList();
            } else {
                ShowMessage("NO ROUTES (OFFLINE?)", Page::StopForm, 1800);
            }
            break;
        case kFormItemOk:
            if (g_config->stop[0] == '\0') {
                ShowMessage("PICK A STOP FIRST", Page::StopForm, 1500);
                break;
            }
            if (g_form_route[0] == '\0') {
                ShowMessage("PICK A ROUTE FIRST", Page::StopForm, 1500);
                break;
            }
            std::snprintf(g_config->route, sizeof(g_config->route), "%.7s",
                          g_form_route);
            SaveAndReboot("stop/route");
            break;
        case kFormItemCancel:
            ShowPage(Page::Menu);
            break;
        default:
            break;
    }
}

// Debug: render a screen of known black rectangles + a label, then inspect
// with `bus-lvgl-fb all` to characterize LVGL I1 blend artifacts. Posted to
// the UI task via the event queue; recovers to the menu on the next long OK.
void BuildTestScreen() {
    if (g_scr != nullptr) {
        lv_obj_delete(g_scr);
        g_scr = nullptr;
    }
    g_scr = MakeScreen();
    struct Rect {
        int x, y, w, h;
    };
    static const Rect kRects[] = {
        {0, 0, 100, 50},     // A: top-left corner
        {64, 100, 100, 50},  // B: middle, x aligned to 64
        {0, 200, 400, 40},   // C: full width
        {200, 60, 150, 30},  // D: right side
    };
    for (const auto& r : kRects) {
        lv_obj_t* bar = lv_obj_create(g_scr);
        lv_obj_set_size(bar, r.w, r.h);
        lv_obj_set_pos(bar, r.x, r.y);
        StyleBar(bar);
    }
    lv_obj_t* lbl = lv_label_create(g_scr);
    lv_label_set_text(lbl, "Test 123");
    lv_obj_set_style_text_font(lbl, &font_asc32, 0);
    lv_obj_set_style_text_color(lbl, lv_color_black(), 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, 150, 150);
    // Park on Card so a later long-OK rebuilds a real screen (safe recovery).
    g_page = Page::Card;
    lv_screen_load(g_scr);
    lv_timer_handler();  // render + flush synchronously (UI task context)
    ESP_LOGI(kTag, "test screen rendered");
}

void HandleEvent(const BusUiEvent& src) {
    if (src.kind == kEvCard) {
        // Fresh card data from the main task: store it; rebuild only while
        // the LVGL card page is actually on screen.
        g_card_snap = src.card;
        if (g_page == Page::BusCard) {
            ShowPage(Page::BusCard);
        }
        return;
    }
    if (src.kind == kEvCardMode) {
        if (src.mode_on) {
            if (g_active && g_page != Page::BusCard) {
                ESP_LOGW(kTag, "card mode requested while settings open — ignored");
                return;
            }
            g_card_lvgl = true;
            g_active = true;
            ShowPage(Page::BusCard);
        } else {
            g_card_lvgl = false;
            if (g_page == Page::BusCard) {
                ExitToCard();
            }
        }
        return;
    }
    BusKeyEvent ev = src.key;
    if (ev.key == kKeyTest) {
        BuildTestScreen();
        return;
    }
    if (BusDisplayGetFlip() && ev.type == kPressClick) {
        // Flipped display: the device is mounted 180 degrees, so the
        // physical UP and DOWN buttons swap meaning.
        if (ev.key == kKeyUp) {
            ev.key = kKeyDown;
        } else if (ev.key == kKeyDown) {
            ev.key = kKeyUp;
        }
    }
    switch (g_page) {
        case Page::Card:
            if (ev.key == kKeyOk && ev.type == kPressLong) {
                g_open_pending = false;
                g_active = true;
                g_menu_sel = 0;
                ShowPage(Page::Menu);
            }
            break;

        case Page::Menu:
            if (ev.key == kKeyOk && ev.type == kPressLong) {
                ExitToCard();
                break;
            }
            if (ev.type != kPressClick) {
                break;
            }
            switch (ev.key) {
                case kKeyTest:  // unreachable: consumed by the top-of-handler hook
                    break;
                case kKeyUp:
                    g_reboot_armed = false;
                    g_menu_sel = (g_menu_sel + kMenuCount - 1) % kMenuCount;
                    UpdateMenu();
                    break;
                case kKeyDown:
                    g_reboot_armed = false;
                    g_menu_sel = (g_menu_sel + 1) % kMenuCount;
                    UpdateMenu();
                    break;
                case kKeyOk:
                    if (g_menu_sel == 0) {
                        StartWifiList();
                    } else if (g_menu_sel == 1) {
                        StartStopForm();
                    } else if (g_menu_sel == kMenuFlip) {
                        // Toggle + save immediately; the rebuilt screen
                        // flushes rotated.
                        g_config->flip = g_config->flip ? 0 : 1;
                        BusDisplaySetFlip(g_config->flip != 0);
                        EpdLvglSetFlip(g_config->flip != 0);
                        BusConfigSave(*g_config);
                        ShowPage(Page::Menu);
                    } else if (g_menu_sel == kMenuCard) {
                        // Toggle canvas <-> LVGL card renderer, persist the
                        // choice, and show the card in the new mode.
                        g_config->card_lvgl = g_config->card_lvgl ? 0 : 1;
                        BusConfigSave(*g_config);
                        ESP_LOGI(kTag, "card renderer -> %s",
                                 g_config->card_lvgl ? "lvgl" : "canvas");
                        if (g_config->card_lvgl) {
                            g_card_lvgl = true;
                            g_active = true;
                            ShowPage(Page::BusCard);   // LVGL card page
                            if (g_on_exit != nullptr) {
                                g_on_exit();           // NotifyRefresh: fill it
                            }
                        } else {
                            g_card_lvgl = false;
                            ExitToCard();              // canvas card
                        }
                    } else if (g_menu_sel == kMenuUpdate) {
                        StartUpdateList();
                    } else if (g_menu_sel == kMenuReboot) {
                        // Two-step so a mis-tap near EXIT can't reboot:
                        // first OK arms (value shows OK=REBOOT?), second
                        // OK restarts. Navigating or rebuilding disarms.
                        if (!g_reboot_armed) {
                            g_reboot_armed = true;
                            UpdateMenu();
                        } else {
                            ESP_LOGI(kTag, "reboot requested from menu");
                            ShowMessage("REBOOTING...", Page::Menu, 10000);
                            vTaskDelay(pdMS_TO_TICKS(1500));
                            esp_restart();
                        }
                    } else {
                        ExitToCard();
                    }
                    break;
            }
            break;

        case Page::WifiList:
            if (ev.key == kKeyOk && ev.type == kPressLong) {
                ShowPage(Page::Menu);
                break;
            }
            if (ev.type == kPressClick && g_ap_count > 0) {
                if (ev.key == kKeyUp && g_wifi_sel > 0) {
                    g_wifi_sel--;
                    UpdateWifiList();
                } else if (ev.key == kKeyDown &&
                           g_wifi_sel < g_ap_count - 1) {
                    g_wifi_sel++;
                    UpdateWifiList();
                } else if (ev.key == kKeyOk) {
                    StartPassEdit();
                }
            }
            break;

        case Page::PassEdit:
            if (ev.key == kKeyOk && ev.type == kPressLong) {
                KbSubmit();
                break;
            }
            if (ev.type == kPressClick) {
                if (ev.key == kKeyUp) {
                    g_kb_sel = (g_kb_sel + SelectableCount() - 1) %
                               SelectableCount();
                } else if (ev.key == kKeyDown) {
                    g_kb_sel = (g_kb_sel + 1) % SelectableCount();
                } else if (ev.key == kKeyOk) {
                    KbActivate();
                    break;  // KbActivate already updated (or changed page)
                }
                UpdatePassEdit();
            }
            break;

        case Page::StopForm:
            if (ev.key == kKeyOk && ev.type == kPressLong) {
                ShowPage(Page::Menu);
                break;
            }
            if (ev.type == kPressClick) {
                if (ev.key == kKeyUp) {
                    g_form_sel = (g_form_sel + kFormItemCount - 1) %
                                 kFormItemCount;
                } else if (ev.key == kKeyDown) {
                    g_form_sel = (g_form_sel + 1) % kFormItemCount;
                } else if (ev.key == kKeyOk) {
                    StopFormActivate();
                    break;
                }
                UpdateStopForm();
            }
            break;

        case Page::StopList: {
            const int total = g_stop_count + 1;
            if (ev.key == kKeyOk && ev.type == kPressLong) {
                ShowPage(Page::StopForm);
                break;
            }
            if (ev.type == kPressClick) {
                if (ev.key == kKeyUp) {
                    g_stop_sel = (g_stop_sel + total - 1) % total;
                } else if (ev.key == kKeyDown) {
                    g_stop_sel = (g_stop_sel + 1) % total;
                } else if (ev.key == kKeyOk) {
                    if (g_stop_sel == 0) {
                        ShowPage(Page::StopForm);
                    } else {
                        std::snprintf(
                            g_config->stop, sizeof(g_config->stop), "%.7s",
                            bus_stops::kStops[g_stop_order[g_stop_sel - 1]].code);
                        g_form_sel = kFormItemRoute;
                        LoadRoutesForStop();
                        ShowPage(Page::StopForm);
                    }
                    break;
                }
                UpdateStopList();
            }
            break;
        }

        case Page::RouteList: {
            const int total = g_route_count + 1;
            if (ev.key == kKeyOk && ev.type == kPressLong) {
                ShowPage(Page::StopForm);
                break;
            }
            if (ev.type == kPressClick) {
                if (ev.key == kKeyUp) {
                    g_route_sel = (g_route_sel + total - 1) % total;
                } else if (ev.key == kKeyDown) {
                    g_route_sel = (g_route_sel + 1) % total;
                } else if (ev.key == kKeyOk) {
                    if (g_route_sel == 0) {
                        ShowPage(Page::StopForm);
                    } else {
                        std::snprintf(g_form_route, sizeof(g_form_route),
                                      "%.7s", g_routes[g_route_sel - 1]);
                        g_form_sel = kFormItemOk;
                        ShowPage(Page::StopForm);
                    }
                    break;
                }
                UpdateRouteList();
            }
            break;
        }

        case Page::UpdateList: {
            if (ev.key == kKeyOk && ev.type == kPressLong) {
                ShowPage(Page::Menu);
                break;
            }
            if (ev.type == kPressClick) {
                if (ev.key == kKeyUp) {
                    g_update_sel = (g_update_sel + kUpdateOptionCount - 1) %
                                   kUpdateOptionCount;
                } else if (ev.key == kKeyDown) {
                    g_update_sel = (g_update_sel + 1) % kUpdateOptionCount;
                } else if (ev.key == kKeyOk) {
                    g_config->update_min = kUpdateOptionVals[g_update_sel];
                    BusConfigSave(*g_config);
                    ESP_LOGI(kTag, "update interval -> %d min",
                             g_config->update_min);
                    if (g_on_exit != nullptr) {
                        g_on_exit();  // wake the loop: apply the new interval
                    }
                    ShowMessage("UPDATE SAVED", Page::Menu, 8000);
                    break;
                }
                UpdateUpdateList();
            }
            break;
        }

        case Page::BusCard:
            // Review page: long-OK drops back to the canvas card.
            if (ev.key == kKeyOk && ev.type == kPressLong) {
                g_card_lvgl = false;
                ExitToCard();
            }
            break;

        case Page::Message:
            RestoreAfterMessage();
            break;
    }
}

void UiTask(void*) {
    BusUiEvent ev;
    for (;;) {
        // Poll: events drive the UI, lv_timer_handler renders + flushes.
        // The 20 ms tick also expires the Message page timeout.
        if (xQueueReceive(g_events, &ev, pdMS_TO_TICKS(20)) == pdTRUE) {
            HandleEvent(ev);
        } else if (g_page == Page::Message &&
                   xTaskGetTickCount() >= g_msg_until) {
            RestoreAfterMessage();
        }
        lv_timer_handler();
    }
}

void Emit(BusKeyEvent event) {
    if (g_events != nullptr) {
        BusUiEvent ev = {};
        ev.kind = kEvKey;
        ev.key = event;
        xQueueSend(g_events, &ev, 0);
    }
}

}  // namespace

void BusUiOpenMenu() {
    if (g_active || g_open_pending || g_events == nullptr) {
        return;
    }
    // LVGL belongs to the UI task: ask it to open the menu via the queue
    // instead of touching widgets from the console task.
    g_open_pending = true;
    BusKeyEvent ev = {kKeyOk, kPressLong};
    Emit(ev);
    ESP_LOGI(kTag, "UI open requested via console");
}

void BusUiTestScreen() {
    if (g_events == nullptr) {
        return;
    }
    BusKeyEvent ev = {kKeyTest, kPressClick};
    Emit(ev);
    ESP_LOGI(kTag, "test screen requested via console");
}

void BusUiInjectKey(int key, bool long_press) {
    if (g_events == nullptr) {
        return;
    }
    BusKeyEvent ev = {};
    switch (key) {
        case 0: ev.key = kKeyUp; break;
        case 1: ev.key = kKeyDown; break;
        case 2: ev.key = kKeyOk; break;
        default: return;
    }
    ev.type = long_press ? kPressLong : kPressClick;
    Emit(ev);
}

void BusUiPushCard(const BusCardSnapshot& snap) {
    if (g_events == nullptr) {
        return;
    }
    BusUiEvent ev = {};
    ev.kind = kEvCard;
    ev.card = snap;
    xQueueSend(g_events, &ev, 0);
}

void BusUiCardMode(bool on) {
    if (g_events == nullptr) {
        return;
    }
    BusUiEvent ev = {};
    ev.kind = kEvCardMode;
    ev.mode_on = on ? 1 : 0;
    xQueueSend(g_events, &ev, 0);
}

bool BusUiCardLvgl() {
    return g_card_lvgl;
}

void BusUiState(char* out, int out_len) {
    static const char* kNames[] = {"card", "menu", "wifi", "pass",
                                   "stopform", "stoplist", "routelist",
                                   "updatelist", "msg", "buscard"};
    const int p = static_cast<int>(g_page);
    if (p < 0 || p >= static_cast<int>(sizeof(kNames) / sizeof(kNames[0]))) {
        std::snprintf(out, out_len, "?");
        return;
    }
    std::snprintf(out, out_len, "%s sel=%d stops=%d routes=%d aps=%d",
                  kNames[p],
                  g_page == Page::StopList ? g_stop_sel
                  : g_page == Page::RouteList ? g_route_sel
                  : g_page == Page::Menu ? g_menu_sel
                  : g_page == Page::WifiList ? g_wifi_sel
                  : g_page == Page::UpdateList ? g_update_sel
                  : -1,
                  g_stop_count, g_route_count, g_ap_count);
}

void BusUiStart(BusConfig* config, void (*on_exit)()) {
    g_config = config;
    g_on_exit = on_exit;
    g_events = xQueueCreate(8, sizeof(BusUiEvent));
    if (g_events == nullptr) {
        ESP_LOGE(kTag, "queue alloc failed");
        return;
    }
    SortStopOrder();
    BusButtonsStart(Emit);
    // LVGL glue: full-screen I1 framebuffer bound to the panel. Fast/flip
    // mirror the display flags; the UI task owns LVGL from here on.
    EpdLvglInit(BusDisplayEpd());
    EpdLvglSetFlip(BusDisplayGetFlip());
    EpdLvglSetFast(BusDisplayGetFast());
    if (xTaskCreate(UiTask, "bus_ui", 10240, nullptr, 4, nullptr) != pdPASS) {
        ESP_LOGE(kTag, "failed to start UI task");
    }
}

bool BusUiActive() {
    return g_active;
}