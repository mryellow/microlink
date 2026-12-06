/**
 * @file ml_derp_link.c
 * @brief The DERP connection's rules: its node list, its attempts, when it
 *        is made and lost, and the run's connected state that follows it.
 *        No FreeRTOS and no socket here; see ml_derp_link.h.
 */
#include "ml_derp_link.h"

#include <stdlib.h>
#include <string.h>

static bool serves_derp(const ml_derp_node_t *n)
{
    return !n->stun_only && n->hostname[0] != '\0';
}

static void pick(const ml_derp_region_t *r, const ml_derp_node_t *n, int index,
                 ml_derp_pick_t *out)
{
    memset(out, 0, sizeof(*out));
    strncpy(out->hostname, n->hostname, sizeof(out->hostname) - 1);
    out->derp_port = n->derp_port;
    out->region_id = r->region_id;
    out->index = index;
}

/* The home region's nodes that serve DERP (want_home), or those of each
 * region not marked to avoid: counted, and entry `at` copied out where it
 * is one of them. */
static int walk(const ml_derp_region_t *regions, int count, uint16_t home,
                bool want_home, int at, ml_derp_pick_t *out)
{
    int len = 0;
    for (int i = 0; i < count; i++) {
        const ml_derp_region_t *r = &regions[i];
        if (want_home ? (home == 0 || r->region_id != home) : r->avoid) {
            continue;
        }
        for (int j = 0; j < r->node_count; j++) {
            if (!serves_derp(&r->nodes[j])) {
                continue;
            }
            if (len == at && out) {
                pick(r, &r->nodes[j], len, out);
            }
            len++;
        }
    }
    return len;
}

int ml_derp_list(const ml_derp_region_t *regions, int count, uint16_t home,
                 int i, ml_derp_pick_t *out)
{
    bool want_home = true;
    int len = walk(regions, count, home, true, -1, NULL);
    if (len == 0) {
        want_home = false;   /* the home region has none */
        len = walk(regions, count, home, false, -1, NULL);
    }
    if (len > 0) {
        int at = (i >= 0 && i < len) ? i : 0;   /* after the last, the first */
        walk(regions, count, home, want_home, at, out);
    }
    return len;
}

int ml_derp_choose(const ml_derp_map_t *m, int i, ml_derp_pick_t *out)
{
    m->lock.lock(m->lock.ctx);
    int len = ml_derp_list(*m->regions, *m->count, *m->home, i, out);
    m->lock.unlock(m->lock.ctx);
    return len;
}

void ml_derp_map_change(const ml_derp_map_t *m, void (*apply)(void *ctx), void *ctx)
{
    m->lock.lock(m->lock.ctx);
    apply(ctx);
    m->lock.unlock(m->lock.ctx);
}

static void clear(void *ctx)
{
    const ml_derp_map_t *m = ctx;
    free(*m->regions);
    free(*m->nodes);
    *m->regions = NULL;
    *m->nodes = NULL;
    *m->count = 0;
    *m->home = 0;
}

void ml_derp_map_clear(const ml_derp_map_t *m)
{
    ml_derp_map_change(m, clear, (void *)m);
}

bool ml_derp_make(const ml_derp_make_ops_t *ops)
{
    int next = 0;
    uint32_t wait = 0;
    for (;;) {
        if (wait > 0 && !ops->wait(ops->ctx, wait)) {
            return false;   /* a stop ended the wait: no attempt */
        }
        if (ops->stopping(ops->ctx)) {
            return false;
        }
        ml_derp_pick_t node;
        int len = ops->choose(ops->ctx, next, &node);
        if (len > 0 && ops->attempt(ops->ctx, &node)) {
            return true;
        }
        next = len > 0 ? node.index + 1 : 0;
        wait = wait == 0 ? ML_DERP_WAIT_FIRST_MS
                         : (wait >= ML_DERP_WAIT_MAX_MS / 2 ? ML_DERP_WAIT_MAX_MS : wait * 2);
    }
}

bool ml_derp_hs_finish(const ml_derp_hs_ops_t *ops)
{
    uint8_t header[5];
    if (ops->read(ops->ctx, header, sizeof(header)) < 0) {
        return false;
    }
    uint32_t len = ((uint32_t)header[1] << 24) | ((uint32_t)header[2] << 16) |
                   ((uint32_t)header[3] << 8) | (uint32_t)header[4];
    if (header[0] != ML_DERP_FRAME_SERVER_INFO || len == 0) {
        return false;
    }
    /* The payload is read whole and not kept: no allocation to fail. */
    uint8_t chunk[64];
    while (len > 0) {
        size_t n = len < sizeof(chunk) ? len : sizeof(chunk);
        if (ops->read(ops->ctx, chunk, n) < 0) {
            return false;
        }
        len -= (uint32_t)n;
    }
    const uint8_t preferred = 0x01;
    return ops->write_frame(ops->ctx, ML_DERP_FRAME_NOTE_PREFERRED, &preferred, 1) >= 0;
}

bool ml_derp_io_pass(const ml_derp_io_ops_t *ops, uint64_t *last_recv_ms)
{
    for (int i = 0; i < ML_DERP_TX_BURST; i++) {
        int r = ops->write_next(ops->ctx);
        if (r == 0) {
            break;
        }
        if (r < 0) {
            ops->lost(ops->ctx);
            return false;
        }
    }
    for (int i = 0; i < ML_DERP_RX_BURST; i++) {
        int r = ops->read_frame(ops->ctx);
        if (ml_derp_read_lost(r, ops->now_ms(ops->ctx), last_recv_ms)) {
            ops->lost(ops->ctx);
            return false;
        }
        if (r == 0) {
            break;
        }
    }
    if (ml_derp_idle_lost(ops->now_ms(ops->ctx), *last_recv_ms)) {
        ops->lost(ops->ctx);
        return false;
    }
    return true;
}

bool ml_derp_read_lost(int ret, uint64_t now_ms, uint64_t *last_recv_ms)
{
    if (ret > 0) {
        *last_recv_ms = now_ms;
        return false;
    }
    return ret < 0;
}

bool ml_derp_idle_lost(uint64_t now_ms, uint64_t last_recv_ms)
{
    return now_ms >= last_recv_ms && now_ms - last_recv_ms >= ML_DERP_IDLE_LOST_MS;
}

bool ml_long_poll_pass(bool long_poll, bool derp_up, microlink_state_t *state,
                       int *reconnect_attempts,
                       void (*on_change)(void *ctx, microlink_state_t s), void *ctx)
{
    if (!long_poll) {
        return false;
    }
    microlink_state_t next = derp_up ? ML_STATE_CONNECTED : ML_STATE_RECONNECTING;
    if (*state == next) {
        return false;
    }
    *state = next;
    if (next == ML_STATE_CONNECTED) {
        *reconnect_attempts = 0;
    }
    if (on_change) {
        on_change(ctx, next);
    }
    return true;
}
