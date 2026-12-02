/**
 * @file url_guard.h
 * @brief Block private / loopback / link-local HTTP(S) targets (SSRF hardening).
 *
 * Rejects non-http(s) schemes, hostname "localhost", and literal IPs in
 * RFC1918 / CGNAT / loopback / link-local / multicast / reserved ranges.
 * Hostnames are resolved via getaddrinfo; any private answer is refused.
 * DNS failure is fail-closed (unresolved host is blocked). DNS can still
 * change between check and connect (TOCTOU).
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Return true if url may be fetched (http/https to a non-private host).
 * On false, writes a short reason into err (when errLen > 0).
 */
bool url_guard_allow(const char *url, char *err, int errLen);

/**
 * Same scheme/loopback/link-local/multicast/metadata checks as url_guard_allow(),
 * while allowing RFC1918 / CGNAT / IPv6 ULA intranet hosts (used for LAN/self-hosted
 * NeoMind image/frame fetches; OTA stays strict via url_guard_allow).
 */
bool url_guard_allow_lan(const char *url, char *err, int errLen);

#ifdef __cplusplus
}
#endif
