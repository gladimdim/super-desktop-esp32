#include "sd_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "mbedtls/base64.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mdns.h"
#include "sd_pair_code.h"
#include "sd_store.h"
#include "sd_wifi_portal.h"
#include "sdkconfig.h"
#include "speak_server.h"

static const char *TAG = "sd_client";

#define WIFI_CONNECTED_BIT BIT0
#define SD_MAX_RESPONSE    (2 * 1024 * 1024)
#define SD_TV_WINDOW_SECS  120

typedef struct {
    char id[SD_ID_LEN];
    char text[300];
} prompt_request_t;

typedef struct {
    char id[SD_ID_LEN];
    uint8_t *wav;
    size_t len;
} voice_request_t;

typedef enum {
    TLS_MODE_PINNED = 0,
    TLS_MODE_CAPTURE = 1,
} tls_mode_t;

typedef struct {
    tls_mode_t mode;
    char expected_fp[SD_FP_LEN];
    char seen_fp[SD_FP_LEN];
    bool changed;
} tls_ctx_t;

static const char *volatile s_state = "starting";
static const char *volatile s_voice_state = "";
static sd_update_cb_t s_on_update;
static EventGroupHandle_t s_wifi_events;
static QueueHandle_t s_prompt_queue;
static QueueHandle_t s_voice_queue;
static SemaphoreHandle_t s_ctrl_lock;
static sd_snapshot_t s_snapshot;

static tls_ctx_t s_tls_ctx;
static mbedtls_x509_crt s_dummy_crt;

static sd_discovered_list_t s_discovered;
static volatile bool s_scanning;
static volatile bool s_scan_req;
static volatile bool s_force_poll;
static volatile bool s_enter_portal_req;
static volatile bool s_exit_portal_req;
static volatile bool s_portal_saved;
static volatile bool s_pair_start_req;
static volatile bool s_pair_cancel_req;
static volatile bool s_legacy_done;
static bool s_mdns_started;
static bool s_speak_started;

static char s_pair_req_name[SD_PC_NAME_LEN];
static char s_pair_req_host[SD_PC_HOST_LEN];
static uint16_t s_pair_req_port;
static sd_pair_status_t s_pair_status;

static sd_discovered_pc_t s_manual_pc;
static bool s_has_manual_pc;

typedef struct {
    char id[SD_ID_LEN];
    char status[SD_STATUS_LEN];
    int64_t last_notified_ms;
} prev_agent_t;

static prev_agent_t s_prev_agents[SD_MAX_AGENTS];
static prev_agent_t s_next_prev_agents[SD_MAX_AGENTS];
static int s_prev_agent_count;
static bool s_have_prev_snapshot;
static char s_finished_notice[SD_NAME_LEN];

static void set_state(const char *state)
{
    s_state = state;
}

// The bridge certificate is valid from 1975 (rcgen's fixed notBefore), while
// the ESP32 RTC starts at 1970. Ensure RTC sits inside a modern window.
static void ensure_clock_in_cert_window(void)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    if (now.tv_sec < 1767225600) {  // 2026-01-01T00:00:00Z
        now.tv_sec = 1767225600;
        now.tv_usec = 0;
        settimeofday(&now, NULL);
    }
}

const char *sd_client_state(void)
{
    return s_state;
}

bool sd_client_paired(void)
{
    sd_pc_profile_t pc;
    return sd_store_get_active_pc(&pc) && pc.token[0] != '\0' && pc.fingerprint[0] != '\0';
}

bool sd_client_wifi_connected(void)
{
    if (s_wifi_events == NULL) {
        return false;
    }
    return (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) != 0;
}

const char *sd_client_voice_state(void)
{
    return s_voice_state;
}

static void utf8_trim_incomplete(char *s)
{
    size_t len = strlen(s);
    if (len == 0) {
        return;
    }
    size_t i = len;
    while (i > 0 && (((unsigned char)s[i - 1]) & 0xC0u) == 0x80u) {
        i--;
    }
    if (i == 0) {
        s[0] = '\0';
        return;
    }
    unsigned char lead = (unsigned char)s[i - 1];
    size_t expected = 1;
    if ((lead & 0x80u) == 0) {
        expected = 1;
    } else if ((lead & 0xE0u) == 0xC0u) {
        expected = 2;
    } else if ((lead & 0xF0u) == 0xE0u) {
        expected = 3;
    } else if ((lead & 0xF8u) == 0xF0u) {
        expected = 4;
    } else {
        s[i - 1] = '\0';
        return;
    }
    if ((len - (i - 1)) < expected) {
        s[i - 1] = '\0';
    }
}

static void copy_string(char *dst, size_t dst_size, const cJSON *item)
{
    if (dst_size == 0) {
        return;
    }
    const char *value = cJSON_IsString(item) ? item->valuestring : NULL;
    if (value == NULL) {
        dst[0] = '\0';
        return;
    }
    strlcpy(dst, value, dst_size);
    utf8_trim_incomplete(dst);
}

static int sd_tls_verify_cb(void *data, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    (void)data;
    if (crt == NULL || crt->raw.p == NULL || crt->raw.len == 0) {
        *flags |= MBEDTLS_X509_BADCERT_OTHER;
        return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    }
    if (depth != 0) {
        *flags = 0;
        return 0;
    }

    char fp[SD_FP_LEN];
    if (!sd_sha256_hex(crt->raw.p, crt->raw.len, fp)) {
        *flags |= MBEDTLS_X509_BADCERT_OTHER;
        return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    }

    if (s_tls_ctx.mode == TLS_MODE_PINNED) {
        if (s_tls_ctx.expected_fp[0] == '\0' ||
            !sd_hex_equal_ct(fp, s_tls_ctx.expected_fp, 64)) {
            ESP_LOGE(TAG, "TLS fingerprint mismatch (got %.12s..., expected %.12s...)",
                     fp, s_tls_ctx.expected_fp);
            *flags |= MBEDTLS_X509_BADCERT_OTHER;
            return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
        }
        *flags = 0;
        return 0;
    }

    if (s_tls_ctx.seen_fp[0] == '\0') {
        strlcpy(s_tls_ctx.seen_fp, fp, sizeof(s_tls_ctx.seen_fp));
        *flags = 0;
        return 0;
    }
    if (!sd_hex_equal_ct(fp, s_tls_ctx.seen_fp, 64)) {
        ESP_LOGE(TAG, "TLS leaf certificate changed mid-pairing");
        s_tls_ctx.changed = true;
        *flags |= MBEDTLS_X509_BADCERT_OTHER;
        return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    }
    *flags = 0;
    return 0;
}

static esp_err_t sd_tls_attach(void *conf)
{
    if (conf != NULL) {
        mbedtls_ssl_config *ssl_conf = (mbedtls_ssl_config *)conf;
        mbedtls_ssl_conf_ca_chain(ssl_conf, &s_dummy_crt, NULL);
        mbedtls_ssl_conf_verify(ssl_conf, sd_tls_verify_cb, NULL);
    }
    return ESP_OK;
}

static esp_err_t http_event_handler(esp_http_client_event_t *event)
{
    (void)event;
    return ESP_OK;
}

static esp_err_t http_call_target(const char *host, uint16_t port, const char *token,
                                    const char *method, const char *path, const char *body,
                                    char **response, int *response_len, int *status_out,
                                    int timeout_ms)
{
    *response = NULL;
    *response_len = 0;
    if (status_out != NULL) {
        *status_out = 0;
    }
    if (host == NULL || host[0] == '\0' || port == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    char url[192];
    snprintf(url, sizeof(url), "https://%s:%u%s", host, (unsigned)port, path);

    esp_http_client_config_t config = {
        .url = url,
        .crt_bundle_attach = sd_tls_attach,
        .skip_cert_common_name_check = true,
        .disable_auto_redirect = true,
        .event_handler = http_event_handler,
        .timeout_ms = timeout_ms,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        return ESP_FAIL;
    }

    bool is_post = strcmp(method, "POST") == 0;
    esp_http_client_set_method(client, is_post ? HTTP_METHOD_POST : HTTP_METHOD_GET);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (token != NULL && token[0] != '\0') {
        char authorization[128];
        snprintf(authorization, sizeof(authorization), "Bearer %s", token);
        esp_http_client_set_header(client, "Authorization", authorization);
    }

    int body_len = body != NULL ? (int)strlen(body) : 0;
    esp_err_t err = esp_http_client_open(client, body_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s %s:%u%s open failed (%s)", method, host, (unsigned)port,
                 path, esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    for (int written = 0; written < body_len;) {
        int n = esp_http_client_write(client, body + written, body_len - written);
        if (n <= 0) {
            ESP_LOGE(TAG, "%s %s: write failed after %d bytes", method, path, written);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }
        written += n;
    }

    int content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status_out != NULL) {
        *status_out = status;
    }

    size_t capacity = (content_len > 0 ? (size_t)content_len : 4096) + 1;
    if (capacity > SD_MAX_RESPONSE) {
        capacity = SD_MAX_RESPONSE;
    }
    char *buffer = heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        buffer = heap_caps_malloc(capacity, MALLOC_CAP_8BIT);
    }
    if (buffer == NULL) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }

    size_t used = 0;
    while (true) {
        if (used + 1025 > capacity) {
            size_t next = capacity * 2;
            if (next > SD_MAX_RESPONSE) {
                next = SD_MAX_RESPONSE;
            }
            if (next <= capacity) {
                break;
            }
            char *grown = heap_caps_realloc(buffer, next, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (grown == NULL) {
                grown = heap_caps_realloc(buffer, next, MALLOC_CAP_8BIT);
            }
            if (grown == NULL) {
                free(buffer);
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                return ESP_ERR_NO_MEM;
            }
            buffer = grown;
            capacity = next;
        }
        int got = esp_http_client_read(client, buffer + used, capacity - used - 1);
        if (got < 0) {
            ESP_LOGW(TAG, "%s %s: read failed", method, path);
            break;
        }
        if (got == 0) {
            break;
        }
        used += got;
    }
    buffer[used] = '\0';

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    *response = buffer;
    *response_len = (int)used;
    return ESP_OK;
}

static esp_err_t http_call_active(const char *method, const char *path, const char *body,
                                    char **response, int *response_len, int *status_out,
                                    int timeout_ms)
{
    sd_pc_profile_t pc;
    if (!sd_store_get_active_pc(&pc) || pc.fingerprint[0] == '\0') {
        *response = NULL;
        *response_len = 0;
        if (status_out != NULL) *status_out = 0;
        return ESP_ERR_INVALID_STATE;
    }
    s_tls_ctx.mode = TLS_MODE_PINNED;
    strlcpy(s_tls_ctx.expected_fp, pc.fingerprint, sizeof(s_tls_ctx.expected_fp));
    s_tls_ctx.seen_fp[0] = '\0';
    s_tls_ctx.changed = false;
    return http_call_target(pc.host, pc.port, pc.token, method, path, body,
                            response, response_len, status_out, timeout_ms);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!sd_wifi_portal_active() && sd_store_has_wifi()) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
        unsigned reason = ev != NULL ? (unsigned)ev->reason : 0;
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        if (!sd_wifi_portal_active() && sd_store_has_wifi()) {
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u), retrying", reason);
            set_state("wifi");
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        if (ev != NULL) {
            ESP_LOGI(TAG, "Wi-Fi connected, IP " IPSTR, IP2STR(&ev->ip_info.ip));
        }
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static esp_err_t wifi_init_once(void)
{
    s_wifi_events = xEventGroupCreate();
    if (s_wifi_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               wifi_event_handler, NULL));
    return ESP_OK;
}

static bool start_sta_with_stored_wifi(void)
{
    char ssid[33];
    char pass[65];
    if (!sd_store_get_wifi(ssid, sizeof(ssid), pass, sizeof(pass))) {
        return false;
    }

    wifi_config_t config = {0};
    strlcpy((char *)config.sta.ssid, ssid, sizeof(config.sta.ssid));
    strlcpy((char *)config.sta.password, pass, sizeof(config.sta.password));
    config.sta.threshold.authmode =
        pass[0] != '\0' ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.pmf_cfg.capable = true;
    config.sta.pmf_cfg.required = false;
    memset(pass, 0, sizeof(pass));

    ESP_LOGI(TAG, "starting STA for SSID '%s'", ssid);
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
    esp_wifi_disconnect();
    esp_wifi_stop();

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode(STA) failed (%s)", esp_err_to_name(err));
        set_state("wifi err");
        return false;
    }
    err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config(STA) failed (%s)", esp_err_to_name(err));
        set_state("wifi err");
        return false;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start() failed (%s)", esp_err_to_name(err));
        set_state("wifi err");
        return false;
    }
    set_state("wifi");
    return true;
}

static void portal_on_saved(const char *manual_host, uint16_t manual_port)
{
    if (s_ctrl_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
    if (manual_host != NULL && manual_host[0] != '\0') {
        strlcpy(s_manual_pc.name, manual_host, sizeof(s_manual_pc.name));
        strlcpy(s_manual_pc.host, manual_host, sizeof(s_manual_pc.host));
        s_manual_pc.port = manual_port != 0 ? manual_port : 8759;
        s_manual_pc.manual = true;
        s_has_manual_pc = true;
    }
    xSemaphoreGive(s_ctrl_lock);
    s_portal_saved = true;
}

static void add_discovered_entry(sd_discovered_list_t *list, const char *name,
                                 const char *host, uint16_t port, bool manual)
{
    if (host == NULL || host[0] == '\0' || port == 0) {
        return;
    }
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->pcs[i].host, host) == 0 && list->pcs[i].port == port) {
            return;
        }
    }
    if (list->count >= SD_MAX_DISCOVERED) {
        return;
    }
    sd_discovered_pc_t *dst = &list->pcs[list->count++];
    strlcpy(dst->name, (name != NULL && name[0] != '\0') ? name : host, sizeof(dst->name));
    strlcpy(dst->host, host, sizeof(dst->host));
    dst->port = port;
    dst->manual = manual;
    ESP_LOGI(TAG, "mDNS host: %s (%s:%u)", dst->name, dst->host, (unsigned)dst->port);
}

static int score_ipv4_candidate(uint32_t ip4, uint32_t my_ip, uint32_t my_mask)
{
    uint32_t a = ip4 & 0xffu;
    uint32_t b = (ip4 >> 8) & 0xffu;
    if (a == 127u) {
        return 0;
    }
    if (my_mask != 0 && (ip4 & my_mask) == (my_ip & my_mask)) {
        return 3;
    }
    if (a == 10u || (a == 192u && b == 168u) || (a == 172u && b >= 16u && b <= 31u)) {
        return 2;
    }
    return 1;
}

static void collect_mdns_results(const mdns_result_t *results, sd_discovered_list_t *list,
                                 uint32_t my_ip, uint32_t my_mask)
{
    for (const mdns_result_t *r = results; r != NULL; r = r->next) {
        char ip_str[16] = "";
        int best_score = 0;
        for (const mdns_ip_addr_t *a = r->addr; a != NULL; a = a->next) {
            if (a->addr.type != ESP_IPADDR_TYPE_V4) {
                continue;
            }
            uint32_t ip4 = ip4_addr_get_u32(&a->addr.u_addr.ip4);
            int score = score_ipv4_candidate(ip4, my_ip, my_mask);
            if (score > best_score) {
                best_score = score;
                snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&a->addr.u_addr.ip4));
            }
        }
        if (best_score == 0 || ip_str[0] == '\0') {
            continue;
        }
        const char *name = NULL;
        for (size_t i = 0; i < r->txt_count; i++) {
            if (r->txt[i].key != NULL && strcmp(r->txt[i].key, "host") == 0 &&
                r->txt[i].value != NULL && r->txt[i].value[0] != '\0') {
                name = r->txt[i].value;
                break;
            }
        }
        if (name == NULL) {
            name = (r->hostname != NULL && r->hostname[0] != '\0')
                       ? r->hostname
                       : r->instance_name;
        }
        uint16_t port = r->port != 0 ? r->port : 8759;
        add_discovered_entry(list, name, ip_str, port, false);
    }
}

static void run_mdns_scan(void)
{
    if (!sd_client_wifi_connected()) {
        return;
    }
    s_scanning = true;
    if (!s_mdns_started) {
        if (mdns_init() == ESP_OK) {
            s_mdns_started = true;
            vTaskDelay(pdMS_TO_TICKS(300));
        } else {
            ESP_LOGW(TAG, "mdns_init failed");
            s_scanning = false;
            return;
        }
    }

    uint32_t my_ip = 0;
    uint32_t my_mask = 0;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    if (netif != NULL && esp_netif_get_ip_info(netif, &info) == ESP_OK) {
        my_ip = info.ip.addr;
        my_mask = info.netmask.addr;
    }

    esp_wifi_set_ps(WIFI_PS_NONE);

    sd_discovered_list_t next = {0};
    mdns_result_t *results = NULL;
    if (mdns_query_generic(NULL, "_omarchy-harness", "_tcp", MDNS_TYPE_PTR,
                           MDNS_QUERY_UNICAST, 1500, 16, &results) == ESP_OK &&
        results != NULL) {
        collect_mdns_results(results, &next, my_ip, my_mask);
        mdns_query_results_free(results);
        results = NULL;
    }
    if (mdns_query_generic(NULL, "_omarchy-harness", "_tcp", MDNS_TYPE_PTR,
                           MDNS_QUERY_MULTICAST, 1500, 16, &results) == ESP_OK &&
        results != NULL) {
        collect_mdns_results(results, &next, my_ip, my_mask);
        mdns_query_results_free(results);
        results = NULL;
    }

    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
    if (s_has_manual_pc) {
        add_discovered_entry(&next, s_manual_pc.name, s_manual_pc.host,
                             s_manual_pc.port, true);
    }
    s_discovered = next;
    xSemaphoreGive(s_ctrl_lock);

    s_scanning = false;
    ESP_LOGI(TAG, "mDNS scan found %d SUPER DESKTOP host(s)", next.count);
}

static void update_pair_status(sd_pair_phase_t phase, const char *name, const char *host,
                               const char *code, const char *message, int seconds_left)
{
    if (s_ctrl_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
    s_pair_status.phase = phase;
    if (name != NULL) strlcpy(s_pair_status.pc_name, name, sizeof(s_pair_status.pc_name));
    if (host != NULL) strlcpy(s_pair_status.pc_host, host, sizeof(s_pair_status.pc_host));
    if (code != NULL) strlcpy(s_pair_status.code, code, sizeof(s_pair_status.code));
    if (message != NULL) strlcpy(s_pair_status.message, message, sizeof(s_pair_status.message));
    s_pair_status.seconds_left = seconds_left;
    xSemaphoreGive(s_ctrl_lock);
}

static void yield_1tick(void)
{
    vTaskDelay(1);
}

static bool cancel_sleep_ms(int ms)
{
    for (int elapsed = 0; elapsed < ms; elapsed += 100) {
        if (s_pair_cancel_req) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return s_pair_cancel_req;
}

static bool finalize_pair_pinned(const char *name, const char *host, uint16_t port,
                                 const char *fingerprint, const char *secret)
{
    cJSON *request = cJSON_CreateObject();
    cJSON_AddStringToObject(request, "deviceName", "ESP32-S3 SD");
    cJSON_AddStringToObject(request, "deviceType", "mobile");
    cJSON_AddStringToObject(request, "deviceId", sd_store_device_id());
    cJSON_AddStringToObject(request, "secret", secret);
    char *body = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);

    s_tls_ctx.mode = TLS_MODE_PINNED;
    strlcpy(s_tls_ctx.expected_fp, fingerprint, sizeof(s_tls_ctx.expected_fp));
    s_tls_ctx.seen_fp[0] = '\0';
    s_tls_ctx.changed = false;

    char *response = NULL;
    int length = 0;
    int status = 0;
    esp_err_t err = http_call_target(host, port, NULL, "POST", "/api/v1/pair", body,
                                     &response, &length, &status, 15000);
    cJSON_free(body);
    if (err != ESP_OK || status != 202) {
        ESP_LOGE(TAG, "pair finalize failed (%d, %d): %s", (int)err, status,
                 response != NULL ? response : "");
        free(response);
        return false;
    }

    cJSON *reply = cJSON_Parse(response);
    free(response);
    char request_id[80] = {0};
    if (reply != NULL) {
        copy_string(request_id, sizeof(request_id), cJSON_GetObjectItem(reply, "requestId"));
        cJSON_Delete(reply);
    }
    if (request_id[0] == '\0') {
        return false;
    }

    for (int attempt = 0; attempt < 90; attempt++) {
        if (s_pair_cancel_req) {
            return false;
        }
        cJSON *poll = cJSON_CreateObject();
        cJSON_AddStringToObject(poll, "requestId", request_id);
        char *poll_body = cJSON_PrintUnformatted(poll);
        cJSON_Delete(poll);

        s_tls_ctx.mode = TLS_MODE_PINNED;
        strlcpy(s_tls_ctx.expected_fp, fingerprint, sizeof(s_tls_ctx.expected_fp));

        response = NULL;
        err = http_call_target(host, port, NULL, "POST", "/api/v1/pair/poll", poll_body,
                               &response, &length, &status, 15000);
        cJSON_free(poll_body);

        if (err != ESP_OK) {
            free(response);
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }
        if (status == 404 || status == 410) {
            free(response);
            return false;
        }

        cJSON *state = cJSON_Parse(response);
        free(response);
        if (state != NULL) {
            const char *pair_status = "";
            const cJSON *st_item = cJSON_GetObjectItem(state, "status");
            if (cJSON_IsString(st_item)) {
                pair_status = st_item->valuestring;
            }
            const cJSON *tok_item = cJSON_GetObjectItem(state, "token");
            if (strcmp(pair_status, "paired") == 0 && cJSON_IsString(tok_item)) {
                sd_pc_profile_t pc = {0};
                strlcpy(pc.name, (name != NULL && name[0] != '\0') ? name : host, sizeof(pc.name));
                strlcpy(pc.host, host, sizeof(pc.host));
                pc.port = port;
                strlcpy(pc.fingerprint, fingerprint, sizeof(pc.fingerprint));
                strlcpy(pc.token, tok_item->valuestring, sizeof(pc.token));
                cJSON_Delete(state);
                return sd_store_upsert_pc(&pc, true);
            }
            if (strcmp(pair_status, "denied") == 0) {
                cJSON_Delete(state);
                set_state("denied");
                return false;
            }
            cJSON_Delete(state);
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    return false;
}

static void run_code_pair(void)
{
    char name[SD_PC_NAME_LEN];
    char host[SD_PC_HOST_LEN];
    uint16_t port;

    xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
    strlcpy(name, s_pair_req_name, sizeof(name));
    strlcpy(host, s_pair_req_host, sizeof(host));
    port = s_pair_req_port != 0 ? s_pair_req_port : 8759;
    s_pair_cancel_req = false;
    xSemaphoreGive(s_ctrl_lock);

    update_pair_status(SD_PAIR_COMPUTING, name, host, "", "Generating pairing code...",
                       SD_TV_WINDOW_SECS);

    char code12[13];
    char formatted[15];
    uint8_t nonce[16];
    uint8_t key[32];
    char commit_hex[65];
    char nonce_hex[33];

    sd_pair_code_generate(code12, formatted, nonce);
    sd_hex_encode(nonce, sizeof(nonce), nonce_hex);
    if (!sd_pair_code_derive(code12, nonce, key, commit_hex, yield_1tick)) {
        update_pair_status(SD_PAIR_FAILED, name, host, formatted, "Crypto init failed", 0);
        return;
    }

    if (s_pair_cancel_req) {
        update_pair_status(SD_PAIR_IDLE, "", "", "", "", 0);
        return;
    }

    char seen_fp[SD_FP_LEN] = {0};
    char request_id[80] = {0};
    int64_t deadline_ms = (esp_timer_get_time() / 1000) + (SD_TV_WINDOW_SECS * 1000LL);

    update_pair_status(SD_PAIR_WAIT_OPEN, name, host, formatted,
                       "Open 'Pair a TV' on PC", SD_TV_WINDOW_SECS);

    while (!s_pair_cancel_req) {
        int left = (int)((deadline_ms - (esp_timer_get_time() / 1000)) / 1000);
        if (left <= 0) {
            update_pair_status(SD_PAIR_FAILED, name, host, formatted, "Pairing timed out", 0);
            memset(key, 0, sizeof(key));
            return;
        }

        cJSON *req = cJSON_CreateObject();
        cJSON_AddStringToObject(req, "deviceType", "mobile");
        cJSON_AddStringToObject(req, "deviceName", "ESP32-S3 SD");
        cJSON_AddStringToObject(req, "deviceId", sd_store_device_id());
        cJSON_AddStringToObject(req, "nonce", nonce_hex);
        cJSON_AddStringToObject(req, "commit", commit_hex);
        char *body = cJSON_PrintUnformatted(req);
        cJSON_Delete(req);

        s_tls_ctx.mode = TLS_MODE_CAPTURE;
        s_tls_ctx.expected_fp[0] = '\0';
        s_tls_ctx.seen_fp[0] = '\0';
        s_tls_ctx.changed = false;

        char *response = NULL;
        int length = 0;
        int status = 0;
        esp_err_t err = http_call_target(host, port, NULL, "POST", "/api/v1/pair/code",
                                         body, &response, &length, &status, 8000);
        cJSON_free(body);

        if (err == ESP_OK && status >= 200 && status < 300) {
            cJSON *reply = cJSON_Parse(response);
            free(response);
            if (reply != NULL) {
                copy_string(request_id, sizeof(request_id),
                            cJSON_GetObjectItem(reply, "requestId"));
                cJSON_Delete(reply);
            }
            if (request_id[0] != '\0' && s_tls_ctx.seen_fp[0] != '\0') {
                strlcpy(seen_fp, s_tls_ctx.seen_fp, sizeof(seen_fp));
                break;
            }
            update_pair_status(SD_PAIR_FAILED, name, host, formatted, "Bad bridge reply", 0);
            memset(key, 0, sizeof(key));
            return;
        }

        const char *msg = "PC unreachable...";
        bool fatal = false;
        if (err == ESP_OK) {
            cJSON *err_json = response != NULL ? cJSON_Parse(response) : NULL;
            char err_code[48] = {0};
            if (err_json != NULL) {
                copy_string(err_code, sizeof(err_code), cJSON_GetObjectItem(err_json, "error"));
                cJSON_Delete(err_json);
            }
            if (status == 403 && strcmp(err_code, "pairing_code_mode_off") == 0) {
                msg = "Open 'Pair a TV' on PC";
            } else if (status == 403 && strcmp(err_code, "pairing_blocked") == 0) {
                msg = "Blocked on this PC";
                fatal = true;
            } else if (status == 403 && strcmp(err_code, "desktop_approval_only") == 0) {
                msg = "Update PC SUPER DESKTOP";
                fatal = true;
            } else if (status == 404) {
                msg = "PC does not support TV code";
                fatal = true;
            } else if (status == 429) {
                msg = "Too many requests, waiting...";
            }
        }
        free(response);
        update_pair_status(fatal ? SD_PAIR_FAILED : SD_PAIR_WAIT_OPEN,
                           name, host, formatted, msg, left);
        if (fatal || cancel_sleep_ms(2000)) {
            memset(key, 0, sizeof(key));
            if (s_pair_cancel_req) {
                update_pair_status(SD_PAIR_IDLE, "", "", "", "", 0);
            }
            return;
        }
    }

    if (s_pair_cancel_req) {
        memset(key, 0, sizeof(key));
        update_pair_status(SD_PAIR_IDLE, "", "", "", "", 0);
        return;
    }

    int left = (int)((deadline_ms - (esp_timer_get_time() / 1000)) / 1000);
    update_pair_status(SD_PAIR_WAIT_CODE, name, host, formatted,
                       "Type this code on PC", left > 0 ? left : 0);

    while (!s_pair_cancel_req) {
        left = (int)((deadline_ms - (esp_timer_get_time() / 1000)) / 1000);
        if (left <= 0) {
            update_pair_status(SD_PAIR_FAILED, name, host, formatted, "Pairing timed out", 0);
            memset(key, 0, sizeof(key));
            return;
        }

        cJSON *poll = cJSON_CreateObject();
        cJSON_AddStringToObject(poll, "requestId", request_id);
        char *poll_body = cJSON_PrintUnformatted(poll);
        cJSON_Delete(poll);

        s_tls_ctx.mode = TLS_MODE_CAPTURE;
        s_tls_ctx.expected_fp[0] = '\0';
        strlcpy(s_tls_ctx.seen_fp, seen_fp, sizeof(s_tls_ctx.seen_fp));
        s_tls_ctx.changed = false;

        char *response = NULL;
        int length = 0;
        int status = 0;
        esp_err_t err = http_call_target(host, port, NULL, "POST", "/api/v1/pair/code/poll",
                                         poll_body, &response, &length, &status, 8000);
        cJSON_free(poll_body);

        if (s_tls_ctx.changed) {
            free(response);
            memset(key, 0, sizeof(key));
            update_pair_status(SD_PAIR_FAILED, name, host, formatted, "Certificate changed!", 0);
            return;
        }
        if (err == ESP_OK && (status == 404 || status == 410)) {
            free(response);
            memset(key, 0, sizeof(key));
            update_pair_status(SD_PAIR_FAILED, name, host, formatted, "Code expired", 0);
            return;
        }
        if (err == ESP_OK && status >= 200 && status < 300 && response != NULL) {
            cJSON *reply = cJSON_Parse(response);
            free(response);
            response = NULL;
            if (reply != NULL) {
                char st[24] = {0};
                copy_string(st, sizeof(st), cJSON_GetObjectItem(reply, "status"));
                if (strcmp(st, "ready") == 0) {
                    const cJSON *box_item = cJSON_GetObjectItem(reply, "box");
                    const cJSON *mac_item = cJSON_GetObjectItem(reply, "mac");
                    const char *box_b64 = cJSON_IsString(box_item) ? box_item->valuestring : NULL;
                    const char *mac_hex = cJSON_IsString(mac_item) ? mac_item->valuestring : NULL;

                    char plain[512];
                    bool opened = (box_b64 != NULL && mac_hex != NULL) &&
                                  sd_pair_code_open(key, request_id, box_b64, mac_hex,
                                                    plain, sizeof(plain));
                    cJSON_Delete(reply);
                    memset(key, 0, sizeof(key));

                    if (!opened) {
                        update_pair_status(SD_PAIR_FAILED, name, host, formatted,
                                           "Invalid pairing box", 0);
                        return;
                    }

                    cJSON *inv = cJSON_Parse(plain);
                    memset(plain, 0, sizeof(plain));
                    if (inv == NULL) {
                        update_pair_status(SD_PAIR_FAILED, name, host, formatted,
                                           "Malformed invitation", 0);
                        return;
                    }

                    char inv_host[SD_PC_HOST_LEN] = {0};
                    char inv_fp[SD_FP_LEN] = {0};
                    char inv_secret[80] = {0};
                    copy_string(inv_host, sizeof(inv_host), cJSON_GetObjectItem(inv, "host"));
                    copy_string(inv_fp, sizeof(inv_fp), cJSON_GetObjectItem(inv, "fingerprint"));
                    copy_string(inv_secret, sizeof(inv_secret), cJSON_GetObjectItem(inv, "secret"));
                    const cJSON *port_item = cJSON_GetObjectItem(inv, "port");
                    uint16_t inv_port = cJSON_IsNumber(port_item) ? (uint16_t)port_item->valueint : port;
                    cJSON_Delete(inv);

                    // Mandatory MITM check: sealed invitation must name the exact leaf cert.
                    if (!sd_hex_equal_ct(inv_fp, seen_fp, 64) || inv_secret[0] == '\0') {
                        update_pair_status(SD_PAIR_FAILED, name, host, formatted,
                                           "Certificate mismatch!", 0);
                        return;
                    }

                    const char *target_host = inv_host[0] != '\0' ? inv_host : host;
                    update_pair_status(SD_PAIR_FINALIZING, name, target_host, formatted,
                                       "Saving credentials...", left);
                    if (finalize_pair_pinned(name, target_host, inv_port, inv_fp, inv_secret)) {
                        s_have_prev_snapshot = false;
                        s_prev_agent_count = 0;
                        s_force_poll = true;
                        set_state("online");
                        update_pair_status(SD_PAIR_DONE, name, target_host, formatted, "Paired!", 0);
                    } else {
                        update_pair_status(SD_PAIR_FAILED, name, target_host, formatted,
                                           "Final approval failed", 0);
                    }
                    memset(inv_secret, 0, sizeof(inv_secret));
                    return;
                }
                cJSON_Delete(reply);
            }
        }
        free(response);
        update_pair_status(SD_PAIR_WAIT_CODE, name, host, formatted,
                           "Type this code on PC", left);
        if (cancel_sleep_ms(1500)) {
            memset(key, 0, sizeof(key));
            update_pair_status(SD_PAIR_IDLE, "", "", "", "", 0);
            return;
        }
    }

    memset(key, 0, sizeof(key));
    update_pair_status(SD_PAIR_IDLE, "", "", "", "", 0);
}

static void parse_harnesses(const char *json, sd_snapshot_t *snapshot)
{
    memset(snapshot, 0, sizeof(*snapshot));
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        return;
    }

    const cJSON *harnesses = cJSON_GetObjectItem(root, "harnesses");
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, harnesses) {
        if (snapshot->count >= SD_MAX_AGENTS) {
            break;
        }
        sd_agent_t *agent = &snapshot->agents[snapshot->count++];
        memset(agent, 0, sizeof(*agent));
        copy_string(agent->id, sizeof(agent->id), cJSON_GetObjectItem(item, "id"));
        copy_string(agent->agent_type, sizeof(agent->agent_type),
                    cJSON_GetObjectItem(item, "agentType"));
        copy_string(agent->name, sizeof(agent->name), cJSON_GetObjectItem(item, "agentName"));
        copy_string(agent->model, sizeof(agent->model), cJSON_GetObjectItem(item, "model"));
        copy_string(agent->status, sizeof(agent->status), cJSON_GetObjectItem(item, "status"));
        copy_string(agent->label, sizeof(agent->label), cJSON_GetObjectItem(item, "label"));
        copy_string(agent->directory, sizeof(agent->directory),
                    cJSON_GetObjectItem(item, "directory"));
        copy_string(agent->last_prompt, sizeof(agent->last_prompt),
                    cJSON_GetObjectItem(item, "lastPrompt"));
        if (agent->name[0] == '\0') {
            strlcpy(agent->name, agent->agent_type, sizeof(agent->name));
        }
    }

    cJSON_Delete(root);
}

static void detect_finished_transitions(const sd_snapshot_t *snapshot)
{
    const char *finished_name = NULL;
    int64_t now_ms = esp_timer_get_time() / 1000;
    const int64_t cooldown_ms = 6000;

    memset(s_next_prev_agents, 0, sizeof(s_next_prev_agents));
    for (int i = 0; i < snapshot->count; i++) {
        const sd_agent_t *agent = &snapshot->agents[i];
        strlcpy(s_next_prev_agents[i].id, agent->id, sizeof(s_next_prev_agents[i].id));
        strlcpy(s_next_prev_agents[i].status, agent->status,
                sizeof(s_next_prev_agents[i].status));

        if (!s_have_prev_snapshot) {
            continue;
        }
        for (int p = 0; p < s_prev_agent_count; p++) {
            const prev_agent_t *prev = &s_prev_agents[p];
            if (strcmp(prev->id, agent->id) != 0) {
                continue;
            }
            s_next_prev_agents[i].last_notified_ms = prev->last_notified_ms;
            if (strcmp(prev->status, agent->status) != 0) {
                ESP_LOGI(TAG, "agent %s status: %s -> %s", agent->name,
                         prev->status, agent->status);
            }
            bool completed =
                (strcmp(agent->status, "FINISHED") == 0 && strcmp(prev->status, "FINISHED") != 0) ||
                (strcmp(agent->status, "IDLE") == 0 && strcmp(prev->status, "WORKING") == 0);
            if (completed &&
                (prev->last_notified_ms == 0 || (now_ms - prev->last_notified_ms >= cooldown_ms))) {
                finished_name = agent->name;
                s_next_prev_agents[i].last_notified_ms = now_ms;
            }
            break;
        }
    }

    memcpy(s_prev_agents, s_next_prev_agents, sizeof(s_prev_agents));
    s_prev_agent_count = snapshot->count;
    s_have_prev_snapshot = true;

    if (finished_name != NULL) {
        if (s_ctrl_lock != NULL) {
            xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
            strlcpy(s_finished_notice, finished_name, sizeof(s_finished_notice));
            xSemaphoreGive(s_ctrl_lock);
        }
        if (sd_store_notify_sound()) {
            speak_server_play_chime();
        }
    }
}

static void poll_once(void)
{
    if (!sd_client_wifi_connected()) {
        set_state("wifi");
        return;
    }
    if (!sd_client_paired()) {
        sd_pc_profile_t pc;
        if (sd_store_get_active_pc(&pc) && pc.token[0] == '\0') {
            set_state("unauthorized");
        } else {
            set_state("unpaired");
        }
        return;
    }

    char *response = NULL;
    int length = 0;
    int status = 0;
    esp_err_t err = http_call_active("GET", "/api/v1/harnesses", NULL,
                                     &response, &length, &status, 15000);
    if (err != ESP_OK) {
        set_state("error");
        free(response);
        return;
    }
    if (status == 401) {
        ESP_LOGW(TAG, "token rejected; open Setup to re-pair");
        sd_store_clear_active_token();
        set_state("unauthorized");
        free(response);
        return;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "harnesses returned %d", status);
        set_state("error");
        free(response);
        return;
    }

    sd_snapshot_t *snapshot = &s_snapshot;
    parse_harnesses(response, snapshot);
    free(response);
    detect_finished_transitions(snapshot);

    set_state("online");
    if (s_on_update != NULL) {
        s_on_update(snapshot);
    }
}

static void url_encode(const char *in, char *out, size_t out_size)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p != '\0' && used + 4 < out_size; p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
            (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            out[used++] = (char)*p;
        } else {
            out[used++] = '%';
            out[used++] = hex[*p >> 4];
            out[used++] = hex[*p & 0x0f];
        }
    }
    out[used] = '\0';
}

static void send_keys(const char *id, const char *text)
{
    cJSON *request = cJSON_CreateObject();
    cJSON_AddStringToObject(request, "text", text);
    cJSON_AddBoolToObject(request, "enter", true);
    char *body = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);

    char encoded[SD_ID_LEN * 3];
    url_encode(id, encoded, sizeof(encoded));
    char path[SD_ID_LEN * 3 + 48];
    snprintf(path, sizeof(path), "/api/v1/harnesses/%s/keys", encoded);

    char *response = NULL;
    int length = 0;
    int status = 0;
    esp_err_t err = http_call_active("POST", path, body, &response, &length, &status, 15000);
    cJSON_free(body);

    if (err == ESP_OK && status >= 200 && status < 300) {
        ESP_LOGI(TAG, "prompt sent to %s", id);
    } else {
        ESP_LOGW(TAG, "prompt to %s failed (%d): %s", id, status,
                 response != NULL ? response : "");
    }
    free(response);
}

static void random_hex(char *out, size_t bytes)
{
    for (size_t i = 0; i < bytes; i++) {
        snprintf(out + i * 2, 3, "%02x", (unsigned)(esp_random() & 0xff));
    }
}

static void send_voice(const voice_request_t *voice)
{
    s_voice_state = "sending";
    char ip[16] = "0.0.0.0";
    esp_netif_ip_info_t info;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif != NULL && esp_netif_get_ip_info(netif, &info) == ESP_OK) {
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    }
    char key[33];
    speak_server_new_key(key);

    char text[1024];
    snprintf(text, sizeof(text),
             "Voice message from my SUPER DESKTOP desk device (the attached WAV file). "
             "1) Run `sd-transcribe <path of the attached WAV>`; it prints the language and "
             "what I said, in any language. 2) Treat that text as my real request and do it. "
             "3) When you are done, answer me out loud by running "
             "`sd-speak --to %s:%d --key %s --lang <language from step 1> \"<one to three short "
             "spoken sentences in that language: the answer or what you did>\"`. "
             "Keep the spoken answer plain, with no code or file paths.",
             ip, SPEAK_SERVER_PORT, key);
    char request_id[33];
    random_hex(request_id, 16);

    cJSON *request = cJSON_CreateObject();
    cJSON_AddStringToObject(request, "text", text);
    cJSON_AddStringToObject(request, "requestId", request_id);
    cJSON *attachments = cJSON_AddArrayToObject(request, "attachments");
    cJSON *file = cJSON_CreateObject();
    cJSON_AddStringToObject(file, "kind", "file");
    cJSON_AddStringToObject(file, "name", "voice.wav");
    cJSON_AddStringToObject(file, "dataBase64", "@B64@");
    cJSON_AddItemToArray(attachments, file);
    char *json = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);

    char *mark = json != NULL ? strstr(json, "@B64@") : NULL;
    size_t b64_len = 0;
    mbedtls_base64_encode(NULL, 0, &b64_len, voice->wav, voice->len);
    char *body = NULL;
    if (mark != NULL) {
        size_t head = mark - json;
        size_t tail = strlen(mark + 5);
        body = heap_caps_malloc(head + b64_len + tail + 1, MALLOC_CAP_SPIRAM);
        if (body != NULL) {
            memcpy(body, json, head);
            size_t written = 0;
            mbedtls_base64_encode((unsigned char *)body + head, b64_len, &written,
                                  voice->wav, voice->len);
            memcpy(body + head + written, mark + 5, tail + 1);
        }
    }
    cJSON_free(json);
    if (body == NULL) {
        ESP_LOGE(TAG, "no memory for the voice upload");
        s_voice_state = "failed";
        return;
    }

    char encoded[SD_ID_LEN * 3];
    url_encode(voice->id, encoded, sizeof(encoded));
    char path[SD_ID_LEN * 3 + 48];
    snprintf(path, sizeof(path), "/api/v1/harnesses/%s/attachment-prompt", encoded);

    char *response = NULL;
    int length = 0;
    int status = 0;
    esp_err_t err = http_call_active("POST", path, body, &response, &length, &status, 90000);
    free(body);
    if (err == ESP_OK && status >= 200 && status < 300) {
        ESP_LOGI(TAG, "voice prompt (%u bytes) sent to %s", (unsigned)voice->len, voice->id);
        s_voice_state = "sent";
    } else {
        ESP_LOGW(TAG, "voice prompt to %s failed (%d): %s", voice->id, status,
                 response != NULL ? response : "");
        s_voice_state = "failed";
    }
    free(response);
}

static void try_legacy_pair_if_configured(void)
{
    if (s_legacy_done || sd_store_pc_count() > 0 ||
        CONFIG_SD_HOST[0] == '\0' || CONFIG_SD_PAIR_SECRET[0] == '\0') {
        s_legacy_done = true;
        return;
    }
    char fp[SD_FP_LEN];
    if (!sd_store_compile_time_fingerprint(fp)) {
        s_legacy_done = true;
        return;
    }
    s_legacy_done = true;
    set_state("pairing");
    if (finalize_pair_pinned(CONFIG_SD_HOST, CONFIG_SD_HOST, (uint16_t)CONFIG_SD_PORT,
                             fp, CONFIG_SD_PAIR_SECRET)) {
        s_have_prev_snapshot = false;
        s_prev_agent_count = 0;
        s_force_poll = true;
        set_state("online");
    } else if (strcmp(sd_client_state(), "denied") != 0) {
        set_state("pair failed");
    }
}

static void client_task(void *arg)
{
    (void)arg;
    ensure_clock_in_cert_window();
    sd_store_init();

    if (wifi_init_once() != ESP_OK) {
        set_state("error");
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(60000));
        }
    }

    if (s_enter_portal_req || !sd_store_has_wifi()) {
        s_enter_portal_req = false;
        set_state("wifi setup");
        sd_wifi_portal_start(portal_on_saved);
    } else {
        start_sta_with_stored_wifi();
    }

    TickType_t last_poll = 0;
    bool scanned_on_boot = false;

    while (true) {
        if (s_enter_portal_req) {
            s_enter_portal_req = false;
            s_exit_portal_req = false;
            s_portal_saved = false;
            xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
            set_state("wifi setup");
            sd_wifi_portal_start(portal_on_saved);
        }

        if (s_portal_saved) {
            s_portal_saved = false;
            vTaskDelay(pdMS_TO_TICKS(700));
            sd_wifi_portal_stop();
            start_sta_with_stored_wifi();
            scanned_on_boot = false;
        }

        if (s_exit_portal_req) {
            s_exit_portal_req = false;
            if (sd_store_has_wifi()) {
                sd_wifi_portal_stop();
                start_sta_with_stored_wifi();
            }
        }

        if (sd_wifi_portal_active()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (!sd_store_has_wifi()) {
            set_state("no wifi");
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        if (sd_client_wifi_connected()) {
            if (!s_speak_started) {
                speak_server_start();
                s_speak_started = true;
            }
            if (!scanned_on_boot) {
                scanned_on_boot = true;
                try_legacy_pair_if_configured();
                if (!sd_client_paired()) {
                    s_scan_req = true;
                }
            }
        }

        if (s_scan_req && sd_client_wifi_connected()) {
            s_scan_req = false;
            run_mdns_scan();
        }

        if (s_pair_cancel_req && s_pair_start_req) {
            s_pair_cancel_req = false;
            s_pair_start_req = false;
            update_pair_status(SD_PAIR_IDLE, "", "", "", "", 0);
        }

        if (s_pair_start_req && sd_client_wifi_connected()) {
            s_pair_start_req = false;
            run_code_pair();
        }

        prompt_request_t request;
        if (xQueueReceive(s_prompt_queue, &request, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (sd_client_wifi_connected() && sd_client_paired()) {
                send_keys(request.id, request.text);
            }
        }
        voice_request_t voice;
        if (xQueueReceive(s_voice_queue, &voice, 0) == pdTRUE) {
            if (sd_client_wifi_connected() && sd_client_paired()) {
                send_voice(&voice);
            }
            free(voice.wav);
        }

        TickType_t now = xTaskGetTickCount();
        if (s_force_poll ||
            (strcmp(sd_client_state(), "unauthorized") != 0 &&
             now - last_poll >= pdMS_TO_TICKS(CONFIG_SD_POLL_SECONDS * 1000))) {
            s_force_poll = false;
            last_poll = now;
            poll_once();
        }
    }
}

void sd_client_start(sd_update_cb_t on_update)
{
    sd_store_init();
    s_ctrl_lock = xSemaphoreCreateMutex();
    s_on_update = on_update;
    s_prompt_queue = xQueueCreate(8, sizeof(prompt_request_t));
    s_voice_queue = xQueueCreate(2, sizeof(voice_request_t));
    if (xTaskCreate(client_task, "sd_client", 16384, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start the client task");
    }
}

bool sd_client_send_prompt(const char *session_id, const char *text)
{
    if (s_prompt_queue == NULL || session_id == NULL || text == NULL) {
        return false;
    }
    prompt_request_t request;
    memset(&request, 0, sizeof(request));
    strlcpy(request.id, session_id, sizeof(request.id));
    strlcpy(request.text, text, sizeof(request.text));
    return xQueueSend(s_prompt_queue, &request, 0) == pdTRUE;
}

bool sd_client_send_voice(const char *session_id, uint8_t *wav, size_t len)
{
    voice_request_t voice = {.wav = wav, .len = len};
    strlcpy(voice.id, session_id, sizeof(voice.id));
    if (s_voice_queue == NULL || xQueueSend(s_voice_queue, &voice, 0) != pdTRUE) {
        free(wav);
        return false;
    }
    s_voice_state = "sending";
    return true;
}

void sd_client_request_scan(void)
{
    s_scan_req = true;
}

void sd_client_get_discovered(sd_discovered_list_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_ctrl_lock == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
    *out = s_discovered;
    xSemaphoreGive(s_ctrl_lock);
}

bool sd_client_is_scanning(void)
{
    return s_scanning;
}

void sd_client_start_code_pair(const char *name, const char *host, uint16_t port)
{
    if (host == NULL || host[0] == '\0' || s_ctrl_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
    strlcpy(s_pair_req_name, (name != NULL && name[0] != '\0') ? name : host,
            sizeof(s_pair_req_name));
    strlcpy(s_pair_req_host, host, sizeof(s_pair_req_host));
    s_pair_req_port = port != 0 ? port : 8759;
    s_pair_cancel_req = false;
    s_pair_status.phase = SD_PAIR_COMPUTING;
    strlcpy(s_pair_status.pc_name, s_pair_req_name, sizeof(s_pair_status.pc_name));
    strlcpy(s_pair_status.pc_host, s_pair_req_host, sizeof(s_pair_status.pc_host));
    s_pair_status.code[0] = '\0';
    strlcpy(s_pair_status.message, "Preparing pairing...", sizeof(s_pair_status.message));
    s_pair_status.seconds_left = SD_TV_WINDOW_SECS;
    xSemaphoreGive(s_ctrl_lock);
    s_pair_start_req = true;
}

void sd_client_cancel_code_pair(void)
{
    s_pair_cancel_req = true;
}

void sd_client_get_pair_status(sd_pair_status_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_ctrl_lock == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
    *out = s_pair_status;
    xSemaphoreGive(s_ctrl_lock);
}

void sd_client_select_pc(int idx)
{
    if (!sd_store_select_pc(idx)) {
        return;
    }
    s_have_prev_snapshot = false;
    s_prev_agent_count = 0;
    memset(&s_snapshot, 0, sizeof(s_snapshot));
    if (s_on_update != NULL) {
        s_on_update(&s_snapshot);
    }
    set_state("starting");
    s_force_poll = true;
}

void sd_client_forget_active_pc(void)
{
    int idx = sd_store_active_pc_index();
    if (idx < 0) {
        return;
    }
    sd_store_remove_pc(idx);
    s_have_prev_snapshot = false;
    s_prev_agent_count = 0;
    memset(&s_snapshot, 0, sizeof(s_snapshot));
    if (s_on_update != NULL) {
        s_on_update(&s_snapshot);
    }
    s_force_poll = true;
}

void sd_client_enter_wifi_setup(void)
{
    s_enter_portal_req = true;
}

void sd_client_exit_wifi_setup(void)
{
    s_exit_portal_req = true;
}

bool sd_client_take_finished_notice(char *name_out, size_t cap)
{
    if (name_out == NULL || cap == 0 || s_ctrl_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
    bool had = s_finished_notice[0] != '\0';
    if (had) {
        strlcpy(name_out, s_finished_notice, cap);
        s_finished_notice[0] = '\0';
    }
    xSemaphoreGive(s_ctrl_lock);
    return had;
}
