#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Encodes `len` bytes into `len * 2 + 1` lowercase hex characters.
void sd_hex_encode(const uint8_t *in, size_t len, char *out);

// Constant-time comparison of two `len`-char hex strings (case-insensitive).
bool sd_hex_equal_ct(const char *a, const char *b, size_t len);

// Computes SHA-256 of `data` as 64 lowercase hex characters + NUL.
bool sd_sha256_hex(const uint8_t *data, size_t len, char out[65]);

#ifdef ESP_PLATFORM
// Generates a random 12-char Crockford pairing code (`code12`), formatted
// `XXXX-XXXX-XXXX` string (`formatted`), and 16-byte random `nonce`.
void sd_pair_code_generate(char code12[13], char formatted[15], uint8_t nonce[16]);
#endif

// Derives the 32-byte pairing key (`PBKDF2-HMAC-SHA256`, 100,000 rounds,
// salt `"sd-tv-pair-v1" || nonce`) and 64-hex commitment (`HMAC-SHA256(key, "commit")`).
// Invokes `yield_cb` periodically when non-NULL so long derivations yield the CPU.
bool sd_pair_code_derive(const char *code12, const uint8_t nonce[16],
                         uint8_t key_out[32], char commit_hex_out[65],
                         void (*yield_cb)(void));

// Verifies `mac_hex` and decrypts `box_b64` bound to `request_id` into `plaintext_out`.
bool sd_pair_code_open(const uint8_t key[32], const char *request_id,
                       const char *box_b64, const char *mac_hex,
                       char *plaintext_out, size_t plaintext_cap);
