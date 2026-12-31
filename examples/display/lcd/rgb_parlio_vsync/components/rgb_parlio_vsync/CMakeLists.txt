idf_component_register(SRCS "rgb_parlio_vsync.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_lcd
                       PRIV_REQUIRES esp_driver_gpio esp_driver_parlio
                       REQUIRED_IDF_TARGETS esp32s31)
