/* Wi-Fi, clock, and a small HTTPS client that keeps one connection open: to api.mistral.ai, or for a
 * moment after a call to another server (http_use).
 *
 * The client is hand-written (instead of esp_http_client) because the assistant needs three things
 * at once: a request body sent while it is still being recorded (chunked upload), a response read
 * slowly while it is being played (streamed speech), and the same connection reused for every step. */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_tls.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "mbedtls/platform.h"

#include "bephone.h"

static const char *TAG = "net";
#define MISTRAL "api.mistral.ai"
#define WIFI_UP BIT0

/* The server the one connection goes to. Only Mistral is ever sent the Mistral key. */
static const char *s_host = MISTRAL;

static EventGroupHandle_t s_ev;

/* ------------------------------------------------------------------ Wi-Fi
 * Up to two networks: the first is tried, and after WIFI_TRIES failed attempts in a row the other one
 * (if set), back and forth until one works. A network that was working is retried first after a drop. */
#define WIFI_TRIES 3
static int s_net;                      /* 0 = wifi_ssid, 1 = wifi_ssid2 */
static int s_fails;

static const char *net_ssid(int i)
{
    return i ? g_cfg.wifi_ssid2 : g_cfg.wifi_ssid;
}

static void wifi_use(int i)
{
    static wifi_config_t wc;
    memset(&wc, 0, sizeof wc);
    strlcpy((char *)wc.sta.ssid, net_ssid(i), sizeof wc.sta.ssid);
    strlcpy((char *)wc.sta.password, i ? g_cfg.wifi_pass2 : g_cfg.wifi_pass, sizeof wc.sta.password);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    s_net = i;
    s_fails = 0;
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        xEventGroupClearBits(s_ev, WIFI_UP);
        if (++s_fails >= WIFI_TRIES && g_cfg.wifi_ssid2[0]) {
            wifi_use(!s_net);
            ESP_LOGW(TAG, "wifi: trying %s", net_ssid(s_net));
        } else if (s_fails == 1) {
            ESP_LOGW(TAG, "wifi disconnected from %s (reason %d), retrying", net_ssid(s_net), d->reason);
        }
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_fails = 0;
        ESP_LOGI(TAG, "wifi connected to %s", net_ssid(s_net));
        xEventGroupSetBits(s_ev, WIFI_UP);
    }
}

const char *net_wifi_name(void)
{
    return net_ssid(s_net);
}

bool net_wifi_up(void)
{
    return s_ev && (xEventGroupGetBits(s_ev) & WIFI_UP);
}

/* ------------------------------------------------------------------ memory for TLS
 * The biggest thing TLS ever asks for is the buffer for one incoming record: up to 16.7 KB, whenever
 * the server sends a full-size one (the voice stream does). After a while no free stretch of memory
 * is that long any more, and the read fails in the middle of a sentence (seen on a call, 2026-12-08).
 * So one block of that size is set aside at start-up and lent to TLS for its large requests. */
#define TLS_RESERVE 16800
/* Every record buffer goes to the reserve, small ones too: while the voice streams, ordinary memory is
 * nearly all taken by the decoder and by Wi-Fi's own packet buffers, and even a 1.7 KB request has
 * failed there. One buffer at a time fits; a second one (sending while receiving) uses ordinary memory. */
#define TLS_LARGE 600
static uint8_t *s_reserve;
static atomic_flag s_reserve_busy = ATOMIC_FLAG_INIT;

static void *tls_calloc(size_t n, size_t size)
{
    size_t total = n * size;
    if (total > TLS_LARGE && total <= TLS_RESERVE && s_reserve && !atomic_flag_test_and_set(&s_reserve_busy)) {
        memset(s_reserve, 0, total);
        return s_reserve;
    }
    return calloc(n, size);
}

static void tls_free(void *p)
{
    if (p && p == s_reserve) {
        atomic_flag_clear(&s_reserve_busy);
        return;
    }
    free(p);
}

void net_start(void)
{
    s_reserve = malloc(TLS_RESERVE);
    mbedtls_platform_set_calloc_free(tls_calloc, tls_free);
    s_ev = xEventGroupCreate();
    setenv("TZ", "IST-5:30", 1);
    tzset();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    if (!g_cfg.wifi_ssid[0]) {
        ESP_LOGW(TAG, "no wifi set: use 'set wifi_ssid ..', 'set wifi_pass ..', then 'restart'");
        return;
    }
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_use(0);
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);      /* needed for Wi-Fi and Bluetooth to share the radio */

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
}

/* ------------------------------------------------------------------ HTTPS */
typedef struct {
    esp_tls_t *tls;
    bool open;
    int status;
    bool chunked;
    long clen;
    long chunk_left;
    bool body_done;
    bool will_close;
    uint8_t rb[1536];
    int rlen, rpos;
} http_t;

static http_t h;
static uint8_t s_cbuf[2100];
#ifdef CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
static esp_tls_client_session_t *s_sess;
#endif

void http_close(void)
{
    if (h.tls) {
        esp_tls_conn_destroy(h.tls);
        h.tls = NULL;
    }
    h.open = false;
}

/* Points the connection at another server (NULL = back to Mistral). `host` must stay valid: pass a
 * string constant. There is memory for one connection only, so the open one is closed first. */
void http_use(const char *host)
{
    if (!host) {
        host = MISTRAL;
    }
    if (strcmp(host, s_host) != 0) {
        http_close();
        s_host = host;
    }
}

bool http_connect(void)
{
    if (h.open) {
        return true;
    }
    if (!net_wifi_up()) {
        return false;
    }
    esp_tls_cfg_t cfg = {
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 12000,
#ifdef CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
        .client_session = s_sess,
#endif
    };
    h.tls = esp_tls_init();
    if (!h.tls) {
        return false;
    }
    if (esp_tls_conn_new_sync(s_host, strlen(s_host), 443, &cfg, h.tls) != 1) {
        ESP_LOGW(TAG, "cannot connect to %s", s_host);
        http_close();
#ifdef CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
        if (s_sess) {                           /* a stale ticket must not block the next try */
            esp_tls_free_client_session(s_sess);
            s_sess = NULL;
        }
#endif
        return false;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(h.tls, &fd) == ESP_OK && fd >= 0) {
        struct timeval tv = {.tv_sec = 20, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        tv.tv_sec = 10;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
#ifdef CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
    esp_tls_client_session_t *ns = esp_tls_get_client_session(h.tls);
    if (ns) {
        if (s_sess) {
            esp_tls_free_client_session(s_sess);
        }
        s_sess = ns;
    }
#endif
    h.open = true;
    h.rlen = h.rpos = 0;
    return true;
}

void http_idle_check(void)
{
    if (!h.open) {
        return;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(h.tls, &fd) != ESP_OK || fd < 0) {
        http_close();
        return;
    }
    fd_set r;
    FD_ZERO(&r);
    FD_SET(fd, &r);
    struct timeval tv = {0, 0};
    if (select(fd + 1, &r, NULL, NULL, &tv) > 0) {   /* nothing is expected while idle: the server is closing */
        http_close();
    }
}

bool http_write(const void *data, size_t len)
{
    const uint8_t *p = data;
    int waits = 0;
    while (len) {
        if (!h.open) {
            return false;
        }
        int r = esp_tls_conn_write(h.tls, p, len);
        if (r > 0) {
            p += r;
            len -= r;
            waits = 0;
        } else if ((r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) && ++waits < 1000) {
            vTaskDelay(1);
        } else {
            ESP_LOGW(TAG, "send failed (-0x%x)", -r);
            http_close();
            return false;
        }
    }
    return true;
}

bool http_start(const char *method, const char *path, const char *ctype, long content_len)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        bool reused = h.open;
        if (!http_connect()) {
            return false;
        }
        char hdr[400];
        bool mistral = strcmp(s_host, MISTRAL) == 0;       /* the key goes to Mistral and nowhere else */
        int n = snprintf(hdr, sizeof hdr,
                         "%s %s HTTP/1.1\r\nHost: %s\r\n%s%s%s"
                         "User-Agent: bephone\r\nAccept: */*\r\nContent-Type: %s\r\n",
                         method, path, s_host, mistral ? "Authorization: Bearer " : "",
                         mistral ? g_cfg.api_key : "", mistral ? "\r\n" : "", ctype);
        if (n < 0 || n > (int)sizeof hdr - 48) {
            ESP_LOGE(TAG, "request header too long");
            return false;
        }
        if (content_len >= 0) {
            n += snprintf(hdr + n, sizeof hdr - n, "Content-Length: %ld\r\n\r\n", content_len);
        } else {
            n += snprintf(hdr + n, sizeof hdr - n, "Transfer-Encoding: chunked\r\n\r\n");
        }
        h.rlen = h.rpos = 0;
        h.body_done = true;
        if (http_write(hdr, n)) {
            return true;
        }
        if (!reused) {
            return false;
        }
    }
    return false;
}

bool http_chunk(const void *data, size_t len)
{
    if (len == 0) {
        return true;
    }
    char pre[12];
    int pn = snprintf(pre, sizeof pre, "%x\r\n", (unsigned)len);
    if (pn + len + 2 <= sizeof s_cbuf) {       /* one write = one TLS record = one packet */
        memcpy(s_cbuf, pre, pn);
        memcpy(s_cbuf + pn, data, len);
        memcpy(s_cbuf + pn + len, "\r\n", 2);
        return http_write(s_cbuf, pn + len + 2);
    }
    return http_write(pre, pn) && http_write(data, len) && http_write("\r\n", 2);
}

bool http_end_chunks(void)
{
    return http_write("0\r\n\r\n", 5);
}

static int rb_fill(void)
{
    if (!h.open) {
        return -1;
    }
    for (int waits = 0; waits < 2000; waits++) {
        int r = esp_tls_conn_read(h.tls, h.rb, sizeof h.rb);
        if (r > 0) {
            h.rlen = r;
            h.rpos = 0;
            return r;
        }
        if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
            continue;
        }
        if (r != 0) {
            ESP_LOGW(TAG, "read failed (-0x%x)", -r);
        }
        return -1;
    }
    return -1;
}

static int rb_getc(void)
{
    if (h.rpos >= h.rlen && rb_fill() <= 0) {
        return -1;
    }
    return h.rb[h.rpos++];
}

/* Reads one line (without its line ending) into `line`; longer lines are cut but still consumed. */
static int rb_line(char *line, int max)
{
    int n = 0;
    for (;;) {
        int c = rb_getc();
        if (c < 0) {
            return -1;
        }
        if (c == '\n') {
            break;
        }
        if (c != '\r' && n < max - 1) {
            line[n++] = (char)c;
        }
    }
    line[n] = 0;
    return n;
}

static int rb_read(uint8_t *buf, int want)
{
    if (h.rpos >= h.rlen && rb_fill() <= 0) {
        return -1;
    }
    int n = h.rlen - h.rpos;
    if (n > want) {
        n = want;
    }
    memcpy(buf, h.rb + h.rpos, n);
    h.rpos += n;
    return n;
}

int http_read_status(void)
{
    char line[200];
    for (;;) {
        if (rb_line(line, sizeof line) < 0 || strncmp(line, "HTTP/1.", 7) != 0 || strlen(line) < 12) {
            http_close();
            return -1;
        }
        h.status = atoi(line + 9);
        h.chunked = false;
        h.clen = -1;
        h.will_close = false;
        h.chunk_left = 0;
        for (;;) {
            int n = rb_line(line, sizeof line);
            if (n < 0) {
                http_close();
                return -1;
            }
            if (n == 0) {
                break;
            }
            if (!strncasecmp(line, "content-length:", 15)) {
                h.clen = atol(line + 15);
            } else if (!strncasecmp(line, "transfer-encoding:", 18) && strcasestr(line + 18, "chunked")) {
                h.chunked = true;
            } else if (!strncasecmp(line, "connection:", 11) && strcasestr(line + 11, "close")) {
                h.will_close = true;
            }
        }
        if (h.status >= 200) {
            break;                           /* 1xx interim answers are skipped */
        }
    }
    h.body_done = (!h.chunked && h.clen == 0) || h.status == 204 || h.status == 304;
    return h.status;
}

int http_body_read(uint8_t *buf, int max)
{
    if (h.body_done) {
        return 0;
    }
    int n;
    if (h.chunked) {
        char line[40];
        if (h.chunk_left == 0) {
            if (rb_line(line, sizeof line) < 0) {
                goto fail;
            }
            h.chunk_left = strtol(line, NULL, 16);
            if (h.chunk_left <= 0) {                     /* last chunk, then optional trailers */
                for (;;) {
                    n = rb_line(line, sizeof line);
                    if (n < 0) {
                        goto fail;
                    }
                    if (n == 0) {
                        break;
                    }
                }
                h.body_done = true;
                return 0;
            }
        }
        n = rb_read(buf, max < h.chunk_left ? max : (int)h.chunk_left);
        if (n <= 0) {
            goto fail;
        }
        h.chunk_left -= n;
        if (h.chunk_left == 0 && rb_line(line, sizeof line) < 0) {   /* the line ending after the chunk */
            goto fail;
        }
        return n;
    }
    if (h.clen >= 0) {
        n = rb_read(buf, max < h.clen ? max : (int)h.clen);
        if (n <= 0) {
            goto fail;
        }
        h.clen -= n;
        if (h.clen == 0) {
            h.body_done = true;
        }
        return n;
    }
    n = rb_read(buf, max);                               /* no length given: the body ends with the connection */
    if (n <= 0) {
        h.body_done = true;
        h.will_close = true;
        return 0;
    }
    return n;
fail:
    http_close();
    return -1;
}

int http_read_all(char *buf, int max)
{
    int len = 0, n;
    uint8_t skip[128];
    for (;;) {
        if (len < max - 1) {
            n = http_body_read((uint8_t *)buf + len, max - 1 - len);
        } else {
            n = http_body_read(skip, sizeof skip);       /* too long: read and drop the rest */
        }
        if (n < 0) {
            return -1;
        }
        if (n == 0) {
            break;
        }
        if (len < max - 1) {
            len += n;
        }
    }
    buf[len] = 0;
    return len;
}

void http_finish(void)
{
    if (h.open && (!h.body_done || h.will_close)) {
        http_close();
    }
}

int http_post_json(const char *path, const char *body, size_t len)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (http_start("POST", path, "application/json", (long)len) && http_write(body, len)) {
            int st = http_read_status();
            if (st > 0) {
                return st;
            }
        }
        http_close();                        /* a kept connection can be dead without notice: try once more */
    }
    return -1;
}
