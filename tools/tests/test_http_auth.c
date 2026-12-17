/* Host unit tests for main/http_auth.c. Run by tools/run_host_tests.py. */
#include <stdio.h>
#include <string.h>

#include "http_auth.h"

static int checks, fails;

static void expect(int cond, const char *what)
{
    checks++;
    if (!cond) {
        fails++;
        printf("FAIL %s\n", what);
    }
}

static void hex_of(const uint8_t *buf, size_t n, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = hex[buf[i] >> 4];
        out[i * 2 + 1] = hex[buf[i] & 0x0f];
    }
    out[n * 2] = '\0';
}

int main(void)
{
    /* 1. NIST SHA-256 test vectors */
    uint8_t digest[32];
    char hex[65];
    http_auth_sha256((const uint8_t *)"", 0, digest);
    hex_of(digest, 32, hex);
    expect(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
           "sha256 empty");

    http_auth_sha256((const uint8_t *)"abc", 3, digest);
    hex_of(digest, 32, hex);
    expect(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
           "sha256 abc");

    /* 2. Salted hash + credential verification */
    const uint8_t salt[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    uint8_t hash[32];
    http_auth_hash_password(salt, "SecretPass123", hash);
    expect(http_auth_verify_credentials("admin", salt, hash, "admin", "SecretPass123"),
           "valid credentials verify");
    expect(!http_auth_verify_credentials("admin", salt, hash, "admin", "WrongPass123"),
           "wrong password fails");
    expect(!http_auth_verify_credentials("admin", salt, hash, "other", "SecretPass123"),
           "wrong user fails");
    expect(!http_auth_verify_credentials("admin", salt, hash, "admin2", "SecretPass123"),
           "prefix user fails");

    /* 3. Username & password validation */
    expect(http_auth_valid_username("admin"), "valid user admin");
    expect(http_auth_valid_username("qSpaces_ops-1"), "valid user symbols");
    expect(!http_auth_valid_username(""), "empty user rejected");
    expect(!http_auth_valid_username("bad user"), "space in user rejected");
    expect(!http_auth_valid_username("bad:user"), "colon in user rejected");
    expect(!http_auth_valid_username("123456789012345678901234567890123"), ">32 user rejected");

    expect(http_auth_valid_password("12345678"), "8-char pass ok");
    expect(http_auth_valid_password("pass with space:ok!"), "printable space/colon in pass ok");
    expect(!http_auth_valid_password("1234567"), "7-char pass rejected");
    expect(!http_auth_valid_password("bad\npass"), "newline in pass rejected");

    /* 4. Basic Auth header parsing */
    char u[34], p[66];
    expect(http_auth_parse_basic("Basic YWRtaW46U2VjcmV0MTI=", u, sizeof(u), p, sizeof(p)) &&
           strcmp(u, "admin") == 0 && strcmp(p, "Secret12") == 0,
           "basic parse standard");
    expect(http_auth_parse_basic("basic  YWRtaW46YTpiOmM= ", u, sizeof(u), p, sizeof(p)) &&
           strcmp(u, "admin") == 0 && strcmp(p, "a:b:c") == 0,
           "basic parse case-insensitive + colons in password");
    expect(!http_auth_parse_basic("Bearer abc", u, sizeof(u), p, sizeof(p)), "bearer rejected");
    expect(!http_auth_parse_basic("Basic !!!", u, sizeof(u), p, sizeof(p)), "bad base64 rejected");
    expect(!http_auth_parse_basic("Basic YWRtaW4=", u, sizeof(u), p, sizeof(p)), "no colon rejected");
    expect(!http_auth_parse_basic("Basic OnBhc3M=", u, sizeof(u), p, sizeof(p)), "empty user rejected");

    /* 5. Rate limiter */
    http_auth_rl_t rl;
    http_auth_rl_init(&rl);
    for (int i = 0; i < HTTP_AUTH_MAX_FAILS - 1; i++) {
        http_auth_rl_note_fail(&rl, 1000);
        expect(!http_auth_rl_is_locked(&rl, 1000), "not locked before max fails");
    }
    http_auth_rl_note_fail(&rl, 1000);
    expect(http_auth_rl_is_locked(&rl, 1000), "locked at max fails");
    expect(http_auth_rl_is_locked(&rl, 1000 + HTTP_AUTH_LOCKOUT_S - 1), "still locked before expiry");
    expect(!http_auth_rl_is_locked(&rl, 1000 + HTTP_AUTH_LOCKOUT_S), "unlocked at expiry");

    /* 6. 4-quadrant access policy */
    /* Always-open status/root routes */
    expect(http_auth_decide("/", false, false, false, false, false) == HTTP_AUTH_ALLOW,
           "/ always allowed");
    expect(http_auth_decide("/api/v1/system/authStatus?_=1", false, false, false, false, false) == HTTP_AUTH_ALLOW,
           "authStatus with query always allowed");

    /* Unconfigured + SoftAP */
    expect(http_auth_decide("/api/v1/system/setAuth", true, false, true, false, false) == HTTP_AUTH_ALLOW,
           "softap unconfigured allows setAuth");
    expect(http_auth_decide("/api/v1/ctprov", true, false, true, false, false) == HTTP_AUTH_ALLOW,
           "softap unconfigured allows ctprov");
    expect(http_auth_decide("/api/v1/system/setFactoryInfo", true, false, true, false, false) == HTTP_AUTH_ALLOW,
           "softap unconfigured allows factory burn-in");
    expect(http_auth_decide("/api/v1/system/getDevInfo", true, false, true, false, false) == HTTP_AUTH_ALLOW,
           "softap unconfigured allows getDevInfo");
    expect(http_auth_decide("/api/v1/network/setWifiParam", true, false, true, false, false) == HTTP_AUTH_DENY_SETUP_REQUIRED,
           "softap unconfigured blocks config before setAuth");

    /* Unconfigured + STA (even during APSTA!) */
    expect(http_auth_decide("/api/v1/system/setAuth", false, false, true, false, false) == HTTP_AUTH_DENY_SETUP_REQUIRED,
           "STA unconfigured blocks setAuth takeover");
    expect(http_auth_decide("/api/v1/ctprov", false, false, true, false, false) == HTTP_AUTH_DENY_SETUP_REQUIRED,
           "STA unconfigured blocks ctprov");
    expect(http_auth_decide("/api/v1/system/getDevInfo", false, false, true, false, false) == HTTP_AUTH_DENY_SETUP_REQUIRED,
           "STA unconfigured blocks getDevInfo");

    /* Configured + SoftAP */
    expect(http_auth_decide("/api/v1/ctprov", true, true, false, false, false) == HTTP_AUTH_ALLOW,
           "softap configured exempts NeoLinker ctprov even if lanHttp=false");
    expect(http_auth_decide("/api/v1/system/getDevInfo", true, true, false, false, false) == HTTP_AUTH_DENY_UNAUTHORIZED,
           "softap configured requires auth on getDevInfo");
    expect(http_auth_decide("/api/v1/system/getDevInfo", true, true, false, true, false) == HTTP_AUTH_ALLOW,
           "softap configured allows valid auth even if lanHttp=false");

    /* Configured + STA */
    expect(http_auth_decide("/api/v1/system/getDevInfo", false, true, false, true, false) == HTTP_AUTH_DENY_LAN_DISABLED,
           "STA denies when lanHttp=false even with valid creds");
    expect(http_auth_decide("/api/v1/ctprov", false, true, true, false, false) == HTTP_AUTH_DENY_UNAUTHORIZED,
           "STA requires auth on ctprov");
    expect(http_auth_decide("/api/v1/system/getDevInfo", false, true, true, false, true) == HTTP_AUTH_DENY_RATE_LIMITED,
           "STA rate limit returns 429");
    expect(http_auth_decide("/api/v1/system/getDevInfo", false, true, true, true, false) == HTTP_AUTH_ALLOW,
           "STA configured + lanHttp=true + valid creds allowed");

    printf("RESULT: %s - %d checks, %d failed\n", fails ? "fail" : "pass", checks, fails);
    return fails ? 1 : 0;
}
