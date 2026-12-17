#include "v3_gas.h"
#include "bridge_config.h"

#include "esp_random.h"
#include "esp_timer.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#ifndef BRIDGE_MOX_GPIO
#define BRIDGE_MOX_GPIO -1
#endif

static uint32_t boot;

static uint32_t boot_id(void)
{
    if (!boot) {
        boot = esp_random();
        if (!boot) boot = 1;
    }
    return boot;
}

#if BRIDGE_EPUCK_V3 && BRIDGE_MOX_GPIO >= 0
#include "esp_adc/adc_oneshot.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mul_schedule.h"
#include <stdlib.h>

static StaticTask_t task_buffer;
static StackType_t task_stack[1024];
static TaskHandle_t task;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t robot, period_ms, warmup_ms, generation, sequence;
static uint64_t started;
static bool pending;
static char latest[110];

static void put(uint8_t *out, uint64_t value, unsigned width)
{
    for (unsigned i = 0; i < width; ++i) out[i] = (uint8_t)(value >> (8 * i));
}

static void format(char *out, uint32_t id, uint64_t when, uint32_t uncertainty, unsigned raw, uint8_t health)
{
    uint8_t wire[52] = {1, health, 0, health == 3 ? 0 : 8, 2, 0, 1};
    put(wire + 8, id, 4);
    put(wire + 12, id, 4);
    put(wire + 16, boot, 4);
    put(wire + 20, ++sequence, 4);
    put(wire + 24, when, 8);
    put(wire + 32, raw, 4);
    put(wire + 36, uncertainty, 4);
    put(wire + 48, mulScheduleCrc(wire, 48), 4);
    static const char hex[] = "0123456789ABCDEF";
    memcpy(out, "GAS1 ", 5);
    for (unsigned i = 0; i < sizeof wire; ++i) {
        out[5 + 2 * i] = hex[wire[i] >> 4];
        out[6 + 2 * i] = hex[wire[i] & 15];
    }
    out[109] = 0;
}

static void worker(void *context)
{
    (void)context;
    adc_oneshot_unit_handle_t adc = NULL;
    adc_channel_t channel;
    uint32_t previous = 0;
    int64_t due = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        portENTER_CRITICAL(&lock);
        uint32_t gen = generation, id = robot, period = period_ms, warmup = warmup_ms;
        uint64_t origin = started;
        portEXIT_CRITICAL(&lock);
        if (gen != previous || !period) {
            if (adc) {
                adc_oneshot_del_unit(adc);
                adc = NULL;
            }
            previous = gen;
            due = 0;
        }
        if (!period || esp_timer_get_time() < due) continue;
        if (!adc) {
            adc_unit_t unit;
            if (adc_oneshot_io_to_channel(BRIDGE_MOX_GPIO, &unit, &channel) == ESP_OK && unit == ADC_UNIT_1) {
                const adc_oneshot_unit_init_cfg_t init = {.unit_id = unit};
                const adc_oneshot_chan_cfg_t cfg = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
                if (adc_oneshot_new_unit(&init, &adc) == ESP_OK && adc_oneshot_config_channel(adc, channel, &cfg) != ESP_OK) {
                    adc_oneshot_del_unit(adc);
                    adc = NULL;
                }
            }
        }
        int raw = 0;
        int64_t before = esp_timer_get_time();
        bool valid = adc && adc_oneshot_read(adc, channel, &raw) == ESP_OK && raw >= 0;
        int64_t after = esp_timer_get_time();
        uint64_t acquisition = (uint64_t)(before + (after - before) / 2);
        uint32_t uncertainty = (uint32_t)((after - before + 1) / 2 + 1);
        char record[sizeof(latest)];
        format(record, id, acquisition, uncertainty, valid ? (unsigned)raw : 0,
               !valid ? 3 : acquisition - origin < (uint64_t)warmup * 1000 ? 1 : 2);
        portENTER_CRITICAL(&lock);
        if (generation == gen) {
            memcpy(latest, record, sizeof latest);
            pending = true;
        }
        portEXIT_CRITICAL(&lock);
        due = after + (int64_t)period * 1000;
    }
}

void v3_gas_stop(void)
{
    portENTER_CRITICAL(&lock);
    if (period_ms) ++generation;
    period_ms = 0;
    pending = false;
    portEXIT_CRITICAL(&lock);
}

bool v3_gas_sample(char *line, size_t size)
{
    if (size < sizeof latest) return false;
    portENTER_CRITICAL(&lock);
    bool ready = pending;
    if (ready) memcpy(line, latest, sizeof latest);
    pending = false;
    portEXIT_CRITICAL(&lock);
    return ready;
}

static bool start(uint32_t id, uint32_t period, uint32_t warm)
{
    (void)boot_id();
    if (!task) task = xTaskCreateStatic(worker, "v3_gas", sizeof task_stack, NULL, 1, task_stack, &task_buffer);
    if (!task) return false;
    portENTER_CRITICAL(&lock);
    robot = id;
    period_ms = period;
    warmup_ms = warm;
    started = (uint64_t)esp_timer_get_time();
    pending = false;
    ++generation;
    portEXIT_CRITICAL(&lock);
    return true;
}
#else
void v3_gas_stop(void) {}
bool v3_gas_sample(char *line, size_t size) { (void)line; (void)size; return false; }
#endif

bool v3_gas_command(const char *line, char *reply, size_t size)
{
    if (strncmp(line, "GAS ", 4)) return false;
    if (!strcmp(line, "GAS TIME")) {
        snprintf(reply, size, "GASTIME domain=esp32 boot=%" PRIu32 " us=%" PRIu64,
                 boot_id(), (uint64_t)esp_timer_get_time());
    } else if (!strcmp(line, "GAS STOP")) {
        v3_gas_stop();
        snprintf(reply, size, "GAS esp32 stopped");
#if BRIDGE_EPUCK_V3 && BRIDGE_MOX_GPIO >= 0
    } else if (!strncmp(line, "GAS START ", 10)) {
        uint32_t id, period, warm;
        char extra;
        bool ok = sscanf(line + 10, "%" SCNu32 " %" SCNu32 " %" SCNu32 " %c", &id, &period, &warm, &extra) == 3 &&
            id && period >= 50 && period <= 10000 && warm <= 600000 && start(id, period, warm);
        snprintf(reply, size, "%s", ok ? "GAS esp32 started" : "ERR gas_arguments");
#endif
    } else {
        snprintf(reply, size, "GAS esp32 adc=%s", BRIDGE_MOX_GPIO >= 0 ? "verified-build" : "unavailable");
    }
    return true;
}
