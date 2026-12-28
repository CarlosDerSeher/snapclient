idf_component_register(SRCS "web_auth.c" "reset_button.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_server
                       PRIV_REQUIRES protocomm mbedtls nvs_flash json esp_timer esp_driver_gpio)
