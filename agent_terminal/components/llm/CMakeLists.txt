idf_component_register(SRCS "llm.c"
                       "llm_sse.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_client mbedtls cjson nvs_flash
                       EMBED_FILES "certs/minimax_ca.pem")
