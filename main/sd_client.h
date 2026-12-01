#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sd_store.h"

#define SD_MAX_AGENTS     32
#define SD_ID_LEN         96
#define SD_TYPE_LEN       24
#define SD_NAME_LEN       48
#define SD_MODEL_LEN      32
#define SD_STATUS_LEN     16
#define SD_LABEL_LEN      64
#define SD_DIR_LEN        96
#define SD_PROMPT_LEN     160
#define SD_MAX_DISCOVERED 8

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

typedef struct {
    char name[SD_PC_NAME_LEN];
    char host[SD_PC_HOST_LEN];
    uint16_t port;
    bool manual;
} sd_discovered_pc_t;

typedef struct {
    sd_discovered_pc_t pcs[SD_MAX_DISCOVERED];
    int count;
} sd_discovered_list_t;

typedef enum {
    SD_PAIR_IDLE = 0,
    SD_PAIR_COMPUTING,
    SD_PAIR_WAIT_OPEN,
    SD_PAIR_WAIT_CODE,
    SD_PAIR_FINALIZING,
    SD_PAIR_DONE,
    SD_PAIR_FAILED,
} sd_pair_phase_t;

typedef struct {
    sd_pair_phase_t phase;
    char pc_name[SD_PC_NAME_LEN];
    char pc_host[SD_PC_HOST_LEN];
    char code[15];
    char message[64];
    int seconds_left;
} sd_pair_status_t;

typedef void (*sd_update_cb_t)(const sd_snapshot_t *snapshot);

// Starts Wi-Fi, optional setup portal, discovery/pairing, and the poll loop.
void sd_client_start(sd_update_cb_t on_update);

// Queues a prompt to be sent by the client task. Returns false if the queue is full.
bool sd_client_send_prompt(const char *session_id, const char *text);

// Queues a recorded WAV for the session as a voice prompt. Takes ownership of
// wav (freed after sending, or right away if the queue is full).
bool sd_client_send_voice(const char *session_id, uint8_t *wav, size_t len);

// "", "sending", "sent", "failed": the last voice prompt.
const char *sd_client_voice_state(void);

// "starting", "no wifi", "wifi setup", "wifi", "unpaired", "pairing",
// "pair failed", "online", "denied", "unauthorized", "error".
const char *sd_client_state(void);

bool sd_client_paired(void);
bool sd_client_wifi_connected(void);

// Triggers an asynchronous mDNS LAN scan (_omarchy-harness._tcp).
void sd_client_request_scan(void);
void sd_client_get_discovered(sd_discovered_list_t *out);
bool sd_client_is_scanning(void);

// Starts/cancels TV code pairing with a specific PC host:port.
void sd_client_start_code_pair(const char *name, const char *host, uint16_t port);
void sd_client_cancel_code_pair(void);
void sd_client_get_pair_status(sd_pair_status_t *out);

// Switches active saved PC or forgets the currently active PC.
void sd_client_select_pc(int idx);
void sd_client_forget_active_pc(void);

// Enters/exits the SoftAP Wi-Fi provisioning portal.
void sd_client_enter_wifi_setup(void);
void sd_client_exit_wifi_setup(void);

// Returns true once when any harness has transitioned to FINISHED since the last call.
bool sd_client_take_finished_notice(char *name_out, size_t cap);
