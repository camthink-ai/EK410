/* Host unit tests for main/factory_cli_parse.c. Run by tools/run_host_tests.py. */
#include <stdio.h>
#include <string.h>

#include "factory_cli_parse.h"

static int checks, fails;

static void expect(int cond, const char *what)
{
    checks++;
    if (!cond) {
        fails++;
        printf("FAIL %s\n", what);
    }
}

int main(void)
{
    uint8_t mac_bytes[6];
    char hex12[13];
    char colon[18];

    /* 1. MAC parsing & formatting */
    expect(factory_parse_mac("D8:85:AC:60:38:3C", mac_bytes, hex12), "colon uppercase MAC");
    expect(strcmp(hex12, "d885ac60383c") == 0, "normalized lowercase hex12");
    expect(mac_bytes[0] == 0xD8 && mac_bytes[5] == 0x3C, "parsed MAC bytes");
    factory_format_mac_colon(mac_bytes, colon);
    expect(strcmp(colon, "D8:85:AC:60:38:3C") == 0, "format colon MAC");

    expect(factory_parse_mac("02-1a-2b-3c-4d-5e", mac_bytes, hex12), "hyphen lowercase MAC");
    expect(strcmp(hex12, "021a2b3c4d5e") == 0, "hyphen hex12");

    expect(factory_parse_mac("A085E3123456", mac_bytes, hex12), "bare 12-hex MAC");
    expect(strcmp(hex12, "a085e3123456") == 0, "bare 12-hex normalized");

    /* Invalid MACs: zero, broadcast, multicast (LSB of byte 0 == 1), mixed seps, bad chars */
    expect(!factory_parse_mac("00:00:00:00:00:00", mac_bytes, hex12), "reject all-zero MAC");
    expect(!factory_parse_mac("FF:FF:FF:FF:FF:FF", mac_bytes, hex12), "reject broadcast MAC");
    expect(!factory_parse_mac("01:80:C2:00:00:00", mac_bytes, hex12), "reject multicast MAC");
    expect(!factory_parse_mac("D9:85:AC:60:38:3C", mac_bytes, hex12), "reject I/G=1 bit");
    expect(!factory_parse_mac("D8:85:AC-60:38:3C", mac_bytes, hex12), "reject mixed separators");
    expect(!factory_parse_mac("D885AC60383", mac_bytes, hex12), "reject short MAC");
    expect(!factory_parse_mac("D8:85:AC:60:38:GG", mac_bytes, hex12), "reject non-hex MAC");

    /* 2. Field validation */
    expect(factory_field_valid("694307EA2F570000", FACTORY_SN_MAX), "valid 16-char SN");
    expect(!factory_field_valid("", FACTORY_SN_MAX), "reject empty field");
    expect(!factory_field_valid("SN WITH SPACE", FACTORY_SN_MAX), "reject spaces");
    expect(!factory_field_valid("012345678901234567890123456789012", FACTORY_SN_MAX), "reject >32 SN");
    expect(!factory_field_valid("TOO_LONG_COUNTRY", FACTORY_COUNTRY_MAX), "reject >8 country");

    /* 3. Command parsing: ignore boot logs / whitespace */
    factory_cli_cmd_t cmd;
    factory_cli_parse_line("", &cmd);
    expect(cmd.kind == FACTORY_CMD_IGNORE, "blank line ignored");
    factory_cli_parse_line("I (1026) app_init: Project name: ek410", &cmd);
    expect(cmd.kind == FACTORY_CMD_IGNORE, "ESP_LOG line ignored");

    /* 4. Simple verbs (case-insensitive, CRLF tolerant) */
    factory_cli_parse_line("  at+ping\r\n", &cmd);
    expect(cmd.kind == FACTORY_CMD_PING, "AT+PING");
    factory_cli_parse_line("EKF PING", &cmd);
    expect(cmd.kind == FACTORY_CMD_PING, "EKF PING");
    factory_cli_parse_line("AT+INFO", &cmd);
    expect(cmd.kind == FACTORY_CMD_INFO, "AT+INFO");
    factory_cli_parse_line("AT+FACTORY?", &cmd);
    expect(cmd.kind == FACTORY_CMD_INFO, "AT+FACTORY?");
    factory_cli_parse_line("EKF GET", &cmd);
    expect(cmd.kind == FACTORY_CMD_INFO, "EKF GET");
    factory_cli_parse_line("AT+FACTORY_RESET", &cmd);
    expect(cmd.kind == FACTORY_CMD_FACTORY_RESET, "AT+FACTORY_RESET");
    factory_cli_parse_line("AT+REBOOT", &cmd);
    expect(cmd.kind == FACTORY_CMD_REBOOT, "AT+REBOOT");
    factory_cli_parse_line("AT+HELP", &cmd);
    expect(cmd.kind == FACTORY_CMD_HELP, "AT+HELP");

    /* 5. AT+FACTORY key=value (comma + space separated + aliases) */
    factory_cli_parse_line(
        "AT+FACTORY=sn=694307EA2F570000,pn=EK410-WHITE-01,hwModel=EK410,hwVer=V1.0,country=EU,mac=02:85:AC:60:09:B8\r\n",
        &cmd);
    expect(cmd.kind == FACTORY_CMD_SET && cmd.has_any, "AT+FACTORY multi-field");
    expect(strcmp(cmd.sn, "694307EA2F570000") == 0, "parsed sn");
    expect(strcmp(cmd.pn, "EK410-WHITE-01") == 0, "parsed pn");
    expect(strcmp(cmd.hwModel, "EK410") == 0, "parsed hwModel");
    expect(strcmp(cmd.hwVer, "V1.0") == 0, "parsed hwVer");
    expect(strcmp(cmd.country, "EU") == 0, "parsed country");
    expect(strcmp(cmd.mac, "0285ac6009b8") == 0 && !cmd.clear_mac, "parsed normalized mac");

    factory_cli_parse_line("EKF SET pn=PN-2026 hw=V1.2 model=EK410 mac=CLEAR", &cmd);
    expect(cmd.kind == FACTORY_CMD_SET && cmd.has_any, "EKF SET aliases + mac=CLEAR");
    expect(strcmp(cmd.pn, "PN-2026") == 0 && strcmp(cmd.hwVer, "V1.2") == 0 &&
           strcmp(cmd.hwModel, "EK410") == 0 && cmd.clear_mac, "aliases & clear_mac set");

    /* 6. JSON mode passthrough */
    factory_cli_parse_line("AT+FACTORY={\"sn\":\"123\",\"pn\":\"P1\"}", &cmd);
    expect(cmd.kind == FACTORY_CMD_SET_JSON, "AT+FACTORY JSON detected");
    expect(strcmp(cmd.json_body, "{\"sn\":\"123\",\"pn\":\"P1\"}") == 0, "JSON body preserved");

    /* 7. Error rejections */
    factory_cli_parse_line("AT+FACTORY=fwVersion=9.9.9", &cmd);
    expect(cmd.kind == FACTORY_CMD_ERROR && strstr(cmd.err, "read-only") != NULL,
           "reject writable fwVersion");
    factory_cli_parse_line("AT+FACTORY=bogus=1", &cmd);
    expect(cmd.kind == FACTORY_CMD_ERROR, "reject unknown key");
    factory_cli_parse_line("AT+FACTORY=mac=01:00:5E:00:00:01", &cmd);
    expect(cmd.kind == FACTORY_CMD_ERROR, "reject multicast MAC in cmd");
    factory_cli_parse_line("AT+FACTORY=", &cmd);
    expect(cmd.kind == FACTORY_CMD_ERROR, "reject empty AT+FACTORY=");
    factory_cli_parse_line("AT+UNKNOWN", &cmd);
    expect(cmd.kind == FACTORY_CMD_ERROR, "reject unknown AT+ verb");

    printf("RESULT: %s - %d checks, %d failed\n", fails ? "fail" : "pass", checks, fails);
    return fails ? 1 : 0;
}
