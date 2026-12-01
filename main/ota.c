/*
 * OTA over WiFi: POST the raw app image (build/bm-proxy.bin) to /ota.
 *   curl --data-binary @build/bm-proxy.bin http://bmcam.local:8080/ota
 * Written to the inactive OTA slot, validated, then reboot. With
 * CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE the new image boots as PENDING_VERIFY
 * and must call ota_mark_valid(), else the bootloader rolls back on next reset.
 */
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bmp.h"

static const char *TAG = "ota";

#define OTA_MAX_TIMEOUTS 3 /* x recv_wait_timeout (15 s) without data -> abort */

void ota_mark_valid(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "image in %s marked valid", run->label);
    }
}

const char *ota_running_info(void)
{
    static char buf[96];
    const esp_app_desc_t *d = esp_app_get_description();
    snprintf(buf, sizeof(buf), "%s %s %s %s", esp_ota_get_running_partition()->label, d->version, d->date, d->time);
    return buf;
}

static void reboot_task(void *p)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

esp_err_t ota_post_handler(httpd_req_t *req)
{
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no ota partition");
    }
    if (req->content_len <= 0 || req->content_len > part->size) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad image size");
    }
    esp_ota_handle_t h;
    esp_err_t err = esp_ota_begin(part, req->content_len, &h);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "receiving %u bytes into %s", (unsigned)req->content_len, part->label);

    static char buf[4096];
    size_t left = req->content_len;
    int timeouts = 0;
    while (left > 0) {
        int n = httpd_req_recv(req, buf, left < sizeof(buf) ? left : sizeof(buf));
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            /* a client that vanished without FIN would otherwise pin the (single) httpd task forever */
            if (++timeouts >= OTA_MAX_TIMEOUTS) {
                esp_ota_abort(h);
                ESP_LOGE(TAG, "upload stalled, aborted with %u bytes left", (unsigned)left);
                return ESP_FAIL;
            }
            continue;
        }
        timeouts = 0;
        if (n <= 0) {
            esp_ota_abort(h);
            ESP_LOGE(TAG, "receive failed");
            return ESP_FAIL;
        }
        if ((err = esp_ota_write(h, buf, n)) != ESP_OK) {
            esp_ota_abort(h);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        }
        left -= (size_t)n;
    }
    if ((err = esp_ota_end(h)) != ESP_OK) { /* verifies image + sha256 */
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
    }
    if ((err = esp_ota_set_boot_partition(part)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "ota ok -> %s, rebooting", part->label);
    httpd_resp_sendstr(req, "ok, rebooting\n");
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}
