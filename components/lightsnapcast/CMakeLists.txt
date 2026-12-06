# i2s_private.h (see player.c, my_i2s_channel_enable_armed)
idf_build_get_property(idf_path IDF_PATH)

idf_component_register(SRCS "snapcast.c" "player.c" "pcm_pool.c" "snapcast_protocol_parser.c"
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "${idf_path}/components/esp_driver_i2s"
                       REQUIRES libbuffer json libmedian timefilter esp_wifi driver esp_timer
                       PRIV_REQUIRES network_interface)
