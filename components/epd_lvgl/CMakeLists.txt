idf_component_register(
    SRCS "epd_lvgl.cc"
    INCLUDE_DIRS "include"
    REQUIRES lvgl__lvgl zectrix_epd esp_timer
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)