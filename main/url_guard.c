/**
 * @file url_guard.c
 * @brief SSRF URL allow-list helper for device-side HTTP fetches.
 *
 * Hostname that resolves to a private address is best-effort: we call
 * getaddrinfo when the host is not already a literal IP. We cannot freeze
 * DNS between this check and the TLS connect.
 */
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "esp_log.h"

#include "url_guard.h"

#define TAG "url_guard"

static void set_err(char *err, int errLen, const char *why)
{
    if (err && errLen > 0) {
        snprintf(err, errLen, "%s", why ? why : "url blocked");
    }
}

static bool ipv4_is_blocked(const uint8_t b[4], bool allow_lan)
{
    /* 0.0.0.0/8 — "this" network / current network */
    if (b[0] == 0) {
        return true;
    }
    /* 127.0.0.0/8 */
    if (b[0] == 127) {
        return true;
    }
    /* 10.0.0.0/8 */
    if (!allow_lan && b[0] == 10) {
        return true;
    }
    /* 100.64.0.0/10 — CGNAT / shared address space */
    if (!allow_lan && b[0] == 100 && (b[1] >= 64 && b[1] <= 127)) {
        return true;
    }
    /* 172.16.0.0/12 */
    if (!allow_lan && b[0] == 172 && (b[1] >= 16 && b[1] <= 31)) {
        return true;
    }
    /* 192.168.0.0/16 */
    if (!allow_lan && b[0] == 192 && b[1] == 168) {
        return true;
    }
    /* 169.254.0.0/16 link-local */
    if (b[0] == 169 && b[1] == 254) {
        return true;
    }
    /* 224.0.0.0/4 multicast and 240.0.0.0/4 reserved */
    if (b[0] >= 224) {
        return true;
    }
    return false;
}

static bool ipv6_is_blocked(const uint8_t b[16], bool allow_lan)
{
    /* :: unspecified */
    static const uint8_t unspec[16] = { 0 };
    if (memcmp(b, unspec, 16) == 0) {
        return true;
    }
    /* ::1 */
    static const uint8_t loopback[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    if (memcmp(b, loopback, 16) == 0) {
        return true;
    }
    /* fc00::/7 unique local */
    if (!allow_lan && (b[0] & 0xfe) == 0xfc) {
        return true;
    }
    /* fe80::/10 link-local */
    if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) {
        return true;
    }
    /* fec0::/10 deprecated site-local */
    if (b[0] == 0xfe && (b[1] & 0xc0) == 0xc0) {
        return true;
    }
    /* ff00::/8 multicast */
    if (b[0] == 0xff) {
        return true;
    }
    /* IPv4-mapped ::ffff:a.b.c.d — apply the same IPv4 rules */
    static const uint8_t v4mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
    if (memcmp(b, v4mapped, 12) == 0) {
        return ipv4_is_blocked(b + 12, allow_lan);
    }
    /* NAT64 64:ff9b::/96 — apply the same IPv4 rules */
    static const uint8_t nat64[12] = { 0x00, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0 };
    if (memcmp(b, nat64, 12) == 0) {
        return ipv4_is_blocked(b + 12, allow_lan);
    }
    /* IPv4-compatible ::a.b.c.d (nonzero low 32 bits) */
    if (memcmp(b, unspec, 12) == 0) {
        return ipv4_is_blocked(b + 12, allow_lan);
    }
    return false;
}

static bool addrinfo_blocked(const struct addrinfo *res, bool allow_lan)
{
    for (const struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET && ai->ai_addr) {
            const struct sockaddr_in *sa = (const struct sockaddr_in *)ai->ai_addr;
            const uint8_t *b = (const uint8_t *)&sa->sin_addr.s_addr;
            if (ipv4_is_blocked(b, allow_lan)) {
                return true;
            }
        } else if (ai->ai_family == AF_INET6 && ai->ai_addr) {
            const struct sockaddr_in6 *sa = (const struct sockaddr_in6 *)ai->ai_addr;
            if (ipv6_is_blocked(sa->sin6_addr.s6_addr, allow_lan)) {
                return true;
            }
        }
    }
    return false;
}

/**
 * Extract host from an http(s) URL into host_out (NUL-terminated).
 * Returns false if scheme/host cannot be parsed.
 */
static bool url_extract_host(const char *url, char *host_out, size_t host_len)
{
    if (!url || !host_out || host_len < 2) {
        return false;
    }
    const char *p = url;
    if (strncasecmp(p, "https://", 8) == 0) {
        p += 8;
    } else if (strncasecmp(p, "http://", 7) == 0) {
        p += 7;
    } else {
        return false;
    }

    /* authority ends at path, query, fragment, or NUL */
    const char *end = p;
    while (*end && *end != '/' && *end != '?' && *end != '#') {
        end++;
    }

    /* userinfo@host — host starts after the last '@' in authority */
    const char *at = NULL;
    for (const char *q = p; q < end; q++) {
        if (*q == '@') {
            at = q;
        }
    }
    if (at) {
        p = at + 1;
    }

    const char *host_end;
    if (*p == '[') {
        /* [IPv6] or [IPv6]:port */
        const char *rb = memchr(p + 1, ']', (size_t)(end - (p + 1)));
        if (!rb) {
            return false;
        }
        p++;
        host_end = rb;
    } else {
        host_end = p;
        while (host_end < end && *host_end != ':') {
            host_end++;
        }
    }

    size_t n = (size_t)(host_end - p);
    if (n == 0 || n >= host_len) {
        return false;
    }
    memcpy(host_out, p, n);
    host_out[n] = '\0';

    /* strip a single trailing dot (DNS root) */
    if (n > 1 && host_out[n - 1] == '.') {
        host_out[n - 1] = '\0';
    }
    return true;
}

static bool url_guard_check(const char *url, bool allow_lan, char *err, int errLen)
{
    if (!url || !url[0]) {
        set_err(err, errLen, "empty url");
        return false;
    }
    if (strncasecmp(url, "https://", 8) != 0 && strncasecmp(url, "http://", 7) != 0) {
        set_err(err, errLen, "url must be http(s)");
        ESP_LOGW(TAG, "blocked non-http(s) url");
        return false;
    }

    char host[256];
    if (!url_extract_host(url, host, sizeof(host))) {
        set_err(err, errLen, "bad url host");
        ESP_LOGW(TAG, "blocked unparseable url host");
        return false;
    }

    if (strcasecmp(host, "localhost") == 0) {
        set_err(err, errLen, "url host blocked");
        ESP_LOGW(TAG, "blocked localhost");
        return false;
    }

    /* Literal IPv4 */
    {
        struct in_addr a4;
        if (inet_pton(AF_INET, host, &a4) == 1) {
            if (ipv4_is_blocked((const uint8_t *)&a4.s_addr, allow_lan)) {
                set_err(err, errLen, "url host blocked");
                ESP_LOGW(TAG, "blocked IPv4 %s", host);
                return false;
            }
            return true; /* allowed literal — no DNS needed */
        }
    }

    /* Literal IPv6 */
    {
        struct in6_addr a6;
        if (inet_pton(AF_INET6, host, &a6) == 1) {
            if (ipv6_is_blocked(a6.s6_addr, allow_lan)) {
                set_err(err, errLen, "url host blocked");
                ESP_LOGW(TAG, "blocked IPv6 %s", host);
                return false;
            }
            return true;
        }
    }

    /* Hostname: best-effort DNS — reject if any answer is blocked. */
    struct addrinfo hints = { 0 };
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, NULL, &hints, &res);
    if (gai != 0 || !res) {
        /* Fail closed: an unresolvable name must not skip the address check
         * (a later attacker-controlled answer could be loopback/link-local). */
        set_err(err, errLen, "url host unresolved");
        ESP_LOGW(TAG, "blocked hostname %s (getaddrinfo %d)", host, gai);
        return false;
    }
    bool blocked = addrinfo_blocked(res, allow_lan);
    freeaddrinfo(res);
    if (blocked) {
        set_err(err, errLen, "url host blocked");
        ESP_LOGW(TAG, "blocked hostname %s (resolved blocked range)", host);
        return false;
    }
    return true;
}

bool url_guard_allow(const char *url, char *err, int errLen)
{
    return url_guard_check(url, false, err, errLen);
}

bool url_guard_allow_lan(const char *url, char *err, int errLen)
{
    return url_guard_check(url, true, err, errLen);
}
