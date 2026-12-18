idf_component_register(
    SRCS "bus_main.cc" "bus_config.cc" "bus_wifi.cc" "bus_api.cc"
         "bus_display.cc" "bus_buttons.cc" "bus_ui.cc" "u8g2_font.cc"
         "u8g2_font_macau.c" "bus_power.cc" "bus_web.cc"
         "font_asc16.c" "font_asc32.c" "font_asc48.c" "font_cjk12.c"
         "font_ui12.c" "font_ui16.c" "font_ui24.c"
         "font_ui48.c" "font_ui88.c"
    INCLUDE_DIRS "."
    REQUIRES hearth_gfx zectrix_epd epd_lvgl
    PRIV_REQUIRES nvs_flash esp_wifi esp_netif esp_http_client esp_http_server
                  console esp_timer mbedtls driver esp_adc esp_https_ota
                  app_update espressif__cjson
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
