/* Host unit tests for main/mqtt_ack_q.c. Run by tools/run_host_tests.py. */
#include <stdio.h>
#include <string.h>

#include "mqtt_ack_q.h"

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
    mqtt_ack_q_t q;
    mqtt_ack_item_t out;

    mqtt_ack_q_init(&q);
    expect(mqtt_ack_q_count(&q) == 0, "empty init count");
    expect(!mqtt_ack_q_has_pending(&q, 100), "empty init has_pending");
    expect(!mqtt_ack_q_peek(&q, 100, &out), "empty peek false");

    /* FIFO push/peek/pop */
    expect(mqtt_ack_q_push(&q, "display_url", "ok", "displayed", 100), "push 1");
    expect(mqtt_ack_q_push(&q, "clear", "error", "panel_busy", 105), "push 2");
    expect(mqtt_ack_q_count(&q) == 2, "count 2");
    expect(mqtt_ack_q_has_pending(&q, 110), "has_pending true");

    expect(mqtt_ack_q_peek(&q, 110, &out), "peek 1");
    expect(strcmp(out.cmd, "display_url") == 0 && strcmp(out.status, "ok") == 0 &&
           strcmp(out.detail, "displayed") == 0 && out.ts_s == 100, "peek 1 fields");
    mqtt_ack_q_pop(&q);
    expect(mqtt_ack_q_count(&q) == 1, "count 1 after pop");

    expect(mqtt_ack_q_peek(&q, 110, &out), "peek 2");
    expect(strcmp(out.cmd, "clear") == 0 && strcmp(out.status, "error") == 0 &&
           strcmp(out.detail, "panel_busy") == 0, "peek 2 fields");
    mqtt_ack_q_pop(&q);
    expect(mqtt_ack_q_count(&q) == 0, "count 0 after pop");

    /* Full queue overwrites oldest */
    mqtt_ack_q_push(&q, "cmd1", "ok", "d1", 200);
    mqtt_ack_q_push(&q, "cmd2", "ok", "d2", 201);
    mqtt_ack_q_push(&q, "cmd3", "ok", "d3", 202);
    mqtt_ack_q_push(&q, "cmd4", "ok", "d4", 203);
    expect(mqtt_ack_q_count(&q) == MQTT_ACK_Q_CAP, "full count");
    mqtt_ack_q_push(&q, "cmd5", "ok", "d5", 204);
    expect(mqtt_ack_q_count(&q) == MQTT_ACK_Q_CAP, "cap maintained on overflow");
    expect(mqtt_ack_q_peek(&q, 205, &out) && strcmp(out.cmd, "cmd2") == 0, "oldest dropped");

    /* TTL expiration */
    expect(mqtt_ack_q_peek(&q, 201 + MQTT_ACK_Q_TTL_S, &out) &&
           strcmp(out.cmd, "cmd2") == 0, "at exact TTL still valid");
    expect(mqtt_ack_q_peek(&q, 201 + MQTT_ACK_Q_TTL_S + 1, &out) &&
           strcmp(out.cmd, "cmd3") == 0, "cmd2 expired at TTL+1");
    expect(!mqtt_ack_q_has_pending(&q, 204 + MQTT_ACK_Q_TTL_S + 1), "all expired");
    expect(mqtt_ack_q_count(&q) == 0, "count 0 after expiry");

    /* Invalid args & boundary truncation */
    expect(!mqtt_ack_q_push(&q, NULL, "ok", "x", 300), "NULL cmd rejected");
    expect(!mqtt_ack_q_push(&q, "", "ok", "x", 300), "empty cmd rejected");
    char long_detail[100];
    memset(long_detail, 'A', sizeof(long_detail) - 1);
    long_detail[sizeof(long_detail) - 1] = '\0';
    expect(mqtt_ack_q_push(&q, "display_url", "error", long_detail, 300), "long detail accepted");
    expect(mqtt_ack_q_peek(&q, 300, &out) && strlen(out.detail) == sizeof(out.detail) - 1,
           "detail truncated cleanly");

    mqtt_ack_q_clear(&q);
    expect(mqtt_ack_q_count(&q) == 0, "cleared");

    printf("RESULT: %s - %d checks, %d failed\n", fails ? "fail" : "pass", checks, fails);
    return fails ? 1 : 0;
}
