idf_component_register(SRCS "relay.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bsp esp_driver_gpio esp_timer nvs_flash)
