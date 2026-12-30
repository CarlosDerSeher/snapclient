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
          html/ota-update.html
          html/favicon.svg)
# the stereo pair page only when the pair is built in
if(CONFIG_SNAPCLIENT_STEREO_PAIR)
    list(APPEND PAGES html/stereo-pair.html)
endif()

# The pages are embedded gzip-compressed, about a quarter of their size; the browser unpacks
# them. This runs when CMake configures (again whenever a page changes), because PlatformIO
# doesn't run custom build commands. mtime=0: the same page always gives the same file.
idf_build_get_property(python PYTHON)
set(PAGES_GZ "")
foreach(page ${PAGES})
    get_filename_component(name ${page} NAME)
    set(src "${CMAKE_CURRENT_LIST_DIR}/${page}")
    set(gz "${CMAKE_CURRENT_BINARY_DIR}/${name}.gz")
    list(APPEND PAGES_GZ "${gz}")
    if(NOT CMAKE_BUILD_EARLY_EXPANSION)
        execute_process(COMMAND ${python} -c "import gzip, sys
data = open(sys.argv[1], 'rb').read()
open(sys.argv[2], 'wb').write(gzip.compress(data, 9, mtime=0))"
                                "${src}" "${gz}"
                        RESULT_VARIABLE result)
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "ui_http_server: can't compress ${page}")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${src}")
    endif()
endforeach()

# auth.js needs the vendored noble files (third_party/README.md) as one gzipped script. It is
# made when CMake configures (again whenever one of them changes), because PlatformIO doesn't
# run custom build commands.
set(NOBLE_GZ "")
if(CONFIG_SNAPCLIENT_WEB_AUTH)
    set(NOBLE_GZ "${CMAKE_CURRENT_BINARY_DIR}/noble.js.gz")
    if(NOT CMAKE_BUILD_EARLY_EXPANSION)
        set(noble_dir "${CMAKE_CURRENT_LIST_DIR}/third_party")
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
                       EMBED_FILES ${PAGES_GZ} ${NOBLE_GZ})

# nothing has to reference the board name struct for it to end up in the image
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u board_name_desc")
