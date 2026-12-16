idf_component_register(SRCS "snapserver_rpc.c" "srpc_selftest.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_timer lwip)
