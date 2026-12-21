idf_component_register(SRCS radio.c radio_web.c radio_defaults.c
                       INCLUDE_DIRS .
                       PRIV_REQUIRES platform_config lwip esp_timer esp_common freertos esp_http_server mdns esp_netif esp_wifi app_update)
