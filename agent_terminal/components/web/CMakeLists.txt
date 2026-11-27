idf_component_register(SRCS "web.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_server net relay sensor app bsp agent llm cjson task
                       EMBED_FILES "www/index.html"
                                  "www/app.css"
                                  "www/app.js"
                                  "www/chat.css"
                                  "www/chat.js"
                                  "www/provision.html"
                                  "www/provision.css"
                                  "www/provision.js"
                                  "www/netscan.js")
