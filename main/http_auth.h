/**
 * @file http_auth.h
 * @brief Stateless HTTP Basic Auth, salted SHA-256 hashing, rate limiting,
 *        and 4-quadrant SoftAP/STA access policy.
 *
 * Pure C module (uses mbedtls on ESP-IDF; built-in FIPS 180-4 SHA-256 on host).
 */
#ifndef __HTTP_AUTH_H__
#define __HTTP_AUTH_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HTTP_AUTH_USER_MAX  32
#define HTTP_AUTH_PASS_MIN  8
#define HTTP_AUTH_PASS_MAX  64
#define HTTP_AUTH_SALT_LEN  16
#define HTTP_AUTH_HASH_LEN  32
#define HTTP_AUTH_MAX_FAILS 5
#define HTTP_AUTH_LOCKOUT_S 10

typedef struct {
    uint8_t fails;
    int64_t lock_until_s;
} http_auth_rl_t;

typedef enum {
    HTTP_AUTH_ALLOW = 0,
    HTTP_AUTH_DENY_SETUP_REQUIRED, /* 403 */
    HTTP_AUTH_DENY_LAN_DISABLED,   /* 403 */
    HTTP_AUTH_DENY_UNAUTHORIZED,   /* 401 */
    HTTP_AUTH_DENY_RATE_LIMITED,   /* 429 */
} http_auth_decision_t;

void http_auth_sha256(const uint8_t *data, size_t len, uint8_t out[HTTP_AUTH_HASH_LEN]);
void http_auth_hash_password(const uint8_t salt[HTTP_AUTH_SALT_LEN],
                             const char *password,
                             uint8_t out_hash[HTTP_AUTH_HASH_LEN]);
bool http_auth_ct_eq(const uint8_t *a, const uint8_t *b, size_t len);

bool http_auth_valid_username(const char *user);
bool http_auth_valid_password(const char *pass);

bool http_auth_parse_basic(const char *header,
                           char *user_out, size_t user_cap,
                           char *pass_out, size_t pass_cap);

bool http_auth_verify_credentials(const char *stored_user,
                                  const uint8_t stored_salt[HTTP_AUTH_SALT_LEN],
                                  const uint8_t stored_hash[HTTP_AUTH_HASH_LEN],
                                  const char *cand_user,
                                  const char *cand_pass);

void http_auth_rl_init(http_auth_rl_t *rl);
bool http_auth_rl_is_locked(http_auth_rl_t *rl, int64_t now_s);
void http_auth_rl_note_fail(http_auth_rl_t *rl, int64_t now_s);
void http_auth_rl_reset(http_auth_rl_t *rl);

http_auth_decision_t http_auth_decide(const char *uri,
                                      bool is_softap_iface,
                                      bool auth_configured,
                                      bool lan_http_enabled,
                                      bool creds_valid,
                                      bool rate_limited);

#ifdef __cplusplus
}
#endif

#endif /* __HTTP_AUTH_H__ */
