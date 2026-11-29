#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SD_MAX_AGENTS 32
#define SD_ID_LEN     96
#define SD_TYPE_LEN   24
#define SD_NAME_LEN   48
#define SD_MODEL_LEN  32
#define SD_STATUS_LEN 16
#define SD_LABEL_LEN  64
#define SD_DIR_LEN    96
#define SD_PROMPT_LEN 160

typedef struct {
    char id[SD_ID_LEN];
    char agent_type[SD_TYPE_LEN];
    char name[SD_NAME_LEN];
    char model[SD_MODEL_LEN];
    char status[SD_STATUS_LEN];
    char label[SD_LABEL_LEN];
    char directory[SD_DIR_LEN];
    char last_prompt[SD_PROMPT_LEN];
} sd_agent_t;

typedef struct {
    sd_agent_t agents[SD_MAX_AGENTS];
    int count;
} sd_snapshot_t;

typedef void (*sd_update_cb_t)(const sd_snapshot_t *snapshot);

// Starts Wi-Fi, pairing (if needed) and the poll loop.
void sd_client_start(sd_update_cb_t on_update);

// Queues a prompt to be sent by the client task. Returns false if the queue is full.
bool sd_client_send_prompt(const char *session_id, const char *text);

// Queues a recorded WAV for the session as a voice prompt. Takes ownership of
// wav (freed after sending, or right away if the queue is full).
bool sd_client_send_voice(const char *session_id, uint8_t *wav, size_t len);

// "", "sending", "sent", "failed": the last voice prompt.
const char *sd_client_voice_state(void);

// "starting", "wifi", "pairing", "online", "denied", "error".
const char *sd_client_state(void);

bool sd_client_paired(void);
