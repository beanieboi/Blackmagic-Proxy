/*
 * WiFi: APSTA. The SoftAP is always available (field fallback). The STA knows several
 * networks and joins the strongest one in range:
 *   - up to WIFI_NVS_MAX saved at runtime (POST :8080/wifi), most recent first
 *   - up to two built in via Kconfig (CONFIG_BMP_STA_SSID / CONFIG_BMP_STA2_SSID), e.g.
 *     from a gitignored sdkconfig.local, so site credentials stay out of the repo
 * Each (re)connect starts with a scan; on disconnect we back off and rescan, so the
 * device follows whichever known network is present (bench vs. onsite).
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

#define WIFI_NVS_MAX   4
#define WIFI_NETS_MAX  (WIFI_NVS_MAX + 2)
#define SCAN_MAX       24
#define BACKOFF_MAX_MS 30000

typedef struct {
    char ssid[33];
    char pass[65];
    bool builtin;
} net_t;

static const char *TAG = "wifi";
static esp_netif_t *s_sta, *s_ap;
static net_t s_nets[WIFI_NETS_MAX];
static int s_nnets;
static char s_ssid[33]; /* network currently joined / being joined */
static char s_hostname[33], s_ap_ssid[33];
static TimerHandle_t s_retry;
static int s_backoff_ms = 1000;

static void add_net(const char *ssid, const char *pass, bool builtin)
{
    if (!ssid[0] || s_nnets >= WIFI_NETS_MAX) {
        return;
    }
    for (int i = 0; i < s_nnets; i++) {
        if (!strcmp(s_nets[i].ssid, ssid)) {
            return; /* first one wins: saved entries are loaded before the built-ins */
        }
    }
    net_t *n = &s_nets[s_nnets++];
    strlcpy(n->ssid, ssid, sizeof(n->ssid));
    strlcpy(n->pass, pass, sizeof(n->pass));
    n->builtin = builtin;
}

static void nvs_key(char *k, size_t len, const char *base, int i)
{
    snprintf(k, len, "%s%d", base, i);
}

/* NVS list: ssid0/pass0 .. ssid3/pass3; legacy single "ssid"/"pass" is read as entry 0 */
static int nvs_load(nvs_handle_t h, net_t *out)
{
    int n = 0;
    for (int i = 0; i < WIFI_NVS_MAX; i++) {
        char k[8];
        size_t l = sizeof(out[n].ssid);
        nvs_key(k, sizeof(k), "ssid", i);
        if (nvs_get_str(h, k, out[n].ssid, &l) != ESP_OK || !out[n].ssid[0]) {
            continue;
        }
        l = sizeof(out[n].pass);
        nvs_key(k, sizeof(k), "pass", i);
        if (nvs_get_str(h, k, out[n].pass, &l) != ESP_OK) {
            out[n].pass[0] = 0;
        }
        n++;
    }
    size_t l = sizeof(out[0].ssid);
    if (n == 0 && nvs_get_str(h, "ssid", out[0].ssid, &l) == ESP_OK && out[0].ssid[0]) {
        l = sizeof(out[0].pass);
        if (nvs_get_str(h, "pass", out[0].pass, &l) != ESP_OK) {
            out[0].pass[0] = 0;
        }
        n = 1;
    }
    return n;
}

static esp_err_t nvs_store(nvs_handle_t h, const net_t *nets, int n)
{
    esp_err_t err = ESP_OK;
    for (int i = 0; i < WIFI_NVS_MAX && err == ESP_OK; i++) {
        char ks[8], kp[8];
        nvs_key(ks, sizeof(ks), "ssid", i);
        nvs_key(kp, sizeof(kp), "pass", i);
        if (i < n) {
            err = nvs_set_str(h, ks, nets[i].ssid);
            if (err == ESP_OK) {
                err = nvs_set_str(h, kp, nets[i].pass);
            }
        } else {
            nvs_erase_key(h, ks);
            nvs_erase_key(h, kp);
        }
    }
    nvs_erase_key(h, "ssid"); /* legacy single entry, now migrated */
    nvs_erase_key(h, "pass");
    return err == ESP_OK ? nvs_commit(h) : err;
}

static void load_config(void)
{
    strlcpy(s_hostname, CONFIG_BMP_HOSTNAME, sizeof(s_hostname));
    s_nnets = 0;
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) == ESP_OK) {
        size_t hl = sizeof(s_hostname);
        if (nvs_get_str(h, "host", s_hostname, &hl) != ESP_OK || !s_hostname[0]) {
            strlcpy(s_hostname, CONFIG_BMP_HOSTNAME, sizeof(s_hostname));
        }
        net_t saved[WIFI_NVS_MAX];
        int n = nvs_load(h, saved);
        for (int i = 0; i < n; i++) {
            add_net(saved[i].ssid, saved[i].pass, false);
        }
        nvs_close(h);
    }
    add_net(CONFIG_BMP_STA_SSID, CONFIG_BMP_STA_PASS, true);
    add_net(CONFIG_BMP_STA2_SSID, CONFIG_BMP_STA2_PASS, true);
}

/* add a saved network (or move it to the front / update its password); optionally set the hostname */
esp_err_t wifi_save_sta(const char *ssid, const char *pass, const char *host)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open("wifi", NVS_READWRITE, &h), TAG, "nvs");
    net_t old[WIFI_NVS_MAX], nets[WIFI_NVS_MAX];
    int n_old = nvs_load(h, old), n = 0;
    strlcpy(nets[n].ssid, ssid, sizeof(nets[n].ssid));
    strlcpy(nets[n].pass, pass, sizeof(nets[n].pass));
    n++;
    for (int i = 0; i < n_old && n < WIFI_NVS_MAX; i++) {
        if (strcmp(old[i].ssid, ssid) != 0) {
            nets[n++] = old[i];
        }
    }
    esp_err_t err = ESP_OK;
    if (host && host[0]) {
        err = nvs_set_str(h, "host", host);
    }
    if (err == ESP_OK) {
        err = nvs_store(h, nets, n);
    }
    nvs_close(h);
    return err;
}

/* remove a saved network; built-in ones can't be forgotten (ESP_ERR_NOT_FOUND) */
esp_err_t wifi_forget(const char *ssid)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open("wifi", NVS_READWRITE, &h), TAG, "nvs");
    net_t old[WIFI_NVS_MAX], nets[WIFI_NVS_MAX];
    int n_old = nvs_load(h, old), n = 0;
    for (int i = 0; i < n_old; i++) {
        if (strcmp(old[i].ssid, ssid) != 0) {
            nets[n++] = old[i];
        }
    }
    esp_err_t err = n == n_old ? ESP_ERR_NOT_FOUND : nvs_store(h, nets, n);
    nvs_close(h);
    return err;
}

/* JSON array of known networks (no passwords) */
int wifi_list_json(char *out, size_t len)
{
    int o = snprintf(out, len, "[");
    for (int i = 0; i < s_nnets && o < (int)len; i++) {
        o += snprintf(out + o, len - o, "%s{\"ssid\":\"%s\",\"source\":\"%s\",\"current\":%s}", i ? "," : "",
                      s_nets[i].ssid, s_nets[i].builtin ? "builtin" : "saved",
                      !strcmp(s_nets[i].ssid, s_ssid) ? "true" : "false");
    }
    if (o < (int)len) {
        o += snprintf(out + o, len - o, "]");
    }
    return o < (int)len ? o : (int)len - 1;
}

static void retry_backoff(void)
{
    xTimerChangePeriod(s_retry, pdMS_TO_TICKS(s_backoff_ms), 0);
    xTimerStart(s_retry, 0);
    if (s_backoff_ms < BACKOFF_MAX_MS) {
        s_backoff_ms *= 2;
    }
}

static void start_scan(void)
{
    wifi_scan_config_t sc = {.show_hidden = false};
    esp_err_t err = esp_wifi_scan_start(&sc, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan start failed: %s, retry in %d ms", esp_err_to_name(err), s_backoff_ms);
        retry_backoff();
    }
}

static void retry_cb(TimerHandle_t t)
{
    start_scan();
}

/* scan finished: join the strongest known network in range */
static void on_scan_done(void)
{
    static wifi_ap_record_t recs[SCAN_MAX];
    uint16_t n = SCAN_MAX;
    if (esp_wifi_scan_get_ap_records(&n, recs) != ESP_OK) {
        n = 0;
    }
    const net_t *best = NULL;
    int best_rssi = -128;
    for (uint16_t r = 0; r < n; r++) {
        for (int i = 0; i < s_nnets; i++) {
            if (!strcmp((const char *)recs[r].ssid, s_nets[i].ssid) && recs[r].rssi > best_rssi) {
                best = &s_nets[i];
                best_rssi =
                    recs[r].rssi; // NOLINT(bugprone-signed-char-misuse,cert-str34-c): rssi is a signed dBm value
            }
        }
    }
    if (!best) {
        ESP_LOGW(TAG, "none of %d known networks in range (%u APs seen), rescan in %d ms", s_nnets, n, s_backoff_ms);
        s_ssid[0] = 0;
        retry_backoff();
        return;
    }
    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, best->ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, best->pass, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = best->pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    strlcpy(s_ssid, best->ssid, sizeof(s_ssid));
    ESP_LOGI(TAG, "joining '%s' (%s, rssi %d)", best->ssid, best->builtin ? "builtin" : "saved", best_rssi);
    if (esp_wifi_set_config(WIFI_IF_STA, &sta) != ESP_OK || esp_wifi_connect() != ESP_OK) {
        retry_backoff();
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_nnets) {
            start_scan();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        on_scan_done();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        ESP_LOGW(TAG, "sta disconnected from '%s' (reason %d), rescan in %d ms", s_ssid, e->reason, s_backoff_ms);
        retry_backoff();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        s_backoff_ms = 1000;
        ESP_LOGI(TAG, "sta got ip " IPSTR " on '%s'", IP2STR(&e->ip_info.ip), s_ssid);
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
    load_config();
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

    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE); /* latency over power, we're on camera power */
    ESP_LOGI(TAG, "ap '%s' up, %d known network(s), hostname %s", CONFIG_BMP_AP_ENABLE ? s_ap_ssid : "-", s_nnets,
             s_hostname);
    for (int i = 0; i < s_nnets; i++) {
        ESP_LOGI(TAG, "  known: '%s' (%s)", s_nets[i].ssid, s_nets[i].builtin ? "builtin" : "saved");
    }
    return ESP_OK;
}
