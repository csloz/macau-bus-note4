#include "epd_lvgl.h"

#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

namespace {

constexpr const char* kTag = "epd.lvgl";
constexpr int kWidth = 400;
constexpr int kHeight = 300;
constexpr size_t kFrameBytes = static_cast<size_t>(kWidth) / 8 * kHeight;  // 15000
constexpr size_t kStride = kWidth / 8;  // 50 bytes/row == the panel's packing
// LVGL 9.6 treats I1 as an indexed format: lv_draw_buf_goto_xy() skips a
// 2-entry palette (LV_COLOR_INDEXED_PALETTE_SIZE(I1)=2 * sizeof(lv_color32_t)
// = 8 bytes) at the head of the buffer for EVERY address it computes. Hand
// LVGL a buffer that includes that 8-byte header, and read the frame back at
// +8. Without it every row lands 8 bytes late: the last row overflows the
// heap block and the pushed frame is skewed (verified via fb dump: all
// rects/labels uniformly +64 px with right-edge bleed into the next row).
constexpr size_t kPaletteBytes = 8;

// Ghosting safety net: every Nth flush forces the OTP waveform even in fast
// mode. The 5-min ghost cleaner is gated off while the settings UI is open,
// so repeated fast refreshes would otherwise accumulate residual ghost.
constexpr uint32_t kOtpEvery = 12;

// Gray card mode: the display renders into an L8 (8-bit luminance) frame —
// LVGL 9.6's sw renderer only has blend handlers for I1 and L8 among the
// grayscale targets (no I2/I4/I8!), so the 4-level output is produced here:
// the flush quantizes L8 -> 2bpp panel codes (0=black..3=white), packs
// 4 px/byte (leftmost pixel in the top two bits) and pushes the vendor
// gray4 waveform, which the driver pre-flashes to an OTP-white base so
// consecutive frames are safe.
constexpr size_t kGrayFrameBytes = static_cast<size_t>(kWidth) * kHeight;  // 120,000 L8
constexpr size_t kGrayStride = kWidth;  // 400 bytes/row
constexpr size_t kGrayPackedBytes = kGrayFrameBytes / 4;  // 30,000 (2bpp)

zectrix_epd_handle_t s_epd = nullptr;
lv_display_t* s_disp = nullptr;
uint8_t* s_fb = nullptr;       // palette header (8B) + frame; LVGL order == panel order
uint8_t* s_rotated = nullptr;  // scratch for the 180-degree rotation
uint8_t* s_gray_fb = nullptr;  // gray mode: 120 KB L8 frame (LVGL renders here)
uint8_t* s_gray_rot = nullptr; // gray mode: 30 KB packed 2bpp output scratch
bool s_flip = false;
bool s_fast = false;
bool s_gray = false;
uint32_t s_flush_count = 0;

// Full-byte bit reversal — the 1bpp half of bus_display's rotation trick.
uint8_t RevBits(uint8_t b) {
    b = static_cast<uint8_t>((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = static_cast<uint8_t>((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = static_cast<uint8_t>((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
}

// Gray-mode quantizer: L8 luminance (0=black..255=white) -> the panel's
// four gray4 codes. Quarter thresholds put font-AA edge pixels on the mid
// levels, which is what smooths the big glyphs.
uint8_t QuantL8(uint8_t v) {
    if (v >= 192) return 3;  // white
    if (v >= 128) return 2;  // light gray
    if (v >= 64) return 1;   // dark gray
    return 0;                // black
}

// Quantize + pack the L8 frame into the 2bpp panel layout (4 px/byte,
// leftmost pixel in the top two bits). With flip, pixels are read in
// reverse (180 degrees = row order and x order both reversed).
void PackGrayFrame(const uint8_t* l8, uint8_t* out, bool flip) {
    if (flip) {
        for (size_t oy = 0; oy < kHeight; oy++) {
            for (size_t ox = 0; ox < kWidth; ox += 4) {
                uint8_t byte = 0;
                for (int k = 0; k < 4; k++) {
                    uint8_t v = l8[(kHeight - 1 - oy) * kWidth +
                                   (kWidth - 1 - (ox + k))];
                    byte |= static_cast<uint8_t>(QuantL8(v) << (6 - 2 * k));
                }
                out[(oy * kWidth + ox) / 4] = byte;
            }
        }
    } else {
        for (size_t i = 0; i < kGrayPackedBytes; i++) {
            uint8_t byte = 0;
            for (int k = 0; k < 4; k++) {
                byte |= static_cast<uint8_t>(QuantL8(l8[i * 4 + k]) << (6 - 2 * k));
            }
            out[i] = byte;
        }
    }
}

void FlushCb(lv_display_t* disp, const lv_area_t* area, uint8_t* px_map) {
    // FULL render mode: px_map is the persistent framebuffer, already in
    // panel layout. Rotate only when the panel is mounted inverted.
    if (!zectrix_epd_is_powered(s_epd)) {
        const esp_err_t on = zectrix_epd_power_on(s_epd);
        if (on != ESP_OK) {
            ESP_LOGE(kTag, "epd power on failed: %s", esp_err_to_name(on));
            lv_display_flush_ready(disp);
            return;
        }
    }
    if (s_gray) {
        // L8 frame -> quantize + pack to 2bpp, then the vendor gray4 path.
        // The driver pre-flashes an OTP-white base on every call, so
        // repeated card refreshes never accumulate residue.
        PackGrayFrame(s_gray_fb, s_gray_rot, s_flip);
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t err = zectrix_epd_refresh_full_gray4_2bpp(
            s_epd, s_gray_rot, kGrayPackedBytes);
        ESP_LOGI(kTag, "gray4 full refresh: %lld ms (%s)",
                 static_cast<long long>((esp_timer_get_time() - t0) / 1000),
                 err == ESP_OK ? "ok" : esp_err_to_name(err));
        if (err != ESP_OK) {
            ESP_LOGE(kTag, "gray4 refresh failed: %s", esp_err_to_name(err));
        }
        lv_display_flush_ready(disp);
        return;
    }
    const uint8_t* frame = s_fb + kPaletteBytes;  // LVGL writes rows at +8
    if (s_flip) {
        // 180 degrees = reverse the byte stream and reverse bits per byte:
        // pixel (x, y) ends up at (W-1-x, H-1-y).
        for (size_t i = 0; i < kFrameBytes; i++) {
            s_rotated[kFrameBytes - 1 - i] = RevBits(s_fb[kPaletteBytes + i]);
        }
        frame = s_rotated;
    }
    s_flush_count++;
    const bool use_fast = s_fast && (s_flush_count % kOtpEvery != 0);
    const int64_t t0 = esp_timer_get_time();
    const esp_err_t err = use_fast
                             ? zectrix_epd_refresh_full_fast_1bpp(
                                   s_epd, frame, kFrameBytes)
                             : zectrix_epd_refresh_full_1bpp(s_epd, frame,
                                                             kFrameBytes);
    ESP_LOGI(kTag, "%s full refresh: %lld ms (%s)", use_fast ? "fast" : "otp",
             static_cast<long long>((esp_timer_get_time() - t0) / 1000),
             err == ESP_OK ? "ok" : esp_err_to_name(err));
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "refresh failed: %s", esp_err_to_name(err));
    }
    lv_display_flush_ready(disp);
}

}  // namespace

void EpdLvglInit(zectrix_epd_handle_t epd) {
    s_epd = epd;
    lv_init();
    lv_tick_set_cb(+[](void) -> uint32_t {
        return static_cast<uint32_t>(esp_timer_get_time() / 1000);
    });
    s_fb = static_cast<uint8_t*>(malloc(kFrameBytes + kPaletteBytes));
    s_rotated = static_cast<uint8_t*>(malloc(kFrameBytes));
    if (s_fb == nullptr || s_rotated == nullptr) {
        ESP_LOGE(kTag, "framebuffer alloc failed");
        return;
    }
    memset(s_fb, 0xFF, kFrameBytes + kPaletteBytes);  // start all-white (bit 1 = no drive)
    // Gray-mode buffers: 120 KB L8 frame + 30 KB packed output. PSRAM first
    // (internal heap is tight); gray mode degrades gracefully to I1-only if
    // both fail. Aligned to 16 B so LVGL's buffer-alignment check always
    // passes (the raw pointer is intentionally never freed). 0xFF = white.
    auto alloc_big = [](size_t n) -> uint8_t* {
        uint8_t* raw = static_cast<uint8_t*>(
            heap_caps_malloc(n + 16, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM));
        if (raw == nullptr) {
            raw = static_cast<uint8_t*>(
                heap_caps_malloc(n + 16, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL));
        }
        if (raw == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(raw) + 15) &
                                          ~static_cast<uintptr_t>(15));
    };
    s_gray_fb = alloc_big(kGrayFrameBytes);
    s_gray_rot = alloc_big(kGrayPackedBytes);
    if (s_gray_fb != nullptr && s_gray_rot != nullptr) {
        memset(s_gray_fb, 0xFF, kGrayFrameBytes);  // start all-white
    } else {
        ESP_LOGW(kTag, "gray buffers alloc failed — I1 only");
    }
    s_disp = lv_display_create(kWidth, kHeight);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_I1);
    // Stride 50 makes the framebuffer byte-identical to the panel's row
    // packing; FULL mode requires stride * height <= buffer size. The extra
    // kPaletteBytes is LVGL's I1 "palette" header (see constant above).
    lv_display_set_buffers_with_stride(s_disp, s_fb, nullptr,
                                       kFrameBytes + kPaletteBytes,
                                       static_cast<uint32_t>(kStride),
                                       LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(s_disp, FlushCb);
    ESP_LOGI(kTag, "LVGL display ready (%dx%d I1, stride %u, %s refresh, gray4 %s)",
             kWidth, kHeight, static_cast<unsigned>(kStride),
             s_fast ? "fast" : "otp",
             (s_gray_fb != nullptr && s_gray_rot != nullptr) ? "ready" : "off");
}

lv_display_t* EpdLvglDisplay() {
    return s_disp;
}

const uint8_t* EpdLvglFrame(bool rotated) {
    return rotated ? s_rotated : s_fb + kPaletteBytes;
}

void EpdLvglSetFlip(bool flip) {
    s_flip = flip;
}

void EpdLvglSetGrayMode(bool on) {
    if (s_disp == nullptr || s_gray_fb == nullptr || s_gray_rot == nullptr ||
        on == s_gray) {
        return;  // idempotent; also the no-op path when gray alloc failed
    }
    s_gray = on;
    if (on) {
        lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_L8);
        lv_display_set_buffers_with_stride(s_disp, s_gray_fb, nullptr,
                                           static_cast<uint32_t>(
                                               kGrayFrameBytes),
                                           static_cast<uint32_t>(kGrayStride),
                                           LV_DISPLAY_RENDER_MODE_FULL);
    } else {
        lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_I1);
        lv_display_set_buffers_with_stride(s_disp, s_fb, nullptr,
                                           static_cast<uint32_t>(
                                               kFrameBytes + kPaletteBytes),
                                           static_cast<uint32_t>(kStride),
                                           LV_DISPLAY_RENDER_MODE_FULL);
    }
    ESP_LOGI(kTag, "display format -> %s", on ? "L8 (gray4)" : "I1");
    // No explicit invalidate: FULL render mode redraws the whole screen on
    // every flush, and the caller (ShowPage) renders via lv_timer_handler()
    // right after switching. Invalidating here would touch the screen that
    // ShowPage is about to delete.
}

bool EpdLvglIsGray() {
    return s_gray;
}

const uint8_t* EpdLvglGrayFrame(bool) {
    // The packed 2bpp frame (30,000 B, 100 B/row) exactly as last pushed
    // to the panel — quantized from the L8 render, flip applied. Valid
    // only while gray mode is on.
    return s_gray ? s_gray_rot : nullptr;
}

void EpdLvglSetFast(bool fast) {
    s_fast = fast;
}

void EpdLvglRepaint() {
    if (s_disp != nullptr) {
        lv_obj_invalidate(lv_screen_active());
    }
}