idf_component_register(SRCS "web_auth.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_server
                       PRIV_REQUIRES protocomm mbedtls nvs_flash json esp_timer)
