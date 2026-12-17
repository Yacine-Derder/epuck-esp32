#ifndef BRIDGE_STAGE7_WIRE_H
#define BRIDGE_STAGE7_WIRE_H

#include "mul_schedule.h"
#include <string.h>

static inline unsigned stage7_nibble(char c)
{
    if (c >= '0' && c <= '9') return (unsigned)(c - '0');
    if (c >= 'A' && c <= 'F') return (unsigned)(c - 'A') + 10;
    if (c >= 'a' && c <= 'f') return (unsigned)(c - 'a') + 10;
    return 16;
}

/* 0 is another prefix, -1 is corrupt Stage 7, 1 is an intact frame. */
static inline int stage7_wire(const char *line)
{
    unsigned n;
    if (!strncmp(line, "LOC1 ", 5)) n = 146;
    else if (!strncmp(line, "ARQ1 ", 5)) n = 60;
    else if (!strncmp(line, "GAS1 ", 5)) n = 52;
    else if (!strncmp(line, "GLP1 ", 5)) n = 120;
    else return 0;
    if (strlen(line) != 5 + 2 * n) return -1;
    uint8_t bytes[146];
    for (unsigned i = 0; i < n; ++i) {
        unsigned hi = stage7_nibble(line[5 + 2 * i]), lo = stage7_nibble(line[6 + 2 * i]);
        if (hi > 15 || lo > 15) return -1;
        bytes[i] = (uint8_t)(16 * hi + lo);
    }
    uint32_t crc = 0;
    for (unsigned i = 0; i < 4; ++i) crc |= (uint32_t)bytes[n - 4 + i] << (8 * i);
    return crc == mulScheduleCrc(bytes, n - 4) ? 1 : -1;
}
#endif
