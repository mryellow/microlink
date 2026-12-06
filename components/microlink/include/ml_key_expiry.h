/**
 * @file ml_key_expiry.h
 * @brief The node key's expiry, as the run's network maps give it.
 *
 * Each map that carries the device's own node, a full map and a streamed one
 * alike, sets it from that node's KeyExpiry: a time, read as an RFC 3339 date
 * and time (Go's time.Time in JSON), its offset applied and its date one that
 * exists; none for a node with no KeyExpiry, which the control plane leaves
 * out for a node that does not expire; and neither, not known, for one that
 * does not read. A map with no node of its own leaves it as it was. Each run
 * starts with neither until it has read a map (microlink_start).
 *
 * The rules here need neither FreeRTOS nor a socket, so that the host suite
 * (test/host) runs them.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "microlink.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    microlink_key_expiry_t kind;
    int64_t at;  /* Unix seconds, for MICROLINK_KEY_EXPIRY_AT; 0 otherwise */
} ml_key_expiry_t;

/**
 * An RFC 3339 date and time ("2027-06-01T12:00:00.123456789+10:00") as Unix
 * seconds, the fraction dropped. False, *out unchanged, for one that does not
 * read whole, or whose date, time or offset does not exist.
 */
bool ml_key_expiry_parse(const char *s, int64_t *out);

/**
 * The expiry a map gives, from map (a MapResponse, full or streamed), into
 * *e. False, *e unchanged, where the map carries no node of its own.
 */
bool ml_key_expiry_from_map(const cJSON *map, ml_key_expiry_t *e);

/** A run's start: neither, until it has read a map. */
void ml_key_expiry_clear(ml_key_expiry_t *e);

/* The run's expiry and the lock it is read and set under. */
typedef struct {
    ml_key_expiry_t *e;
    void *ctx;
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
} ml_key_expiry_store_t;

/** microlink_start: the run starts with neither. */
void ml_key_expiry_run_start(const ml_key_expiry_store_t *s);

/**
 * A map the run has read, full or streamed: one that carries the device's own
 * node sets the expiry from it, read before the lock is taken. Returns whether
 * it did.
 */
bool ml_key_expiry_take_map(const ml_key_expiry_store_t *s, const cJSON *map);

/** microlink_get_key_expiry: the expiry, and *at (if not NULL) its time or 0. */
microlink_key_expiry_t ml_key_expiry_get(const ml_key_expiry_store_t *s, int64_t *at);

#ifdef __cplusplus
}
#endif
