/*
 * Debug logging that works without a cable:
 *  - every ESP_LOG line and esp_rom_printf (TinyUSB traces) is mirrored into a ring
 *    buffer in .noinit RAM, so it survives panics/WDT/soft resets
 *  - GET :8080/log dumps the ring (incl. the previous boot's tail)
 *  - TCP :2323 streams it live (`nc bmcam.local 2323`)
 *  - UART0 keeps getting everything as usual
 * The vprintf hook only memcpy()s under a spinlock; network I/O happens in
 * a separate task, so logging from the lwIP thread can't deadlock.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "bmp.h"

#define RING_SIZE  (24 * 1024)
#define RING_MAGIC 0xB10C1095u
#define LIVE_PORT  2323
#define LIVE_MAX   2

typedef struct {
    uint32_t magic;
    uint32_t wpos; /* total bytes ever written; index = wpos % RING_SIZE */
    uint32_t boots;
    char buf[RING_SIZE];
} ring_t;

static __NOINIT_ATTR ring_t s_ring; /* .noinit DRAM: survives panic/WDT/soft reset */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_uart_vprintf;

static void ring_write(const char *p, size_t n)
{
    portENTER_CRITICAL_SAFE(&s_mux);
    for (size_t i = 0; i < n; i++) {
        s_ring.buf[s_ring.wpos++ % RING_SIZE] = p[i];
    }
    portEXIT_CRITICAL_SAFE(&s_mux);
}

/* copy out up to len bytes starting at *pos; advances *pos, skips data that was overwritten */
size_t dbglog_read(uint32_t *pos, char *out, size_t len)
{
    portENTER_CRITICAL_SAFE(&s_mux);
    uint32_t w = s_ring.wpos;
    if (w - *pos > RING_SIZE) {
        *pos = w - RING_SIZE;
    }
    size_t n = 0;
    while (*pos != w && n < len) {
        out[n++] = s_ring.buf[(*pos)++ % RING_SIZE];
    }
    portEXIT_CRITICAL_SAFE(&s_mux);
    return n;
}

uint32_t dbglog_oldest(void)
{
    uint32_t w = s_ring.wpos;
    return w > RING_SIZE ? w - RING_SIZE : 0;
}

static int log_vprintf(const char *fmt, va_list ap)
{
    char line[256];
    va_list cp;
    va_copy(cp, ap);
    int n = vsnprintf(line, sizeof(line), fmt, cp);
    va_end(cp);
    if (n > 0) {
        ring_write(line, n < sizeof(line) ? n : sizeof(line) - 1);
    }
    return s_uart_vprintf(fmt, ap);
}

/* ROM printf channel 2 (free: no USB-Serial-JTAG console). Catches esp_rom_printf,
 * which TinyUSB uses for its debug output (also from ISRs) and early boot code. */
static void IRAM_ATTR rom_putc(char c)
{
    portENTER_CRITICAL_SAFE(&s_mux);
    s_ring.buf[s_ring.wpos++ % RING_SIZE] = c;
    portEXIT_CRITICAL_SAFE(&s_mux);
}

static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    default: return "other";
    }
}

const char *dbglog_reset_reason(void)
{
    return reset_reason_str(esp_reset_reason());
}

static void live_task(void *arg)
{
    int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls < 0) {
        ESP_LOGE("dbglog", "live log socket failed: %s", strerror(errno));
        vTaskDelete(NULL);
        return;
    }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(LIVE_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(ls, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(ls, 1) < 0) {
        ESP_LOGE("dbglog", "live log listen failed: %s", strerror(errno));
        close(ls);
        vTaskDelete(NULL);
        return;
    }
    fcntl(ls, F_SETFL, fcntl(ls, F_GETFL, 0) | O_NONBLOCK);
    int cl[LIVE_MAX] = {-1, -1};
    uint32_t pos[LIVE_MAX];
    static char chunk[1024];

    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd >= 0) {
            int slot = -1;
            for (int i = 0; i < LIVE_MAX && slot < 0; i++) {
                if (cl[i] < 0) {
                    slot = i;
                }
            }
            if (slot < 0) {
                close(fd);
            } else {
                fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
                cl[slot] = fd;
                pos[slot] = dbglog_oldest(); /* replay history first */
            }
        }
        for (int i = 0; i < LIVE_MAX; i++) {
            if (cl[i] < 0) {
                continue;
            }
            for (;;) {
                uint32_t p = pos[i];
                size_t n = dbglog_read(&p, chunk, sizeof(chunk));
                if (!n) {
                    break;
                }
                int s = send(cl[i], chunk, n, 0);
                if (s < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    break; /* retry later from the same position */
                }
                if (s <= 0) {
                    close(cl[i]);
                    cl[i] = -1;
                    break;
                }
                pos[i] += s;
            }
            /* detect closed peer */
            char c;
            if (cl[i] >= 0 && recv(cl[i], &c, 1, MSG_DONTWAIT) == 0) {
                close(cl[i]);
                cl[i] = -1;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void dbglog_init(void)
{
    if (s_ring.magic != RING_MAGIC || esp_reset_reason() == ESP_RST_POWERON) {
        memset(&s_ring, 0, sizeof(s_ring));
        s_ring.magic = RING_MAGIC;
    }
    s_ring.boots++;
    s_uart_vprintf = esp_log_set_vprintf(log_vprintf);
    esp_rom_install_channel_putc(2, rom_putc);
    char hdr[96];
    int n = snprintf(hdr, sizeof(hdr), "\n===== boot #%lu, reset reason: %s =====\n", (unsigned long)s_ring.boots,
                     dbglog_reset_reason());
    ring_write(hdr, n);
}

void dbglog_start_live(void)
{
    xTaskCreate(live_task, "dbglog_live", 3072, NULL, 2, NULL);
}
