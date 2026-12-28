/**
 * @file button.h
 * @brief MAIN SoftAP / leave-prov; PAGE BLE; MAIN+PAGE power-off / factory
 */
#ifndef __BUTTON_H__
#define __BUTTON_H__

#ifdef __cplusplus
extern "C" {
#endif

void button_open(void);
/** Ignore already-held wake key(s) until both MAIN and PAGE are released. */
void button_ignore_until_release(void);

#ifdef __cplusplus
}
#endif

#endif /* __BUTTON_H__ */
