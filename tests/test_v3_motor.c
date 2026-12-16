#include "v3_motor.h"
#include "v3_sensor.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct { char last[32]; unsigned count; bool blocked; } uart_t;
static bool send(void *ctx, const char *line)
{
    uart_t *uart = ctx;
    if (uart->blocked) return false;
    assert(strlen(line) < sizeof uart->last);
    strcpy(uart->last, line);
    ++uart->count;
    return true;
}

static void expect(v3_motor_t *m, uart_t *uart, uint32_t now, const char *line)
{
    unsigned count = uart->count;
    v3_motor_tick(m, now, send, uart);
    assert(uart->count == count + 1 && !strcmp(uart->last, line));
}

int main(void)
{
    v3_motor_t motor;
    uart_t uart = {0};
    v3_motor_init(&motor);
    expect(&motor, &uart, 0, "STOP\n");
    assert(!motor.ready && !motor.stopped);
    assert(v3_motor_reply(&motor, "OK STOP", 1) == V3_STOP);
    v3_motor_owner(&motor, 1);
    expect(&motor, &uart, 2, "STOP\n");
    assert(v3_motor_reply(&motor, "OK STOP", 3) == V3_STOP);
    assert(!v3_motor_command(&motor, 1, "MOTOR_HB", 4, 4));
    assert(!v3_motor_command(&motor, 1, "M -1001 1000", 4, 4));
    assert(!v3_motor_command(&motor, 1, "M 1000 1000 junk", 4, 4));
    assert(!v3_motor_command(&motor, 2, "M 500 500", 4, 4));
    assert(!v3_motor_command(&motor, 1, "M 500 500", 4, 204));
    assert(v3_motor_command(&motor, 1, "M -1000 1000", 4, 4));
    expect(&motor, &uart, 4, "ARM\n");
    assert(v3_motor_reply(&motor, "OK ARM", 5) == V3_ARM);
    expect(&motor, &uart, 5, "M -1000 1000\n");
    assert(v3_motor_reply(&motor, "OK M", 6) == V3_MOVE);
    assert(!v3_motor_command(&motor, 1, "CONTROL_HB", 50, 50));
    expect(&motor, &uart, 86, "HB\n");
    assert(v3_motor_reply(&motor, "OK HB", 87) == V3_HEARTBEAT);
    assert(v3_motor_command(&motor, 1, "MOTOR_HB", 160, 160));
    expect(&motor, &uart, 167, "HB\n");
    assert(v3_motor_reply(&motor, "OK HB", 168) == V3_HEARTBEAT);
    expect(&motor, &uart, 360, "STOP\n");
    assert(motor.state == V3_STOPPING && motor.stopped == 2);
    assert(v3_motor_reply(&motor, "OK STOP", 511) == V3_IDLE);
    v3_motor_tick(&motor, 511, send, &uart);
    expect(&motor, &uart, 536, "STOP\n");
    assert(v3_motor_reply(&motor, "OK STOP", 537) == V3_STOP);
    assert(!v3_motor_command(&motor, 1, "M 1 1", 535, 538));
    assert(v3_motor_command(&motor, 1, "M 1 1", 538, 538));
    expect(&motor, &uart, 538, "ARM\n");
    assert(v3_motor_command(&motor, 1, "STOP", 539, 539));
    assert(v3_motor_reply(&motor, "OK ARM", 540) == V3_IDLE);
    expect(&motor, &uart, 540, "STOP\n");
    assert(!motor.pending && !motor.have_motion);
    v3_motor_owner(&motor, 0);
    assert(v3_motor_reply(&motor, "OK STOP", 541) == V3_STOP);
    v3_motor_owner(&motor, 2);
    uart.blocked = true;
    v3_motor_tick(&motor, 542, send, &uart);
    assert(!motor.ready && motor.stop_pending && motor.waiting == V3_IDLE);
    uart.blocked = false;
    expect(&motor, &uart, 543, "STOP\n");
    assert(v3_motor_reply(&motor, "OK STOP", 544) == V3_STOP);
    assert(v3_motor_command(&motor, 2, "M 1 1", 545, 545));
    expect(&motor, &uart, 545, "ARM\n");
    expect(&motor, &uart, 695, "STOP\n");
    assert(v3_motor_reply(&motor, "OK ARM", 696) == V3_IDLE);
    assert(v3_motor_reply(&motor, "BOOT EPUCK_UART_BRIDGE 1", 697) == V3_IDLE);
    expect(&motor, &uart, 698, "STOP\n");
    assert(v3_motor_reply(&motor, "OK STOP", UINT32_MAX - 3u) == V3_IDLE);
    v3_motor_init(&motor);
    v3_motor_owner(&motor, 3);
    expect(&motor, &uart, UINT32_MAX - 4u, "STOP\n");
    assert(v3_motor_reply(&motor, "OK STOP", UINT32_MAX - 3u) == V3_STOP);
    assert(v3_motor_command(&motor, 3, "ARM", UINT32_MAX - 2u, 0));
    expect(&motor, &uart, 0, "ARM\n");
    assert(v3_motor_reply(&motor, "OK ARM", 1) == V3_ARM);
    expect(&motor, &uart, 197, "STOP\n");

    v3_sample_t sample = {0};
    const char *data = "DATA 65535 1 2 3 4 5 6 7 8 91 92 93 94 95 96 97 98 -32768 0 32767 -2147483648 2147483647";
    char out[192];
    assert(v3_sample_parse(&sample, data, UINT32_MAX - 10u));
    assert(!v3_sample_parse(&sample, "DATA 65536 1 2 3", 0));
    assert(!v3_sample_parse(&sample, "DATA 99", 0));
    assert(v3_sample_format(&sample, out, sizeof out, 10) > 0);
    assert(!strcmp(out, "DATA2 1 21 65535 1 2 3 4 5 6 7 8 -32768 0 32767 -2147483648 2147483647"));
    puts("V3 motor/watchdog/UART fault and DATA2 compatibility passed");
}
