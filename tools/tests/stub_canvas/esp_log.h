#ifndef STUB_CANVAS_ESP_LOG_H_
#define STUB_CANVAS_ESP_LOG_H_
#include <stdio.h>
#define ESP_LOGE(tag, ...) do { (void)(tag); if (0) { printf(__VA_ARGS__); } } while (0)
#define ESP_LOGW(tag, ...) do { (void)(tag); if (0) { printf(__VA_ARGS__); } } while (0)
#define ESP_LOGI(tag, ...) do { (void)(tag); if (0) { printf(__VA_ARGS__); } } while (0)
#define ESP_LOGD(tag, ...) do { (void)(tag); if (0) { printf(__VA_ARGS__); } } while (0)
#endif
