/*
 * USB network adapter facing the camera.
 *
 *   camera (USB host)                     ESP32-S3 (USB device)
 *   [ NIC, MAC=host_mac ] <-- USB net --> [ lwIP netif "usb", MAC=own_mac, CONFIG_BMP_USB_IP/24 ]
 *                                         [ DHCP server -> CONFIG_BMP_CAMERA_IP ]
 *
 * RNDIS with a locally administered host MAC (Linux names it usb0, like Android
 * USB tethering). The Micro Studio Camera 4K G2 ignores CDC-ECM (binds the driver,
 * never sends a frame) and talks RNDIS.
 *
 * esp_tinyusb only ships NCM glue + descriptors; for RNDIS we implement
 * TinyUSB's tud_network_* callbacks and descriptors ourselves. TinyUSB is not
 * thread safe, so TX frames are queued and pushed from the TinyUSB task
 * (usbd_defer_func), kicked again on every transfer-complete event.
 */
#include <stdatomic.h>
#include <string.h>
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "dhcpserver/dhcpserver.h"
#include "dhcpserver/dhcpserver_options.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/esp_netif_net_stack.h"
#include "lwip/inet.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tusb.h"
#include "bmp.h"

#if !CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
#error "needs CONFIG_TINYUSB_NET_MODE_ECM_RNDIS"
#endif
#include "class/net/net_device.h"
#include "device/dcd.h"
#include "device/usbd_pvt.h"

static const char *TAG = "usb_net";

/* ------------------------------------------------------------------ state */

static esp_netif_t *s_netif;
static uint32_t s_cam_ip; /* network order; last address leased to the camera */
static usb_net_stats_t s_st;

/* Frame copies carry a header (len) and a canary after the payload, checked on free:
 * catches anything (lwIP, TinyUSB, us) writing past a frame, and says which path. */
#define FRAME_HDR    4
#define FRAME_CANARY 0xC0FFEE42u
static _Atomic uint32_t s_canary_hits;

static uint8_t *frame_alloc(size_t len)
{
    uint8_t *b = heap_caps_malloc_prefer(FRAME_HDR + len + sizeof(uint32_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    if (!b) {
        return NULL;
    }
    uint32_t c = FRAME_CANARY, l = len;
    memcpy(b, &l, sizeof(l));
    memcpy(b + FRAME_HDR + len, &c, sizeof(c));
    return b + FRAME_HDR;
}

static void frame_free(void *data, const char *path)
{
    uint8_t *b = (uint8_t *)data - FRAME_HDR;
    uint32_t l, c;
    memcpy(&l, b, sizeof(l));
    memcpy(&c, b + FRAME_HDR + l, sizeof(c));
    if (l > 2048 || c != FRAME_CANARY) {
        s_canary_hits++;
        esp_rom_printf("usb_net: %s frame %p len %lu overrun, canary 0x%08lx\n", path, data, (unsigned long)l,
                       (unsigned long)c);
    }
    free(b);
}
static uint8_t s_host_mac[6], s_own_mac[6];

/* "usb_net" at DEBUG level logs a one-line summary of every frame */
static void trace_frame(const char *dir, const uint8_t *f, size_t len)
{
    if (esp_log_level_get(TAG) < ESP_LOG_DEBUG || len < 14) {
        return;
    }
    uint16_t et = (f[12] << 8) | f[13];
    if (et == 0x0800 && len >= 34) {
        ESP_LOGD(TAG, "%s %u IPv4 proto %u %u.%u.%u.%u -> %u.%u.%u.%u", dir, (unsigned)len, f[23], f[26], f[27], f[28],
                 f[29], f[30], f[31], f[32], f[33]);
    } else {
        ESP_LOGD(TAG, "%s %u ethertype 0x%04x " MACSTR " -> " MACSTR, dir, (unsigned)len, et, MAC2STR(f + 6),
                 MAC2STR(f));
    }
}

/* frame from the camera -> lwIP (called in TinyUSB task) */
static void deliver_rx(const void *buffer, uint16_t len)
{
    if (!s_netif || len == 0) {
        return;
    }
    s_st.rx_frames++;
    s_st.rx_bytes += len;
    trace_frame("rx", buffer, len);
    void *copy = frame_alloc(len);
    if (!copy) {
        s_st.rx_drop++;
        return;
    }
    memcpy(copy, buffer, len);
    esp_netif_receive(s_netif, copy, len, NULL);
}

/* ------------------------------------------------------------------ RNDIS glue */

#define TXQ_LEN 24
typedef struct {
    uint8_t *buf;
    uint16_t len;
} txf_t;

static QueueHandle_t s_txq;
static atomic_bool s_kick_pending;

uint8_t tud_network_mac_address[6]; /* host-side MAC, used by RNDIS */

static void txq_flush(void)
{
    txf_t f;
    while (xQueueReceive(s_txq, &f, 0) == pdTRUE) {
        frame_free(f.buf, "tx");
        s_st.tx_drop++;
    }
}

/* runs in the TinyUSB task */
static void tx_kick(void *arg)
{
    atomic_store(&s_kick_pending, false);
    if (!tud_ready()) {
        txq_flush();
        return;
    }
    txf_t f;
    while (tud_network_can_xmit(0) && xQueueReceive(s_txq, &f, 0) == pdTRUE) {
        tud_network_xmit(f.buf, f.len); /* -> tud_network_xmit_cb copies + frees */
    }
}

static void schedule_kick(bool in_isr)
{
    if (!atomic_exchange(&s_kick_pending, true)) {
        usbd_defer_func(tx_kick, NULL, in_isr);
    }
}

/* TX watchdog: if TinyUSB's event queue was full, the deferred kick (or even the IN
 * completion) is dropped and TX would sit forever. Re-kick when frames wait but none
 * went out for a while; if that doesn't help either, the endpoint itself is wedged. */
static void tx_watchdog_task(void *arg)
{
    uint32_t last_tx = 0, stuck = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        uint32_t tx = s_st.tx_frames;
        if (!tud_ready() || uxQueueMessagesWaiting(s_txq) == 0 || tx != last_tx) {
            last_tx = tx;
            stuck = 0;
            continue;
        }
        stuck++;
        if (stuck == 1 || stuck % 20 == 0) {
            ESP_LOGW(TAG, "tx stalled: %u frames queued, can_xmit %d, kick pending %d (%lu x 500 ms)",
                     (unsigned)uxQueueMessagesWaiting(s_txq), tud_network_can_xmit(0), (int)s_kick_pending,
                     (unsigned long)stuck);
        }
        atomic_store(&s_kick_pending, false);
        schedule_kick(false);
    }
}

/* every queued TinyUSB event; an IN completion frees the endpoint -> push the next frame */
void tud_event_hook_cb(uint8_t rhport, uint32_t eventid, bool in_isr)
{
    if (eventid == DCD_EVENT_XFER_COMPLETE && s_txq &&
        (in_isr ? uxQueueMessagesWaitingFromISR(s_txq) : uxQueueMessagesWaiting(s_txq)) > 0) {
        schedule_kick(in_isr);
    }
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg)
{
    memcpy(dst, ref, arg);
    frame_free(ref, "tx");
    s_st.tx_frames++;
    s_st.tx_bytes += arg;
    return arg;
}

bool tud_network_recv_cb(const uint8_t *src, uint16_t size)
{
    if (s_st.rx_frames == 0) {
        ESP_LOGI(TAG, "first frame from the camera");
    }
    deliver_rx(src, size);
    tud_network_recv_renew();
    return true;
}

void tud_network_init_cb(void)
{
}

/* CDC-ECM only; TinyUSB's class driver references it */
void tud_network_set_packet_filter_cb(uint16_t filter)
{
}

static esp_err_t nic_send(void *buffer, size_t len)
{
    if (!tud_ready() || len > CFG_TUD_NET_MTU) {
        s_st.tx_drop++;
        return ESP_OK;
    }
    txf_t f = {.buf = frame_alloc(len), .len = (uint16_t)len};
    if (!f.buf) {
        s_st.tx_drop++;
        return ESP_OK;
    }
    memcpy(f.buf, buffer, len);
    if (xQueueSend(s_txq, &f, 0) != pdTRUE) {
        frame_free(f.buf, "tx");
        s_st.tx_drop++;
        return ESP_OK;
    }
    schedule_kick(false);
    return ESP_OK;
}

/* descriptors */
enum { STR_LANG, STR_MANUF, STR_PRODUCT, STR_SERIAL, STR_NET, STR_COUNT };
#define EP_NOTIF      0x81
#define EP_OUT        0x02
#define EP_IN         0x82
#define CFG_RNDIS_LEN (TUD_CONFIG_DESC_LEN + TUD_RNDIS_DESC_LEN)

static const uint8_t s_cfg_rndis[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, CFG_RNDIS_LEN, 0, 500),
    TUD_RNDIS_DESCRIPTOR(0, STR_NET, EP_NOTIF, 8, EP_OUT, EP_IN, 64),
};
static tusb_desc_device_t s_dev_desc = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC, /* IAD */
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = TINYUSB_ESPRESSIF_VID,
    .idProduct = 0x4000,
    .bcdDevice = 0x0101, /* same as the old rndis-phone profile, so the camera sees an unchanged device */
    .iManufacturer = STR_MANUF,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};
static char s_serial_str[13];
static const char *s_strings[STR_COUNT];

static esp_err_t nic_start(tinyusb_config_t *cfg)
{
    s_txq = xQueueCreate(TXQ_LEN, sizeof(txf_t));
    xTaskCreate(tx_watchdog_task, "usb_txwd", 2560, NULL, 3, NULL);
    memcpy(tud_network_mac_address, s_host_mac, 6);
    snprintf(s_serial_str, sizeof(s_serial_str), "%02X%02X%02X%02X%02X%02X", MAC2STR(s_own_mac));
    static const char langid[] = {0x09, 0x04};
    s_strings[STR_LANG] = langid;
    s_strings[STR_MANUF] = CONFIG_TINYUSB_DESC_MANUFACTURER_STRING;
    s_strings[STR_PRODUCT] = CONFIG_TINYUSB_DESC_PRODUCT_STRING;
    s_strings[STR_SERIAL] = s_serial_str;
    s_strings[STR_NET] = "RNDIS network";

    cfg->descriptor.device = &s_dev_desc;
    cfg->descriptor.string = s_strings;
    cfg->descriptor.string_count = STR_COUNT;
    cfg->descriptor.full_speed_config = s_cfg_rndis;
    return tinyusb_driver_install(cfg);
}

/* ------------------------------------------------------------------ public */

static void on_usb_event(tinyusb_event_t *e, void *arg)
{
    static const char *names[] = {"ATTACHED", "DETACHED", "SUSPENDED", "RESUMED"};
    switch (e->id) {
    case TINYUSB_EVENT_ATTACHED: s_st.attached++; break;
    case TINYUSB_EVENT_DETACHED: s_st.detached++; break;
    case TINYUSB_EVENT_SUSPENDED: s_st.suspended++; break;
    default: break;
    }
    ESP_LOGI(TAG, "usb event: %s", e->id < 4 ? names[e->id] : "?");
}

static void on_ip_assigned(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    const ip_event_assigned_ip_to_client_t *e = data;
    if (e->esp_netif != s_netif) {
        return;
    }
    s_cam_ip = e->ip.addr;
    s_st.leases++;
    ESP_LOGI(TAG, "camera leased " IPSTR " (mac " MACSTR ")", IP2STR(&e->ip), MAC2STR(e->mac));
}

static void l2_free(void *h, void *buffer)
{
    frame_free(buffer, "rx");
}

static esp_err_t netif_transmit(void *h, void *buffer, size_t len)
{
    trace_frame("tx", buffer, len);
    return nic_send(buffer, len);
}

esp_netif_t *usb_net_netif(void)
{
    return s_netif;
}

bool usb_net_mounted(void)
{
    return tud_mounted();
}

uint32_t camera_ip(void)
{
    return s_cam_ip;
}

void usb_net_stats(usb_net_stats_t *out)
{
    *out = s_st;
    out->mounted = tud_mounted();
    out->suspended_now = tud_suspended();
}

void usb_net_host_mac(uint8_t out[6])
{
    memcpy(out, s_host_mac, 6);
}

void usb_net_set_dns(const esp_netif_dns_info_t *dns)
{
    if (s_netif && dns->ip.u_addr.ip4.addr) {
        esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, (esp_netif_dns_info_t *)dns);
    }
}

esp_err_t usb_net_start(void)
{
    /* ESP_MAC_ETH is a universally administered address no other interface uses */
    uint8_t eth[6];
    ESP_ERROR_CHECK(esp_read_mac(eth, ESP_MAC_ETH));
    esp_derive_local_mac(s_own_mac, eth);
    s_own_mac[5] ^= 0x55; /* keep it distinct from a local host MAC derived the same way */
    esp_derive_local_mac(s_host_mac, eth);

    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(on_usb_event);
    ESP_ERROR_CHECK(nic_start(&tusb_cfg));

    static esp_netif_ip_info_t ip_info;
    ip_info.ip.addr = ipaddr_addr(CONFIG_BMP_USB_IP);
    ip_info.gw.addr = ip_info.ip.addr;
    ip_info.netmask.addr = ipaddr_addr("255.255.255.0");

    esp_netif_inherent_config_t base_cfg = {
        .flags = ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP,
        .ip_info = &ip_info,
        .if_key = "usb",
        .if_desc = "usb-nic",
        .route_prio = 5, /* never the default route while WiFi is up */
    };
    esp_netif_driver_ifconfig_t driver_cfg = {
        .handle = (void *)1,
        .transmit = netif_transmit,
        .driver_free_rx_buffer = l2_free,
    };
    struct esp_netif_netstack_config stack_cfg = {
        .lwip =
            {
                .init_fn = ethernetif_init,
                .input_fn = ethernetif_input,
            },
    };
    esp_netif_config_t cfg = {
        .base = &base_cfg,
        .driver = &driver_cfg,
        .stack = &stack_cfg,
    };
    s_netif = esp_netif_new(&cfg);
    if (!s_netif) {
        return ESP_FAIL;
    }
    esp_netif_set_mac(s_netif, s_own_mac);

    /* Hand out CONFIG_BMP_CAMERA_IP (+3 spare) to the camera */
    s_cam_ip = ipaddr_addr(CONFIG_BMP_CAMERA_IP);
    dhcps_lease_t lease = {.enable = true};
    lease.start_ip.addr = s_cam_ip;
    lease.end_ip.addr = htonl(ntohl(s_cam_ip) + 3);
    ESP_ERROR_CHECK(
        esp_netif_dhcps_option(s_netif, ESP_NETIF_OP_SET, ESP_NETIF_REQUESTED_IP_ADDRESS, &lease, sizeof(lease)));
    dhcps_offer_t offer = OFFER_DNS;
    ESP_ERROR_CHECK(
        esp_netif_dhcps_option(s_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer)));
    esp_netif_dns_info_t dns = {.ip.type = ESP_IPADDR_TYPE_V4};
    dns.ip.u_addr.ip4.addr = ipaddr_addr("1.1.1.1");
    esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &dns);

    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ASSIGNED_IP_TO_CLIENT, on_ip_assigned, NULL));

    esp_netif_action_start(s_netif, 0, 0, 0);

    /* Camera may stream/phone home through us */
    if (esp_netif_napt_enable(s_netif) != ESP_OK) {
        ESP_LOGW(TAG, "NAPT enable failed; camera won't have upstream internet");
    }

    ESP_LOGI(TAG, "usb nic rndis, host mac " MACSTR ", own " IPSTR, MAC2STR(s_host_mac), IP2STR(&ip_info.ip));
    return ESP_OK;
}
