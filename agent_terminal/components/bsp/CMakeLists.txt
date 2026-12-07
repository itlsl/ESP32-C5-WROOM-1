idf_component_register(SRCS "bsp.c"
                       INCLUDE_DIRS "include"
                       REQUIRES driver esp_driver_i2c esp_driver_gpio esp_driver_ledc nvs_flash esp_timer)
