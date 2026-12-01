#include "sd_wifi_portal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "sd_store.h"

static const char *TAG = "sd_portal";

#define MAX_SCAN_SSIDS 16
#define PORTAL_CTRL_PORT 32769

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool open;
} scanned_ap_t;

static volatile bool s_active;
static volatile bool s_stop_requested;
static sd_wifi_portal_saved_cb_t s_on_saved;
static httpd_handle_t s_httpd;
static SemaphoreHandle_t s_dns_done;
static scanned_ap_t s_aps[MAX_SCAN_SSIDS];
static int s_ap_count;

void sd_wifi_portal_ssid(char out[32])
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, 32, "SUPER-DESKTOP-%02X%02X", mac[4], mac[5]);
}

static void scan_nearby_aps(void)
{
    s_ap_count = 0;
    wifi_scan_config_t scan_cfg = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    if (esp_wifi_scan_start(&scan_cfg, true) != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan failed");
        return;
    }

    uint16_t total = 0;
    if (esp_wifi_scan_get_ap_num(&total) != ESP_OK || total == 0) {
        return;
    }
    uint16_t fetch = total > 24 ? 24 : total;
    wifi_ap_record_t *records = calloc(fetch, sizeof(wifi_ap_record_t));
    if (records == NULL) {
        return;
    }
    if (esp_wifi_scan_get_ap_records(&fetch, records) == ESP_OK) {
        for (uint16_t i = 0; i < fetch && s_ap_count < MAX_SCAN_SSIDS; i++) {
            const char *name = (const char *)records[i].ssid;
            if (name[0] == '\0') {
                continue;
            }
            bool dup = false;
            for (int j = 0; j < s_ap_count; j++) {
                if (strcmp(s_aps[j].ssid, name) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                strlcpy(s_aps[s_ap_count].ssid, name, sizeof(s_aps[s_ap_count].ssid));
                s_aps[s_ap_count].rssi = records[i].rssi;
                s_aps[s_ap_count].open = (records[i].authmode == WIFI_AUTH_OPEN);
                s_ap_count++;
            }
        }
    }
    free(records);
    ESP_LOGI(TAG, "found %d unique 2.4 GHz SSIDs", s_ap_count);
}

static void dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket failed");
        if (s_dns_done != NULL) {
            xSemaphoreGive(s_dns_done);
        }
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "DNS bind :53 failed");
        close(sock);
        if (s_dns_done != NULL) {
            xSemaphoreGive(s_dns_done);
        }
        vTaskDelete(NULL);
        return;
    }

    uint8_t buf[512];
    while (!s_stop_requested) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int n = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&peer, &peer_len);
        if (n < 12) {
            continue;
        }
        uint16_t qdcount = (uint16_t)((buf[4] << 8) | buf[5]);
        if (qdcount == 0) {
            continue;
        }
        int q = 12;
        while (q < n && buf[q] != 0) {
            uint8_t label_len = buf[q];
            if (label_len >= 64 || q + 1 + label_len >= n) {
                q = n;
                break;
            }
            q += 1 + label_len;
        }
        if (q + 5 > n) {
            continue;
        }
        int resp_len = q + 5;
        if (resp_len + 16 > (int)sizeof(buf)) {
            continue;
        }

        buf[2] = 0x81;
        buf[3] = 0x80;
        buf[4] = 0x00;
        buf[5] = 0x01;
        buf[6] = 0x00;
        buf[7] = 0x01;
        buf[8] = 0x00;
        buf[9] = 0x00;
        buf[10] = 0x00;
        buf[11] = 0x00;

        static const uint8_t answer[16] = {
            0xC0, 0x0C,
            0x00, 0x01,
            0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C,
            0x00, 0x04,
            192, 168, 4, 1,
        };
        memcpy(buf + resp_len, answer, sizeof(answer));
        sendto(sock, buf, resp_len + sizeof(answer), 0, (struct sockaddr *)&peer, peer_len);
    }

    close(sock);
    if (s_dns_done != NULL) {
        xSemaphoreGive(s_dns_done);
    }
    vTaskDelete(NULL);
}

static void append_str(char **dst, size_t *rem, const char *s)
{
    if (*rem <= 1) {
        return;
    }
    size_t len = strlen(s);
    if (len >= *rem) {
        len = *rem - 1;
    }
    memcpy(*dst, s, len);
    *dst += len;
    *rem -= len;
    **dst = '\0';
}

static void append_html_escaped(char **dst, size_t *rem, const char *s)
{
    for (; *s != '\0' && *rem > 8; s++) {
        switch (*s) {
        case '&': append_str(dst, rem, "&amp;"); break;
        case '<': append_str(dst, rem, "&lt;"); break;
        case '>': append_str(dst, rem, "&gt;"); break;
        case '"': append_str(dst, rem, "&quot;"); break;
        case '\'': append_str(dst, rem, "&#39;"); break;
        default:
            *(*dst)++ = *s;
            (*rem)--;
            **dst = '\0';
            break;
        }
    }
}

static esp_err_t index_handler(httpd_req_t *req)
{
    size_t cap = 8192;
    char *html = malloc(cap);
    if (html == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    char *p = html;
    size_t rem = cap;
    *p = '\0';

    append_str(&p, &rem,
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>SUPER DESKTOP Wi-Fi</title>"
        "<style>body{font-family:system-ui,sans-serif;background:#101418;color:#e6edf3;"
        "max-width:420px;margin:20px auto;padding:0 16px}"
        "h2{margin:0 0 8px;font-size:20px}p{color:#8b949e;font-size:13px;margin:0 0 14px}"
        "label{display:block;font-size:13px;margin:10px 0 4px;color:#8b949e}"
        "input{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;"
        "border:1px solid #30363d;background:#1b222c;color:#e6edf3;font-size:15px}"
        "button.net{display:block;width:100%;text-align:left;padding:9px 12px;margin:6px 0;"
        "border-radius:8px;border:1px solid #30363d;background:#1b222c;color:#e6edf3;font-size:14px}"
        "button.save{width:100%;margin-top:16px;padding:12px;border:0;border-radius:8px;"
        "background:#58a6ff;color:#101418;font-weight:700;font-size:15px}"
        ".row{display:flex;gap:8px}.row>div:first-child{flex:2}.row>div:last-child{flex:1}"
        "</style></head><body><h2>&#9889; SUPER DESKTOP</h2>"
        "<p>Connect this ESP32-S3 to your 2.4 GHz Wi-Fi.</p>");

    if (s_ap_count > 0) {
        append_str(&p, &rem, "<label>Nearby 2.4 GHz networks (tap to fill)</label>");
        for (int i = 0; i < s_ap_count; i++) {
            char meta[32];
            snprintf(meta, sizeof(meta), " (%d dBm%s)", s_aps[i].rssi,
                     s_aps[i].open ? ", open" : "");
            append_str(&p, &rem, "<button type='button' class='net' data-ssid=\"");
            append_html_escaped(&p, &rem, s_aps[i].ssid);
            append_str(&p, &rem, "\" onclick=\"pick(this)\">");
            append_html_escaped(&p, &rem, s_aps[i].ssid);
            append_str(&p, &rem, meta);
            append_str(&p, &rem, "</button>");
        }
    }

    char cur_ssid[33] = {0};
    sd_store_get_wifi(cur_ssid, sizeof(cur_ssid), NULL, 0);

    append_str(&p, &rem,
        "<form method='POST' action='/save'>"
        "<label>Wi-Fi SSID (2.4 GHz)</label>"
        "<input id='ssid' name='ssid' required maxlength='32' value=\"");
    append_html_escaped(&p, &rem, cur_ssid);
    append_str(&p, &rem,
        "\"><label>Wi-Fi Password</label>"
        "<input id='pass' name='pass' type='password' maxlength='64' placeholder='leave blank if open'>"
        "<div class='row'><div><label>Optional Bridge IP (if mDNS blocked)</label>"
        "<input name='host' maxlength='63' placeholder='auto via mDNS'></div>"
        "<div><label>Port</label><input name='port' value='8759' maxlength='5'></div></div>"
        "<button class='save' type='submit'>Save &amp; Connect</button></form>"
        "<script>function pick(b){document.getElementById('ssid').value=b.getAttribute('data-ssid');"
        "document.getElementById('pass').focus();}</script></body></html>");

    httpd_resp_set_type(req, "text/html");
    esp_err_t err = httpd_resp_sendstr(req, html);
    free(html);
    return err;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static void url_decode(const char *src, size_t len, char *dst, size_t cap)
{
    size_t out = 0;
    for (size_t i = 0; i < len && out + 1 < cap; i++) {
        if (src[i] == '+') {
            dst[out++] = ' ';
        } else if (src[i] == '%' && i + 2 < len) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[out++] = (char)((hi << 4) | lo);
                i += 2;
            } else {
                dst[out++] = src[i];
            }
        } else {
            dst[out++] = src[i];
        }
    }
    dst[out] = '\0';
}

static void parse_form_field(const char *body, const char *key, char *out, size_t cap)
{
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = body;
    while (p != NULL && *p != '\0') {
        const char *amp = strchr(p, '&');
        size_t pair_len = amp != NULL ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', pair_len);
        if (eq != NULL && (size_t)(eq - p) == klen && memcmp(p, key, klen) == 0) {
            url_decode(eq + 1, pair_len - klen - 1, out, cap);
            return;
        }
        p = amp != NULL ? amp + 1 : NULL;
    }
}

static esp_err_t save_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 1024) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "Invalid form size");
    }
    char *body = malloc((size_t)req->content_len + 1);
    if (body == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    int used = 0;
    while (used < req->content_len) {
        int got = httpd_req_recv(req, body + used, req->content_len - used);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (got <= 0) {
            free(body);
            return ESP_FAIL;
        }
        used += got;
    }
    body[used] = '\0';

    char ssid[33];
    char pass[65];
    char host[SD_PC_HOST_LEN];
    char port_str[16];
    parse_form_field(body, "ssid", ssid, sizeof(ssid));
    parse_form_field(body, "pass", pass, sizeof(pass));
    parse_form_field(body, "host", host, sizeof(host));
    parse_form_field(body, "port", port_str, sizeof(port_str));
    free(body);

    if (ssid[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "SSID is required");
    }
    if (!sd_store_set_wifi(ssid, pass)) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    memset(pass, 0, sizeof(pass));

    int port = atoi(port_str);
    if (port <= 0 || port > 65535) {
        port = 8759;
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req,
        "<!DOCTYPE html><html><body style='font-family:system-ui,sans-serif;"
        "background:#101418;color:#e6edf3;padding:24px;text-align:center'>"
        "<h2>Saved!</h2><p>Connecting to Wi-Fi now. Look at the ESP32 screen to pick your PC.</p>"
        "</body></html>");

    if (s_on_saved != NULL) {
        s_on_saved(host, (uint16_t)port);
    }
    return ESP_OK;
}

static esp_err_t redirect_404_handler(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_sendstr(req, "");
}

bool sd_wifi_portal_start(sd_wifi_portal_saved_cb_t on_saved)
{
    s_on_saved = on_saved;
    if (s_active) {
        return true;
    }

    s_stop_requested = false;
    s_active = true;

    char ap_ssid[32];
    sd_wifi_portal_ssid(ap_ssid);

    wifi_config_t ap_cfg = {0};
    strlcpy((char *)ap_cfg.ap.ssid, ap_ssid, sizeof(ap_cfg.ap.ssid));
    ap_cfg.ap.ssid_len = (uint8_t)strlen(ap_ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    esp_wifi_disconnect();
    esp_wifi_stop();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    scan_nearby_aps();
    ESP_ERROR_CHECK(esp_wifi_stop());

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    if (s_dns_done == NULL) {
        s_dns_done = xSemaphoreCreateBinary();
    } else {
        xSemaphoreTake(s_dns_done, 0);
    }
    if (xTaskCreate(dns_task, "sd_dns", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "could not start DNS responder");
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.ctrl_port = PORTAL_CTRL_PORT;
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 8;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "portal httpd_start failed");
        sd_wifi_portal_stop();
        return false;
    }

    static const httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_handler,
    };
    static const httpd_uri_t save_uri = {
        .uri = "/save",
        .method = HTTP_POST,
        .handler = save_handler,
    };
    httpd_register_uri_handler(s_httpd, &index_uri);
    httpd_register_uri_handler(s_httpd, &save_uri);
    httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, redirect_404_handler);

    ESP_LOGI(TAG, "captive portal ready on SSID %s (http://192.168.4.1)", ap_ssid);
    return true;
}

void sd_wifi_portal_stop(void)
{
    if (!s_active && s_httpd == NULL) {
        return;
    }
    s_stop_requested = true;
    if (s_dns_done != NULL) {
        xSemaphoreTake(s_dns_done, pdMS_TO_TICKS(500));
    }
    if (s_httpd != NULL) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    s_active = false;
    ESP_LOGI(TAG, "captive portal stopped");
}

bool sd_wifi_portal_active(void)
{
    return s_active;
}
