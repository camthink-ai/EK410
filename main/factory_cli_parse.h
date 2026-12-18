/**
 * @file factory_cli_parse.h
 * @brief Pure-C parser and validators for UART0 factory provisioning commands.
 *
 * Host-tested directly via tools/tests/test_factory_cli.c (no ESP-IDF deps).
 */
#ifndef FACTORY_CLI_PARSE_H_
#define FACTORY_CLI_PARSE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACTORY_SN_MAX      32
#define FACTORY_PN_MAX      32
#define FACTORY_HW_MAX      16
#define FACTORY_MODEL_MAX   24
#define FACTORY_COUNTRY_MAX 8
#define FACTORY_MAC_HEX_LEN 12
#define FACTORY_CLI_JSON_MAX 256

typedef enum {
    FACTORY_CMD_IGNORE = 0,
    FACTORY_CMD_ERROR,
    FACTORY_CMD_PING,
    FACTORY_CMD_INFO,
    FACTORY_CMD_SET,
    FACTORY_CMD_SET_JSON,
    FACTORY_CMD_FACTORY_RESET,
    FACTORY_CMD_REBOOT,
    FACTORY_CMD_HELP,
} factory_cmd_kind_t;

typedef struct {
    factory_cmd_kind_t kind;
    char err[64];
    char sn[FACTORY_SN_MAX + 1];
    char pn[FACTORY_PN_MAX + 1];
    char hwVer[FACTORY_HW_MAX + 1];
    char hwModel[FACTORY_MODEL_MAX + 1];
    char country[FACTORY_COUNTRY_MAX + 1];
    char mac[FACTORY_MAC_HEX_LEN + 1]; /* normalized lowercase 12 hex chars */
    bool clear_mac;
    bool has_any;
    char json_body[FACTORY_CLI_JSON_MAX];
} factory_cli_cmd_t;

/** True if s is 1..max_len printable non-space ASCII (0x21..0x7E). */
bool factory_field_valid(const char *s, size_t max_len);

/**
 * Parse a unicast MAC ("AA:BB:CC:DD:EE:FF", "AA-BB-CC-DD-EE-FF", or
 * "AABBCCDDEEFF", case-insensitive). Rejects all-zero, broadcast, and
 * multicast (bit 0 of byte 0 set) addresses as required by esp_base_mac_addr_set.
 */
bool factory_parse_mac(const char *in, uint8_t out_bytes[6], char out_hex12[13]);

/** Format 6 MAC bytes as uppercase "AA:BB:CC:DD:EE:FF". */
void factory_format_mac_colon(const uint8_t bytes[6], char out_colon[18]);

/** Parse one trimmed/raw UART line into a factory_cli_cmd_t. */
void factory_cli_parse_line(const char *line, factory_cli_cmd_t *out);

#ifdef __cplusplus
}
#endif

#endif /* FACTORY_CLI_PARSE_H_ */
