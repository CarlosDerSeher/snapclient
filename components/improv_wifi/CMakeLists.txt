cmake_minimum_required(VERSION 3.15)

# Improv Wi-Fi over the console serial line. The protocol (frame checks,
# commands, RPC responses) is the Improv SDK, a submodule: improv-sdk-cpp
# (https://github.com/improv-wifi/sdk-cpp). Its own CMakeLists isn't used,
# only its source.
idf_component_register(
   SRCS "improv_serial.cpp" "wifi_provisioning.c"
        "improv-sdk-cpp/src/improv.cpp"
   PRIV_INCLUDE_DIRS "improv-sdk-cpp/src" "priv_include"
   INCLUDE_DIRS "include"
   PRIV_REQUIRES driver esp_app_format esp_wifi esp_pm esp_timer network_interface web_auth
)
