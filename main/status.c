/*
 * Proxy's own status/config/debug server on CONFIG_BMP_STATUS_PORT.
 *   GET  /                 status page + WiFi form
 *   GET  /status           JSON
 *   GET  /probe            GET http://camera/control/api/v1/system via the USB link
 *   POST /wifi             ssid, pass[, hostname] -> NVS, reboot
 *   POST /ota              raw app image -> inactive slot, reboot (ota.c)
 *   GET  /log              log ring (current + previous boots)
 *   GET  /loglevel?tag=usb_net&level=debug   (tag "*" = all)
 *   GET  /coredump         ELF core dump of the last crash; DELETE erases it
 *   GET  /usb[?profile=N[&pin=1] | ?auto=1]   USB class profile (see usb_net.c)
 *   POST /reboot
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_core_dump.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "bmp.h"

static const char *TAG = "status";

static bool coredump_present(size_t *size)
{
    size_t addr = 0, sz = 0;
    if (esp_core_dump_image_get(&addr, &sz) != ESP_OK) {
        return false;
    }
    if (size) {
        *size = sz;
    }
    return true;
}

static esp_err_t h_status(httpd_req_t *req)
{
    char ssid[33], buf[1400];
    esp_ip4_addr_t sta, ap;
    int rssi;
    wifi_status(ssid, sizeof(ssid), &sta, &ap, &rssi);
    esp_ip4_addr_t cam = {.addr = camera_ip()};
    usb_net_stats_t u;
    usb_net_stats(&u);
    usb_net_profile_info_t pi;
    usb_net_profile_info(&pi);
    size_t cd = 0;
    bool has_cd = coredump_present(&cd);
    snprintf(
        buf, sizeof(buf),
        "{\"uptime_s\":%lld,\"reset_reason\":\"%s\",\"firmware\":\"%s\",\"hostname\":\"%s\","
        "\"free_heap\":%lu,\"min_free_heap\":%lu,\"free_internal\":%lu,\"min_free_internal\":%lu,\"coredump_bytes\":%u,"
        "\"wifi\":{\"sta_ssid\":\"%s\",\"sta_ip\":\"" IPSTR "\",\"rssi\":%d,\"ap_ip\":\"" IPSTR "\"},"
        "\"usb\":{\"profile\":\"%s\",\"profile_index\":%d,\"pinned\":%s,\"known_good\":%s,\"tried_mask\":%lu,"
        "\"probe\":\"%s\",\"host_mac\":\"" MACSTR
        "\",\"host_bound\":%lu,\"mounted\":%s,\"suspended\":%s,\"attached\":%lu,\"detached\":%lu,\"suspends\":%lu,"
        "\"leases\":%lu,\"camera_ip\":\"" IPSTR "\",\"rx_frames\":%lu,\"rx_bytes\":%llu,"
        "\"rx_drop\":%lu,\"tx_frames\":%lu,\"tx_bytes\":%llu,\"tx_drop\":%lu},"
        "\"relay\":{\"ports\":\"%s\",\"active\":%d,\"total\":%lu}}\n",
        esp_timer_get_time() / 1000000, dbglog_reset_reason(), ota_running_info(), wifi_hostname(),
        (unsigned long)esp_get_free_heap_size(), (unsigned long)esp_get_minimum_free_heap_size(),
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), has_cd ? (unsigned)cd : 0, ssid,
        IP2STR(&sta), rssi, IP2STR(&ap), pi.name, pi.index, pi.pinned ? "true" : "false", pi.good ? "true" : "false",
        (unsigned long)pi.tried, pi.probe, MAC2STR(pi.host_mac), (unsigned long)u.host_bound,
        u.mounted ? "true" : "false", u.suspended_now ? "true" : "false", (unsigned long)u.attached,
        (unsigned long)u.detached, (unsigned long)u.suspended, (unsigned long)u.leases, IP2STR(&cam),
        (unsigned long)u.rx_frames, (unsigned long long)u.rx_bytes, (unsigned long)u.rx_drop,
        (unsigned long)u.tx_frames, (unsigned long long)u.tx_bytes, (unsigned long)u.tx_drop, CONFIG_BMP_FWD_PORTS,
        relay_active(), (unsigned long)relay_total());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t h_probe(httpd_req_t *req)
{
    char url[96], body[2048];
    esp_ip4_addr_t cam = {.addr = camera_ip()};
    snprintf(url, sizeof(url), "http://" IPSTR "/control/api/v1/system", IP2STR(&cam));
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = 3000};
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    int n = 0, code = 0;
    esp_err_t err = esp_http_client_open(c, 0);
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(c);
        code = esp_http_client_get_status_code(c);
        n = esp_http_client_read_response(c, body, sizeof(body) - 1);
        n = n < 0 ? 0 : n;
    }
    body[n] = 0;
    esp_http_client_cleanup(c);
    httpd_resp_set_type(req, "text/plain");
    char hdr[160];
    snprintf(hdr, sizeof(hdr), "GET %s -> %s %d\n\n", url, err == ESP_OK ? "HTTP" : esp_err_to_name(err), code);
    httpd_resp_sendstr_chunk(req, hdr);
    httpd_resp_sendstr_chunk(req, body);
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t h_log(httpd_req_t *req)
{
    static char chunk[1024];
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    uint32_t pos = dbglog_oldest();
    size_t n;
    while ((n = dbglog_read(&pos, chunk, sizeof(chunk))) > 0) {
        if (httpd_resp_send_chunk(req, chunk, (ssize_t)n) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_loglevel(httpd_req_t *req)
{
    char q[96], tag[32] = "*", lvl[16] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "tag", tag, sizeof(tag));
        httpd_query_key_value(q, "level", lvl, sizeof(lvl));
    }
    static const char *names[] = {"none", "error", "warn", "info", "debug", "verbose"};
    for (int i = 0; i < 6; i++) {
        if (!strcmp(lvl, names[i])) {
            esp_log_level_set(tag, (esp_log_level_t)i);
            ESP_LOGI(TAG, "log level %s=%s", tag, names[i]);
            return httpd_resp_sendstr(req, "ok\n");
        }
    }
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                               "usage: /loglevel?tag=<tag|*>&level=none|error|warn|info|debug|verbose");
}

static esp_err_t h_coredump(httpd_req_t *req)
{
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no core dump");
    }
    const esp_partition_t *p =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    if (!p) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no coredump partition");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"coredump.elf\"");
    static char buf[2048];
    for (size_t off = 0; off < size; off += sizeof(buf)) {
        size_t n = size - off < sizeof(buf) ? size - off : sizeof(buf);
        if (esp_partition_read(p, addr - p->address + off, buf, n) != ESP_OK ||
            httpd_resp_send_chunk(req, buf, (ssize_t)n) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_coredump_delete(httpd_req_t *req)
{
    esp_err_t err = esp_core_dump_image_erase();
    return err == ESP_OK ? httpd_resp_sendstr(req, "erased\n")
                         : httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
}

static void urldecode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') {
            *o++ = ' ';
        } else if (*s == '%' && isxdigit((int)s[1]) && isxdigit((int)s[2])) {
            char h[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

static void reboot_task(void *p)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static esp_err_t h_reboot(httpd_req_t *req)
{
    httpd_resp_sendstr(req, "rebooting\n");
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

/* GET /usb                     -> profiles + current state
 * GET /usb?profile=N[&pin=1]    -> select profile (pin = disable auto-probe), reboot
 * GET /usb?auto=1               -> re-enable auto-probe from profile 0, reboot
 * GET /usb?selftest=1           -> like auto, but the probe ignores rx (exercise the cycle) */
static esp_err_t h_usb(httpd_req_t *req)
{
    char q[64], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        esp_err_t err = ESP_ERR_INVALID_ARG;
        if (httpd_query_key_value(q, "auto", v, sizeof(v)) == ESP_OK && !strcmp(v, "1")) {
            err = usb_net_reprobe();
        } else if (httpd_query_key_value(q, "selftest", v, sizeof(v)) == ESP_OK && !strcmp(v, "1")) {
            err = usb_net_selftest();
        } else if (httpd_query_key_value(q, "profile", v, sizeof(v)) == ESP_OK) {
            char pin[4] = "0";
            httpd_query_key_value(q, "pin", pin, sizeof(pin));
            char *end;
            long idx = strtol(v, &end, 10);
            if (end != v && *end == 0) {
                err = usb_net_select_profile((int)idx, !strcmp(pin, "1"));
            }
        }
        if (err != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "usage: /usb?profile=N[&pin=1] | /usb?auto=1");
        }
        ESP_LOGI(TAG, "usb profile change requested: %s", q);
        return h_reboot(req);
    }
    usb_net_profile_info_t pi;
    usb_net_profile_info(&pi);
    char buf[512];
    int n =
        snprintf(buf, sizeof(buf),
                 "{\"current\":%d,\"pinned\":%s,\"known_good\":%s,\"tried_mask\":%lu,\"probe\":\"%s\",\"profiles\":[",
                 pi.index, pi.pinned ? "true" : "false", pi.good ? "true" : "false", (unsigned long)pi.tried, pi.probe);
    for (int i = 0; i < pi.count && n < (int)sizeof(buf) - 40; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%s\"%s\"", i ? "," : "", usb_net_profile_name(i));
    }
    snprintf(buf + n, sizeof(buf) - n, "]}\n");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t h_wifi(httpd_req_t *req)
{
    char body[384] = {0}, ssid[100] = {0}, pass[200] = {0}, host[64] = {0};
    if (req->content_len >= sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "too long");
    }
    int got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n <= 0) {
            return ESP_FAIL;
        }
        got += n;
    }
    if (httpd_query_key_value(body, "forget", ssid, sizeof(ssid)) == ESP_OK) {
        urldecode(ssid);
        esp_err_t err = wifi_forget(ssid);
        if (err == ESP_ERR_NOT_FOUND) {
            return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not a saved network (built-ins can't be forgotten)");
        }
        if (err != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "nvs write failed");
        }
        ESP_LOGI(TAG, "forgot sta network '%s', rebooting", ssid);
        return h_reboot(req);
    }
    if (httpd_query_key_value(body, "ssid", ssid, sizeof(ssid)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid missing");
    }
    httpd_query_key_value(body, "pass", pass, sizeof(pass));
    httpd_query_key_value(body, "hostname", host, sizeof(host));
    urldecode(ssid);
    urldecode(pass);
    urldecode(host);
    if (strlen(ssid) > 32 || strlen(pass) > 64 || strlen(host) > 32) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid/pass/hostname too long");
    }
    for (char *c = host; *c; c++) {
        if (!isalnum((int)*c) && *c != '-') {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "hostname: [a-z0-9-] only");
        }
    }
    if (wifi_save_sta(ssid, pass, host) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "nvs write failed");
    }
    ESP_LOGI(TAG, "saved sta network '%s' hostname '%s', rebooting", ssid, host[0] ? host : wifi_hostname());
    return h_reboot(req);
}

static esp_err_t h_wifi_list(httpd_req_t *req)
{
    char buf[640];
    int n = wifi_list_json(buf, sizeof(buf) - 1);
    buf[n++] = '\n';
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static const char INDEX[] =
    "<!doctype html><meta name=viewport content='width=device-width'><title>bm-proxy</title>"
    "<style>body{font:14px monospace;margin:16px;max-width:48em}input{font:inherit}pre{white-space:pre-wrap}</style>"
    "<h3>bm-proxy</h3><pre id=s>...</pre>"
    "<p><a href=/probe>probe camera</a> &middot; <a id=c>camera API docs</a> &middot; <a href=/log>log</a>"
    " &middot; <a href=/coredump>coredump</a>"
    "<h4>WiFi networks</h4><p>joins the strongest known network in range</p><ul id=w></ul>"
    "<form method=post action=/wifi>"
    "<input name=ssid placeholder=ssid required> <input name=pass type=password placeholder=password> "
    "<input name=hostname placeholder=hostname> <button>add + reboot</button></form>"
    "<script>c.href='http://'+location.hostname+'/control/documentation.html';"
    "fetch('/status').then(r=>r.json()).then(j=>s.textContent=JSON.stringify(j,null,1));"
    "fetch('/wifi').then(r=>r.json()).then(l=>l.forEach(n=>{let i=document.createElement('li');"
    "i.textContent=n.ssid+' ('+n.source+(n.current?', current':'')+') ';if(n.source=='saved'){"
    "let f=document.createElement('form');f.method='post';f.action='/wifi';f.style.display='inline';"
    "let h=document.createElement('input');h.type='hidden';h.name='forget';h.value=n.ssid;"
    "let b=document.createElement('button');b.textContent='forget + reboot';f.append(h,b);i.append(f)}"
    "w.append(i)}))</script>";

/* Stack headroom per task. Task stacks live on the heap, so an overflow silently
 * corrupts a neighbouring heap block; the watcher logs into the crash-proof ring. */
#define STACK_LOW 256

static esp_err_t h_tasks(httpd_req_t *req)
{
    static TaskStatus_t ts[40];
    static char buf[(40 * 48) + 64];
    UBaseType_t n = uxTaskGetSystemState(ts, sizeof(ts) / sizeof(ts[0]), NULL);
    int len = snprintf(buf, sizeof(buf), "%-16s %5s %s\n", "task", "prio", "min_free_stack");
    for (UBaseType_t i = 0; i < n && len < (int)sizeof(buf) - 48; i++) {
        len += snprintf(buf + len, sizeof(buf) - len, "%-16s %5u %lu\n", ts[i].pcTaskName,
                        (unsigned)ts[i].uxCurrentPriority, (unsigned long)ts[i].usStackHighWaterMark);
    }
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, buf, len);
}

static void stack_watch_task(void *arg)
{
    static TaskStatus_t ts[40];
    static uint32_t warned[40]; /* lowest value already reported, by slot */
    for (;;) {
        UBaseType_t n = uxTaskGetSystemState(ts, sizeof(ts) / sizeof(ts[0]), NULL);
        for (UBaseType_t i = 0; i < n; i++) {
            uint32_t hwm = ts[i].usStackHighWaterMark;
            uint32_t slot = ts[i].xTaskNumber % 40;
            if (hwm < STACK_LOW && (warned[slot] == 0 || hwm < warned[slot])) {
                warned[slot] = hwm ? hwm : 1;
                ESP_LOGE(TAG, "task %s: only %lu bytes of stack left", ts[i].pcTaskName, (unsigned long)hwm);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX, sizeof(INDEX) - 1);
}

esp_err_t status_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CONFIG_BMP_STATUS_PORT;
    cfg.ctrl_port = 32769;
    cfg.max_open_sockets = 4;
    cfg.max_uri_handlers = 16;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 6144;
    cfg.recv_wait_timeout = 15;
    httpd_handle_t h;
    ESP_RETURN_ON_ERROR(httpd_start(&h, &cfg), TAG, "httpd_start");
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = h_index},
        {.uri = "/status", .method = HTTP_GET, .handler = h_status},
        {.uri = "/probe", .method = HTTP_GET, .handler = h_probe},
        {.uri = "/wifi", .method = HTTP_POST, .handler = h_wifi},
        {.uri = "/wifi", .method = HTTP_GET, .handler = h_wifi_list},
        {.uri = "/ota", .method = HTTP_POST, .handler = ota_post_handler},
        {.uri = "/log", .method = HTTP_GET, .handler = h_log},
        {.uri = "/loglevel", .method = HTTP_GET, .handler = h_loglevel},
        {.uri = "/coredump", .method = HTTP_GET, .handler = h_coredump},
        {.uri = "/coredump", .method = HTTP_DELETE, .handler = h_coredump_delete},
        {.uri = "/reboot", .method = HTTP_POST, .handler = h_reboot},
        {.uri = "/usb", .method = HTTP_GET, .handler = h_usb},
        {.uri = "/tasks", .method = HTTP_GET, .handler = h_tasks},
    };
    xTaskCreate(stack_watch_task, "stack_watch", 3072, NULL, 1, NULL);
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(h, &uris[i]);
    }
    return ESP_OK;
}
