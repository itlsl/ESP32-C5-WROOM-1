idf_component_register(SRCS "app_main.c"
                       INCLUDE_DIRS "."
                       REQUIRES bsp audio display sensor relay net web app ui agent llm task esp_adc esp_driver_pcnt
                       EMBED_FILES "assets/voice_test.pcm")
