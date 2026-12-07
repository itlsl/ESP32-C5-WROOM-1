idf_component_register(SRCS "web.c"
                       "web_auth.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_server net relay sensor app bsp agent llm cjson task
                                factory_reset mbedtls nvs_flash freertos app_update
                       EMBED_FILES "www/index.html"
                                  "www/app.css"
                                  "www/app.js"
                                  "www/chat.css"
                                  "www/chat.js"
                                  "www/login.html"
                                  "www/provision.html"
                                  "www/provision.css"
                                  "www/provision.js"
                                  "www/netscan.js")
