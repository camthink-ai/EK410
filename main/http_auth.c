/**
 * @file http_auth.c
 * @brief Stateless HTTP Basic Auth, salted SHA-256 hashing, rate limiting,
 *        and 4-quadrant SoftAP/STA access policy.
 */
#include <string.h>

#include "http_auth.h"

#ifdef ESP_PLATFORM
#include "mbedtls/sha256.h"
#endif

#ifndef ESP_PLATFORM
static inline uint32_t rotr32(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static void host_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    uint64_t bit_len = (uint64_t)len * 8ULL;
    size_t total_blocks = (len + 1 + 8 + 63) / 64;
    for (size_t b = 0; b < total_blocks; b++) {
        uint8_t blk[64];
        memset(blk, 0, sizeof(blk));
        size_t off = b * 64;
        for (size_t i = 0; i < 64; i++) {
            size_t pos = off + i;
            if (pos < len) {
                blk[i] = data[pos];
            } else if (pos == len) {
                blk[i] = 0x80;
            }
        }
        if (b + 1 == total_blocks) {
            for (int i = 0; i < 8; i++) {
                blk[56 + i] = (uint8_t)(bit_len >> (56 - i * 8));
            }
        }
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = ((uint32_t)blk[i * 4] << 24) |
                   ((uint32_t)blk[i * 4 + 1] << 16) |
                   ((uint32_t)blk[i * 4 + 2] << 8) |
                   ((uint32_t)blk[i * 4 + 3]);
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], bv = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hv = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = hv + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & bv) ^ (a & c) ^ (bv & c);
            uint32_t temp2 = S0 + maj;
            hv = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = bv;
            bv = a;
            a = temp1 + temp2;
        }
        h[0] += a;
        h[1] += bv;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hv;
    }

    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(h[i]);
    }
}
#endif

void http_auth_sha256(const uint8_t *data, size_t len, uint8_t out[HTTP_AUTH_HASH_LEN])
{
    if (!out) {
        return;
    }
    static const uint8_t empty = 0;
    const uint8_t *src = (data && len > 0) ? data : &empty;
#ifdef ESP_PLATFORM
    (void)mbedtls_sha256(src, len, out, 0);
#else
    host_sha256(src, len, out);
#endif
}

void http_auth_hash_password(const uint8_t salt[HTTP_AUTH_SALT_LEN],
                             const char *password,
                             uint8_t out_hash[HTTP_AUTH_HASH_LEN])
{
    uint8_t buf[HTTP_AUTH_SALT_LEN + HTTP_AUTH_PASS_MAX];
    if (!salt || !out_hash) {
        return;
    }
    memcpy(buf, salt, HTTP_AUTH_SALT_LEN);
    size_t plen = password ? strlen(password) : 0;
    if (plen > HTTP_AUTH_PASS_MAX) {
        plen = HTTP_AUTH_PASS_MAX;
    }
    if (plen > 0) {
        memcpy(buf + HTTP_AUTH_SALT_LEN, password, plen);
    }
    http_auth_sha256(buf, HTTP_AUTH_SALT_LEN + plen, out_hash);
    memset(buf, 0, sizeof(buf));
}

bool http_auth_ct_eq(const uint8_t *a, const uint8_t *b, size_t len)
{
    if (!a || !b) {
        return false;
    }
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

bool http_auth_valid_username(const char *user)
{
    if (!user) {
        return false;
    }
    size_t n = strlen(user);
    if (n < 1 || n > HTTP_AUTH_USER_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)user[i];
        if (c < 0x21 || c > 0x7e || c == ':') {
            return false;
        }
    }
    return true;
}

bool http_auth_valid_password(const char *pass)
{
    if (!pass) {
        return false;
    }
    size_t n = strlen(pass);
    if (n < HTTP_AUTH_PASS_MIN || n > HTTP_AUTH_PASS_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)pass[i];
        if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

static int b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static unsigned char ascii_lower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

bool http_auth_parse_basic(const char *header,
                           char *user_out, size_t user_cap,
                           char *pass_out, size_t pass_cap)
{
    if (!header || !user_out || user_cap < 2 || !pass_out || pass_cap < 2) {
        return false;
    }
    user_out[0] = '\0';
    pass_out[0] = '\0';

    while (*header == ' ' || *header == '\t') {
        header++;
    }
    const char *prefix = "basic";
    for (int i = 0; i < 5; i++) {
        if (ascii_lower((unsigned char)header[i]) != (unsigned char)prefix[i]) {
            return false;
        }
    }
    if (header[5] != ' ' && header[5] != '\t') {
        return false;
    }
    const char *p = header + 6;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' ||
                       p[len - 1] == '\r' || p[len - 1] == '\n')) {
        len--;
    }
    if (len == 0 || (len % 4) != 0) {
        return false;
    }

    uint8_t dec[144];
    size_t dlen = 0;
    for (size_t i = 0; i < len; i += 4) {
        unsigned char c0 = (unsigned char)p[i];
        unsigned char c1 = (unsigned char)p[i + 1];
        unsigned char c2 = (unsigned char)p[i + 2];
        unsigned char c3 = (unsigned char)p[i + 3];
        int v0 = b64_val(c0);
        int v1 = b64_val(c1);
        if (v0 < 0 || v1 < 0) {
            return false;
        }
        bool last = (i + 4 == len);
        int pad = 0;
        int v2 = 0, v3 = 0;
        if (c2 == '=') {
            if (!last || c3 != '=') {
                return false;
            }
            pad = 2;
        } else {
            v2 = b64_val(c2);
            if (v2 < 0) {
                return false;
            }
            if (c3 == '=') {
                if (!last) {
                    return false;
                }
                pad = 1;
            } else {
                v3 = b64_val(c3);
                if (v3 < 0) {
                    return false;
                }
            }
        }
        uint32_t triple = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12) |
                          ((uint32_t)v2 << 6) | (uint32_t)v3;
        size_t emit = 3U - (size_t)pad;
        if (dlen + emit >= sizeof(dec)) {
            return false;
        }
        dec[dlen++] = (uint8_t)((triple >> 16) & 0xFFU);
        if (emit >= 2) {
            dec[dlen++] = (uint8_t)((triple >> 8) & 0xFFU);
        }
        if (emit >= 3) {
            dec[dlen++] = (uint8_t)(triple & 0xFFU);
        }
    }

    const uint8_t *colon = memchr(dec, ':', dlen);
    if (!colon) {
        memset(dec, 0, sizeof(dec));
        return false;
    }
    size_t ulen = (size_t)(colon - dec);
    size_t plen = dlen - ulen - 1;
    if (ulen == 0 || ulen >= user_cap || plen >= pass_cap) {
        memset(dec, 0, sizeof(dec));
        return false;
    }
    /* Reject embedded NULs inside credentials. */
    if (memchr(dec, '\0', dlen) != NULL) {
        memset(dec, 0, sizeof(dec));
        return false;
    }
    memcpy(user_out, dec, ulen);
    user_out[ulen] = '\0';
    if (plen > 0) {
        memcpy(pass_out, colon + 1, plen);
    }
    pass_out[plen] = '\0';
    memset(dec, 0, sizeof(dec));
    return true;
}

bool http_auth_verify_credentials(const char *stored_user,
                                  const uint8_t stored_salt[HTTP_AUTH_SALT_LEN],
                                  const uint8_t stored_hash[HTTP_AUTH_HASH_LEN],
                                  const char *cand_user,
                                  const char *cand_pass)
{
    if (!stored_user || !stored_user[0] || !stored_salt || !stored_hash ||
        !cand_user || !cand_pass) {
        return false;
    }
    uint8_t cand_hash[HTTP_AUTH_HASH_LEN];
    http_auth_hash_password(stored_salt, cand_pass, cand_hash);
    bool hash_ok = http_auth_ct_eq(cand_hash, stored_hash, HTTP_AUTH_HASH_LEN);
    memset(cand_hash, 0, sizeof(cand_hash));

    size_t slen = strlen(stored_user);
    size_t clen = strlen(cand_user);
    bool user_ok = (slen == clen) &&
                   http_auth_ct_eq((const uint8_t *)stored_user,
                                   (const uint8_t *)cand_user, slen);
    return user_ok && hash_ok;
}

void http_auth_rl_init(http_auth_rl_t *rl)
{
    if (!rl) {
        return;
    }
    rl->fails = 0;
    rl->lock_until_s = 0;
}

bool http_auth_rl_is_locked(http_auth_rl_t *rl, int64_t now_s)
{
    if (!rl) {
        return false;
    }
    if (rl->lock_until_s > 0) {
        if (now_s < rl->lock_until_s) {
            return true;
        }
        /* Lockout expired — allow next attempt cleanly. */
        rl->fails = 0;
        rl->lock_until_s = 0;
    }
    return false;
}

void http_auth_rl_note_fail(http_auth_rl_t *rl, int64_t now_s)
{
    if (!rl) {
        return;
    }
    if (rl->fails < HTTP_AUTH_MAX_FAILS) {
        rl->fails++;
    }
    if (rl->fails >= HTTP_AUTH_MAX_FAILS) {
        rl->lock_until_s = now_s + HTTP_AUTH_LOCKOUT_S;
    }
}

void http_auth_rl_reset(http_auth_rl_t *rl)
{
    http_auth_rl_init(rl);
}

static bool uri_equals(const char *uri, const char *target)
{
    if (!uri || !target) {
        return false;
    }
    size_t n = strlen(target);
    if (strncmp(uri, target, n) != 0) {
        return false;
    }
    return uri[n] == '\0' || uri[n] == '?';
}

http_auth_decision_t http_auth_decide(const char *uri,
                                      bool is_softap_iface,
                                      bool auth_configured,
                                      bool lan_http_enabled,
                                      bool creds_valid,
                                      bool rate_limited)
{
    if (uri_equals(uri, "/") || uri_equals(uri, "/api/v1/system/authStatus")) {
        return HTTP_AUTH_ALLOW;
    }
    if (!is_softap_iface) {
        if (!lan_http_enabled) {
            return HTTP_AUTH_DENY_LAN_DISABLED;
        }
        if (!auth_configured) {
            return HTTP_AUTH_DENY_SETUP_REQUIRED;
        }
        if (rate_limited) {
            return HTTP_AUTH_DENY_RATE_LIMITED;
        }
        return creds_valid ? HTTP_AUTH_ALLOW : HTTP_AUTH_DENY_UNAUTHORIZED;
    }

    /* SoftAP interface (physical button window) */
    if (uri_equals(uri, "/api/v1/ctprov")) {
        return HTTP_AUTH_ALLOW;
    }
    if (!auth_configured) {
        if (uri_equals(uri, "/api/v1/system/setAuth") ||
            uri_equals(uri, "/api/v1/system/setFactoryInfo") ||
            uri_equals(uri, "/api/v1/system/getDevInfo")) {
            return HTTP_AUTH_ALLOW;
        }
        return HTTP_AUTH_DENY_SETUP_REQUIRED;
    }
    if (rate_limited) {
        return HTTP_AUTH_DENY_RATE_LIMITED;
    }
    return creds_valid ? HTTP_AUTH_ALLOW : HTTP_AUTH_DENY_UNAUTHORIZED;
}
