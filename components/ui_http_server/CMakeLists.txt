set(PAGES html/index.html
          html/index.js
          html/settings-ui.js
          html/styles.css
          html/general-settings.html
          html/device-info.html
          html/dsp-settings.html
          html/dac-settings.html
          html/eq-settings.html
          html/ota-update.html)
# the stereo pair page only when the pair is built in
if(CONFIG_SNAPCLIENT_STEREO_PAIR)
    list(APPEND PAGES html/stereo-pair.html)
endif()

idf_component_register(SRCS "ui_http_server.c"
                             "ota_handlers.c"
                             "ota_validate.c"
                             "device_info.c"
                             "board_name.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_server settings_manager dsp_processor_settings tas5805m_settings mbedtls network_interface esp_wifi esp_timer esp_hw_support heap json app_update stereo_pair
                       PRIV_REQUIRES nvs_flash custom_board efuse spi_flash esp_psram
                       EMBED_TXTFILES ${PAGES}
                       EMBED_FILES html/favicon.svg)

# nothing has to reference the board name struct for it to end up in the image
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u board_name_desc")
