idf_component_register(SRCS "app_main.c"
                       INCLUDE_DIRS "."
                       REQUIRES bsp display sensor relay net web app ui agent llm task esp_adc)
