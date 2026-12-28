idf_component_register(SRCS "main.c" "connection_handler.c"
                       INCLUDE_DIRS "."

                       PRIV_REQUIRES esp_timer esp_wifi nvs_flash esp_driver_gpio diagnostics audio_board audio_hal audio_sal opus flac app_update lightsnapcast dsp_processor stereo_pair snapserver_rpc
                       				 ui_http_server web_auth network_interface custom_board settings_manager tas5805m_settings udp_logger buttons
                       )

set_source_files_properties(main.c PROPERTIES COMPILE_FLAGS -Wno-implicit-fallthrough)
