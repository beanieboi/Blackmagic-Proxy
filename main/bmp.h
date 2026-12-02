#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"

/* usb_net.c: USB RNDIS NIC facing the camera, with DHCP server */
esp_err_t usb_net_start(void);
esp_netif_t *usb_net_netif(void);
bool usb_net_mounted(void);
void usb_net_set_dns(const esp_netif_dns_info_t *dns);

/* wifi.c: APSTA; STA creds from NVS, falling back to Kconfig */
esp_err_t wifi_start(void);
esp_err_t wifi_save_sta(const char *ssid, const char *pass, const char *host);
esp_err_t wifi_forget(const char *ssid);
int wifi_list_json(char *out, size_t len);
void wifi_status(char *sta_ssid, size_t ssid_len, esp_ip4_addr_t *sta_ip, esp_ip4_addr_t *ap_ip, int *rssi);

/* relay.c: TCP relay WiFi:port -> camera:port */
esp_err_t relay_start(void);
int relay_active(void);
uint32_t relay_total(void);

/* status.c: status/config HTTP server */
esp_err_t status_start(void);

uint32_t camera_ip(void);

/* ota.c */
#include "esp_http_server.h"
void ota_mark_valid(void);
const char *ota_running_info(void);
esp_err_t ota_post_handler(httpd_req_t *req);

/* dbglog.c */
void dbglog_init(void);
void dbglog_start_live(void);
size_t dbglog_read(uint32_t *pos, char *out, size_t len);
uint32_t dbglog_oldest(void);
const char *dbglog_reset_reason(void);

typedef struct {
    bool mounted, suspended_now;
    uint32_t attached, detached, suspended, leases;
    uint32_t rx_frames, rx_drop, tx_frames, tx_drop;
    uint64_t rx_bytes, tx_bytes;
} usb_net_stats_t;
void usb_net_stats(usb_net_stats_t *out);

void usb_net_host_mac(uint8_t out[6]);
const char *wifi_hostname(void);
