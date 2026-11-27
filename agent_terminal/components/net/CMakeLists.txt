idf_component_register(SRCS "net.c" "captive_dns.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_timer lwip esp_http_client)
