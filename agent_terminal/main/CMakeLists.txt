idf_component_register(SRCS "app_main.c"
                       INCLUDE_DIRS "."
                       REQUIRES bsp audio display sensor relay net web app ui esp_adc
                       EMBED_FILES "assets/voice_test.pcm")
