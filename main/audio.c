#include "audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "sd_audio";

#define RECORD_CAPACITY (AUDIO_SAMPLE_RATE * AUDIO_MAX_RECORD_SECONDS)
#define CHUNK_SAMPLES 512
#define WAV_HEADER_LEN 44

static esp_codec_dev_handle_t s_dev;
static int16_t *s_samples;
static volatile size_t s_count;
static volatile bool s_recording;
static volatile bool s_playing;
static SemaphoreHandle_t s_done;
static SemaphoreHandle_t s_play_lock;

static void record_task(void *arg)
{
    (void)arg;
    int16_t chunk[CHUNK_SAMPLES];
    while (true) {
        if (!s_recording) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (esp_codec_dev_read(s_dev, chunk, sizeof(chunk)) != ESP_CODEC_DEV_OK) {
            continue;
        }
        size_t room = RECORD_CAPACITY - s_count;
        size_t take = room < CHUNK_SAMPLES ? room : CHUNK_SAMPLES;
        if (s_recording && take > 0) {
            memcpy(s_samples + s_count, chunk, take * sizeof(int16_t));
            s_count += take;
        }
        if (!s_recording || s_count >= RECORD_CAPACITY) {
            xSemaphoreGive(s_done);
            while (s_recording && s_count >= RECORD_CAPACITY) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }
}

static i2s_std_config_t i2s_config(void)
{
    i2s_std_config_t config = {
        .clk_cfg = {
            .sample_rate_hz = AUDIO_SAMPLE_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_AUDIO_PIN_MCLK,
            .bclk = BOARD_AUDIO_PIN_BCLK,
            .ws = BOARD_AUDIO_PIN_WS,
            .dout = BOARD_AUDIO_PIN_DOUT,
            .din = BOARD_AUDIO_PIN_DIN,
        },
    };
    return config;
}

bool audio_init(void)
{
    s_samples = heap_caps_malloc(RECORD_CAPACITY * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_done = xSemaphoreCreateBinary();
    s_play_lock = xSemaphoreCreateMutex();
    if (s_samples == NULL || s_done == NULL || s_play_lock == NULL) {
        ESP_LOGE(TAG, "no memory for the record buffer");
        return false;
    }

    gpio_config_t pa = {
        .pin_bit_mask = 1ULL << BOARD_AUDIO_PIN_PA,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&pa);
    gpio_set_level(BOARD_AUDIO_PIN_PA, 0);

    i2c_master_bus_config_t bus_config = {
        .i2c_port = BOARD_CODEC_I2C_PORT,
        .sda_io_num = BOARD_CODEC_PIN_SDA,
        .scl_io_num = BOARD_CODEC_PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {
            .enable_internal_pullup = true,
        },
    };
    i2c_master_bus_handle_t bus = NULL;
    if (i2c_new_master_bus(&bus_config, &bus) != ESP_OK) {
        ESP_LOGE(TAG, "codec i2c bus failed");
        return false;
    }

    i2s_chan_config_t chan_config = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_config.auto_clear = true;
    i2s_chan_handle_t tx = NULL;
    i2s_chan_handle_t rx = NULL;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_config, &tx, &rx));
    i2s_std_config_t std_config = i2s_config();
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &std_config));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx, &std_config));
    ESP_ERROR_CHECK(i2s_channel_enable(tx));
    ESP_ERROR_CHECK(i2s_channel_enable(rx));

    audio_codec_i2s_cfg_t data_config = {
        .port = I2S_NUM_0,
        .rx_handle = rx,
        .tx_handle = tx,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&data_config);

    audio_codec_i2c_cfg_t ctrl_config = {
        .port = BOARD_CODEC_I2C_PORT,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = bus,
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&ctrl_config);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    if (data_if == NULL || ctrl_if == NULL || gpio_if == NULL) {
        ESP_LOGE(TAG, "codec interfaces failed");
        return false;
    }

    es8311_codec_cfg_t es8311_config = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = BOARD_AUDIO_PIN_PA,
        .use_mclk = true,
        .hw_gain = {
            .pa_voltage = 5.0,
            .codec_dac_voltage = 3.3,
        },
    };
    const audio_codec_if_t *codec_if = es8311_codec_new(&es8311_config);
    if (codec_if == NULL) {
        ESP_LOGE(TAG, "ES8311 not found");
        return false;
    }

    esp_codec_dev_cfg_t dev_config = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = codec_if,
        .data_if = data_if,
    };
    s_dev = esp_codec_dev_new(&dev_config);
    esp_codec_dev_sample_info_t format = {
        .bits_per_sample = 16,
        .channel = 1,
        .sample_rate = AUDIO_SAMPLE_RATE,
    };
    if (s_dev == NULL || esp_codec_dev_open(s_dev, &format) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "codec open failed");
        s_dev = NULL;
        return false;
    }
    esp_codec_dev_set_in_gain(s_dev, 24.0);
    esp_codec_dev_set_out_vol(s_dev, 60);
    // The codec driver turns the amplifier on; keep it off until something plays.
    gpio_set_level(BOARD_AUDIO_PIN_PA, 0);

    xTaskCreate(record_task, "record", 4096, NULL, 6, NULL);
    ESP_LOGI(TAG, "ES8311 ready");
    return true;
}

bool audio_ready(void)
{
    return s_dev != NULL;
}

void audio_record_start(void)
{
    if (s_dev == NULL || s_playing) {
        return;
    }
    s_count = 0;
    xSemaphoreTake(s_done, 0);
    s_recording = true;
}

void audio_record_cancel(void)
{
    s_recording = false;
}

int audio_record_seconds(void)
{
    return (int)(s_count / AUDIO_SAMPLE_RATE);
}

static void put_le(uint8_t *at, uint32_t value, int bytes)
{
    for (int i = 0; i < bytes; i++) {
        at[i] = (uint8_t)(value >> (8 * i));
    }
}

uint8_t *audio_record_stop(size_t *wav_len)
{
    *wav_len = 0;
    if (!s_recording) {
        return NULL;
    }
    s_recording = false;
    xSemaphoreTake(s_done, pdMS_TO_TICKS(200));

    size_t data_len = s_count * sizeof(int16_t);
    // Shorter than a second is an accidental hold, not a request.
    if (s_count < AUDIO_SAMPLE_RATE) {
        return NULL;
    }
    uint8_t *wav = heap_caps_malloc(WAV_HEADER_LEN + data_len, MALLOC_CAP_SPIRAM);
    if (wav == NULL) {
        return NULL;
    }
    memcpy(wav, "RIFF", 4);
    put_le(wav + 4, 36 + data_len, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    put_le(wav + 16, 16, 4);
    put_le(wav + 20, 1, 2);  // PCM
    put_le(wav + 22, 1, 2);  // mono
    put_le(wav + 24, AUDIO_SAMPLE_RATE, 4);
    put_le(wav + 28, AUDIO_SAMPLE_RATE * 2, 4);
    put_le(wav + 32, 2, 2);
    put_le(wav + 34, 16, 2);
    memcpy(wav + 36, "data", 4);
    put_le(wav + 40, data_len, 4);
    memcpy(wav + WAV_HEADER_LEN, s_samples, data_len);
    *wav_len = WAV_HEADER_LEN + data_len;
    return wav;
}

static uint32_t get_le(const uint8_t *at, int bytes)
{
    uint32_t value = 0;
    for (int i = 0; i < bytes; i++) {
        value |= (uint32_t)at[i] << (8 * i);
    }
    return value;
}

bool audio_play_wav(const uint8_t *wav, size_t len)
{
    if (s_dev == NULL || len < 12 || memcmp(wav, "RIFF", 4) != 0 ||
        memcmp(wav + 8, "WAVE", 4) != 0) {
        return false;
    }
    const uint8_t *data = NULL;
    size_t data_len = 0;
    bool format_ok = false;
    for (size_t at = 12; at + 8 <= len;) {
        uint32_t size = get_le(wav + at + 4, 4);
        const uint8_t *body = wav + at + 8;
        if (size > len - at - 8) {
            size = len - at - 8;
        }
        if (memcmp(wav + at, "fmt ", 4) == 0 && size >= 16) {
            format_ok = get_le(body, 2) == 1 && get_le(body + 2, 2) == 1 &&
                        get_le(body + 4, 4) == AUDIO_SAMPLE_RATE && get_le(body + 14, 2) == 16;
        } else if (memcmp(wav + at, "data", 4) == 0) {
            data = body;
            data_len = size & ~(size_t)1;
            break;
        }
        at += 8 + size + (size & 1);
    }
    if (!format_ok || data == NULL) {
        ESP_LOGW(TAG, "unsupported WAV (need 16 kHz mono 16-bit PCM)");
        return false;
    }

    if (s_play_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_play_lock, portMAX_DELAY);
    s_recording = false;
    s_playing = true;
    gpio_set_level(BOARD_AUDIO_PIN_PA, 1);
    for (size_t at = 0; at < data_len; at += CHUNK_SAMPLES * 2) {
        size_t n = data_len - at < CHUNK_SAMPLES * 2 ? data_len - at : CHUNK_SAMPLES * 2;
        esp_codec_dev_write(s_dev, (void *)(data + at), n);
    }
    // Let the DMA drain before the amplifier goes off.
    static int16_t silence[CHUNK_SAMPLES];
    esp_codec_dev_write(s_dev, silence, sizeof(silence));
    gpio_set_level(BOARD_AUDIO_PIN_PA, 0);
    s_playing = false;
    xSemaphoreGive(s_play_lock);
    return true;
}

bool audio_playing(void)
{
    return s_playing;
}

bool audio_play_notify_chime(void)
{
    if (s_dev == NULL || s_play_lock == NULL || s_recording || s_playing) {
        return false;
    }
    if (xSemaphoreTake(s_play_lock, 0) != pdTRUE) {
        return false;
    }
    if (s_recording || s_playing) {
        xSemaphoreGive(s_play_lock);
        return false;
    }

    ESP_LOGI(TAG, "playing notify chime");
    int16_t buf[256];
    memset(buf, 0, sizeof(buf));

    gpio_set_level(BOARD_AUDIO_PIN_PA, 1);
    // 16 ms lead-in silence so NS4150 wakes up click-free.
    esp_codec_dev_write(s_dev, buf, sizeof(buf));

    const int total_samples = 5120;  // 320 ms at 16 kHz
    for (int offset = 0; offset < total_samples; offset += 256) {
        for (int i = 0; i < 256; i++) {
            float t = (float)(offset + i) / (float)AUDIO_SAMPLE_RATE;
            float sample = 0.0f;

            // Note 1: G5 (783.99 Hz), soft 8 ms attack, gentle decay.
            if (t < 0.160f) {
                float env = (t < 0.008f) ? sinf(1.570796327f * t / 0.008f) : 1.0f;
                env *= expf(-t / 0.060f);
                sample += env * (sinf(6.283185307f * 783.99f * t) +
                                 0.14f * sinf(6.283185307f * 1567.98f * t));
            }

            // Note 2: C6 (1046.50 Hz) overlapping from 95 ms for a warm chime.
            if (t >= 0.095f) {
                float t2 = t - 0.095f;
                float env = (t2 < 0.008f) ? sinf(1.570796327f * t2 / 0.008f) : 1.0f;
                env *= expf(-t2 / 0.085f);
                sample += env * (sinf(6.283185307f * 1046.50f * t2) +
                                 0.12f * sinf(6.283185307f * 2093.00f * t2));
            }

            if (t > 0.305f) {
                float tail = (0.320f - t) / 0.015f;
                if (tail < 0.0f) {
                    tail = 0.0f;
                }
                sample *= tail;
            }

            int32_t pcm = (int32_t)(sample * 10500.0f);
            if (pcm > 30000) pcm = 30000;
            if (pcm < -30000) pcm = -30000;
            buf[i] = (int16_t)pcm;
        }
        esp_codec_dev_write(s_dev, buf, sizeof(buf));
    }

    // 32 ms tail silence to let DMA drain before muting PA.
    memset(buf, 0, sizeof(buf));
    esp_codec_dev_write(s_dev, buf, sizeof(buf));
    esp_codec_dev_write(s_dev, buf, sizeof(buf));

    gpio_set_level(BOARD_AUDIO_PIN_PA, 0);
    xSemaphoreGive(s_play_lock);
    return true;
}
