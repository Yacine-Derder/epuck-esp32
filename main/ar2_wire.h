#ifndef AR2_WIRE_H
#define AR2_WIRE_H
#include "mul_schedule.h"
#include <string.h>

static inline unsigned ar2_hex(char c)
{
    if (c >= '0' && c <= '9') return (unsigned)(c - '0');
    if (c >= 'A' && c <= 'F') return (unsigned)(c - 'A' + 10);
    if (c >= 'a' && c <= 'f') return (unsigned)(c - 'a' + 10);
    return 16;
}

/* Validate framing and CRC before admission to the measurement queue. */
static inline bool ar2_wire(const char *line)
{
    uint8_t bytes[97];
    if (strlen(line) != 4 + 2 * sizeof bytes) return false;
    for (unsigned i = 0; i < sizeof bytes; ++i) {
        unsigned high = ar2_hex(line[4 + 2 * i]), low = ar2_hex(line[5 + 2 * i]);
        if (high >= 16 || low >= 16) return false;
        bytes[i] = (uint8_t)(high * 16 + low);
    }
    uint32_t expected = 0;
    for (unsigned i = 0; i < 4; ++i) expected |= (uint32_t)bytes[93 + i] << (8 * i);
    return mulScheduleCrc(bytes, 93) == expected;
}
#endif
