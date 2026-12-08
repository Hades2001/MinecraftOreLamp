idf_component_register(SRCS "makerhub.c" "ryzobee.c" "ryzobee_protocol.c" "ryzobee_ota.c"
                       INCLUDE_DIRS "."
                       REQUIRES "nvs_flash" "esp_event" "esp_netif" "esp_wifi" "esp_driver_uart" "json" "esp_timer" "lwip"
                       PRIV_REQUIRES "mqtt" "mbedtls" "app_update" "esp_http_client")
