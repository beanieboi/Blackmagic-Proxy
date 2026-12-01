idf_component_register(
    SRCS "main.c" "usb_net.c" "wifi.c" "relay.c" "status.c" "ota.c" "dbglog.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_netif esp_wifi esp_event nvs_flash lwip esp_http_server esp_http_client
                  esp_timer app_update esp_app_format espcoredump esp_partition
)
