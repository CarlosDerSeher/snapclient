idf_component_register(SRCS "buttons.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES audio_board audio_hal custom_board driver esp_driver_gpio
                                     esp_timer)
