/**
 * @file mqtt_ack_q.h
 * @brief Bounded ring queue for deferred MQTT cmd_ack completions.
 *
 * Pure C (no ESP-IDF dependencies) so host unit tests compile directly.
 */
#ifndef __MQTT_ACK_Q_H__
#define __MQTT_ACK_Q_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MQTT_ACK_Q_CAP   4
#define MQTT_ACK_Q_TTL_S 300

typedef struct {
    char cmd[24];
    char status[16];
    char detail[64];
    int64_t ts_s;
} mqtt_ack_item_t;

typedef struct {
    mqtt_ack_item_t items[MQTT_ACK_Q_CAP];
    size_t head;
    size_t count;
} mqtt_ack_q_t;

void mqtt_ack_q_init(mqtt_ack_q_t *q);
void mqtt_ack_q_clear(mqtt_ack_q_t *q);
bool mqtt_ack_q_push(mqtt_ack_q_t *q, const char *cmd, const char *status,
                     const char *detail, int64_t now_s);
bool mqtt_ack_q_peek(mqtt_ack_q_t *q, int64_t now_s, mqtt_ack_item_t *out);
void mqtt_ack_q_pop(mqtt_ack_q_t *q);
bool mqtt_ack_q_has_pending(mqtt_ack_q_t *q, int64_t now_s);
size_t mqtt_ack_q_count(const mqtt_ack_q_t *q);

#ifdef __cplusplus
}
#endif

#endif /* __MQTT_ACK_Q_H__ */
