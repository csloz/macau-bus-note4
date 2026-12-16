// Shared e-paper display access for the card renderer and the button UI.
#pragma once

#include "hearth_canvas.h"
#include "zectrix_epd.h"

// Bind the shared canvas to the panel driver handle.
void BusDisplayInit(zectrix_epd_handle_t epd);

// The single shared 400x300 1bpp canvas. Render a full frame, then call
// BusDisplayPaint (or BusDisplayPaintRows for a fast partial band update).
HearthCanvas& BusDisplayCanvas();

// The panel handle behind the display boundary (for the LVGL glue).
zectrix_epd_handle_t BusDisplayEpd();

// Flip mode: everything is painted rotated 180 degrees. UP/DOWN key
// swapping is handled in the UI layer.
void BusDisplaySetFlip(bool flip);
bool BusDisplayGetFlip();
/** Use the fast SSD2683 waveform for full + partial refreshes (more ghosting). */
void BusDisplaySetFast(bool fast);
bool BusDisplayGetFast();

// Full-screen refresh. Powers the panel on first if needed. Blocks until the
// panel reports busy-release (~2-3 s).
//
// fast_ok=false forces the slow OTP waveform even when fast mode is on; the
// OTP waveform flashes every pixel and is what clears ghosting left by fast
// refreshes. The scheduled background refresh passes false.
void BusDisplayPaint(bool fast_ok = true);

// Partial refresh of the row band [y0, y1). The canvas row stride matches the
// panel's packed row width, so the band is refreshed straight from the canvas.
// A successful full refresh must have happened since boot before this works.
void BusDisplayPaintRows(int y0, int y1);

// Full-screen four-gray refresh (vendor gray4 waveform, single pass, ~2.5 s).
// `frame` is a caller-owned 2bpp buffer of ZECTRIX_EPD_2BPP_FRAME_BYTES bytes
// (4 px/byte, leftmost pixel top-2-bits, 0=black … 3=white) and is ROTATED IN
// PLACE when flip mode is on. Powers the panel on first if needed. After this
// call, partial refreshes are blocked until the next full 1bpp paint
// re-establishes the B/W base (page-exit paints and the 5-min ghost cleaner
// both do a full refresh, so recovery is automatic).
esp_err_t BusDisplayShowGray4(uint8_t* frame);
