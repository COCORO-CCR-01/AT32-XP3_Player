idf_component_register(SRCS "main.c" "tf_bridge.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_driver_sdmmc esp_driver_sdspi esp_driver_spi sdmmc fatfs esp_timer)
