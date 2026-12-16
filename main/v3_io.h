#ifndef V3_IO_H
#define V3_IO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
void v3_io_start(void);
bool v3_io_ready(void);
void v3_io_owner(uint32_t owner);
bool v3_io_submit(uint32_t owner, const char *line, uint32_t now);
bool v3_io_reply(uint32_t owner, char *line, size_t capacity);
bool v3_io_sample(char *line, size_t capacity, uint32_t now);
#endif
