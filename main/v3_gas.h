#ifndef BRIDGE_V3_GAS_H
#define BRIDGE_V3_GAS_H

#include <stdbool.h>
#include <stddef.h>

#ifdef BRIDGE_HOST_TEST
static inline bool v3_gas_command(const char *command, char *reply, size_t size)
{
    (void)command; (void)reply; (void)size;
    return false;
}
static inline bool v3_gas_sample(char *line, size_t size)
{
    (void)line; (void)size;
    return false;
}
static inline void v3_gas_stop(void) {}
#else
bool v3_gas_command(const char *command, char *reply, size_t size);
bool v3_gas_sample(char *line, size_t size);
void v3_gas_stop(void);
#endif
#endif
