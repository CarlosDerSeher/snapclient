# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Firmware version (esp_app_get_description()->version, logged at boot): git
# describe in a git checkout, e.g. v0.0.4-12-g1a2b3c4-dirty; the hash is the
# commit on GitHub. Without .git (a source archive), version.txt, which git
# archive fills in (export-subst in .gitattributes). Set here because IDF would
# otherwise prefer version.txt over git describe.
git_describe(PROJECT_VER "${CMAKE_CURRENT_LIST_DIR}")
if(NOT PROJECT_VER OR PROJECT_VER MATCHES "NOTFOUND")
  file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/version.txt" PROJECT_VER LIMIT_COUNT 1)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
               "${CMAKE_CURRENT_LIST_DIR}/version.txt")
  if(NOT PROJECT_VER OR PROJECT_VER MATCHES "Format:")
    set(PROJECT_VER "unknown")
  endif()
endif()

# lwIP: acknowledge as soon as the application has read a full segment
# (default: a quarter of the receive window, otherwise the delayed ACK timer,
# CONFIG_LWIP_TCP_TMR_INTERVAL). Under packet loss the server's congestion
# window shrinks to a few segments; it then waits for our ACKs, and a delayed
# ACK (up to 250 ms) outlasts its retransmit timeout, so it resends data we
# already have and shrinks the window further. Applies to all components;
# lwIP's opt.h only sets the default when it is not defined yet.
idf_build_set_property(COMPILE_OPTIONS "-DTCP_WND_UPDATE_THRESHOLD=TCP_MSS" APPEND)

# lwIP DNS cache (only SNTP resolves names): 2 entries with names up to 39
# characters instead of 4 x 256 B, which saves ~1 KB of DRAM. A longer name
# fails to resolve (ERR_ARG). lwIP's opt.h only sets defaults not defined yet.
idf_build_set_property(COMPILE_OPTIONS "-DDNS_TABLE_SIZE=2" APPEND)
idf_build_set_property(COMPILE_OPTIONS "-DDNS_MAX_NAME_LENGTH=40" APPEND)

project(snapclient)

# this is needed by udp_logger component. We don't want autostart.
if(CONFIG_ESP32_UDP_LOGGER_ENABLED)
  idf_build_set_property(COMPILE_OPTIONS "-DESP32_UDP_LOGGER_NO_AUTOSTART" APPEND)
endif()

# idf.py merged-bin: two files named after version, chip and board:
#   build/snapclient-v0.1.0-esp32-adau1961.bin      the whole firmware, to flash at 0x0
#   build/snapclient-v0.1.0-esp32-adau1961-ota.bin  for OTA updates, a copy of snapclient.bin
# idf.py merge-bin writes the first one with a name of your choice.
idf_build_get_property(merged_target IDF_TARGET)
idf_build_get_property(merged_python PYTHON)
set(merged_name "snapclient-${PROJECT_VER}-${merged_target}")
if(NOT "${CONFIG_SNAPCLIENT_BOARD_NAME}" STREQUAL "")
  string(APPEND merged_name "-${CONFIG_SNAPCLIENT_BOARD_NAME}")
endif()
# the board name is free text
string(REGEX REPLACE "[^A-Za-z0-9._-]" "_" merged_name "${merged_name}")
add_custom_target(merged-bin
  COMMAND ${merged_python} -m esptool --chip ${merged_target} merge_bin -o "${merged_name}.bin" "@flash_args"
  COMMAND ${CMAKE_COMMAND} -E copy "${PROJECT_NAME}.bin" "${merged_name}-ota.bin"
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
  USES_TERMINAL VERBATIM)
add_dependencies(merged-bin gen_project_binary bootloader partition_table_bin
                 blank_ota_data)
