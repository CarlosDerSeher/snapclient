set(PAGES html/index.html
          html/index.js
          html/auth.js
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

# auth.js needs the vendored noble files (third_party/README.md) as one gzipped script. It is
# made when CMake configures (again whenever one of them changes), because PlatformIO doesn't
# run custom build commands.
set(NOBLE_GZ "")
if(CONFIG_SNAPCLIENT_WEB_AUTH)
    set(NOBLE_GZ "${CMAKE_CURRENT_BINARY_DIR}/noble.js.gz")
    if(NOT CMAKE_BUILD_EARLY_EXPANSION)
        set(noble_dir "${CMAKE_CURRENT_LIST_DIR}/third_party")
        idf_build_get_property(python PYTHON)
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
        execute_process(COMMAND ${python} "${noble_dir}/bundle_noble.py" "${NOBLE_GZ}"
                        RESULT_VARIABLE result)
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "ui_http_server: can't bundle the noble files")
        endif()
        file(GLOB noble_files "${noble_dir}/noble-*/*.js")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                     "${noble_dir}/bundle_noble.py" ${noble_files})
    endif()
endif()

idf_component_register(SRCS "ui_http_server.c"
                             "ota_handlers.c"
                             "ota_validate.c"
                             "device_info.c"
                             "board_name.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_server web_auth settings_manager dsp_processor_settings tas5805m_settings mbedtls network_interface esp_wifi esp_timer esp_hw_support heap json app_update stereo_pair
                       PRIV_REQUIRES nvs_flash custom_board efuse spi_flash esp_psram
                       EMBED_TXTFILES ${PAGES}
                       EMBED_FILES html/favicon.svg ${NOBLE_GZ})

# nothing has to reference the board name struct for it to end up in the image
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u board_name_desc")
