/*
 * WiFi: APSTA. The SoftAP is always available (field fallback); STA joins the
 * configured network (NVS "wifi/ssid","wifi/pass", else Kconfig defaults).
 */
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "nvs.h"
#include "bmp.h"

static const char *TAG = "wifi";
static esp_netif_t *s_sta, *s_ap;
static char s_ssid[33], s_hostname[33], s_ap_ssid[33];
static TimerHandle_t s_retry;
static int s_backoff_ms = 1000;

static void load_sta(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    strlcpy(s_hostname, CONFIG_BMP_HOSTNAME, sizeof(s_hostname));
    strlcpy(ssid, CONFIG_BMP_STA_SSID, ssid_len);
    strlcpy(pass, CONFIG_BMP_STA_PASS, pass_len);
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) == ESP_OK) {
        size_t hl = sizeof(s_hostname);
        if (nvs_get_str(h, "host", s_hostname, &hl) != ESP_OK || !s_hostname[0]) {
            strlcpy(s_hostname, CONFIG_BMP_HOSTNAME, sizeof(s_hostname));
        }
        size_t l = ssid_len;
        if (nvs_get_str(h, "ssid", ssid, &l) == ESP_OK) {
            l = pass_len;
            if (nvs_get_str(h, "pass", pass, &l) != ESP_OK) {
                pass[0] = 0;
            }
        }
        nvs_close(h);
    }
}

esp_err_t wifi_save_sta(const char *ssid, const char *pass, const char *host)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open("wifi", NVS_READWRITE, &h), TAG, "nvs");
    esp_err_t err = nvs_set_str(h, "ssid", ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", pass);
    }
    if (err == ESP_OK && host && host[0]) {
        err = nvs_set_str(h, "host", host);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void retry_cb(TimerHandle_t t)
{
    esp_wifi_connect();
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_ssid[0]) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        ESP_LOGW(TAG, "sta disconnected (reason %d), retry in %d ms", e->reason, s_backoff_ms);
        xTimerChangePeriod(s_retry, pdMS_TO_TICKS(s_backoff_ms), 0);
        xTimerStart(s_retry, 0);
        if (s_backoff_ms < 30000) {
            s_backoff_ms *= 2;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        s_backoff_ms = 1000;
        ESP_LOGI(TAG, "sta got ip " IPSTR, IP2STR(&e->ip_info.ip));
        esp_netif_dns_info_t dns;
        if (esp_netif_get_dns_info(s_sta, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK) {
            usb_net_set_dns(&dns);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *e = data;
        ESP_LOGI(TAG, "ap client " MACSTR " joined", MAC2STR(e->mac));
    }
}

const char *wifi_hostname(void)
{
    return s_hostname;
}

void wifi_status(char *sta_ssid, size_t ssid_len, esp_ip4_addr_t *sta_ip, esp_ip4_addr_t *ap_ip, int *rssi)
{
    esp_netif_ip_info_t ip = {0};
    strlcpy(sta_ssid, s_ssid, ssid_len);
    esp_netif_get_ip_info(s_sta, &ip);
    *sta_ip = ip.ip;
    ap_ip->addr = 0;
    if (s_ap && esp_netif_get_ip_info(s_ap, &ip) == ESP_OK) {
        *ap_ip = ip.ip;
    }
    wifi_ap_record_t ap;
    *rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

esp_err_t wifi_start(void)
{
    char pass[65];
    load_sta(s_ssid, sizeof(s_ssid), pass, sizeof(pass));
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s-%02x%02x", CONFIG_BMP_AP_SSID, mac[4], mac[5]);

    s_sta = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(s_sta, s_hostname);
#if CONFIG_BMP_AP_ENABLE
    s_ap = esp_netif_create_default_wifi_ap();
#endif
    s_retry = xTimerCreate("wifi_retry", pdMS_TO_TICKS(1000), pdFALSE, NULL, retry_cb);

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

#if CONFIG_BMP_AP_ENABLE
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    wifi_config_t ap = {
        .ap =
            {
                .password = CONFIG_BMP_AP_PASS,
                .channel = CONFIG_BMP_AP_CHANNEL,
                .max_connection = 4,
                .authmode = strlen(CONFIG_BMP_AP_PASS) >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
            },
    };
    strlcpy((char *)ap.ap.ssid, s_ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(s_ap_ssid);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
#else
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
#endif

    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, s_ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, pass, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));

    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE); /* latency over power, we're on camera power */
    ESP_LOGI(TAG, "ap '%s' up, sta ssid '%s', hostname %s", CONFIG_BMP_AP_ENABLE ? s_ap_ssid : "-", s_ssid, s_hostname);
    return ESP_OK;
}
