#include "v3_motor.h"
#include <stdio.h>
#include <string.h>

void v3_motor_init(v3_motor_t *m)
{
    *m = (v3_motor_t){.state = V3_STOPPING, .stop_pending = true};
}

void v3_motor_stop(v3_motor_t *m, bool fault)
{
    m->state = V3_STOPPING;
    m->ready = m->pending = m->have_motion = false;
    if (m->waiting != V3_STOP) {
        m->waiting = V3_IDLE;
        m->stop_pending = true;
        m->stop_retry = false;
    }
    if (fault) ++m->faults;
}

void v3_motor_owner(v3_motor_t *m, uint32_t owner)
{
    if (owner == m->owner) return;
    m->owner = owner;
    v3_motor_stop(m, false);
}

static bool speed(const char **text, int *out)
{
    const char *p = *text;
    if (*p != ' ') return false;
    while (*p == ' ') ++p;
    bool negative = *p == '-';
    if (negative) ++p;
    if (*p < '0' || *p > '9') return false;
    int v = 0;
    do {
        v = v * 10 + (*p++ - '0');
        if (v > 1000) return false;
    } while (*p >= '0' && *p <= '9');
    *text = p;
    *out = negative ? -v : v;
    return true;
}

bool v3_motor_command(v3_motor_t *m, uint32_t owner, const char *line, uint32_t arrival, uint32_t now)
{
    if (!owner || owner != m->owner || now - arrival >= V3_MOTOR_FRESH_MS) return false;
    if (!strcmp(line, "STOP")) {
        v3_motor_stop(m, false);
        return true;
    }
    bool predates_stop = now - m->stop_completed_ms < V3_MOTOR_FRESH_MS &&
                         now - arrival > now - m->stop_completed_ms;
    if (!m->ready || m->state == V3_STOPPING || predates_stop) return false;
    if (!strcmp(line, "MOTOR_HB")) {
        if (m->state != V3_ARMED || !m->have_motion) return false;
        m->fresh_ms = arrival;
        return true;
    }
    if (!strcmp(line, "ARM")) {
        if (m->state != V3_DISARMED) return false;
        m->state = V3_ARMING;
        m->fresh_ms = arrival;
        return true;
    }
    int left, right;
    if (line[0] != 'M') return false;
    const char *args = line + 1;
    if (!speed(&args, &left) || !speed(&args, &right) || *args) return false;
    if (m->state == V3_DISARMED) m->state = V3_ARMING;
    m->left = left;
    m->right = right;
    m->fresh_ms = arrival;
    m->pending = true;
    return true;
}

void v3_motor_tick(v3_motor_t *m, uint32_t now, v3_send_fn send, void *ctx)
{
    if (m->waiting != V3_IDLE && now - m->sent_ms >= V3_MOTOR_ACK_MS) {
        bool stop = m->waiting == V3_STOP;
        m->waiting = V3_IDLE;
        v3_motor_stop(m, true);
        m->stop_retry = stop;
        m->stop_retry_ms = now;
    }
    if ((m->state == V3_ARMED || m->state == V3_ARMING) &&
        (!m->owner || now - m->fresh_ms >= V3_MOTOR_FRESH_MS)) v3_motor_stop(m, true);
    if (m->waiting != V3_IDLE) return;

    v3_motor_op_t op = V3_IDLE;
    char frame[32];
    const char *data = NULL;
    if (m->stop_pending && (!m->stop_retry || now - m->stop_retry_ms >= 25u)) {
        op = V3_STOP; data = "STOP\n";
    } else if (m->state == V3_ARMING) {
        op = V3_ARM; data = "ARM\n";
    } else if (m->state == V3_ARMED && m->pending) {
        op = V3_MOVE;
        (void)snprintf(frame, sizeof frame, "M %d %d\n", m->left, m->right);
        data = frame;
    } else if (m->state == V3_ARMED && m->have_motion && now - m->last_ack_ms >= V3_MOTOR_HB_MS) {
        op = V3_HEARTBEAT; data = "HB\n";
    }
    else if (m->state == V3_DISARMED && now - m->last_ack_ms >= 500u) {
        op = V3_PING; data = "PING\n";
    }
    if (!data || !send(ctx, data)) return;
    m->waiting = op;
    m->sent_owner = m->owner;
    m->sent_ms = now;
    if (op == V3_STOP) m->stop_pending = false;
    if (op == V3_MOVE) {
        m->pending = false;
        m->sent_left = m->left;
        m->sent_right = m->right;
    }
}

v3_motor_op_t v3_motor_reply(v3_motor_t *m, const char *line, uint32_t now)
{
    if (!strncmp(line, "BOOT ", 5) || !strncmp(line, "ERR ", 4)) {
        m->waiting = V3_IDLE;
        v3_motor_stop(m, true);
        return V3_IDLE;
    }
    v3_motor_op_t op = !strcmp(line, "OK STOP") ? V3_STOP :
        !strcmp(line, "OK ARM") ? V3_ARM : !strcmp(line, "OK M") ? V3_MOVE :
        !strcmp(line, "OK HB") ? V3_HEARTBEAT :
        !strcmp(line, "PONG") ? V3_PING : V3_IDLE;
    if (op == V3_IDLE) return op;
    if (op != m->waiting || now - m->sent_ms >= V3_MOTOR_ACK_MS ||
        (op != V3_STOP && op != V3_PING &&
         (!m->owner || now - m->fresh_ms >= V3_MOTOR_FRESH_MS))) {
        ++m->ignored;
        return V3_IDLE;
    }
    m->waiting = V3_IDLE;
    m->last_ack_ms = now;
    if (op == V3_STOP) {
        m->state = V3_DISARMED;
        m->ready = true;
        m->stop_completed_ms = now;
        ++m->stopped;
    } else if (op == V3_ARM) m->state = V3_ARMED;
    else if (op == V3_MOVE) m->have_motion = true;
    return op;
}
