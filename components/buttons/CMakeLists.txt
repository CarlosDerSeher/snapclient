idf_component_register(SRCS "buttons.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES audio_board audio_hal driver esp_driver_gpio esp_timer)
