#ifndef STUB_CANVAS_SEMPHR_H_
#define STUB_CANVAS_SEMPHR_H_
#include "FreeRTOS.h"
typedef int StaticSemaphore_t;
typedef void *SemaphoreHandle_t;
static inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *buf) {
    return (SemaphoreHandle_t)(buf ? buf : (StaticSemaphore_t *)1);
}
static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) {
    (void)s; (void)t; return pdTRUE;
}
static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
    (void)s; return pdTRUE;
}
#endif
