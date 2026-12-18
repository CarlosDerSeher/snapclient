idf_component_register(SRCS "heap_diag.c" "sync_diag.c" "crash_diag.c" "flash_vdd.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_app_format app_update efuse spi_flash esp_hw_support lightsnapcast network_interface esp_event esp_netif esp_timer esp_wifi)

if(CONFIG_SNAPCLIENT_HEAP_DIAG AND CONFIG_IDF_TARGET_ARCH_XTENSA)
  # crash_diag.c keeps the panic backtrace across the reset
  target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
endif()
