/*
 * Tests for the node key's expiry (components/microlink/src/ml_key_expiry.c):
 * maps, full or streamed, given as JSON as the control plane sends them.
 */
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "ml_key_expiry.h"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* 2027-06-01T12:00:00Z */
#define T0 1811851200LL

static bool parse(const char *s, int64_t *v)
{
    *v = -12345;
    return ml_key_expiry_parse(s, v);
}

static void test_parse(void)
{
    int64_t v;
    CHECK(parse("1970-01-01T00:00:00Z", &v) && v == 0);
    CHECK(parse("2027-06-01T12:00:00Z", &v) && v == T0);
    /* Fractional seconds, as Go writes them, dropped. */
    CHECK(parse("2027-06-01T12:00:00.5Z", &v) && v == T0);
    CHECK(parse("2027-06-01T12:00:00.123456789Z", &v) && v == T0);
    /* The offset applied. */
    CHECK(parse("2027-06-01T22:00:00+10:00", &v) && v == T0);
    CHECK(parse("2027-06-01T08:30:00.25-03:30", &v) && v == T0);
    CHECK(parse("2027-06-02T09:59:00+21:59", &v) && v == T0);
    CHECK(parse("2027-06-01t12:00:00z", &v) && v == T0);
    /* Leap days, and the century rules. */
    CHECK(parse("2028-02-29T00:00:00Z", &v) && v == 1835395200LL);
    CHECK(parse("2000-02-29T00:00:00Z", &v) && v == 951782400LL);
    CHECK(parse("2027-03-01T00:00:00Z", &v) && v == 1803859200LL);
    CHECK(parse("1969-12-31T23:59:59Z", &v) && v == -1);
    CHECK(parse("2099-12-31T23:59:59Z", &v) && v == 4102444799LL);
    /* Dates that do not exist. */
    CHECK(!parse("2027-02-29T00:00:00Z", &v) && v == -12345);
    CHECK(!parse("2100-02-29T00:00:00Z", &v));
    CHECK(!parse("2027-04-31T00:00:00Z", &v));
    CHECK(!parse("2027-13-01T00:00:00Z", &v));
    CHECK(!parse("2027-00-01T00:00:00Z", &v));
    CHECK(!parse("2027-06-00T00:00:00Z", &v));
    CHECK(!parse("2027-06-01T24:00:00Z", &v));
    CHECK(!parse("2027-06-01T12:60:00Z", &v));
    CHECK(!parse("2027-06-01T12:00:60Z", &v));
    CHECK(!parse("2027-06-01T12:00:00+24:00", &v));
    CHECK(!parse("2027-06-01T12:00:00+10:60", &v));
    /* Strings that do not read whole. */
    CHECK(!parse("2027-06-01T12:00:00", &v));      /* no offset */
    CHECK(!parse("2027-06-01 12:00:00Z", &v));
    CHECK(!parse("2027-06-01T12:00:00.Z", &v));
    CHECK(!parse("2027-06-01T12:00:00Zx", &v));
    CHECK(!parse("2027-06-01T12:00:00+1000", &v));
    CHECK(!parse("2027-6-01T12:00:00Z", &v));
    CHECK(!parse("27-06-01T12:00:00Z", &v));
    CHECK(!parse("", &v));
    CHECK(!ml_key_expiry_parse(NULL, &v));
}

static ml_key_expiry_t E;

/* A map as JSON; whether it carried a node of its own. */
static bool from(const char *json)
{
    cJSON *j = cJSON_Parse(json);
    CHECK(j != NULL);
    bool r = ml_key_expiry_from_map(j, &E);
    cJSON_Delete(j);
    return r;
}

static void test_maps(void)
{
    /* A run starts with neither. */
    E.kind = MICROLINK_KEY_EXPIRY_AT;
    E.at = 99;
    ml_key_expiry_clear(&E);
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_UNKNOWN && E.at == 0);

    /* A full map. */
    CHECK(from("{\"Node\":{\"ID\":1,\"KeyExpiry\":\"2027-06-01T22:00:00.000000001+10:00\","
               "\"Addresses\":[\"100.64.0.1/32\"]},\"Peers\":[],\"DERPMap\":{}}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_AT && E.at == T0);
    /* A streamed map with no node of its own leaves it. */
    CHECK(!from("{\"PeersChanged\":[{\"ID\":2,\"KeyExpiry\":\"2030-01-01T00:00:00Z\"}]}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_AT && E.at == T0);
    CHECK(!from("{\"Node\":null}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_AT && E.at == T0);
    /* A streamed one with its node replaces it: here with no KeyExpiry, the key's
     * expiry disabled in the console. */
    CHECK(from("{\"Node\":{\"ID\":1,\"Addresses\":[\"100.64.0.1/32\"]}}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_NONE && E.at == 0);
    /* Then one that does not read: neither. */
    CHECK(from("{\"Node\":{\"ID\":1,\"KeyExpiry\":\"2027-02-29T00:00:00Z\"}}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_UNKNOWN && E.at == 0);
    CHECK(from("{\"Node\":{\"ID\":1,\"KeyExpiry\":\"2027-06-01T12:00:00Z\"}}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_AT && E.at == T0);
    CHECK(from("{\"Node\":{\"ID\":1,\"KeyExpiry\":1811851200}}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_UNKNOWN);
    CHECK(from("{\"Node\":{\"ID\":1,\"KeyExpiry\":null}}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_UNKNOWN);
    /* Its name as the control plane writes it, no other case. */
    CHECK(from("{\"Node\":{\"ID\":1,\"keyexpiry\":\"2027-06-01T12:00:00Z\"}}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_NONE);
    /* A later full map replaces what a streamed one gave. */
    CHECK(from("{\"Node\":{\"ID\":1,\"KeyExpiry\":\"2027-06-01T08:30:00-03:30\"},\"Peers\":[]}"));
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_AT && E.at == T0);
    /* And the next run starts with neither again, the instance the same. */
    ml_key_expiry_clear(&E);
    CHECK(E.kind == MICROLINK_KEY_EXPIRY_UNKNOWN && E.at == 0);
}

/* ---- The run's store, as microlink_start, the coordination task and
 * microlink_get_key_expiry reach it ---- */

static ml_key_expiry_t run_e;
static int locks, unlocks, held;
static ml_key_expiry_t at_unlock;  /* the expiry as the lock was given back */

static void lk(void *ctx) { CHECK(ctx == &run_e && !held); locks++; held = 1; }
static void ul(void *ctx) { CHECK(ctx == &run_e && held); unlocks++; held = 0; at_unlock = run_e; }

static const ml_key_expiry_store_t S = { .e = &run_e, .ctx = &run_e, .lock = lk, .unlock = ul };

static bool take(const char *json)
{
    cJSON *j = cJSON_Parse(json);
    CHECK(j != NULL);
    bool r = ml_key_expiry_take_map(&S, j);
    cJSON_Delete(j);
    return r;
}

static microlink_key_expiry_t get(int64_t *at)
{
    int was = locks;
    *at = -1;
    microlink_key_expiry_t k = ml_key_expiry_get(&S, at);
    CHECK(locks == was + 1 && unlocks == locks && !held);  /* read under the lock */
    return k;
}

static void test_run(void)
{
    int64_t at;
    /* An instance used before: its last run left an expiry. */
    run_e.kind = MICROLINK_KEY_EXPIRY_AT;
    run_e.at = T0;
    ml_key_expiry_run_start(&S);
    CHECK(locks == 1 && unlocks == 1 && at_unlock.kind == MICROLINK_KEY_EXPIRY_UNKNOWN);
    CHECK(get(&at) == MICROLINK_KEY_EXPIRY_UNKNOWN && at == 0);
    /* A full map: set under the lock. */
    CHECK(take("{\"Node\":{\"ID\":1,\"KeyExpiry\":\"2027-06-01T12:00:00.5Z\"},\"Peers\":[]}"));
    CHECK(at_unlock.kind == MICROLINK_KEY_EXPIRY_AT && at_unlock.at == T0);
    CHECK(get(&at) == MICROLINK_KEY_EXPIRY_AT && at == T0);
    CHECK(ml_key_expiry_get(&S, NULL) == MICROLINK_KEY_EXPIRY_AT);
    /* A streamed map with no node of its own: no lock taken, nothing changed. */
    int was = locks;
    CHECK(!take("{\"PeersChanged\":[]}"));
    CHECK(locks == was);
    CHECK(get(&at) == MICROLINK_KEY_EXPIRY_AT && at == T0);
    /* A streamed map whose own node has no KeyExpiry: none. */
    CHECK(take("{\"Node\":{\"ID\":1}}"));
    CHECK(get(&at) == MICROLINK_KEY_EXPIRY_NONE && at == 0);
    /* One whose KeyExpiry does not read: neither. */
    CHECK(take("{\"Node\":{\"ID\":1,\"KeyExpiry\":\"2027-06-31T00:00:00Z\"}}"));
    CHECK(get(&at) == MICROLINK_KEY_EXPIRY_UNKNOWN && at == 0);
    CHECK(take("{\"Node\":{\"ID\":1,\"KeyExpiry\":\"2027-06-02T00:00:00+12:00\"}}"));
    CHECK(get(&at) == MICROLINK_KEY_EXPIRY_AT && at == T0);
    /* The same instance stopped and started again: neither until a map. */
    ml_key_expiry_run_start(&S);
    CHECK(get(&at) == MICROLINK_KEY_EXPIRY_UNKNOWN && at == 0);
    CHECK(!held && locks == unlocks);
}

int main(void)
{
    test_parse();
    test_maps();
    test_run();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_key_expiry: all passed\n");
    return 0;
}
