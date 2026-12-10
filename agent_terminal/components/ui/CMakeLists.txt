idf_component_register(SRCS "ui.c" "ui_draw.c" "ui_font.c"
                       INCLUDE_DIRS "include"
                       REQUIRES display sensor relay net llm task esp_timer)
