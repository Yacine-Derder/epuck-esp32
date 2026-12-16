#include "v3_sensor.h"
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

bool v3_sample_parse(v3_sample_t *sample, const char *line, uint32_t now)
{
    if (strncmp(line, "DATA ", 5)) return false;
    const char *p = line + 4;
    v3_sample_t next = {.seq = sample->seq + 1u, .at = now};
    for (unsigned i = 0; i < 22; ++i) {
        if (*p != ' ') return false;
        while (*p == ' ') ++p;
        bool negative = i != 0 && *p == '-';
        if (negative) ++p;
        if (*p < '0' || *p > '9') return false;
        uint32_t limit = i == 0 ? UINT16_MAX : i < 20 ? INT16_MAX : INT32_MAX;
        if (negative) ++limit;
        uint32_t v = 0;
        do {
            unsigned digit = (unsigned)(*p++ - '0');
            if (v > (limit - digit) / 10u) return false;
            v = v * 10u + digit;
        } while (*p >= '0' && *p <= '9');
        next.value[i] = (int32_t)(negative ? -(int64_t)v : v);
    }
    if (*p) return false;
    *sample = next;
    return true;
}

int v3_sample_format(const v3_sample_t *s, char *out, size_t cap, uint32_t now)
{
    const int32_t *v = s->value;
    return snprintf(out, cap, "DATA2 %" PRIu32 " %" PRIu32 " %" PRId32
        " %" PRId32 " %" PRId32 " %" PRId32 " %" PRId32
        " %" PRId32 " %" PRId32 " %" PRId32 " %" PRId32
        " %" PRId32 " %" PRId32 " %" PRId32 " %" PRId32 " %" PRId32,
        s->seq, now - s->at, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8],
        v[17], v[18], v[19], v[20], v[21]);
}
