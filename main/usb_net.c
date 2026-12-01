/*
 * USB network adapter facing the camera.
 *
 *   camera (USB host)                     ESP32-S3 (USB device)
 *   [ NIC, MAC=host_mac ] <-- USB net --> [ lwIP netif "usb", MAC=own_mac, CONFIG_BMP_USB_IP/24 ]
 *                                         [ DHCP server -> CONFIG_BMP_CAMERA_IP ]
 *
 * We don't know which USB network class the camera's host stack accepts, so
 * (in ECM_RNDIS builds) the device presents one of several *profiles*, picked
 * per boot:
 *
 *   0 ecm-adapter  CDC-ECM, universally administered MAC -> Linux names it ethX,
 *                  like a real USB Ethernet adapter
 *   1 rndis-phone  RNDIS, locally administered MAC -> usb0, like Android tethering
 *   2 ecm-local    CDC-ECM, locally administered MAC -> usb0
 *
 * Auto-probe: once the host has configured the device, if no frame arrives
 * within CONFIG_BMP_USB_PROBE_S the next untried profile is saved to NVS and
 * the chip restarts (one round per power-on). A profile that ever carried
 * traffic is remembered as good and never auto-abandoned. Override with
 * GET :8080/usb?profile=N[&pin=1] or reset with ?auto=1.
 *
 * NCM builds (CONFIG_TINYUSB_NET_MODE_NCM) use esp_tinyusb's own glue and have
 * one fixed profile.
 *
 * esp_tinyusb only ships NCM glue + descriptors; for ECM/RNDIS we implement
 * TinyUSB's tud_network_* callbacks and descriptors ourselves. TinyUSB is not
 * thread safe, so TX frames are queued and pushed from the TinyUSB task
 * (usbd_defer_func), kicked again on every transfer-complete event.
 */
#include <stdatomic.h>
#include <string.h>
#include "esp_attr.h"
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
#include "nvs.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tusb.h"
#include "bmp.h"

#if CONFIG_TINYUSB_NET_MODE_NCM
#include "tinyusb_net.h"
#elif CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
#include "class/net/net_device.h"
#include "device/dcd.h"
#include "device/usbd_pvt.h"
#else
#error "Select CONFIG_TINYUSB_NET_MODE_ECM_RNDIS or CONFIG_TINYUSB_NET_MODE_NCM"
#endif

static const char *TAG = "usb_net";

/* ------------------------------------------------------------------ profiles */

typedef enum { CLS_ECM, CLS_RNDIS, CLS_NCM } nic_class_t;
typedef struct {
    nic_class_t cls;
    bool universal_mac;
    const char *name;
} usb_profile_t;

#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
static const usb_profile_t s_profiles[] = {
    {CLS_ECM, true, "ecm-adapter"},
    {CLS_RNDIS, false, "rndis-phone"},
    {CLS_ECM, false, "ecm-local"},
};
#else
static const usb_profile_t s_profiles[] = {
    {CLS_NCM, true, "ncm"},
};
#endif
#define N_PROFILES ((int)(sizeof(s_profiles) / sizeof(s_profiles[0])))

/* survives the esp_restart() between profiles; reset on power-on */
#define PROBE_MAGIC 0x05B9F00Du
typedef struct {
    uint32_t magic;
    uint32_t tried;    /* bitmask of profiles tried without traffic this power cycle */
    uint32_t selftest; /* /usb?selftest=1: probe ignores rx, 10 s timeout, until power-off */
} probe_state_t;
static __NOINIT_ATTR probe_state_t s_probe;

static int s_profile;
static bool s_pinned, s_good;
static const char *s_probe_result = "pending";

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

static void nvs_load(void)
{
    nvs_handle_t h;
    uint8_t v;
    if (nvs_open("usb", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    if (nvs_get_u8(h, "profile", &v) == ESP_OK && v < N_PROFILES) {
        s_profile = v;
    }
    if (nvs_get_u8(h, "pinned", &v) == ESP_OK) {
        s_pinned = v;
    }
    if (nvs_get_u8(h, "good", &v) == ESP_OK) {
        s_good = v;
    }
    nvs_close(h);
}

static esp_err_t nvs_save(int profile, bool pinned, bool good)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("usb", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_u8(h, "profile", (uint8_t)profile);
    nvs_set_u8(h, "pinned", pinned);
    nvs_set_u8(h, "good", good);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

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

/* ------------------------------------------------------------------ ECM / RNDIS glue */
#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS

#define TXQ_LEN 24
typedef struct {
    uint8_t *buf;
    uint16_t len;
} txf_t;

static QueueHandle_t s_txq;
static atomic_bool s_kick_pending;
/* ECM: TinyUSB may report can_xmit before the host selected data alt 1 (e.g. after
 * re-enumeration), so only transmit once the host proved the data interface is
 * active: packet filter request or first received frame. Reset on (de)attach. */
static bool s_ecm_active;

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
    if (s_profiles[s_profile].cls == CLS_ECM && !s_ecm_active) {
        return; /* stays queued; kicked again when the interface becomes active */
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
    if (!s_ecm_active) {
        s_ecm_active = true;
        tx_kick(NULL);
    }
    deliver_rx(src, size);
    tud_network_recv_renew();
    return true;
}

void tud_network_init_cb(void)
{
}

/* CDC-ECM SET_ETHERNET_PACKET_FILTER: the host's cdc_ether driver has bound */
void tud_network_set_packet_filter_cb(uint16_t filter)
{
    s_st.host_bound++;
    ESP_LOGI(TAG, "host set ECM packet filter 0x%04x (driver bound)", filter);
    s_ecm_active = true;
    tx_kick(NULL); /* we are in the TinyUSB task */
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
enum { STR_LANG, STR_MANUF, STR_PRODUCT, STR_SERIAL, STR_NET, STR_MAC, STR_COUNT };
#define EP_NOTIF      0x81
#define EP_OUT        0x02
#define EP_IN         0x82
#define CFG_ECM_LEN   (TUD_CONFIG_DESC_LEN + TUD_CDC_ECM_DESC_LEN)
#define CFG_RNDIS_LEN (TUD_CONFIG_DESC_LEN + TUD_RNDIS_DESC_LEN)

static const uint8_t s_cfg_ecm[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, CFG_ECM_LEN, 0, 500),
    TUD_CDC_ECM_DESCRIPTOR(0, STR_NET, STR_MAC, EP_NOTIF, 64, EP_OUT, EP_IN, 64, CFG_TUD_NET_MTU),
};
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
    .bcdDevice = 0x0100,
    .iManufacturer = STR_MANUF,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};
static char s_mac_str[13], s_serial_str[13];
static const char *s_strings[STR_COUNT];

static esp_err_t nic_start(tinyusb_config_t *cfg)
{
    const usb_profile_t *p = &s_profiles[s_profile];
    s_txq = xQueueCreate(TXQ_LEN, sizeof(txf_t));
    xTaskCreate(tx_watchdog_task, "usb_txwd", 2560, NULL, 3, NULL);
    memcpy(tud_network_mac_address, s_host_mac, 6);
    snprintf(s_mac_str, sizeof(s_mac_str), "%02X%02X%02X%02X%02X%02X", MAC2STR(s_host_mac));
    snprintf(s_serial_str, sizeof(s_serial_str), "%02X%02X%02X%02X%02X%02X", MAC2STR(s_own_mac));
    static const char langid[] = {0x09, 0x04};
    s_strings[STR_LANG] = langid;
    s_strings[STR_MANUF] = CONFIG_TINYUSB_DESC_MANUFACTURER_STRING;
    s_strings[STR_PRODUCT] = CONFIG_TINYUSB_DESC_PRODUCT_STRING;
    s_strings[STR_SERIAL] = s_serial_str;
    s_strings[STR_NET] = p->cls == CLS_RNDIS ? "RNDIS network" : "CDC Ethernet";
    s_strings[STR_MAC] = s_mac_str;
    s_dev_desc.bcdDevice = 0x0100 + s_profile; /* visible in lsusb, handy when debugging */

    cfg->descriptor.device = &s_dev_desc;
    cfg->descriptor.string = s_strings;
    cfg->descriptor.string_count = STR_COUNT;
    cfg->descriptor.full_speed_config = p->cls == CLS_RNDIS ? s_cfg_rndis : s_cfg_ecm;
    return tinyusb_driver_install(cfg);
}

/* ------------------------------------------------------------------ NCM (esp_tinyusb glue) */
#else

static esp_err_t ncm_rx(void *buffer, uint16_t len, void *ctx)
{
    deliver_rx(buffer, len);
    return ESP_OK;
}

static esp_err_t nic_send(void *buffer, size_t len)
{
    if (!tud_ready()) {
        s_st.tx_drop++;
        return ESP_OK;
    }
    if (tinyusb_net_send_sync(buffer, len, NULL, pdMS_TO_TICKS(100)) != ESP_OK) {
        s_st.tx_drop++;
    } else {
        s_st.tx_frames++;
        s_st.tx_bytes += len;
    }
    return ESP_OK;
}

static esp_err_t nic_start(tinyusb_config_t *cfg)
{
    ESP_ERROR_CHECK(tinyusb_driver_install(cfg));
    tinyusb_net_config_t net = {.on_recv_callback = ncm_rx};
    memcpy(net.mac_addr, s_host_mac, 6);
    return tinyusb_net_init(&net);
}

#endif

/* ------------------------------------------------------------------ auto-probe */

static uint32_t probe_rx(void)
{
    return s_probe.selftest ? 0 : s_st.rx_frames;
}

static void probe_task(void *arg)
{
    const int timeout_ms = s_probe.selftest ? 10000 : CONFIG_BMP_USB_PROBE_S * 1000;
    for (;;) {
        while (!tud_mounted()) {
            vTaskDelay(pdMS_TO_TICKS(250));
        }
        ESP_LOGI(TAG, "host configured us (profile %s), waiting up to %ds for traffic%s", s_profiles[s_profile].name,
                 timeout_ms / 1000, s_probe.selftest ? " [SELFTEST: ignoring rx]" : "");
        int waited = 0;
        while (tud_mounted() && probe_rx() == 0 && waited < timeout_ms) {
            vTaskDelay(pdMS_TO_TICKS(250));
            waited += 250;
        }
        if (!tud_mounted()) {
            continue; /* unplugged before we could tell; start over on next mount */
        }
        if (probe_rx()) {
            ESP_LOGI(TAG, "profile %s works: first frame after %d ms", s_profiles[s_profile].name, waited);
            s_probe_result = "traffic";
            s_probe.tried = 0;
            if (!s_good) {
                s_good = true;
                nvs_save(s_profile, s_pinned, true);
            }
            break;
        }

        ESP_LOGW(TAG, "profile %s: configured but no frames in %ds (ecm driver bound: %s)", s_profiles[s_profile].name,
                 timeout_ms / 1000, s_st.host_bound ? "yes" : "no/n.a.");
        if (s_pinned) {
            s_probe_result = "no traffic (pinned)";
            break;
        }
        if (s_good) {
            s_probe_result = "no traffic (profile worked before; /usb?auto=1 to re-probe)";
            break;
        }
        s_probe.tried |= 1u << s_profile;
        int next = -1;
        for (int i = 0; i < N_PROFILES; i++) {
            if (!(s_probe.tried & (1u << i))) {
                next = i;
                break;
            }
        }
        if (next < 0 && s_profile == 0) {
            s_probe_result = "no traffic with any profile";
            ESP_LOGE(TAG, "no profile got traffic this power cycle; staying on %s", s_profiles[0].name);
            break;
        }
        if (next < 0) {
            next = 0; /* exhausted: fall back to the default and stop there */
            ESP_LOGE(TAG, "no profile got traffic; returning to %s", s_profiles[0].name);
        } else {
            ESP_LOGW(TAG, "switching to profile %s and restarting", s_profiles[next].name);
        }
        nvs_save(next, false, false);
        vTaskDelay(pdMS_TO_TICKS(300)); /* let the log reach the ring */
        esp_restart();
    }
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ public */

static void on_usb_event(tinyusb_event_t *e, void *arg)
{
    static const char *names[] = {"ATTACHED", "DETACHED", "SUSPENDED", "RESUMED"};
#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
    if (e->id == TINYUSB_EVENT_ATTACHED || e->id == TINYUSB_EVENT_DETACHED) {
        s_ecm_active = false;
    }
#endif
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

void usb_net_profile_info(usb_net_profile_info_t *out)
{
    out->index = s_profile;
    out->count = N_PROFILES;
    out->name = s_profiles[s_profile].name;
    out->pinned = s_pinned;
    out->good = s_good;
    out->tried = s_probe.tried;
    out->probe = s_probe_result;
    memcpy(out->host_mac, s_host_mac, 6);
}

const char *usb_net_profile_name(int i)
{
    return i >= 0 && i < N_PROFILES ? s_profiles[i].name : NULL;
}

esp_err_t usb_net_select_profile(int profile, bool pin)
{
    if (profile < 0 || profile >= N_PROFILES) {
        return ESP_ERR_INVALID_ARG;
    }
    s_probe.tried = 0;
    s_probe.selftest = 0;
    return nvs_save(profile, pin, false);
}

esp_err_t usb_net_reprobe(void)
{
    s_probe.tried = 0;
    s_probe.selftest = 0;
    return nvs_save(0, false, false);
}

esp_err_t usb_net_selftest(void)
{
    esp_err_t err = usb_net_reprobe();
    s_probe.selftest = 1;
    return err;
}

void usb_net_set_dns(const esp_netif_dns_info_t *dns)
{
    if (s_netif && dns->ip.u_addr.ip4.addr) {
        esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, (esp_netif_dns_info_t *)dns);
    }
}

esp_err_t usb_net_start(void)
{
    if (s_probe.magic != PROBE_MAGIC || esp_reset_reason() == ESP_RST_POWERON) {
        s_probe.magic = PROBE_MAGIC;
        s_probe.tried = 0;
        s_probe.selftest = 0;
    }
    nvs_load();
    const usb_profile_t *p = &s_profiles[s_profile];

    /* ESP_MAC_ETH is a universally administered address no other interface uses */
    uint8_t eth[6];
    ESP_ERROR_CHECK(esp_read_mac(eth, ESP_MAC_ETH));
    esp_derive_local_mac(s_own_mac, eth);
    s_own_mac[5] ^= 0x55; /* keep it distinct from a local host MAC derived the same way */
    if (p->universal_mac) {
        memcpy(s_host_mac, eth, 6);
    } else {
        esp_derive_local_mac(s_host_mac, eth);
    }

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

    xTaskCreate(probe_task, "usb_probe", 3072, NULL, 3, NULL);

    ESP_LOGI(TAG, "usb nic profile %d/%d '%s'%s%s, host mac " MACSTR ", own " IPSTR " (tried mask 0x%lx)", s_profile,
             N_PROFILES, p->name, s_pinned ? " [pinned]" : "", s_good ? " [known good]" : "", MAC2STR(s_host_mac),
             IP2STR(&ip_info.ip), (unsigned long)s_probe.tried);
    return ESP_OK;
}
