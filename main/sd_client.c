#include "sd_client.h"
#include "sd_cert.h"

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
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "speak_server.h"

static const char *TAG = "sd_client";

#define WIFI_CONNECTED_BIT BIT0
#define SD_NVS_NAMESPACE "sd"
#define SD_MAX_RESPONSE (2 * 1024 * 1024)

static char s_token[96];
static char s_device_id[33];
static const char *volatile s_state = "starting";
static sd_update_cb_t s_on_update;
static EventGroupHandle_t s_wifi_events;
static QueueHandle_t s_prompt_queue;
static QueueHandle_t s_voice_queue;
static const char *volatile s_voice_state = "";
static sd_snapshot_t s_snapshot;

typedef struct {
    char id[SD_ID_LEN];
    char text[300];
} prompt_request_t;

typedef struct {
    char id[SD_ID_LEN];
    uint8_t *wav;
    size_t len;
} voice_request_t;

static void set_state(const char *state)
{
    s_state = state;
}

// The bridge certificate is valid from 1975 (rcgen's fixed notBefore), while
// the ESP32 RTC starts at 1970. mbedTLS would reject it as "not yet valid"
// until the clock is moved into the certificate's window.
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
    return s_token[0] != '\0';
}

static void copy_string(char *dst, size_t dst_size, const cJSON *item)
{
    const char *value = cJSON_IsString(item) ? item->valuestring : NULL;
    if (value == NULL) {
        dst[0] = '\0';
        return;
    }
    strlcpy(dst, value, dst_size);
}

static void store_token(const char *token)
{
    strlcpy(s_token, token, sizeof(s_token));
    nvs_handle_t handle;
    if (nvs_open(SD_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (token != NULL && token[0] != '\0') {
        nvs_set_str(handle, "token", token);
    } else {
        nvs_erase_key(handle, "token");
    }
    nvs_commit(handle);
    nvs_close(handle);
}

static void store_load(void)
{
    s_token[0] = '\0';
    s_device_id[0] = '\0';

    nvs_handle_t handle;
    if (nvs_open(SD_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        size_t size = sizeof(s_token);
        nvs_get_str(handle, "token", s_token, &size);
        size = sizeof(s_device_id);
        nvs_get_str(handle, "devid", s_device_id, &size);
        nvs_close(handle);
    }

    if (s_device_id[0] == '\0') {
        uint8_t raw[16];
        esp_fill_random(raw, sizeof(raw));
        for (int i = 0; i < (int)sizeof(raw); i++) {
            snprintf(s_device_id + i * 2, 3, "%02x", raw[i]);
        }
        if (nvs_open(SD_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_str(handle, "devid", s_device_id);
            nvs_commit(handle);
            nvs_close(handle);
        }
    }
}

static esp_err_t http_event_handler(esp_http_client_event_t *event)
{
    (void)event;
    return ESP_OK;
}

// Performs one HTTPS request against the bridge. The self-signed certificate in
// sd_cert.h is used as the only trust anchor; the certificate has no matching
// CN for an IP address, so the common-name check is skipped.
static esp_err_t http_call_timeout(const char *method, const char *path, const char *body,
                                   char **response, int *response_len, int *status_out,
                                   int timeout_ms)
{
    *response = NULL;
    *response_len = 0;
    if (status_out != NULL) {
        *status_out = 0;
    }

    char url[192];
    snprintf(url, sizeof(url), "https://%s:%d%s", CONFIG_SD_HOST, CONFIG_SD_PORT, path);

    esp_http_client_config_t config = {
        .url = url,
        .cert_pem = SD_CERT_PEM,
        .skip_cert_common_name_check = true,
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
    if (s_token[0] != '\0') {
        char authorization[128];
        snprintf(authorization, sizeof(authorization), "Bearer %s", s_token);
        esp_http_client_set_header(client, "Authorization", authorization);
    }

    int body_len = body != NULL ? (int)strlen(body) : 0;
    esp_err_t err = esp_http_client_open(client, body_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s %s: open failed (%s)", method, path, esp_err_to_name(err));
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

static esp_err_t http_call(const char *method, const char *path, const char *body,
                           char **response, int *response_len, int *status_out)
{
    return http_call_timeout(method, path, body, response, response_len, status_out, 15000);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi disconnected, retrying");
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static esp_err_t wifi_start(void)
{
    s_wifi_events = xEventGroupCreate();
    if (s_wifi_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               wifi_event_handler, NULL));

    wifi_config_t config = {0};
    strlcpy((char *)config.sta.ssid, CONFIG_SD_WIFI_SSID, sizeof(config.sta.ssid));
    strlcpy((char *)config.sta.password, CONFIG_SD_WIFI_PASSWORD, sizeof(config.sta.password));
    config.sta.threshold.authmode =
        CONFIG_SD_WIFI_PASSWORD[0] != '\0' ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_start());
    return ESP_OK;
}

static bool wait_for_wifi(void)
{
    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdTRUE, pdMS_TO_TICKS(45000));
    return (bits & WIFI_CONNECTED_BIT) != 0;
}

static bool pair_device(void)
{
    if (CONFIG_SD_PAIR_SECRET[0] == '\0') {
        ESP_LOGE(TAG, "CONFIG_SD_PAIR_SECRET is empty; run tools/invitation.sh");
        return false;
    }

    cJSON *request = cJSON_CreateObject();
    cJSON_AddStringToObject(request, "deviceName", "ESP32-S3 SD");
    cJSON_AddStringToObject(request, "deviceType", "mobile");
    cJSON_AddStringToObject(request, "deviceId", s_device_id);
    cJSON_AddStringToObject(request, "secret", CONFIG_SD_PAIR_SECRET);
    char *body = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);

    char *response = NULL;
    int length = 0;
    int status = 0;
    esp_err_t err = http_call("POST", "/api/v1/pair", body, &response, &length, &status);
    cJSON_free(body);

    if (err != ESP_OK || status != 202) {
        ESP_LOGE(TAG, "pair request failed (status %d): %s", status,
                 response != NULL ? response : "");
        free(response);
        return false;
    }

    cJSON *reply = cJSON_Parse(response);
    free(response);
    const cJSON *request_id_item = reply != NULL ? cJSON_GetObjectItem(reply, "requestId") : NULL;
    char request_id[80] = {0};
    copy_string(request_id, sizeof(request_id), request_id_item);
    if (reply != NULL) {
        cJSON_Delete(reply);
    }
    if (request_id[0] == '\0') {
        ESP_LOGE(TAG, "pair reply had no requestId");
        return false;
    }

    set_state("pairing");
    for (int attempt = 0; attempt < 150; attempt++) {
        cJSON *poll = cJSON_CreateObject();
        cJSON_AddStringToObject(poll, "requestId", request_id);
        char *poll_body = cJSON_PrintUnformatted(poll);
        cJSON_Delete(poll);

        response = NULL;
        err = http_call("POST", "/api/v1/pair/poll", poll_body, &response, &length, &status);
        cJSON_free(poll_body);
        if (err != ESP_OK) {
            free(response);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        if (status == 404 || status == 410) {
            ESP_LOGE(TAG, "pairing request expired (status %d)", status);
            free(response);
            return false;
        }

        cJSON *state = cJSON_Parse(response);
        const cJSON *status_item = state != NULL ? cJSON_GetObjectItem(state, "status") : NULL;
        const char *pair_status = cJSON_IsString(status_item) ? status_item->valuestring : "";
        const cJSON *token_item = state != NULL ? cJSON_GetObjectItem(state, "token") : NULL;

        if (strcmp(pair_status, "paired") == 0 && cJSON_IsString(token_item)) {
            store_token(token_item->valuestring);
            if (state != NULL) {
                cJSON_Delete(state);
            }
            free(response);
            ESP_LOGI(TAG, "paired");
            return true;
        }
        if (strcmp(pair_status, "denied") == 0) {
            if (state != NULL) {
                cJSON_Delete(state);
            }
            free(response);
            set_state("denied");
            ESP_LOGE(TAG, "pairing denied on the desktop");
            return false;
        }
        if (state != NULL) {
            cJSON_Delete(state);
        }
        free(response);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    return false;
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

static void poll_once(void)
{
    char *response = NULL;
    int length = 0;
    int status = 0;
    esp_err_t err = http_call("GET", "/api/v1/harnesses", NULL, &response, &length, &status);
    if (err != ESP_OK) {
        set_state("error");
        free(response);
        return;
    }
    if (status == 401) {
        ESP_LOGW(TAG, "token rejected; flash a new pairing secret to re-pair");
        store_token("");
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
    esp_err_t err = http_call("POST", path, body, &response, &length, &status);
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

// The harness gets the WAV as a file attachment plus instructions: transcribe
// it locally, act on it, then answer out loud through this device.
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

    // Splice the base64 in place of the placeholder so the WAV is copied once.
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
    esp_err_t err = http_call_timeout("POST", path, body, &response, &length, &status, 90000);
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

static void client_task(void *arg)
{
    (void)arg;
    ensure_clock_in_cert_window();
    store_load();

    if (wifi_start() != ESP_OK) {
        set_state("error");
        vTaskDelete(NULL);
        return;
    }
    set_state("wifi");
    if (!wait_for_wifi()) {
        ESP_LOGE(TAG, "Wi-Fi did not connect");
        set_state("error");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Wi-Fi connected");
    speak_server_start();

    int failures = 0;
    while (!sd_client_paired()) {
        set_state("pairing");
        if (pair_device()) {
            break;
        }
        if (strcmp(sd_client_state(), "denied") == 0) {
            vTaskDelay(pdMS_TO_TICKS(30000));
        } else if (++failures >= 3) {
            set_state("error");
            ESP_LOGE(TAG, "pairing failed; flash a fresh secret from tools/invitation.sh");
            vTaskDelete(NULL);
            return;
        } else {
            vTaskDelay(pdMS_TO_TICKS(10000));
        }
    }

    set_state("online");
    TickType_t last_poll = 0;

    while (true) {
        prompt_request_t request;
        if (xQueueReceive(s_prompt_queue, &request, pdMS_TO_TICKS(200)) == pdTRUE) {
            send_keys(request.id, request.text);
        }
        voice_request_t voice;
        if (xQueueReceive(s_voice_queue, &voice, 0) == pdTRUE) {
            send_voice(&voice);
            free(voice.wav);
        }

        TickType_t now = xTaskGetTickCount();
        if (strcmp(sd_client_state(), "unauthorized") != 0 &&
            now - last_poll >= pdMS_TO_TICKS(CONFIG_SD_POLL_SECONDS * 1000)) {
            last_poll = now;
            poll_once();
        }
    }
}

void sd_client_start(sd_update_cb_t on_update)
{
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

const char *sd_client_voice_state(void)
{
    return s_voice_state;
}
