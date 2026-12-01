/**
 * @file sleep.h
 * @brief Power policy: always-on / timed cycle / hibernate / front-panel power-off.
 *
 * Deep sleep wakes on MAIN and/or PAGE GPIO, or the cycle timer.
 * Button wake no longer auto-opens SoftAP/BLE — only reconnects.
 * Power-off (MAIN+PAGE release) enables MAIN wake only.
 */
#ifndef __SLEEP_H__
#define __SLEEP_H__

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SLEEP_WAKE_NONE = 0,   /* power-on / HW RESET / SW restart */
    SLEEP_WAKE_TIMER,      /* cycle timer */
    SLEEP_WAKE_MAIN,       /* MAIN GPIO — normal reconnect boot */
    SLEEP_WAKE_PAGE,       /* PAGE GPIO — normal reconnect boot (cycle/hibernate) */
} sleep_wake_src_t;

/* Call once early in app_main (after config_open). */
void sleep_capture_wake_cause(void);

/* Peek / consume deep-sleep button wake intent (clears on consume). */
sleep_wake_src_t sleep_get_wake_src(void);
sleep_wake_src_t sleep_consume_wake_src(void);

/* If mode==CYCLE: schedule deep sleep after wake window. SoftAP/BLE cancel. */
void sleep_arm_from_config(void);
/* First time per boot that STA is online: optional wake URL + arm cycle (if
 * CYCLE). Later calls re-arm a cancelled CYCLE window and run a hibernate
 * that was saved while deferred. */
void sleep_on_sta_online(void);
/* CYCLE: bound this boot even when STA never gets an IP (router down, wrong
 * password). Arms the window now; a later GOT_IP runs the normal wake path. */
void sleep_arm_offline_fallback(void);
/* HIBERNATE + GPIO (not timer) wake: arm wakeSec one-shot → sleep_now().
 * SoftAP/BLE cancel via sleep_cancel(); timer cb aborts if prov is up. */
void sleep_arm_hibernate_button_resleep(void);
/* A SoftAP / BLE window just closed: re-arm CYCLE, bound an offline boot,
 * and run a hibernate that was saved while the window was up. */
void sleep_on_prov_closed(void);
/* Remember mode=hibernate saved while it could not run (SoftAP up / no STA);
 * the next sleep_on_sta_online() / sleep_on_prov_closed() enters it. */
void sleep_set_hibernate_pending(bool on);
/* Drop a deferred hibernate and a button-wake return. Call when leaving
 * HIBERNATE for CYCLE or always — not when an entry attempt fails. */
void sleep_clear_hibernate_return(void);
/* Bind follow-up error ack only while an entry is in flight (s_entering). */
void sleep_set_ack_cmd(const char *cmd);
void sleep_cancel(void);
/* Refresh the wake window (MQTT downlink / user activity).
 * CYCLE restarts its window. HIBERNATE does too while a return-to-sleep
 * is still owed (button wake or deferred hibernate). SoftAP/BLE only cancel. */
void sleep_kick(void);
/* Enter deep sleep now. SoftAP refused; BLE closed first. Wakes: MAIN/PAGE/timer.
 * Returns false if SoftAP is up, already entering, or task spawn failed. */
bool sleep_now(void);
/* Like sleep_now(), but binds ack_cmd before spawning sleep_go so aborts can
 * follow up. Caller should publish ok only after this returns true. */
bool sleep_now_ack(const char *ack_cmd);
/* Front-panel power-off: closes SoftAP if up, then same teardown as sleep_now,
 * but only MAIN can wake. Panel image is kept. */
bool sleep_power_off(void);
bool sleep_is_armed(void);
/* True while sleep_now/power_off is closing BLE — SoftAP must not reopen. */
bool sleep_closing_for_entry(void);

#ifdef __cplusplus
}
#endif

#endif /* __SLEEP_H__ */
