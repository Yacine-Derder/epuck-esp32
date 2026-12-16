#include <assert.h>
#include <setjmp.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include "../main/bridge_transport.c"
#include "v3_motor.h"

static jmp_buf tick_end;
static uint32_t time_ms, motor_owner;
static const char *uart_rx;
static char uart_tx[512];
static size_t uart_length;
static v3_motor_t motor;
static char motor_reply[64];
static char dspic_tx[32];

void bridge_test_log(const char *level, const char *tag, const char *format, ...)
{ (void)level; (void)tag; (void)format; }
unsigned xEventGroupGetBits(void *group) { (void)group; return 1; }
int xQueueReceive(void *q, void *event, int ticks) { (void)q; (void)event; (void)ticks; return 0; }
int uart_read_bytes(int port, void *out, unsigned length, int ticks)
{
    (void)port; (void)ticks;
    if (!uart_rx) return 0;
    size_t n = strlen(uart_rx);
    if (n > length) n = length;
    memcpy(out, uart_rx, n);
    uart_rx += n;
    if (!*uart_rx) uart_rx = NULL;
    return (int)n;
}
int uart_tx_chars(int port, const char *data, unsigned n)
{
    (void)port;
    assert(uart_length + n < sizeof uart_tx);
    memcpy(uart_tx + uart_length, data, n);
    uart_tx[uart_length += n] = 0;
    return (int)n;
}
int uart_flush_input(int port) { (void)port; return 0; }
int gpio_set_level(int pin, int level) { (void)pin; (void)level; return 0; }
uint32_t esp_random(void) { static uint32_t seed; return ++seed; }
int64_t esp_timer_get_time(void) { return (int64_t)time_ms * 1000; }
int xTaskCreate(void (*fn)(void *), const char *name, unsigned stack, void *arg, int p, void *handle)
{ (void)fn; (void)name; (void)stack; (void)arg; (void)p; (void)handle; return pdPASS; }
void vTaskDelay(unsigned ticks) { assert(ticks == 1); longjmp(tick_end, 1); }

void v3_io_owner(uint32_t owner)
{
    v3_motor_owner(&motor, owner);
    motor_owner = owner;
}
bool v3_io_ready(void) { return motor.ready; }
bool v3_io_submit(uint32_t owner, const char *line, uint32_t arrival)
{
    return v3_motor_command(&motor, owner, line, arrival, time_ms);
}
bool v3_io_reply(uint32_t owner, char *line, size_t cap)
{
    if (owner != motor_owner || !*motor_reply) return false;
    assert(snprintf(line, cap, "%s", motor_reply) < (int)cap);
    motor_reply[0] = 0;
    return true;
}
bool v3_io_sample(char *line, size_t cap, uint32_t now)
{ (void)line; (void)cap; (void)now; return false; }
static bool dspic_send(void *ctx, const char *line)
{
    (void)ctx;
    assert(strlen(line) < sizeof dspic_tx);
    strcpy(dspic_tx, line);
    return true;
}
static void run(uint32_t now)
{
    time_ms = now;
    if (!setjmp(tick_end)) transport_task(NULL);
    v3_motor_tick(&motor, now, dspic_send, NULL);
}
static void cmd(int fd, const char *text)
{
    assert(send(fd, text, strlen(text), 0) == (ssize_t)strlen(text));
}
static void expect(int fd, const char *value)
{
    char output[4096];
    ssize_t n = recv(fd, output, sizeof output - 1, MSG_DONTWAIT);
    assert(n > 0);
    output[n] = 0;
    assert(strstr(output, value));
}

static void copy_tcp(int peer)
{
    char out[4096];
    for (;;) {
        ssize_t n = recv(peer, out, sizeof out, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        assert(n > 0 && fwrite(out, 1, (size_t)n, stdout) == (size_t)n);
    }
}

int main(int argc, char **argv)
{
    bool forward = argc == 2 && !strcmp(argv[1], "--forward");
    v3_motor_init(&motor);
    wifi_bit = 1;
    listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in address = {.sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    assert(bind(listener, (struct sockaddr *)&address, sizeof address) == 0);
    assert(listen(listener, 1) == 0 && fcntl(listener, F_SETFL, O_NONBLOCK) == 0);
    socklen_t size = sizeof address;
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
    int peer = socket(AF_INET, SOCK_STREAM, 0);
    assert(peer >= 0 && connect(peer, (struct sockaddr *)&address, size) == 0);
    int one = 1;
    assert(setsockopt(peer, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0);
    run(5);
    if (forward) {
        copy_tcp(peer);
        char record[BRIDGE_LINE], ready_record[48];
        snprintf(ready_record, sizeof ready_record, "SESSION %s READY\n", stm_session);
        uart_rx = ready_record;
        run(6);
        copy_tcp(peer);
        unsigned n = 0;
        while (fgets(record, sizeof record, stdin)) {
            assert(strchr(record, '\n'));
            uart_rx = record;
            run(7 + n++);
            copy_tcp(peer);
        }
        fprintf(stderr, "ESP loopback: inputs=%u bytes=%" PRIu32 " depth_high=%" PRIu32
                        " drops=%" PRIu32 " errors=%" PRIu32 "\n",
                n, tcp_bytes_sent, telemetry_high, telemetry_drops, telemetry_corrupt);
        assert(!telemetry_drops && !telemetry_corrupt);
        disconnect_client("test_cleanup", 0);
        close(peer);
        close(listener);
        return 0;
    }
    expect(peer, "READY\n");
    assert(ready && !stm_ready && motor_owner && strcmp(session, stm_session));
    cmd(peer, "LINK_STATUS\n");
    run(6);
    expect(peer, "V3STAT esp=ready dspic=unavailable stm=unavailable rf=unknown");
    assert(strstr(uart_tx, "OPEN ") && !strcmp(dspic_tx, "STOP\n"));
    assert(v3_motor_reply(&motor, "OK STOP", 6) == V3_STOP);
    cmd(peer, "M 42 -42\n");
    run(7);
    assert(!strcmp(dspic_tx, "ARM\n") && !strstr(uart_tx, "M 42"));
    assert(v3_motor_reply(&motor, "OK ARM", 8) == V3_ARM);
    run(8);
    assert(!strcmp(dspic_tx, "M 42 -42\n"));
    assert(v3_motor_reply(&motor, "OK M", 9) == V3_MOVE);
    strcpy(motor_reply, "[MOTOR] OK M left=42 right=-42");
    run(9);
    expect(peer, "[MOTOR] OK M left=42 right=-42\n");
    char record[80], old[17];
    strcpy(old, stm_session);
    snprintf(record, sizeof record, "SESSION %s READY\n", stm_session);
    uart_rx = record;
    run(10);
    assert(stm_ready && strstr(uart_tx, "CONTROL_HB"));
    mulTelemetry_t measurement = {
        .type = mulTlmRange, .radio = 2, .role = 2, .mode = 5, .epoch = 1,
        .node = 142, .peer = 132, .rawMm = 1800, .flags = mulTlmRawValid
    };
    char uwb[MUL_TLM_LINE + 1];
    assert(mulTelemetryEncode(uwb, sizeof uwb, &measurement));
    strcat(uwb, "\n");
    uart_rx = uwb;
    cmd(peer, "MOTOR_HB\n");
    run(10);
    expect(peer, uwb);
    assert(motor.have_motion && motor.fresh_ms == 10);
    uart_rx = "SN1 v=1 node=142 kind=tdof a=132 b=134 cycle=4 session=0000000000000001 plan=12345678 "
              "seq=6 dtu=-24 mm=-113 stamp=0000004444 age_ms=5 queue_ms=0 cal=1 static=1 ppb=90 cond_ppb=0\n"
              "XR1 v=1 node=142 kind=4 a=132 b=142 op=1 cycle=4 plan=12345678 "
              "stamp=0000004444 age_ms=10 reply_us=2500 dtu=504 mm=2365 valid=1 cal=1\n";
    run(10);
    char research[512] = {0};
    size_t received=0;
    while (!strstr(research,"XR1 v=1 node=142") || !strstr(research,"SN1 v=1 node=142 kind=tdof")) {
        struct pollfd ready_fd={.fd=peer,.events=POLLIN};
        assert(received+1<sizeof research && poll(&ready_fd,1,250)==1);
        ssize_t bytes=recv(peer,research+received,sizeof research-1-received,MSG_DONTWAIT);
        assert(bytes>0);
        received+=(size_t)bytes;
        research[received]=0;
    }
    assert(motor.have_motion && stm_ready);
    cmd(peer, "rf off\n");
    run(11);
    assert(strstr(uart_tx, "rf off\n"));
    snprintf(record, sizeof record, "SESSION %s LOST\n", old);
    uart_rx = record;
    cmd(peer, "STOP\n");
    run(12);
    assert(client >= 0 && !stm_ready && strcmp(old, stm_session) && !strcmp(dspic_tx, "STOP\n"));
    uart_record("RSP 0000000300000004 stale");
    assert(!tcp_out.count);
    assert(v3_motor_reply(&motor, "OK STOP", 13) == V3_STOP);
    bridge_transport_wifi_lost(201);
    assert(!motor_owner);
    run(14);
    assert(client < 0 && !motor.pending);
    expect(peer, "reason=wifi_lost");
    close(peer);
    close(listener);
    puts("V3 real loopback TCP, mocked split UARTs, stale STM session and Wi-Fi loss passed");
}
