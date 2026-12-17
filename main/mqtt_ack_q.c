/**
 * @file mqtt_ack_q.c
 * @brief Bounded ring queue for deferred MQTT cmd_ack completions.
 */
#include <string.h>

#include "mqtt_ack_q.h"

static void copy_trunc(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    if (n > 0) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

static void prune_expired(mqtt_ack_q_t *q, int64_t now_s)
{
    while (q->count > 0) {
        const mqtt_ack_item_t *it = &q->items[q->head];
        if (now_s >= it->ts_s && (now_s - it->ts_s) > MQTT_ACK_Q_TTL_S) {
            q->head = (q->head + 1) % MQTT_ACK_Q_CAP;
            q->count--;
        } else {
            break;
        }
    }
}

void mqtt_ack_q_init(mqtt_ack_q_t *q)
{
    if (!q) {
        return;
    }
    memset(q, 0, sizeof(*q));
}

void mqtt_ack_q_clear(mqtt_ack_q_t *q)
{
    mqtt_ack_q_init(q);
}

bool mqtt_ack_q_push(mqtt_ack_q_t *q, const char *cmd, const char *status,
                     const char *detail, int64_t now_s)
{
    if (!q || !cmd || !cmd[0]) {
        return false;
    }
    prune_expired(q, now_s);
    if (q->count == MQTT_ACK_Q_CAP) {
        /* Drop oldest so the newest completion result is preserved. */
        q->head = (q->head + 1) % MQTT_ACK_Q_CAP;
        q->count--;
    }
    size_t tail = (q->head + q->count) % MQTT_ACK_Q_CAP;
    mqtt_ack_item_t *dst = &q->items[tail];
    copy_trunc(dst->cmd, sizeof(dst->cmd), cmd);
    copy_trunc(dst->status, sizeof(dst->status), status);
    copy_trunc(dst->detail, sizeof(dst->detail), detail);
    dst->ts_s = now_s;
    q->count++;
    return true;
}

bool mqtt_ack_q_peek(mqtt_ack_q_t *q, int64_t now_s, mqtt_ack_item_t *out)
{
    if (!q) {
        return false;
    }
    prune_expired(q, now_s);
    if (q->count == 0) {
        return false;
    }
    if (out) {
        *out = q->items[q->head];
    }
    return true;
}

void mqtt_ack_q_pop(mqtt_ack_q_t *q)
{
    if (!q || q->count == 0) {
        return;
    }
    q->head = (q->head + 1) % MQTT_ACK_Q_CAP;
    q->count--;
}

bool mqtt_ack_q_has_pending(mqtt_ack_q_t *q, int64_t now_s)
{
    return mqtt_ack_q_peek(q, now_s, NULL);
}

size_t mqtt_ack_q_count(const mqtt_ack_q_t *q)
{
    return q ? q->count : 0;
}
