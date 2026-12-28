idf_component_register(
    SRCS "src/esp_lcd_axs15260.c"
    INCLUDE_DIRS "include"
    REQUIRES "driver" "esp_lcd"
    PRIV_REQUIRES "esp_mm"
)
