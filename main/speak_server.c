#include "speak_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "sd_speak";

#define KEY_SLOTS 4
#define KEY_LIFETIME_US (60LL * 60 * 1000000)
#define MAX_WAV (4 * 1024 * 1024)

typedef struct {
    char key[33];
    int64_t issued;
} reply_key_t;

typedef struct {
    uint8_t *wav;
    size_t len;
} clip_t;

static reply_key_t s_keys[KEY_SLOTS];
static int s_next_key;
static SemaphoreHandle_t s_lock;
static QueueHandle_t s_clips;

void speak_server_new_key(char key[33])
{
    uint8_t raw[16];
    esp_fill_random(raw, sizeof(raw));
    for (int i = 0; i < 16; i++) {
        snprintf(key + i * 2, 3, "%02x", raw[i]);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    reply_key_t *slot = &s_keys[s_next_key];
    s_next_key = (s_next_key + 1) % KEY_SLOTS;
    strlcpy(slot->key, key, sizeof(slot->key));
    slot->issued = esp_timer_get_time();
    xSemaphoreGive(s_lock);
}

static bool key_valid(const char *key)
{
    if (strlen(key) != 32) {
        return false;
    }
    bool valid = false;
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < KEY_SLOTS; i++) {
        if (s_keys[i].key[0] != '\0' && now - s_keys[i].issued < KEY_LIFETIME_US) {
            // Constant-time compare.
            unsigned diff = 0;
            for (int c = 0; c < 32; c++) {
                diff |= (unsigned char)s_keys[i].key[c] ^ (unsigned char)key[c];
            }
            valid |= diff == 0;
        }
    }
    xSemaphoreGive(s_lock);
    return valid;
}

static esp_err_t speak_handler(httpd_req_t *req)
{
    char key[40] = "";
    if (httpd_req_get_hdr_value_str(req, "X-SD-Key", key, sizeof(key)) != ESP_OK ||
        !key_valid(key)) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "bad key\n");
    }
    if (req->content_len < 44 || req->content_len > MAX_WAV) {
        httpd_resp_set_status(req, "413 Payload Too Large");
        return httpd_resp_sendstr(req, "need a WAV up to 4 MB\n");
    }

    uint8_t *wav = heap_caps_malloc(req->content_len, MALLOC_CAP_SPIRAM);
    if (wav == NULL) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "no memory\n");
    }
    size_t used = 0;
    while (used < req->content_len) {
        int got = httpd_req_recv(req, (char *)wav + used, req->content_len - used);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (got <= 0) {
            free(wav);
            return ESP_FAIL;
        }
        used += got;
    }

    clip_t clip = {.wav = wav, .len = used};
    if (xQueueSend(s_clips, &clip, 0) != pdTRUE) {
        free(wav);
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "busy\n");
    }
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_sendstr(req, "playing\n");
}

static void player_task(void *arg)
{
    (void)arg;
    clip_t clip;
    while (true) {
        if (xQueueReceive(s_clips, &clip, portMAX_DELAY) == pdTRUE) {
            if (clip.wav == NULL) {
                audio_play_notify_chime();
            } else {
                if (!audio_play_wav(clip.wav, clip.len)) {
                    ESP_LOGW(TAG, "could not play %u bytes", (unsigned)clip.len);
                }
                free(clip.wav);
            }
        }
    }
}

void speak_server_play_chime(void)
{
    if (s_clips == NULL || uxQueueMessagesWaiting(s_clips) > 0) {
        return;
    }
    clip_t chime = {.wav = NULL, .len = 0};
    xQueueSend(s_clips, &chime, 0);
}

void speak_server_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_clips = xQueueCreate(4, sizeof(clip_t));
    xTaskCreate(player_task, "player", 5120, NULL, 5, NULL);

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = SPEAK_SERVER_PORT;
    config.ctrl_port = SPEAK_SERVER_PORT + 1;
    config.recv_wait_timeout = 15;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "speak server failed to start");
        return;
    }
    httpd_uri_t speak = {
        .uri = "/speak",
        .method = HTTP_POST,
        .handler = speak_handler,
    };
    httpd_register_uri_handler(server, &speak);
    ESP_LOGI(TAG, "listening on port %d", SPEAK_SERVER_PORT);
}
