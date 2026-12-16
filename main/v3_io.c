#include "v3_io.h"
#include "bridge_config.h"

#if BRIDGE_EPUCK_V3
#include "v3_motor.h"
#include "v3_sensor.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define MOTOR_UART UART_NUM_2
typedef struct { uint32_t owner, arrival; char line[64]; } command_t;
typedef struct { uint32_t owner; char line[192]; } reply_t;
static QueueHandle_t commands, replies, samples, events;
static atomic_uint owner, urgent_stop;
static bool enabled;
static v3_motor_t motor;
static v3_sample_t latest;
static uint32_t delivered;
static uint16_t stream_period = 1000, requested_period;
static bool stream_pending = true, stream_confirmed, sensor_busy, sensor_fence;
static char line[192];
static unsigned length;
static bool discard, tx_fragment;
static atomic_bool dspic_ready;
static uint32_t sensor_owner, sensor_at, stop_reply_owner;
static bool sensor_read;

static uint32_t clock_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static void post(uint32_t recipient, const char *text)
{
    if (!recipient) return;
    reply_t item = {.owner = recipient};
    snprintf(item.line, sizeof item.line, "%.191s", text);
    if (xQueueSend(replies, &item, 0) != pdPASS) v3_motor_stop(&motor, true);
}

static bool transmit(void *ctx, const char *text)
{
    (void)ctx;
    if (strncmp(text, "STOP", 4) && (atomic_load(&urgent_stop) || motor.owner != atomic_load(&owner)))
        return false;
    size_t n = strlen(text);
    /* This task is the sole writer. An idle FIFO fits every command. */
    if (uart_wait_tx_done(MOTOR_UART, 0) != ESP_OK) return false;
    if (tx_fragment) {
        if (uart_tx_chars(MOTOR_UART, "\t\n", 2) == 2) tx_fragment = false;
        return false;
    }
    int sent = uart_tx_chars(MOTOR_UART, text, n);
    if (sent > 0 && sent != (int)n) {
        tx_fragment = true;
        v3_motor_stop(&motor, true);
    }
    return sent == (int)n;
}

static void receive_record(uint32_t now)
{
    if (v3_sample_parse(&latest, line, now)) {
        xQueueOverwrite(samples, &latest);
        if (sensor_busy && sensor_read) {
            post(sensor_owner, line);
            sensor_busy = false;
        }
        return;
    }
    if (!strcmp(line, "BOOT EPUCK_UART_BRIDGE 1")) {
        xQueueReset(samples);
        sensor_busy = sensor_fence = stream_confirmed = false;
        stream_pending = true;
    }
    v3_motor_op_t ack = v3_motor_reply(&motor, line, now);
    if (ack == V3_MOVE) {
        char msg[64];
        snprintf(msg, sizeof msg, "[MOTOR] OK M left=%d right=%d", motor.sent_left, motor.sent_right);
        post(motor.sent_owner, msg);
    } else if (ack == V3_ARM) post(motor.sent_owner, "[MOTOR] OK ARM");
    else if (ack == V3_STOP && stop_reply_owner) {
        post(stop_reply_owner, "[MOTOR] OK STOP");
        stop_reply_owner = 0;
    }
    else if (ack == V3_PING) sensor_fence = false;
    else if (sensor_busy && !sensor_read && !strcmp(line, "OK STREAM") &&
             now - sensor_at < V3_MOTOR_ACK_MS) {
        stream_period = requested_period;
        stream_confirmed = true;
        sensor_busy = false;
        char msg[72];
        snprintf(msg, sizeof msg, "[STREAM] OK STREAM acknowledged=%u ms", stream_period);
        post(sensor_owner, msg);
    }
}

static bool sensor_command(const char *text)
{
    if (!strcmp(text, "R")) return true;
    if (strncmp(text, "STREAM ", 7) || text[7] < '0' || text[7] > '9') return false;
    char *end;
    unsigned long period = strtoul(text + 7, &end, 10);
    return !*end && (!period || (period >= 50 && period <= 10000));
}

static void motor_task(void *ctx)
{
    (void)ctx;
    v3_motor_init(&motor);
    while (true) {
        uint32_t now = clock_ms();
        uint32_t current = atomic_load(&owner);
        v3_motor_owner(&motor, current);
        if (sensor_busy && now - sensor_at >= V3_MOTOR_ACK_MS) {
            post(sensor_owner, "ERR dsPIC sensor acknowledgement timeout");
            if (!sensor_read) stream_confirmed = false;
            sensor_busy = false;
            sensor_fence = true;
        }
        if (stop_reply_owner != current) stop_reply_owner = 0;
        uint32_t stop = atomic_load(&urgent_stop);
        if (stop) {
            xQueueReset(commands);
            v3_motor_stop(&motor, false);
            if (stop == current) stop_reply_owner = stop;
            atomic_store(&urgent_stop, 0);
        }
        uart_event_t event;
        for (unsigned budget = 0; budget < 8 && xQueueReceive(events, &event, 0); ++budget) {
            if (event.type != UART_DATA) {
                v3_motor_stop(&motor, true);
                uart_flush_input(MOTOR_UART);
                length = 0;
                discard = true;
            }
        }
        v3_motor_tick(&motor, now, transmit, NULL);
        uint8_t bytes[192];
        int n = uart_read_bytes(MOTOR_UART, bytes, sizeof bytes, 0);
        if (n < 0) v3_motor_stop(&motor, true);
        for (int i = 0; i < n; ++i) {
            unsigned byte = bytes[i];
            if (byte == '\n') {
                if (!discard && length) {
                    if (line[length - 1] == '\r') --length;
                    line[length] = 0;
                    receive_record(now);
                }
                length = 0;
                discard = false;
            } else if (length >= sizeof line - 1 || (byte != '\r' && (byte < 32 || byte > 126)))
                discard = true;
            else if (!discard) line[length++] = (char)byte;
        }
        if (stream_pending && !sensor_busy && !sensor_fence && motor.ready &&
            motor.state == V3_DISARMED && motor.waiting == V3_IDLE) {
            char wire[24];
            snprintf(wire, sizeof wire, "STREAM %u\n", stream_period);
            if (transmit(NULL, wire)) {
                requested_period = stream_period;
                sensor_at = now;
                sensor_owner = 0;
                sensor_read = false;
                sensor_busy = true;
                stream_pending = false;
            }
        }
        command_t command;
        for (unsigned budget = 0; budget < 4 && xQueueReceive(commands, &command, 0); ++budget) {
            if (atomic_load(&urgent_stop) || command.owner != atomic_load(&owner) ||
                now - command.arrival >= V3_MOTOR_FRESH_MS) continue;
            if (!strcmp(command.line, "MOTOR_STATUS")) {
                char msg[96];
                snprintf(msg, sizeof msg, "[MOTOR] ready=%u state=%u faults=%" PRIu32 " stop_ack=%" PRIu32,
                         motor.ready, (unsigned)motor.state, motor.faults, motor.stopped);
                post(current, msg);
            } else if (!strcmp(command.line, "STREAM_STATUS")) {
                char msg[114];
                snprintf(msg, sizeof msg, "[STREAM] acknowledged=%u confirmed=%u sample_age_ms=%" PRIu32,
                         stream_period, stream_confirmed, latest.seq ? now - latest.at : UINT32_MAX);
                post(current, msg);
            } else if (sensor_command(command.line)) {
                char wire[sizeof command.line + 2];
                snprintf(wire, sizeof wire, "%s\n", command.line);
                if (!sensor_busy && !sensor_fence && motor.ready && motor.waiting == V3_IDLE && transmit(NULL, wire)) {
                    sensor_owner = current;
                    sensor_at = now;
                    sensor_read = command.line[0] == 'R';
                    sensor_busy = true;
                    if (!sensor_read) {
                        requested_period = (uint16_t)strtoul(command.line + 7, NULL, 10);
                        stream_pending = false;
                    }
                } else post(current, "ERR dsPIC busy");
            } else if (!v3_motor_command(&motor, command.owner, command.line, command.arrival, now))
                post(current, "ERR motor command rejected");
        }
        v3_motor_owner(&motor, atomic_load(&owner));
        if (atomic_load(&urgent_stop)) v3_motor_stop(&motor, false);
        v3_motor_tick(&motor, clock_ms(), transmit, NULL);
        atomic_store(&dspic_ready, motor.ready);
        vTaskDelay(1);
    }
}

void v3_io_start(void)
{
#if BRIDGE_DSPIC_TX >= 0
    commands = xQueueCreate(8, sizeof(command_t));
    replies = xQueueCreate(8, sizeof(reply_t));
    samples = xQueueCreate(1, sizeof(v3_sample_t));
    if (!commands || !replies || !samples) return;
    uart_config_t config = {
        .baud_rate = 115200, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT
    };
    if (uart_driver_install(MOTOR_UART, 512, 0, 16, &events, 0) != ESP_OK) return;
    if (uart_param_config(MOTOR_UART, &config) != ESP_OK ||
        uart_set_pin(MOTOR_UART, BRIDGE_DSPIC_TX, BRIDGE_DSPIC_RX,
                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
        (void)uart_driver_delete(MOTOR_UART);
        return;
    }
    enabled = xTaskCreate(motor_task, "dspic", 4096, NULL, 7, NULL) == pdPASS;
    if (!enabled) (void)uart_driver_delete(MOTOR_UART);
#else
    /* Do not select either pad until the new PCB routing is verified. */
    (void)motor_task;
#endif
}

void v3_io_owner(uint32_t generation)
{
    atomic_store(&owner, generation);
}

bool v3_io_submit(uint32_t generation, const char *text, uint32_t now)
{
    if (!enabled || !generation || atomic_load(&owner) != generation) return false;
    if (!strcmp(text, "STOP")) {
        atomic_store(&urgent_stop, generation);
        return true;
    }
    if (atomic_load(&urgent_stop)) return false;
    if (strlen(text) >= sizeof(((command_t *)0)->line)) return false;
    command_t item = {.owner = generation, .arrival = now};
    strcpy(item.line, text);
    return xQueueSend(commands, &item, 0) == pdPASS;
}

bool v3_io_reply(uint32_t generation, char *out, size_t capacity)
{
    reply_t item;
    if (!enabled || xQueueReceive(replies, &item, 0) != pdPASS || item.owner != generation)
        return false;
    int n = snprintf(out, capacity, "%s", item.line);
    return n >= 0 && (size_t)n < capacity;
}

bool v3_io_sample(char *out, size_t capacity, uint32_t now)
{
    v3_sample_t sample;
    if (!enabled || xQueuePeek(samples, &sample, 0) != pdPASS || sample.seq == delivered ||
        now - sample.at >= 500u) return false;
    delivered = sample.seq;
    int n = v3_sample_format(&sample, out, capacity, now);
    return n >= 0 && (size_t)n < capacity;
}
bool v3_io_ready(void) { return enabled && atomic_load(&dspic_ready); }
#endif
