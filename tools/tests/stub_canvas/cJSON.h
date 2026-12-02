#ifndef STUB_CANVAS_CJSON_H_
#define STUB_CANVAS_CJSON_H_
#include <stddef.h>
typedef struct cJSON {
    struct cJSON *next;
    int type;
    char *valuestring;
    int valueint;
    double valuedouble;
    struct cJSON *child;
    char *string;
} cJSON;

static inline const cJSON *cJSON_GetObjectItem(const cJSON *o, const char *k) {
    (void)o; (void)k; return NULL;
}
static inline int cJSON_IsNumber(const cJSON *v) { (void)v; return 0; }
static inline int cJSON_IsString(const cJSON *v) { (void)v; return 0; }
static inline int cJSON_IsArray(const cJSON *v) { (void)v; return 0; }
static inline int cJSON_IsBool(const cJSON *v) { (void)v; return 0; }
static inline int cJSON_IsTrue(const cJSON *v) { (void)v; return 0; }
#define cJSON_ArrayForEach(element, array) \
    for ((element) = ((array) ? (array)->child : NULL); (element) != NULL; (element) = (element)->next)
#endif
