idf_component_register(SRCS "display.c" "st77916_init.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bsp esp_driver_gpio esp_driver_spi esp_lcd)
