#pragma once

#include <stdbool.h>
#include <stddef.h>

#define SPEAK_SERVER_PORT 8760

// Accepts POST /speak (a 16 kHz mono WAV) on the LAN and plays it, but only
// with a reply key that this device handed out in a recent voice prompt.
void speak_server_start(void);

// Creates a fresh reply key (32 hex characters plus NUL) and remembers it.
void speak_server_new_key(char key[33]);

// Queues a non-blocking gentle notification chime on the speaker task.
void speak_server_play_chime(void);
