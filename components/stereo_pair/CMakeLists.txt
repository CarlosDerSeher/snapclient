idf_component_register(SRCS "stereo_pair.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_timer esp_wifi lwip lightsnapcast network_interface settings_manager snapserver_rpc)
