idf_component_register(SRCS "factory_reset.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bsp net freertos nvs_flash)
