#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 16 kHz mono 16-bit, both ways.
#define AUDIO_SAMPLE_RATE 16000
#define AUDIO_MAX_RECORD_SECONDS 30

bool audio_init(void);
bool audio_ready(void);

// Recording runs until stop or cancel, capped at AUDIO_MAX_RECORD_SECONDS.
void audio_record_start(void);
void audio_record_cancel(void);
// Returns a malloc'd WAV file (caller frees), or NULL if nothing was recorded.
uint8_t *audio_record_stop(size_t *wav_len);
int audio_record_seconds(void);

// Plays a 16 kHz mono 16-bit PCM WAV. Blocks until done.
bool audio_play_wav(const uint8_t *wav, size_t len);
bool audio_playing(void);

// Plays a short, gentle two-tone chime for FINISHED harness notifications.
bool audio_play_notify_chime(void);
