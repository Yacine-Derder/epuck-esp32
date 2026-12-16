#ifndef V3_MOTOR_H
#define V3_MOTOR_H
#include <stdbool.h>
#include <stdint.h>

#define V3_MOTOR_FRESH_MS 200u
#define V3_MOTOR_ACK_MS 150u
#define V3_MOTOR_HB_MS 80u

typedef enum { V3_DISARMED, V3_ARMING, V3_ARMED, V3_STOPPING } v3_motor_state_t;
typedef enum { V3_IDLE, V3_ARM, V3_MOVE, V3_HEARTBEAT, V3_STOP, V3_PING } v3_motor_op_t;
typedef struct {
    uint32_t owner, sent_owner, fresh_ms, sent_ms, last_ack_ms, stop_retry_ms, stop_completed_ms;
    int left, right, sent_left, sent_right;
    v3_motor_state_t state;
    v3_motor_op_t waiting;
    bool ready, pending, stop_pending, stop_retry, have_motion;
    uint32_t stopped, faults, ignored;
} v3_motor_t;
typedef bool (*v3_send_fn)(void *, const char *);
void v3_motor_init(v3_motor_t *m);
void v3_motor_stop(v3_motor_t *m, bool fault);
void v3_motor_owner(v3_motor_t *m, uint32_t owner);
bool v3_motor_command(v3_motor_t *m, uint32_t owner, const char *line, uint32_t arrival, uint32_t now);
void v3_motor_tick(v3_motor_t *m, uint32_t now, v3_send_fn send, void *ctx);
v3_motor_op_t v3_motor_reply(v3_motor_t *m, const char *line, uint32_t now);
#endif
