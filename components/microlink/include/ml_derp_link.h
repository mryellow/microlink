/**
 * @file ml_derp_link.h
 * @brief When the DERP connection is made, which node it is made to, and
 *        the run's connected state that follows it.
 *
 * The rules here need neither FreeRTOS nor a socket: ml_derp.c and
 * ml_coord.c reach the network, the time and their locks through the tables
 * below, and the host suite (test/host) gives them as the test gives them.
 *
 *  - The run is connected only while its network map has been read and its
 *    DERP connection is up: at each pass of the long poll the state follows
 *    the DERP task's own event (ml_long_poll_pass).
 *  - The DERP task makes its connection, first or again, until it is up or
 *    the run is stopped, waiting 1 s before the second attempt and doubling
 *    to 16 s (ml_derp_make). A connection is made only once a whole
 *    ServerInfo frame is read and the first NotePreferred frame written
 *    (ml_derp_hs_finish), and is lost on a read or write that fails or once
 *    130 s pass with no frame read (ml_derp_idle_lost).
 *  - Attempts go to the home region's nodes that serve DERP in the map's
 *    order, the next after each failed attempt and the first after each
 *    loss; where the home region has none, to those of each region not
 *    marked to avoid (ml_derp_list). A map's regions and home region change
 *    together, and an attempt chooses its node under the same lock
 *    (ml_derp_choose, ml_derp_map_change).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "microlink.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * DERP Map Types (parsed from MapResponse, used by coord, DERP and STUN)
 * ========================================================================== */

/* The map keeps every region and every node a map gives, in the map's order,
 * in storage allocated to its size (ml_derp_map_commit_json). */

typedef struct {
    char hostname[64];
    char ipv4[16];
    char ipv6[46];
    uint16_t stun_port;     /* 0 = default 3478 */
    uint16_t derp_port;     /* 0 = default 443 */
    bool stun_only;         /* true if node only serves STUN, not DERP */
} ml_derp_node_t;

typedef struct {
    uint16_t region_id;
    char code[8];           /* e.g. "dfw", "nyc", "sfo" */
    ml_derp_node_t *nodes;  /* node_count of them */
    uint16_t node_count;
    bool avoid;             /* true if region should be avoided */
} ml_derp_region_t;

/* ============================================================================
 * Fixed values
 * ========================================================================== */

/* No frame read for this long loses the connection: two of the server's
 * longest KeepAlive intervals (60 s plus up to 5 s). */
#define ML_DERP_IDLE_LOST_MS    130000u
/* The wait before the second attempt, doubled at each failed one to the
 * most, as the coordination task waits between its own attempts. */
#define ML_DERP_WAIT_FIRST_MS   1000u
#define ML_DERP_WAIT_MAX_MS     16000u

#define ML_DERP_FRAME_SERVER_INFO   0x03
#define ML_DERP_FRAME_NOTE_PREFERRED 0x07

/* ============================================================================
 * The node list
 * ========================================================================== */

/* A node chosen for an attempt, copied out of the map. */
typedef struct {
    char hostname[64];
    uint16_t derp_port;     /* as the map gives it: 0 = default 443 */
    uint16_t region_id;
    int index;              /* its place in the list */
} ml_derp_pick_t;

/* The list's length. Where it is above zero, *out is the list's entry i, or
 * its first where i is past its last. The list is the home region's nodes
 * that serve DERP (not STUN-only, with a host name), in the map's order;
 * where the home region has none, those of each region not marked to avoid,
 * region by region. */
int ml_derp_list(const ml_derp_region_t *regions, int count, uint16_t home,
                 int i, ml_derp_pick_t *out);

/* ============================================================================
 * The map and its lock
 * ========================================================================== */

typedef struct {
    void *ctx;
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
} ml_lock_ops_t;

/* The map as the coordination task keeps it: the regions and their count,
 * one allocation of every region's nodes, and the home region, each changed
 * only under the lock. Only lock holders read the regions and nodes, and the
 * task that changes them. */
typedef struct {
    ml_derp_region_t **regions;
    ml_derp_node_t **nodes;
    uint16_t *count;
    uint16_t *home;
    ml_lock_ops_t lock;
} ml_derp_map_t;

/* ml_derp_list under the lock, so the choice sees the regions and the home
 * region both as they were before a change or both as after it. */
int ml_derp_choose(const ml_derp_map_t *m, int i, ml_derp_pick_t *out);

/* Calls apply under the lock, which changes the regions, the home region or
 * both. */
void ml_derp_map_change(const ml_derp_map_t *m, void (*apply)(void *ctx), void *ctx);

/* Neither regions nor a home region, their storage freed: each run starts
 * so. */
void ml_derp_map_clear(const ml_derp_map_t *m);

/* ============================================================================
 * Making the connection
 * ========================================================================== */

typedef struct {
    void *ctx;
    /* Waits ms; false when a stop ended the wait. */
    bool (*wait)(void *ctx, uint32_t ms);
    /* Whether the run is being stopped. */
    bool (*stopping)(void *ctx);
    /* ml_derp_choose over the run's map. */
    int (*choose)(void *ctx, int i, ml_derp_pick_t *out);
    /* One attempt to the node: whether the connection was made. */
    bool (*attempt)(void *ctx, const ml_derp_pick_t *node);
} ml_derp_make_ops_t;

/* Makes the connection until it is made (true) or a stop ends a wait or
 * comes before an attempt (false), with no count of attempts. The first
 * attempt goes to the list's first node with no wait; each after a failed
 * one to the next node, after the last to the first, waiting 1 s before the
 * second attempt and doubling to 16 s. An attempt where the list is empty
 * fails as one whose connection is not made. */
bool ml_derp_make(const ml_derp_make_ops_t *ops);

typedef struct {
    void *ctx;
    /* Reads exactly n bytes: 0, or below 0 when the read fails. */
    int (*read)(void *ctx, uint8_t *buf, size_t n);
    /* Writes one frame: 0 or above, or below 0 when the write fails. */
    int (*write_frame)(void *ctx, uint8_t type, const uint8_t *payload, size_t n);
} ml_derp_hs_ops_t;

/* The handshake's end, after the ClientInfo frame: reads the ServerInfo
 * frame whole and writes the first NotePreferred frame. True only where the
 * frame is of its type with a length above zero, its every byte read, and
 * the NotePreferred frame written, each without error. */
bool ml_derp_hs_finish(const ml_derp_hs_ops_t *ops);

/* ============================================================================
 * The connection while it is up
 * ========================================================================== */

#define ML_DERP_TX_BURST    8   /* queued frames written per pass */
#define ML_DERP_RX_BURST    4   /* frames read per pass */

typedef struct {
    void *ctx;
    /* Writes the next queued frame: 1 written, 0 none queued, below 0 the
     * write failed. */
    int (*write_next)(void *ctx);
    /* Reads the next frame and acts on it: 1 a frame read, 0 none yet,
     * below 0 the read failed, the transport closed, or a frame written in
     * answer (a Pong) failed. */
    int (*read_frame)(void *ctx);
    uint64_t (*now_ms)(void *ctx);
    /* The connection is lost: its flag and ML_EVT_DERP_CONNECTED cleared. */
    void (*lost)(void *ctx);
} ml_derp_io_ops_t;

/* One pass of the DERP task over an up connection: up to ML_DERP_TX_BURST
 * queued writes, then up to ML_DERP_RX_BURST frames read, each frame moving
 * *last_recv_ms on, then the 130 s check. A write or read that fails, or
 * ML_DERP_IDLE_LOST_MS with no frame read, calls lost once and ends the
 * pass: false. True while the connection is kept. */
bool ml_derp_io_pass(const ml_derp_io_ops_t *ops, uint64_t *last_recv_ms);

/* A read of the connection's next frame, as poll_derp_read returns it:
 * above 0 a frame read, which moves *last_recv_ms to now_ms; 0 none yet;
 * below 0 a read that fails. Whether the connection is lost. */
bool ml_derp_read_lost(int ret, uint64_t now_ms, uint64_t *last_recv_ms);

/* Whether a connection whose last frame was read at last_recv_ms is lost at
 * now_ms: once ML_DERP_IDLE_LOST_MS have passed. */
bool ml_derp_idle_lost(uint64_t now_ms, uint64_t last_recv_ms);

/* ============================================================================
 * A map's DERP part (ml_derp_map_json.c, which needs cJSON)
 * ========================================================================== */

struct cJSON;

/* The home region a map's own node names: its HomeDERP, else the region of
 * its legacy DERP string ("127.3.3.40:REGION"), else default_region. */
uint16_t ml_derp_home_of(const struct cJSON *node, uint16_t default_region);

/* A map's DERP part, committed under the map's lock: one whose DERPMap
 * carries its Regions replaces the region list, every region and node in
 * the map's order, and one that carries the device's own node ("Node") sets
 * the home region, the two together. A map with neither changes nothing; so
 * does one whose regions' storage cannot be allocated, with a log. */
void ml_derp_map_commit_json(const ml_derp_map_t *m, const struct cJSON *map,
                             uint16_t default_region);

/* ============================================================================
 * The run's state
 * ========================================================================== */

/* One pass of the coordination task. In the long poll, sets *state to
 * ML_STATE_CONNECTED while derp_up (the DERP task's ML_EVT_DERP_CONNECTED)
 * and ML_STATE_RECONNECTING while not, whatever it was before; on each entry
 * into ML_STATE_CONNECTED zeroes *reconnect_attempts; and calls on_change,
 * where given, with the new state at each change. Before the long poll it
 * changes nothing. Returns whether the state changed. */
bool ml_long_poll_pass(bool long_poll, bool derp_up, microlink_state_t *state,
                       int *reconnect_attempts,
                       void (*on_change)(void *ctx, microlink_state_t s), void *ctx);

#ifdef __cplusplus
}
#endif
