set(priv_requires lightsnapcast)
if(CONFIG_SNAPCLIENT_LED_VU_METER)
  list(APPEND priv_requires led_strip esp_driver_gpio)
endif()

idf_component_register(SRCS "led_vu.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES ${priv_requires})
