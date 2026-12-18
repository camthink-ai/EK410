/**
 * @file factory_cli_parse.c
 * @brief Pure-C parser and validators for UART0 factory provisioning commands.
 */
#include "factory_cli_parse.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static bool ascii_eq_nocase(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool ascii_starts_nocase(const char *s, const char *prefix)
{
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) {
            return false;
        }
        s++;
        prefix++;
    }
    return true;
}

static void copy_bounded(char *dst, size_t cap, const char *src, size_t len)
{
    if (!cap) {
        return;
    }
    size_t n = (len < cap - 1) ? len : (cap - 1);
    if (n) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

static void set_error(factory_cli_cmd_t *out, const char *msg)
{
    out->kind = FACTORY_CMD_ERROR;
    copy_bounded(out->err, sizeof(out->err), msg, strlen(msg));
}

bool factory_field_valid(const char *s, size_t max_len)
{
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t len = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x21 || *p > 0x7E) {
            return false;
        }
        if (++len > max_len) {
            return false;
        }
    }
    return true;
}

bool factory_parse_mac(const char *in, uint8_t out_bytes[6], char out_hex12[13])
{
    if (!in) {
        return false;
    }
    size_t len = strlen(in);
    uint8_t bytes[6] = {0};

    if (len == 12) {
        for (int i = 0; i < 6; i++) {
            int hi = hex_val(in[i * 2]);
            int lo = hex_val(in[i * 2 + 1]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            bytes[i] = (uint8_t)((hi << 4) | lo);
        }
    } else if (len == 17) {
        char sep = in[2];
        if (sep != ':' && sep != '-') {
            return false;
        }
        for (int i = 0; i < 6; i++) {
            if (i > 0 && in[i * 3 - 1] != sep) {
                return false;
            }
            int hi = hex_val(in[i * 3]);
            int lo = hex_val(in[i * 3 + 1]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            bytes[i] = (uint8_t)((hi << 4) | lo);
        }
    } else {
        return false;
    }

    bool all_zero = true;
    bool all_ff = true;
    for (int i = 0; i < 6; i++) {
        if (bytes[i] != 0x00) {
            all_zero = false;
        }
        if (bytes[i] != 0xFF) {
            all_ff = false;
        }
    }
    if (all_zero || all_ff || (bytes[0] & 0x01) != 0) {
        return false;
    }

    if (out_bytes) {
        memcpy(out_bytes, bytes, 6);
    }
    if (out_hex12) {
        snprintf(out_hex12, 13, "%02x%02x%02x%02x%02x%02x",
                 bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]);
    }
    return true;
}

void factory_format_mac_colon(const uint8_t bytes[6], char out_colon[18])
{
    if (!bytes || !out_colon) {
        return;
    }
    snprintf(out_colon, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]);
}

static bool assign_kv(factory_cli_cmd_t *out, const char *key, const char *val)
{
    if (ascii_eq_nocase(key, "fwver") || ascii_eq_nocase(key, "fwversion") ||
        ascii_eq_nocase(key, "swver") || ascii_eq_nocase(key, "swversion") ||
        ascii_eq_nocase(key, "fw")) {
        set_error(out, "fwVersion is read-only");
        return false;
    }
    if (ascii_eq_nocase(key, "sn")) {
        if (!factory_field_valid(val, FACTORY_SN_MAX)) {
            set_error(out, "invalid sn");
            return false;
        }
        copy_bounded(out->sn, sizeof(out->sn), val, strlen(val));
        out->has_any = true;
        return true;
    }
    if (ascii_eq_nocase(key, "pn")) {
        if (!factory_field_valid(val, FACTORY_PN_MAX)) {
            set_error(out, "invalid pn");
            return false;
        }
        copy_bounded(out->pn, sizeof(out->pn), val, strlen(val));
        out->has_any = true;
        return true;
    }
    if (ascii_eq_nocase(key, "hwver") || ascii_eq_nocase(key, "hw")) {
        if (!factory_field_valid(val, FACTORY_HW_MAX)) {
            set_error(out, "invalid hwVer");
            return false;
        }
        copy_bounded(out->hwVer, sizeof(out->hwVer), val, strlen(val));
        out->has_any = true;
        return true;
    }
    if (ascii_eq_nocase(key, "hwmodel") || ascii_eq_nocase(key, "model")) {
        if (!factory_field_valid(val, FACTORY_MODEL_MAX)) {
            set_error(out, "invalid hwModel");
            return false;
        }
        copy_bounded(out->hwModel, sizeof(out->hwModel), val, strlen(val));
        out->has_any = true;
        return true;
    }
    if (ascii_eq_nocase(key, "country")) {
        if (!factory_field_valid(val, FACTORY_COUNTRY_MAX)) {
            set_error(out, "invalid country");
            return false;
        }
        copy_bounded(out->country, sizeof(out->country), val, strlen(val));
        out->has_any = true;
        return true;
    }
    if (ascii_eq_nocase(key, "mac")) {
        if (val[0] == '\0' || ascii_eq_nocase(val, "clear")) {
            out->clear_mac = true;
            out->mac[0] = '\0';
            out->has_any = true;
            return true;
        }
        char hex12[13] = {0};
        if (!factory_parse_mac(val, NULL, hex12)) {
            set_error(out, "invalid unicast MAC");
            return false;
        }
        copy_bounded(out->mac, sizeof(out->mac), hex12, strlen(hex12));
        out->clear_mac = false;
        out->has_any = true;
        return true;
    }
    set_error(out, "unknown key");
    return false;
}

static void parse_set_payload(factory_cli_cmd_t *out, const char *p)
{
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (*p == '\0') {
        set_error(out, "no fields specified");
        return;
    }
    if (*p == '{') {
        size_t len = strlen(p);
        if (len >= sizeof(out->json_body)) {
            set_error(out, "json payload too long");
            return;
        }
        out->kind = FACTORY_CMD_SET_JSON;
        copy_bounded(out->json_body, sizeof(out->json_body), p, len);
        return;
    }

    out->kind = FACTORY_CMD_SET;
    while (*p) {
        while (*p && (*p == ',' || isspace((unsigned char)*p))) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *tok_start = p;
        while (*p && *p != ',' && !isspace((unsigned char)*p)) {
            p++;
        }
        size_t tok_len = (size_t)(p - tok_start);
        const char *eq = memchr(tok_start, '=', tok_len);
        if (!eq || eq == tok_start) {
            set_error(out, "expected key=value");
            return;
        }
        char key[32];
        size_t klen = (size_t)(eq - tok_start);
        if (klen >= sizeof(key)) {
            set_error(out, "unknown key");
            return;
        }
        copy_bounded(key, sizeof(key), tok_start, klen);

        char val[96];
        size_t vlen = tok_len - klen - 1;
        if (vlen >= sizeof(val)) {
            set_error(out, "invalid field value");
            return;
        }
        copy_bounded(val, sizeof(val), eq + 1, vlen);

        if (!assign_kv(out, key, val)) {
            return;
        }
    }

    if (!out->has_any) {
        set_error(out, "no fields specified");
    }
}

void factory_cli_parse_line(const char *line, factory_cli_cmd_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->kind = FACTORY_CMD_IGNORE;
    if (!line) {
        return;
    }

    while (*line && isspace((unsigned char)*line)) {
        line++;
    }
    size_t len = strlen(line);
    while (len > 0 && isspace((unsigned char)line[len - 1])) {
        len--;
    }
    if (len == 0) {
        return;
    }

    char buf[320];
    if (len >= sizeof(buf)) {
        if (ascii_starts_nocase(line, "AT+") || ascii_starts_nocase(line, "EKF ")) {
            set_error(out, "command line too long");
        }
        return;
    }
    copy_bounded(buf, sizeof(buf), line, len);

    if (!ascii_starts_nocase(buf, "AT+") &&
        !ascii_starts_nocase(buf, "EKF ") &&
        !ascii_eq_nocase(buf, "EKF")) {
        return;
    }

    if (ascii_eq_nocase(buf, "AT+PING") || ascii_eq_nocase(buf, "EKF PING")) {
        out->kind = FACTORY_CMD_PING;
        return;
    }
    if (ascii_eq_nocase(buf, "AT+INFO") ||
        ascii_eq_nocase(buf, "AT+FACTORY?") ||
        ascii_eq_nocase(buf, "EKF GET")) {
        out->kind = FACTORY_CMD_INFO;
        return;
    }
    if (ascii_eq_nocase(buf, "AT+FACTORY_RESET")) {
        out->kind = FACTORY_CMD_FACTORY_RESET;
        return;
    }
    if (ascii_eq_nocase(buf, "AT+REBOOT")) {
        out->kind = FACTORY_CMD_REBOOT;
        return;
    }
    if (ascii_eq_nocase(buf, "AT+HELP") || ascii_eq_nocase(buf, "EKF HELP")) {
        out->kind = FACTORY_CMD_HELP;
        return;
    }
    if (ascii_starts_nocase(buf, "AT+FACTORY=")) {
        parse_set_payload(out, buf + 11);
        return;
    }
    if (ascii_starts_nocase(buf, "EKF SET ")) {
        parse_set_payload(out, buf + 8);
        return;
    }
    if (ascii_eq_nocase(buf, "EKF SET") || ascii_eq_nocase(buf, "AT+FACTORY")) {
        set_error(out, "missing parameters");
        return;
    }

    set_error(out, "unknown command");
}
