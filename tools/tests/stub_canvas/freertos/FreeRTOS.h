#ifndef STUB_CANVAS_FREERTOS_H_
#define STUB_CANVAS_FREERTOS_H_
#include <stdint.h>
#include <stdlib.h>
typedef int BaseType_t;
typedef uint32_t TickType_t;
typedef int portMUX_TYPE;
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define portMAX_DELAY 0xFFFFFFFFu
#define portMUX_INITIALIZER_UNLOCKED 0
#define taskENTER_CRITICAL(mux) ((void)(mux))
#define taskEXIT_CRITICAL(mux)  ((void)(mux))
#define vTaskDelay(t)           ((void)(t))
#endif
