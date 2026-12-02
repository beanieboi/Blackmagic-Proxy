#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "mdns.h"
#include "nvs_flash.h"
#include "bmp.h"

static const char *TAG = "bmp";

static void start_mdns(void)
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mdns init failed");
        return;
    }
    mdns_hostname_set(wifi_hostname());
    mdns_instance_name_set("Blackmagic camera proxy");
    mdns_service_add("Blackmagic camera", "_http", "_tcp", 80, NULL, 0);
    mdns_service_add("Blackmagic camera (TLS)", "_https", "_tcp", 443, NULL, 0);
    mdns_service_add("bm-proxy status", "_http", "_tcp", CONFIG_BMP_STATUS_PORT, NULL, 0);
}

void app_main(void); /* called by IDF startup, no header declares it */
void app_main(void)
{
    dbglog_init();
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ESP_ERROR_CHECK(usb_net_start());
    ESP_ERROR_CHECK(wifi_start());
    dbglog_start_live();
    ESP_ERROR_CHECK(relay_start());
    ESP_ERROR_CHECK(status_start());
    start_mdns();
    ota_mark_valid();

    ESP_LOGI(TAG, "up (reset: %s): camera expected at %s, forwarding ports %s, status on :%d, live log on :2323",
             dbglog_reset_reason(), CONFIG_BMP_CAMERA_IP, CONFIG_BMP_FWD_PORTS, CONFIG_BMP_STATUS_PORT);
}
