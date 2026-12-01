#include "sd_store.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/x509_crt.h"
#include "nvs.h"
#include "sd_pair_code.h"
#include "sdkconfig.h"

#if __has_include("sd_cert.h")
#include "sd_cert.h"
#define SD_HAS_EMBEDDED_CERT 1
#else
#define SD_HAS_EMBEDDED_CERT 0
#endif

static const char *TAG = "sd_store";

#define SD_NVS_NAMESPACE "sd"
#define SD_PCS_MAGIC     0x53445043u /* 'SDPC' */
#define SD_PCS_VERSION   1u

typedef struct {
    uint32_t magic;
    uint32_t version;
    int32_t count;
    int32_t active;
    sd_pc_profile_t items[SD_MAX_PCS];
} sd_pcs_blob_t;

static SemaphoreHandle_t s_lock;
static bool s_initialized;
static char s_device_id[33];
static char s_wifi_ssid[33];
static char s_wifi_pass[65];
static sd_pcs_blob_t s_pcs;
static bool s_notify_sound = true;

static void save_pcs_locked(void)
{
    nvs_handle_t handle;
    if (nvs_open(SD_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    esp_err_t err = nvs_set_blob(handle, "pcs", &s_pcs, sizeof(s_pcs));
    if (err == ESP_OK) {
        nvs_commit(handle);
    } else {
        ESP_LOGW(TAG, "failed to save pcs blob (%s)", esp_err_to_name(err));
    }
    nvs_close(handle);
}

bool sd_store_compile_time_fingerprint(char out[SD_FP_LEN])
{
    if (out == NULL) {
        return false;
    }
    out[0] = '\0';
#if SD_HAS_EMBEDDED_CERT
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    int rc = mbedtls_x509_crt_parse(&crt, (const unsigned char *)SD_CERT_PEM,
                                    sizeof(SD_CERT_PEM));
    bool ok = rc == 0 && crt.raw.p != NULL && crt.raw.len > 0 &&
              sd_sha256_hex(crt.raw.p, crt.raw.len, out);
    mbedtls_x509_crt_free(&crt);
    return ok;
#else
    return false;
#endif
}

void sd_store_init(void)
{
    if (s_initialized) {
        return;
    }
    s_lock = xSemaphoreCreateMutex();
    s_initialized = true;

    memset(&s_pcs, 0, sizeof(s_pcs));
    s_pcs.magic = SD_PCS_MAGIC;
    s_pcs.version = SD_PCS_VERSION;
    s_pcs.active = -1;

    char legacy_token[SD_TOKEN_LEN] = {0};
    bool has_pcs_blob = false;

    nvs_handle_t handle;
    if (nvs_open(SD_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        size_t size = sizeof(s_device_id);
        nvs_get_str(handle, "devid", s_device_id, &size);

        size = sizeof(s_wifi_ssid);
        if (nvs_get_str(handle, "w_ssid", s_wifi_ssid, &size) != ESP_OK) {
            s_wifi_ssid[0] = '\0';
        }
        size = sizeof(s_wifi_pass);
        if (nvs_get_str(handle, "w_pass", s_wifi_pass, &size) != ESP_OK) {
            s_wifi_pass[0] = '\0';
        }
        uint8_t notify_sound = 1;
        if (nvs_get_u8(handle, "n_snd", &notify_sound) == ESP_OK) {
            s_notify_sound = (notify_sound != 0);
        }

        sd_pcs_blob_t loaded = {0};
        size = sizeof(loaded);
        if (nvs_get_blob(handle, "pcs", &loaded, &size) == ESP_OK &&
            size == sizeof(loaded) &&
            loaded.magic == SD_PCS_MAGIC &&
            loaded.version == SD_PCS_VERSION &&
            loaded.count >= 0 && loaded.count <= SD_MAX_PCS) {
            s_pcs = loaded;
            if (s_pcs.active >= s_pcs.count) {
                s_pcs.active = s_pcs.count > 0 ? 0 : -1;
            }
            has_pcs_blob = true;
        } else {
            size = sizeof(legacy_token);
            if (nvs_get_str(handle, "token", legacy_token, &size) != ESP_OK) {
                legacy_token[0] = '\0';
            }
        }
        nvs_close(handle);
    }

    if (s_device_id[0] == '\0') {
        uint8_t raw[16];
        esp_fill_random(raw, sizeof(raw));
        sd_hex_encode(raw, sizeof(raw), s_device_id);
        if (nvs_open(SD_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_str(handle, "devid", s_device_id);
            nvs_commit(handle);
            nvs_close(handle);
        }
    }

    if (s_wifi_ssid[0] == '\0' && CONFIG_SD_WIFI_SSID[0] != '\0') {
        strlcpy(s_wifi_ssid, CONFIG_SD_WIFI_SSID, sizeof(s_wifi_ssid));
        strlcpy(s_wifi_pass, CONFIG_SD_WIFI_PASSWORD, sizeof(s_wifi_pass));
    }

    if (!has_pcs_blob && legacy_token[0] != '\0' && CONFIG_SD_HOST[0] != '\0') {
        char fp[SD_FP_LEN];
        if (sd_store_compile_time_fingerprint(fp)) {
            sd_pc_profile_t migrated = {0};
            strlcpy(migrated.name, CONFIG_SD_HOST, sizeof(migrated.name));
            strlcpy(migrated.host, CONFIG_SD_HOST, sizeof(migrated.host));
            migrated.port = (uint16_t)CONFIG_SD_PORT;
            strlcpy(migrated.fingerprint, fp, sizeof(migrated.fingerprint));
            strlcpy(migrated.token, legacy_token, sizeof(migrated.token));
            s_pcs.items[0] = migrated;
            s_pcs.count = 1;
            s_pcs.active = 0;
            save_pcs_locked();
            ESP_LOGI(TAG, "migrated legacy NVS pairing for %s", migrated.host);
        }
    }
}

const char *sd_store_device_id(void)
{
    return s_device_id;
}

bool sd_store_has_wifi(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool has = s_wifi_ssid[0] != '\0';
    xSemaphoreGive(s_lock);
    return has;
}

bool sd_store_get_wifi(char *ssid, size_t ssid_cap, char *pass, size_t pass_cap)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool has = s_wifi_ssid[0] != '\0';
    if (ssid != NULL && ssid_cap > 0) {
        strlcpy(ssid, s_wifi_ssid, ssid_cap);
    }
    if (pass != NULL && pass_cap > 0) {
        strlcpy(pass, s_wifi_pass, pass_cap);
    }
    xSemaphoreGive(s_lock);
    return has;
}

bool sd_store_set_wifi(const char *ssid, const char *pass)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_wifi_ssid, ssid, sizeof(s_wifi_ssid));
    strlcpy(s_wifi_pass, pass != NULL ? pass : "", sizeof(s_wifi_pass));

    bool ok = false;
    nvs_handle_t handle;
    if (nvs_open(SD_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        ok = nvs_set_str(handle, "w_ssid", s_wifi_ssid) == ESP_OK &&
             nvs_set_str(handle, "w_pass", s_wifi_pass) == ESP_OK &&
             nvs_commit(handle) == ESP_OK;
        nvs_close(handle);
    }
    xSemaphoreGive(s_lock);
    return ok;
}

int sd_store_pc_count(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int count = (int)s_pcs.count;
    xSemaphoreGive(s_lock);
    return count;
}

int sd_store_active_pc_index(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int active = (int)s_pcs.active;
    xSemaphoreGive(s_lock);
    return active;
}

bool sd_store_get_pc(int idx, sd_pc_profile_t *out)
{
    if (out == NULL) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = idx >= 0 && idx < s_pcs.count;
    if (ok) {
        *out = s_pcs.items[idx];
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool sd_store_get_active_pc(sd_pc_profile_t *out)
{
    if (out == NULL) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_pcs.active >= 0 && s_pcs.active < s_pcs.count;
    if (ok) {
        *out = s_pcs.items[s_pcs.active];
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool sd_store_select_pc(int idx)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = idx >= 0 && idx < s_pcs.count;
    if (ok && s_pcs.active != idx) {
        s_pcs.active = idx;
        save_pcs_locked();
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool sd_store_upsert_pc(const sd_pc_profile_t *pc, bool make_active)
{
    if (pc == NULL || pc->host[0] == '\0' || pc->port == 0) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int target = -1;
    for (int i = 0; i < s_pcs.count; i++) {
        if (strcmp(s_pcs.items[i].host, pc->host) == 0 && s_pcs.items[i].port == pc->port) {
            target = i;
            break;
        }
    }
    if (target < 0) {
        if (s_pcs.count < SD_MAX_PCS) {
            target = s_pcs.count++;
        } else {
            // Evict the first non-active slot to stay within SD_MAX_PCS.
            int evict = s_pcs.active == 0 ? 1 : 0;
            for (int i = evict; i + 1 < SD_MAX_PCS; i++) {
                s_pcs.items[i] = s_pcs.items[i + 1];
            }
            if (s_pcs.active > evict) {
                s_pcs.active--;
            }
            target = SD_MAX_PCS - 1;
        }
    }
    s_pcs.items[target] = *pc;
    if (s_pcs.items[target].name[0] == '\0') {
        strlcpy(s_pcs.items[target].name, s_pcs.items[target].host,
                sizeof(s_pcs.items[target].name));
    }
    if (make_active || s_pcs.active < 0) {
        s_pcs.active = target;
    }
    save_pcs_locked();
    xSemaphoreGive(s_lock);
    return true;
}

bool sd_store_remove_pc(int idx)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx < 0 || idx >= s_pcs.count) {
        xSemaphoreGive(s_lock);
        return false;
    }
    for (int i = idx; i + 1 < s_pcs.count; i++) {
        s_pcs.items[i] = s_pcs.items[i + 1];
    }
    s_pcs.count--;
    memset(&s_pcs.items[s_pcs.count], 0, sizeof(sd_pc_profile_t));
    if (s_pcs.count == 0) {
        s_pcs.active = -1;
    } else if (s_pcs.active == idx) {
        s_pcs.active = 0;
    } else if (s_pcs.active > idx) {
        s_pcs.active--;
    }
    save_pcs_locked();
    xSemaphoreGive(s_lock);
    return true;
}

void sd_store_clear_active_token(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_pcs.active >= 0 && s_pcs.active < s_pcs.count) {
        s_pcs.items[s_pcs.active].token[0] = '\0';
        save_pcs_locked();
    }
    xSemaphoreGive(s_lock);

    nvs_handle_t handle;
    if (nvs_open(SD_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_erase_key(handle, "token");
        nvs_commit(handle);
        nvs_close(handle);
    }
}

bool sd_store_notify_sound(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool enabled = s_notify_sound;
    xSemaphoreGive(s_lock);
    return enabled;
}

bool sd_store_set_notify_sound(bool enabled)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_notify_sound = enabled;
    bool ok = false;
    nvs_handle_t handle;
    if (nvs_open(SD_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        ok = nvs_set_u8(handle, "n_snd", enabled ? 1 : 0) == ESP_OK &&
             nvs_commit(handle) == ESP_OK;
        nvs_close(handle);
    }
    xSemaphoreGive(s_lock);
    return ok;
}
