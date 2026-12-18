// LVGL display glue for the Zectrix NOTE4 e-paper panel (SSD1683/SSD2683,
// 400x300, 1bpp).
//
// LVGL renders the FULL screen into a persistent I1 framebuffer
// (LV_DISPLAY_RENDER_MODE_FULL, stride 50 = the panel's row packing, so the
// framebuffer layout IS the panel layout when flip is off). The flush
// callback rotates it 180 degrees when flip mode is on (reverse byte stream +
// RevBits per byte, the proven bus_display path) and pushes it as a full 1bpp
// refresh. Fast vs OTP waveform follows the fast flag; as a ghosting safety
// net, every kOtpEvery flushes forces an OTP refresh even in fast mode (the
// 5-min ghost cleaner does not run while the settings UI is open).
//
// Threading: LVGL is not thread-safe. Exactly one task (the settings-UI task)
// may call lv_timer_handler() and any lv_* API. This component's flush runs
// inside that task's lv_timer_handler() call; the SPI push blocks there, just
// like the canvas paint path it replaces.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"
#include "zectrix_epd.h"

// Initialize LVGL and bind it to the panel. Allocates the framebuffer
// (15 KB) + rotation scratch (15 KB), creates the 400x300 I1 display in FULL
// render mode and installs the flush callback. Call once, from the task that
// will own LVGL thereafter.
void EpdLvglInit(zectrix_epd_handle_t epd);

// The LVGL display; screens, groups and styles hang off this.
lv_display_t* EpdLvglDisplay();

// Debug: pointer to the LVGL-order framebuffer (rotated=false) or the last
// rotated frame that was pushed to the panel (rotated=true). 15000 bytes,
// stride 50. Read-only; do not call while the UI task is mid-flush.
const uint8_t* EpdLvglFrame(bool rotated);

// Mirror of the BusDisplay flip/fast flags. Call EpdLvglRepaint() after
// changing flip so the next lv_timer_handler() re-pushes rotated.
void EpdLvglSetFlip(bool flip);
void EpdLvglSetFast(bool fast);

// Gray (4-level) card mode: switches the display between the I1 framebuffer
// (1bpp — menu/settings pages, fast/OTP waveforms) and an L8 framebuffer
// (8-bit luminance; the flush quantizes it to the panel's four gray4 levels,
// packs 2bpp and pushes the vendor gray4 waveform, which the driver
// pre-flashes to an OTP-white base so consecutive frames are safe).
// Idempotent — call from the UI task before building the page that needs
// the mode; the next lv_timer_handler() renders and pushes in it. All other
// pages stay 1bpp.
void EpdLvglSetGrayMode(bool on);
bool EpdLvglIsGray();

// Debug: the packed 2bpp gray frame (30,000 bytes, stride 100, 4 px/byte,
// leftmost pixel in the top two bits, codes 0=black..3=white) exactly as
// last pushed to the panel. nullptr when gray mode is off.
const uint8_t* EpdLvglGrayFrame(bool rotated);

// Force a full repaint: invalidates the whole screen so the next
// lv_timer_handler() renders and pushes it.
void EpdLvglRepaint();