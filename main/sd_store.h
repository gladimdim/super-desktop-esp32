#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SD_MAX_PCS     4
#define SD_PC_NAME_LEN 40
#define SD_PC_HOST_LEN 64
#define SD_FP_LEN      65
#define SD_TOKEN_LEN   96

typedef struct {
    char name[SD_PC_NAME_LEN];
    char host[SD_PC_HOST_LEN];
    uint16_t port;
    char fingerprint[SD_FP_LEN];
    char token[SD_TOKEN_LEN];
} sd_pc_profile_t;

// Loads NVS credentials, device ID, Wi-Fi settings, and saved PC profiles.
// Safe to call multiple times; subsequent calls are no-ops.
void sd_store_init(void);

// Returns the persistent 32-hex device installation ID.
const char *sd_store_device_id(void);

// Wi-Fi credentials (NVS takes precedence over CONFIG_SD_WIFI_* fallbacks).
bool sd_store_has_wifi(void);
bool sd_store_get_wifi(char *ssid, size_t ssid_cap, char *pass, size_t pass_cap);
bool sd_store_set_wifi(const char *ssid, const char *pass);

// Saved PC profiles (up to SD_MAX_PCS).
int sd_store_pc_count(void);
int sd_store_active_pc_index(void);
bool sd_store_get_pc(int idx, sd_pc_profile_t *out);
bool sd_store_get_active_pc(sd_pc_profile_t *out);
bool sd_store_select_pc(int idx);
bool sd_store_upsert_pc(const sd_pc_profile_t *pc, bool make_active);
bool sd_store_remove_pc(int idx);
void sd_store_clear_active_token(void);

// Extracts the SHA-256 hex fingerprint of the optional compile-time sd_cert.h.
// Returns false when sd_cert.h was not generated.
bool sd_store_compile_time_fingerprint(char out[SD_FP_LEN]);

// Notification chime on FINISHED harness transition (persisted in NVS, default on).
bool sd_store_notify_sound(void);
bool sd_store_set_notify_sound(bool enabled);
