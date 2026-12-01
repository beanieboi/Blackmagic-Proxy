/*
 * L4 relay: accept TCP on every configured port (all WiFi interfaces) and
 * splice it to camera_ip():port over the USB link. Protocol-agnostic, so
 * HTTP, HTTPS (end-to-end TLS) and WebSockets pass through untouched. The
 * camera only ever sees CONFIG_BMP_USB_IP as peer, so it needs no gateway.
 */
#include <errno.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "bmp.h"

#define RELAY_MAX_CONN    12
#define RELAY_BUF         2920
#define CONNECT_TIMEOUT_S 3
#define SEND_TIMEOUT_S    30
#define RELAY_STACK       3072 /* measured peak ~860 B (/tasks) */
#define DRAIN_IDLE_S      5    /* after client EOF: close once the camera is quiet this long */

static const char *TAG = "relay";
static SemaphoreHandle_t s_slots;
static QueueHandle_t s_jobs; /* accepted connections -> worker pool */
static _Atomic int s_active;
static _Atomic uint32_t s_total;

typedef struct {
    int fd;
    uint16_t port;
} conn_arg_t;

int relay_active(void)
{
    return s_active;
}

uint32_t relay_total(void)
{
    return s_total;
}

static void tune(int fd)
{
    int one = 1, idle = 30, intvl = 10, cnt = 3;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    struct timeval tv = {.tv_sec = SEND_TIMEOUT_S};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int connect_camera(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_in sa = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = camera_ip(),
    };
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (r < 0 && errno != EINPROGRESS) {
        goto fail;
    }
    if (r < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds); // NOLINT(clang-analyzer-security.ArrayBound): lwIP FD_SETSIZE covers all its fds
        struct timeval tv = {.tv_sec = CONNECT_TIMEOUT_S};
        if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0) {
            errno = ETIMEDOUT;
            goto fail;
        }
        int soerr = 0;
        socklen_t l = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &l);
        if (soerr) {
            errno = soerr;
            goto fail;
        }
    }
    fcntl(fd, F_SETFL, fl);
    return fd;
fail:
    close(fd);
    return -1;
}

static bool send_all(int fd, const uint8_t *buf, int len)
{
    while (len > 0) {
        int n = send(fd, buf, len, 0);
        if (n <= 0) {
            return false;
        }
        buf += n;
        len -= n;
    }
    return true;
}

/* splice one accepted client to the camera until both directions are closed */
static void relay_conn(conn_arg_t a, uint8_t *buf)
{
    int fds[2] = {a.fd, -1};

    fds[1] = connect_camera(a.port);
    if (fds[1] < 0) {
        ESP_LOGW(TAG, ":%u camera connect failed: %s", a.port, strerror(errno));
        goto out;
    }
    tune(fds[0]);
    tune(fds[1]);

    /*
     * Never send a FIN on a socket we keep open (no shutdown(SHUT_WR)). If the peer's FIN
     * then arrives, lwIP moves the pcb to TIME_WAIT while our netconn still points at it;
     * when the pcb pool or heap runs dry, tcp_alloc() -> tcp_kill_timewait() frees that pcb
     * without telling the netconn, and our later close() is a use-after-free / double free.
     * So: camera EOF -> close both (graceful, queued data still goes out; the camera pcb is
     * the passive closer). Client EOF -> stop reading the client, keep relaying the camera's
     * response until it closes or goes idle, then close both.
     */
    bool client_eof = false;
    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fds[1], &rfds); // NOLINT(clang-analyzer-security.ArrayBound): lwIP FD_SETSIZE covers all its fds
        if (!client_eof) {
            FD_SET(fds[0], &rfds); // NOLINT(clang-analyzer-security.ArrayBound): lwIP FD_SETSIZE covers all its fds
        }
        struct timeval idle = {.tv_sec = DRAIN_IDLE_S};
        int maxfd = fds[0] > fds[1] ? fds[0] : fds[1];
        int r = select(maxfd + 1, &rfds, NULL, NULL, client_eof ? &idle : NULL);
        if (r <= 0) {
            break; /* error, or camera idle after the client finished */
        }
        for (int i = 0; i < 2; i++) {
            if (!FD_ISSET(fds[i], &rfds)) {
                continue;
            }
            int n = recv(fds[i], buf, RELAY_BUF, 0);
            if (n > 0) {
                if (!send_all(fds[!i], buf, n)) {
                    goto out;
                }
            } else if (n == 0 && i == 0) {
                client_eof = true;
            } else {
                goto out; /* camera EOF or error */
            }
        }
    }
out:
    for (int i = 0; i < 2; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
    }
}

/* Fixed worker pool: no per-connection task create/delete (stack churn, per-thread lwIP
 * semaphores freed with the task) and a fixed memory footprint. */
static void worker_task(void *p)
{
    uint8_t *buf = p;
    conn_arg_t a;
    for (;;) {
        xQueueReceive(s_jobs, &a, portMAX_DELAY);
        relay_conn(a, buf);
        s_active--;
        xSemaphoreGive(s_slots);
    }
}

static void listen_task(void *p)
{
    uint16_t port = (uint16_t)(uintptr_t)p;
    int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls < 0) {
        ESP_LOGE(TAG, "socket :%u failed: %s", port, strerror(errno));
        vTaskDelete(NULL);
        return;
    }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(ls, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(ls, 4) < 0) {
        ESP_LOGE(TAG, "listen :%u failed: %s", port, strerror(errno));
        close(ls);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "listening :%u -> camera:%u", port, port);

    for (;;) {
        xSemaphoreTake(s_slots, portMAX_DELAY);
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int fd = accept(ls, (struct sockaddr *)&peer, &pl);
        if (fd < 0) {
            xSemaphoreGive(s_slots);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        /* Don't relay what arrives from the camera side back to the camera */
        struct sockaddr_in local;
        socklen_t ll = sizeof(local);
        getsockname(fd, (struct sockaddr *)&local, &ll);
        esp_netif_ip_info_t usb_ip;
        if (esp_netif_get_ip_info(usb_net_netif(), &usb_ip) == ESP_OK && local.sin_addr.s_addr == usb_ip.ip.addr) {
            close(fd);
            xSemaphoreGive(s_slots);
            continue;
        }
        conn_arg_t a = {.fd = fd, .port = port};
        s_active++;
        s_total++;
        char ip[16];
        inet_ntoa_r(peer.sin_addr, ip, sizeof(ip));
        ESP_LOGI(TAG, ":%u %s connected (%d active)", port, ip, s_active);
        xQueueSend(s_jobs, &a, portMAX_DELAY); /* never blocks: a slot implies an idle worker */
    }
}

esp_err_t relay_start(void)
{
    s_slots = xSemaphoreCreateCounting(RELAY_MAX_CONN, RELAY_MAX_CONN);
    s_jobs = xQueueCreate(RELAY_MAX_CONN, sizeof(conn_arg_t));
    if (!s_slots || !s_jobs) {
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < RELAY_MAX_CONN; i++) {
        uint8_t *buf = malloc(RELAY_BUF);
        if (!buf || xTaskCreate(worker_task, "relay_conn", RELAY_STACK, buf, 5, NULL) != pdPASS) {
            free(buf);
            ESP_LOGE(TAG, "worker %d: out of memory", i);
            return ESP_ERR_NO_MEM;
        }
    }
    char ports[] = CONFIG_BMP_FWD_PORTS;
    for (char *save, *tok = strtok_r(ports, ", ", &save); tok; tok = strtok_r(NULL, ", ", &save)) {
        long port = strtol(tok, NULL, 10);
        if (port <= 0 || port > 65535 || port == CONFIG_BMP_STATUS_PORT) {
            ESP_LOGE(TAG, "bad forward port '%s'", tok);
            continue;
        }
        xTaskCreate(listen_task, "relay_listen", 3072, (void *)(uintptr_t)port, 5, NULL);
    }
    return ESP_OK;
}
