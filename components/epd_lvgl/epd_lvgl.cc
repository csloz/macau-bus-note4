#include "epd_lvgl.h"

#include <cstdlib>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"

namespace {

constexpr const char* kTag = "epd.lvgl";
constexpr int kWidth = 400;
constexpr int kHeight = 300;
constexpr size_t kFrameBytes = static_cast<size_t>(kWidth) / 8 * kHeight;  // 15000
constexpr size_t kStride = kWidth / 8;  // 50 bytes/row == the panel's packing

// Ghosting safety net: every Nth flush forces the OTP waveform even in fast
// mode. The 5-min ghost cleaner is gated off while the settings UI is open,
// so repeated fast refreshes would otherwise accumulate residual ghost.
constexpr uint32_t kOtpEvery = 12;

zectrix_epd_handle_t s_epd = nullptr;
lv_display_t* s_disp = nullptr;
uint8_t* s_fb = nullptr;       // persistent frame; LVGL order == panel order
uint8_t* s_rotated = nullptr;  // scratch for the 180-degree rotation
bool s_flip = false;
bool s_fast = false;
uint32_t s_flush_count = 0;

// Full-byte bit reversal — the 1bpp half of bus_display's rotation trick.
uint8_t RevBits(uint8_t b) {
    b = static_cast<uint8_t>((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = static_cast<uint8_t>((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = static_cast<uint8_t>((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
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
    const uint8_t* frame = s_fb;
    if (s_flip) {
        // 180 degrees = reverse the byte stream and reverse bits per byte:
        // pixel (x, y) ends up at (W-1-x, H-1-y).
        for (size_t i = 0; i < kFrameBytes; i++) {
            s_rotated[kFrameBytes - 1 - i] = RevBits(s_fb[i]);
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
    s_fb = static_cast<uint8_t*>(malloc(kFrameBytes));
    s_rotated = static_cast<uint8_t*>(malloc(kFrameBytes));
    if (s_fb == nullptr || s_rotated == nullptr) {
        ESP_LOGE(kTag, "framebuffer alloc failed");
        return;
    }
    memset(s_fb, 0xFF, kFrameBytes);  // start all-white (bit 1 = no drive)
    s_disp = lv_display_create(kWidth, kHeight);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_I1);
    // Stride 50 makes the framebuffer byte-identical to the panel's row
    // packing; FULL mode requires stride * height <= buffer size (exact).
    lv_display_set_buffers_with_stride(s_disp, s_fb, nullptr, kFrameBytes,
                                       static_cast<uint32_t>(kStride),
                                       LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(s_disp, FlushCb);
    ESP_LOGI(kTag, "LVGL display ready (%dx%d I1, stride %u, %s refresh)",
             kWidth, kHeight, static_cast<unsigned>(kStride),
             s_fast ? "fast" : "otp");
}

lv_display_t* EpdLvglDisplay() {
    return s_disp;
}

void EpdLvglSetFlip(bool flip) {
    s_flip = flip;
}

void EpdLvglSetFast(bool fast) {
    s_fast = fast;
}

void EpdLvglRepaint() {
    if (s_disp != nullptr) {
        lv_obj_invalidate(lv_screen_active());
    }
}