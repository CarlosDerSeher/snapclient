if(CONFIG_SNAPCLIENT_APP_UI)
    # One page, stored gzip-compressed: CMake compresses it when it configures,
    # again after each change of the file (PlatformIO skips custom commands)
    set(PAGES)
    set(APP_SRCS "ui_auth.c" "ui_live.c")
    if(CONFIG_SNAPCLIENT_SNMP)
        list(APPEND APP_SRCS "ui_snmp.c")
    endif()
    set(APP_PAGE "${CMAKE_CURRENT_BINARY_DIR}/app.html.gz")
    if(NOT CMAKE_BUILD_EARLY_EXPANSION)
        idf_build_get_property(python PYTHON)
        execute_process(COMMAND ${python} "${CMAKE_CURRENT_LIST_DIR}/gzip_page.py"
                                "${CMAKE_CURRENT_LIST_DIR}/html/app.html" "${APP_PAGE}"
                        RESULT_VARIABLE gzip_result)
        if(NOT gzip_result EQUAL 0)
            message(FATAL_ERROR "app.html not compressed: ${gzip_result}")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                     "${CMAKE_CURRENT_LIST_DIR}/html/app.html")
    endif()
else()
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
endif() # CONFIG_SNAPCLIENT_APP_UI

idf_component_register(SRCS "ui_http_server.c"
                             "ota_handlers.c"
                             "ota_validate.c"
                             "device_info.c"
                             "board_name.c"
                             ${APP_SRCS}
                       INCLUDE_DIRS "include"
                       REQUIRES lightsnapcast esp_http_server settings_manager dsp_processor_settings tas5805m_settings mbedtls network_interface esp_wifi esp_timer esp_hw_support heap json app_update stereo_pair
                       PRIV_REQUIRES lwip nvs_flash custom_board efuse spi_flash esp_psram
                       EMBED_TXTFILES ${PAGES}
                       EMBED_FILES html/favicon.svg ${APP_PAGE})

# nothing has to reference the board name struct for it to end up in the image
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u board_name_desc")
