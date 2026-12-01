#include "sd_pair_code.h"

#include <stdio.h>
#include <string.h>

#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

#ifdef ESP_PLATFORM
#include "esp_random.h"
#endif

#define SD_TV_ROUNDS 100000
#define SD_TV_BOX_MAX 2048

static char ascii_lower_ct(unsigned char c)
{
    unsigned is_upper = (unsigned)(c >= 'A' && c <= 'Z');
    return (char)(c + (is_upper * ('a' - 'A')));
}

void sd_hex_encode(const uint8_t *in, size_t len, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex[in[i] >> 4];
        out[i * 2 + 1] = hex[in[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

bool sd_hex_equal_ct(const char *a, const char *b, size_t len)
{
    if (a == NULL || b == NULL || strlen(a) != len || strlen(b) != len) {
        return false;
    }
    unsigned diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (unsigned char)ascii_lower_ct((unsigned char)a[i]) ^
                (unsigned char)ascii_lower_ct((unsigned char)b[i]);
    }
    return diff == 0;
}

bool sd_sha256_hex(const uint8_t *data, size_t len, char out[65])
{
    if (data == NULL || out == NULL) {
        return false;
    }
    uint8_t digest[32];
    if (mbedtls_sha256(data, len, digest, 0) != 0) {
        return false;
    }
    sd_hex_encode(digest, sizeof(digest), out);
    return true;
}

#ifdef ESP_PLATFORM
void sd_pair_code_generate(char code12[13], char formatted[15], uint8_t nonce[16])
{
    static const char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    uint8_t raw[12];
    esp_fill_random(raw, sizeof(raw));
    esp_fill_random(nonce, 16);

    int pos = 0;
    for (int i = 0; i < 12; i++) {
        char c = alphabet[raw[i] & 31];
        code12[i] = c;
        if (i == 4 || i == 8) {
            formatted[pos++] = '-';
        }
        formatted[pos++] = c;
    }
    code12[12] = '\0';
    formatted[pos] = '\0';
}
#endif

static bool hmac_sha256_2(const uint8_t *key, size_t key_len,
                          const uint8_t *part1, size_t len1,
                          const uint8_t *part2, size_t len2,
                          uint8_t out[32])
{
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == NULL) {
        return false;
    }
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    bool ok = mbedtls_md_setup(&ctx, info, 1) == 0 &&
              mbedtls_md_hmac_starts(&ctx, key, key_len) == 0 &&
              (len1 == 0 || mbedtls_md_hmac_update(&ctx, part1, len1) == 0) &&
              (len2 == 0 || mbedtls_md_hmac_update(&ctx, part2, len2) == 0) &&
              mbedtls_md_hmac_finish(&ctx, out) == 0;
    mbedtls_md_free(&ctx);
    return ok;
}

bool sd_pair_code_derive(const char *code12, const uint8_t nonce[16],
                         uint8_t key_out[32], char commit_hex_out[65],
                         void (*yield_cb)(void))
{
    if (code12 == NULL || nonce == NULL || key_out == NULL || commit_hex_out == NULL) {
        return false;
    }
    size_t code_len = strlen(code12);
    if (code_len == 0) {
        return false;
    }

    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == NULL) {
        return false;
    }

    static const char prefix[] = "sd-tv-pair-v1";
    uint8_t salt[13 + 16 + 4];
    memcpy(salt, prefix, 13);
    memcpy(salt + 13, nonce, 16);
    salt[29] = 0;
    salt[30] = 0;
    salt[31] = 0;
    salt[32] = 1;

    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    uint8_t u[32];
    uint8_t t[32];
    bool ok = mbedtls_md_setup(&ctx, info, 1) == 0 &&
              mbedtls_md_hmac_starts(&ctx, (const uint8_t *)code12, code_len) == 0 &&
              mbedtls_md_hmac_update(&ctx, salt, sizeof(salt)) == 0 &&
              mbedtls_md_hmac_finish(&ctx, u) == 0;
    if (ok) {
        memcpy(t, u, sizeof(t));
        for (int iter = 1; iter < SD_TV_ROUNDS; iter++) {
            if (mbedtls_md_hmac_reset(&ctx) != 0 ||
                mbedtls_md_hmac_update(&ctx, u, sizeof(u)) != 0 ||
                mbedtls_md_hmac_finish(&ctx, u) != 0) {
                ok = false;
                break;
            }
            for (size_t j = 0; j < sizeof(t); j++) {
                t[j] ^= u[j];
            }
            if (yield_cb != NULL && (iter & 4095) == 0) {
                yield_cb();
            }
        }
    }
    mbedtls_md_free(&ctx);

    if (ok) {
        memcpy(key_out, t, 32);
        uint8_t commit_raw[32];
        static const char commit_label[] = "commit";
        ok = hmac_sha256_2(key_out, 32, (const uint8_t *)commit_label, 6, NULL, 0, commit_raw);
        if (ok) {
            sd_hex_encode(commit_raw, sizeof(commit_raw), commit_hex_out);
        }
        memset(commit_raw, 0, sizeof(commit_raw));
    }

    memset(u, 0, sizeof(u));
    memset(t, 0, sizeof(t));
    return ok;
}

bool sd_pair_code_open(const uint8_t key[32], const char *request_id,
                       const char *box_b64, const char *mac_hex,
                       char *plaintext_out, size_t plaintext_cap)
{
    if (key == NULL || request_id == NULL || box_b64 == NULL ||
        mac_hex == NULL || plaintext_out == NULL || plaintext_cap == 0) {
        return false;
    }
    if (strlen(mac_hex) != 64) {
        return false;
    }

    uint8_t buf[SD_TV_BOX_MAX];
    size_t box_len = 0;
    if (mbedtls_base64_decode(buf, sizeof(buf), &box_len,
                              (const unsigned char *)box_b64, strlen(box_b64)) != 0) {
        return false;
    }
    if (box_len >= plaintext_cap) {
        return false;
    }

    size_t req_len = strlen(request_id);
    uint8_t mac_key[32];
    uint8_t expected_mac[32];
    static const char mac_label[] = "mac";
    bool ok = hmac_sha256_2(key, 32, (const uint8_t *)mac_label, 3, NULL, 0, mac_key) &&
              hmac_sha256_2(mac_key, 32, (const uint8_t *)request_id, req_len,
                            buf, box_len, expected_mac);
    memset(mac_key, 0, sizeof(mac_key));
    if (!ok) {
        return false;
    }

    char expected_hex[65];
    sd_hex_encode(expected_mac, sizeof(expected_mac), expected_hex);
    if (!sd_hex_equal_ct(expected_hex, mac_hex, 64)) {
        return false;
    }

    uint8_t enc_key[32];
    static const char enc_label[] = "enc";
    if (!hmac_sha256_2(key, 32, (const uint8_t *)enc_label, 3, NULL, 0, enc_key)) {
        return false;
    }

    for (size_t offset = 0; offset < box_len; offset += 32) {
        uint32_t idx = (uint32_t)(offset / 32);
        uint8_t be32[4] = {
            (uint8_t)(idx >> 24),
            (uint8_t)(idx >> 16),
            (uint8_t)(idx >> 8),
            (uint8_t)(idx),
        };
        uint8_t block[32];
        if (!hmac_sha256_2(enc_key, 32, (const uint8_t *)request_id, req_len,
                           be32, sizeof(be32), block)) {
            memset(enc_key, 0, sizeof(enc_key));
            return false;
        }
        size_t chunk = box_len - offset;
        if (chunk > 32) {
            chunk = 32;
        }
        for (size_t j = 0; j < chunk; j++) {
            plaintext_out[offset + j] = (char)(buf[offset + j] ^ block[j]);
        }
        memset(block, 0, sizeof(block));
    }
    memset(enc_key, 0, sizeof(enc_key));
    plaintext_out[box_len] = '\0';
    return true;
}
