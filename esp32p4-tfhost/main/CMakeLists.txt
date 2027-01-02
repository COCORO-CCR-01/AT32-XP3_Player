idf_component_register(SRCS "main.c" "tf_bridge.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_driver_sdmmc sdmmc fatfs esp_timer)
