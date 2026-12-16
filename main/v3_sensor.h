#ifndef V3_SENSOR_H
#define V3_SENSOR_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
typedef struct {
    uint32_t seq, at;
    int32_t value[22];
} v3_sample_t;
bool v3_sample_parse(v3_sample_t *sample, const char *line, uint32_t now);
int v3_sample_format(const v3_sample_t *sample, char *out, size_t cap, uint32_t now);
#endif
