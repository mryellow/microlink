/*
 * Tests for the DERP connection's rules (components/microlink/src/ml_derp_link.c):
 * when the run is connected, when the DERP connection is made and lost, how
 * its attempts are made again, and which node each goes to. The DERP
 * connection's frames and failures, the network map and the time are given
 * here as the test gives them, and a map's change and an attempt's choice of
 * node are paused where the test gives (two threads over one lock).
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ml_derp_link.h"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* ---- A map ---- */

#define TEST_REGIONS 8
#define TEST_NODES 8   /* room per region in the pool */

/* Every test region's nodes, from one pool: the map's own storage is the
 * coordination task's (ml_derp_map_json.c), not these tests'. */
static ml_derp_node_t g_pool[8192];
static size_t g_next;

static void node(ml_derp_region_t *r, const char *host, uint16_t port, bool stun_only)
{
    ml_derp_node_t *n = &r->nodes[r->node_count++];
    memset(n, 0, sizeof(*n));
    strncpy(n->hostname, host, sizeof(n->hostname) - 1);
    n->derp_port = port;
    n->stun_only = stun_only;
}

static ml_derp_region_t *region(ml_derp_region_t *regions, uint16_t *count, uint16_t id, bool avoid)
{
    ml_derp_region_t *r = &regions[(*count)++];
    memset(r, 0, sizeof(*r));
    if (g_next + TEST_NODES > sizeof(g_pool) / sizeof(g_pool[0])) g_next = 0;
    r->nodes = &g_pool[g_next];
    g_next += TEST_NODES;
    r->region_id = id;
    r->avoid = avoid;
    return r;
}

/* Region 1: a, b (STUN-only), c, d. Region 2 (avoid): e. Region 3: f, a
 * node with no host name, g. Region 4: STUN-only h only. */
static void map_four(ml_derp_region_t *regions, uint16_t *count)
{
    *count = 0;
    ml_derp_region_t *r = region(regions, count, 1, false);
    node(r, "a", 0, false);
    node(r, "b", 0, true);
    node(r, "c", 8443, false);
    node(r, "d", 0, false);
    r = region(regions, count, 2, true);
    node(r, "e", 0, false);
    r = region(regions, count, 3, false);
    node(r, "f", 0, false);
    node(r, "", 0, false);
    node(r, "g", 0, false);
    r = region(regions, count, 4, false);
    node(r, "h", 0, true);
}

static const char *at(const ml_derp_region_t *regions, int count, uint16_t home, int i,
                      int *len, uint16_t *rid, uint16_t *port)
{
    static ml_derp_pick_t p;
    memset(&p, 0, sizeof(p));
    *len = ml_derp_list(regions, count, home, i, &p);
    if (rid) *rid = p.region_id;
    if (port) *port = p.derp_port;
    return *len > 0 ? p.hostname : NULL;
}

static void test_list(void)
{
    ml_derp_region_t regions[TEST_REGIONS];
    uint16_t count;
    map_four(regions, &count);
    int len;
    uint16_t rid, port;

    /* The home region's nodes that serve DERP, in the map's order. */
    CHECK(strcmp(at(regions, count, 1, 0, &len, &rid, &port), "a") == 0 && len == 3 && rid == 1);
    CHECK(strcmp(at(regions, count, 1, 1, &len, &rid, &port), "c") == 0 && port == 8443);
    CHECK(strcmp(at(regions, count, 1, 2, &len, &rid, &port), "d") == 0);
    /* Past the last, the first. */
    CHECK(strcmp(at(regions, count, 1, 3, &len, NULL, NULL), "a") == 0);
    CHECK(strcmp(at(regions, count, 1, 99, &len, NULL, NULL), "a") == 0);
    CHECK(strcmp(at(regions, count, 3, 1, &len, &rid, NULL), "g") == 0 && len == 2 && rid == 3);
    /* An avoided home region is still the home region. */
    CHECK(strcmp(at(regions, count, 2, 0, &len, &rid, NULL), "e") == 0 && len == 1 && rid == 2);

    /* The home region has none (STUN-only, or not in the map, or none set):
     * each region not marked to avoid, region by region. */
    static const char *const all[] = {"a", "c", "d", "f", "g"};
    static const uint16_t homes[] = {4, 9, 0};
    for (size_t h = 0; h < sizeof(homes) / sizeof(homes[0]); h++) {
        for (int i = 0; i < 5; i++) {
            const char *got = at(regions, count, homes[h], i, &len, &rid, NULL);
            CHECK(len == 5 && got && strcmp(got, all[i]) == 0);
        }
        CHECK(strcmp(at(regions, count, homes[h], 5, &len, NULL, NULL), "a") == 0);
    }

    /* None anywhere: empty. */
    count = 0;
    ml_derp_region_t *r = region(regions, &count, 1, false);
    node(r, "s", 0, true);
    r = region(regions, &count, 2, true);
    node(r, "x", 0, false);
    CHECK(at(regions, count, 1, 0, &len, NULL, NULL) == NULL && len == 0);
    CHECK(at(regions, count, 3, 0, &len, NULL, NULL) == NULL && len == 0);
    CHECK(at(regions, 0, 1, 0, &len, NULL, NULL) == NULL && len == 0);
}

/* ---- Attempts ---- */

#define MAX_STEPS 64

typedef struct {
    /* The test's map. */
    ml_derp_region_t regions[TEST_REGIONS];
    uint16_t count;
    uint16_t home;
    /* Attempt k (from 0) is made where made_at == k; -1 for never. */
    int made_at;
    /* A stop asked before wait w (from 0), or during it; -1 for none. */
    int stop_before_wait, stop_in_wait;
    /* Called before attempt k, with k: changes the map between attempts. */
    void (*before_attempt)(void *t, int k);
    /* What happened. */
    int attempts;
    char hosts[MAX_STEPS][64];
    int waits;
    uint32_t wait_ms[MAX_STEPS];
    bool stopped;
    int chooses;
} script_t;

static bool s_wait(void *ctx, uint32_t ms)
{
    script_t *s = ctx;
    if (s->waits == s->stop_before_wait) s->stopped = true;
    s->wait_ms[s->waits] = ms;
    if (s->waits == s->stop_in_wait) {
        s->stopped = true;
        s->waits++;
        return false;
    }
    s->waits++;
    return s->waits < MAX_STEPS;   /* a runaway loop ends as a stop */
}

static bool s_stopping(void *ctx)
{
    return ((script_t *)ctx)->stopped;
}

static int s_choose(void *ctx, int i, ml_derp_pick_t *out)
{
    script_t *s = ctx;
    s->chooses++;
    if (s->before_attempt) s->before_attempt(s, s->chooses - 1);
    return ml_derp_list(s->regions, s->count, s->home, i, out);
}

static bool s_attempt(void *ctx, const ml_derp_pick_t *n)
{
    script_t *s = ctx;
    int k = s->attempts++;
    strncpy(s->hosts[k], n->hostname, sizeof(s->hosts[k]) - 1);
    return k == s->made_at;
}

static void script_init(script_t *s)
{
    memset(s, 0, sizeof(*s));
    s->made_at = -1;
    s->stop_before_wait = -1;
    s->stop_in_wait = -1;
    map_four(s->regions, &s->count);
    s->home = 1;
}

static bool make(script_t *s)
{
    const ml_derp_make_ops_t ops = {
        .ctx = s, .wait = s_wait, .stopping = s_stopping,
        .choose = s_choose, .attempt = s_attempt,
    };
    return ml_derp_make(&ops);
}

static void test_attempts(void)
{
    script_t s;

    /* Made at the first attempt: no wait. */
    script_init(&s);
    s.made_at = 0;
    CHECK(make(&s));
    CHECK(s.attempts == 1 && s.waits == 0 && strcmp(s.hosts[0], "a") == 0);

    /* No count of attempts: made at the 12th, waiting 1 s before the second
     * and doubling to 16 s; each after a failed one to the next node, after
     * the last to the first. */
    script_init(&s);
    s.made_at = 11;
    CHECK(make(&s));
    CHECK(s.attempts == 12 && s.waits == 11);
    static const uint32_t want[] = {1000, 2000, 4000, 8000, 16000, 16000, 16000, 16000,
                                    16000, 16000, 16000};
    for (int i = 0; i < 11; i++) CHECK(s.wait_ms[i] == want[i]);
    static const char *const order[] = {"a", "c", "d", "a", "c", "d", "a", "c", "d", "a", "c", "d"};
    for (int i = 0; i < 12; i++) CHECK(strcmp(s.hosts[i], order[i]) == 0);

    /* After a connection made is lost, the next make starts again at the
     * first node with no wait, and from 1 s. */
    script_init(&s);
    s.made_at = 1;
    CHECK(make(&s));
    CHECK(strcmp(s.hosts[1], "c") == 0);
    s.attempts = 0;
    s.waits = 0;
    s.made_at = 2;
    CHECK(make(&s));
    CHECK(s.attempts == 3 && strcmp(s.hosts[0], "a") == 0 && strcmp(s.hosts[1], "c") == 0 &&
          strcmp(s.hosts[2], "d") == 0);
    CHECK(s.waits == 2 && s.wait_ms[0] == 1000 && s.wait_ms[1] == 2000);

    /* Never made: attempts go on until the test's runaway bound stops them. */
    script_init(&s);
    CHECK(!make(&s));
    CHECK(s.attempts == MAX_STEPS && s.waits == MAX_STEPS);
    CHECK(s.wait_ms[MAX_STEPS - 1] == 16000);
}

static void test_stop(void)
{
    script_t s;

    /* A stop during a wait starts no attempt. */
    for (int w = 0; w < 6; w++) {
        script_init(&s);
        s.stop_in_wait = w;
        CHECK(!make(&s));
        CHECK(s.attempts == w + 1 && s.waits == w + 1);
    }
    /* A stop that comes before an attempt, its wait run out, starts none. */
    script_init(&s);
    s.stop_before_wait = 2;
    CHECK(!make(&s));
    CHECK(s.attempts == 3);
    /* A stop before the first attempt. */
    script_init(&s);
    s.stopped = true;
    CHECK(!make(&s));
    CHECK(s.attempts == 0 && s.chooses == 0);
}

static void test_empty_list(void)
{
    /* No node anywhere: each attempt fails as one whose connection is not
     * made, with no attempt on the network, and the waits run on. */
    script_t s;
    script_init(&s);
    s.count = 0;
    s.stop_in_wait = 5;
    CHECK(!make(&s));
    CHECK(s.attempts == 0 && s.chooses == 6);
    static const uint32_t want[] = {1000, 2000, 4000, 8000, 16000, 16000};
    for (int i = 0; i < 6; i++) CHECK(s.wait_ms[i] == want[i]);
}

/* Before the third attempt (k == 2), the map's home region moves to 3. */
static void home_to_3(void *t, int k)
{
    if (k == 2) ((script_t *)t)->home = 3;
}

/* Before the second attempt, region 1 loses node c. */
static void drop_c(void *t, int k)
{
    script_t *s = t;
    if (k != 1) return;
    ml_derp_region_t *r = &s->regions[0];
    r->nodes[2].hostname[0] = '\0';
}

/* Before the second attempt the list shrinks to one node. */
static void shrink(void *t, int k)
{
    script_t *s = t;
    if (k != 1) return;
    s->count = 0;
    ml_derp_region_t *r = region(s->regions, &s->count, 1, false);
    node(r, "z", 0, false);
}

static void test_map_followed(void)
{
    script_t s;

    /* A map that names another home region is followed from the next attempt. */
    script_init(&s);
    s.made_at = 3;
    s.before_attempt = home_to_3;
    CHECK(make(&s));
    CHECK(strcmp(s.hosts[0], "a") == 0 && strcmp(s.hosts[1], "c") == 0);
    CHECK(strcmp(s.hosts[2], "f") == 0 && strcmp(s.hosts[3], "g") == 0);

    /* A map that changes the regions: the next attempt is to the next entry
     * of the list as it now stands. */
    script_init(&s);
    s.made_at = 1;
    s.before_attempt = drop_c;
    CHECK(make(&s));
    CHECK(strcmp(s.hosts[0], "a") == 0 && strcmp(s.hosts[1], "d") == 0);

    /* A list that shrinks below the next entry: the first. */
    script_init(&s);
    s.made_at = 1;
    s.before_attempt = shrink;
    CHECK(make(&s));
    CHECK(strcmp(s.hosts[1], "z") == 0);

    /* A connection made is kept through a later map: once made, nothing
     * reads the map until the next loss, whose first attempt is to the new
     * list's first node. */
    script_init(&s);
    s.made_at = 0;
    CHECK(make(&s));
    int chose = s.chooses;
    s.home = 3;
    CHECK(s.chooses == chose && s.attempts == 1);
    s.attempts = 0;
    CHECK(make(&s));
    CHECK(strcmp(s.hosts[0], "f") == 0);
}

/* ---- The map's lock ---- */

typedef struct {
    pthread_mutex_t mu;
    /* The thread that takes the lock while `pause_holder` is set holds it,
     * after signalling `held`, until `go` is set. */
    pthread_mutex_t gate;
    pthread_cond_t cv;
    bool pause_holder, held, go;
} test_lock_t;

static void tl_lock(void *ctx)
{
    test_lock_t *l = ctx;
    pthread_mutex_lock(&l->mu);
    pthread_mutex_lock(&l->gate);
    if (l->pause_holder) {
        l->pause_holder = false;
        l->held = true;
        pthread_cond_broadcast(&l->cv);
        while (!l->go) pthread_cond_wait(&l->cv, &l->gate);
    }
    pthread_mutex_unlock(&l->gate);
}

static void tl_unlock(void *ctx)
{
    pthread_mutex_unlock(&((test_lock_t *)ctx)->mu);
}

typedef struct {
    ml_derp_region_t regions[TEST_REGIONS];
    uint16_t count;
    uint16_t home;
    ml_derp_region_t *rp;   /* the map's regions: here, regions */
    ml_derp_node_t *np;
    test_lock_t lock;
    ml_derp_map_t map;
    /* Set: the change, between its regions and its home region, signals
     * `midway` and waits for `go`. */
    bool pause_midway, midway;
    ml_derp_pick_t got;
    int got_len;
    bool chose;
} locked_t;

static void locked_init(locked_t *t)
{
    memset(t, 0, sizeof(*t));
    map_four(t->regions, &t->count);
    t->home = 1;
    pthread_mutex_init(&t->lock.mu, NULL);
    pthread_mutex_init(&t->lock.gate, NULL);
    pthread_cond_init(&t->lock.cv, NULL);
    t->rp = t->regions;
    t->np = NULL;
    t->map = (ml_derp_map_t){
        .regions = &t->rp, .nodes = &t->np, .count = &t->count, .home = &t->home,
        .lock = { .ctx = &t->lock, .lock = tl_lock, .unlock = tl_unlock },
    };
}

/* The change: regions 5 ("n") and 6 ("m") in place of the four, then the
 * home region 6. Before it the choice is "a" (home 1); after it "m" (home
 * 6); between its two writes, regions 5 and 6 with home 1, "n" (home 1 has
 * none, so every region's). */
static void apply_both(void *ctx)
{
    locked_t *t = ctx;
    t->count = 0;
    ml_derp_region_t *r = region(t->regions, &t->count, 5, false);
    node(r, "n", 0, false);
    r = region(t->regions, &t->count, 6, false);
    node(r, "m", 0, false);
    if (t->pause_midway) {
        pthread_mutex_lock(&t->lock.gate);
        t->midway = true;
        pthread_cond_broadcast(&t->lock.cv);
        while (!t->lock.go) pthread_cond_wait(&t->lock.cv, &t->lock.gate);
        pthread_mutex_unlock(&t->lock.gate);
    }
    t->home = 6;
}

static void *do_change(void *arg)
{
    locked_t *t = arg;
    ml_derp_map_change(&t->map, apply_both, t);
    return NULL;
}

static void *do_choose(void *arg)
{
    locked_t *t = arg;
    t->got_len = ml_derp_choose(&t->map, 0, &t->got);
    __atomic_store_n(&t->chose, true, __ATOMIC_SEQ_CST);
    return NULL;
}

static void wait_flag(test_lock_t *l, bool *flag)
{
    pthread_mutex_lock(&l->gate);
    while (!*flag) pthread_cond_wait(&l->cv, &l->gate);
    pthread_mutex_unlock(&l->gate);
}

static void release(test_lock_t *l)
{
    pthread_mutex_lock(&l->gate);
    l->go = true;
    pthread_cond_broadcast(&l->cv);
    pthread_mutex_unlock(&l->gate);
}

static void test_lock(void)
{
    pthread_t a, b;
    locked_t t;

    /* A choice made while a change is paused between its two writes waits
     * for it, and takes both as after: "m", not the "n" of the regions
     * changed and the home region not. */
    locked_init(&t);
    t.pause_midway = true;
    pthread_create(&a, NULL, do_change, &t);
    wait_flag(&t.lock, &t.midway);
    pthread_create(&b, NULL, do_choose, &t);
    usleep(50000);
    CHECK(!__atomic_load_n(&t.chose, __ATOMIC_SEQ_CST));   /* waiting on the change */
    release(&t.lock);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    CHECK(t.got_len == 1 && strcmp(t.got.hostname, "m") == 0 && t.got.region_id == 6);

    /* A change made while a choice is paused, holding the lock, before it
     * reads the map, waits for it; the choice takes both as before. */
    locked_init(&t);
    t.lock.pause_holder = true;
    pthread_create(&b, NULL, do_choose, &t);
    wait_flag(&t.lock, &t.lock.held);
    pthread_create(&a, NULL, do_change, &t);
    usleep(50000);
    CHECK(t.count == 4 && t.home == 1);   /* the change has not begun */
    release(&t.lock);
    pthread_join(b, NULL);
    pthread_join(a, NULL);
    CHECK(t.got_len == 3 && strcmp(t.got.hostname, "a") == 0 && t.got.region_id == 1);
    CHECK(t.count == 2 && t.home == 6);

    /* A run starts with neither, the map's storage freed. */
    locked_init(&t);
    t.rp = calloc(t.count, sizeof(*t.rp));
    t.np = calloc(4, sizeof(*t.np));
    memcpy(t.rp, t.regions, t.count * sizeof(*t.rp));
    CHECK(ml_derp_choose(&t.map, 0, &t.got) == 3);
    ml_derp_map_clear(&t.map);
    CHECK(t.count == 0 && t.home == 0 && t.rp == NULL && t.np == NULL);
    CHECK(ml_derp_choose(&t.map, 0, &t.got) == 0);
}

/* ---- The handshake's end ---- */

typedef struct {
    uint8_t in[256];
    size_t in_len, in_pos;
    int fail_read_at;      /* the read call, from 1, that fails; 0 for none */
    int reads;
    int write_ret;
    int writes;
    uint8_t wtype;
    uint8_t wpayload[8];
    size_t wlen;
} hs_t;

static int hs_read(void *ctx, uint8_t *buf, size_t n)
{
    hs_t *h = ctx;
    h->reads++;
    if (h->reads == h->fail_read_at || h->in_pos + n > h->in_len) return -1;
    memcpy(buf, h->in + h->in_pos, n);
    h->in_pos += n;
    return 0;
}

static int hs_write(void *ctx, uint8_t type, const uint8_t *p, size_t n)
{
    hs_t *h = ctx;
    h->writes++;
    h->wtype = type;
    h->wlen = n;
    memcpy(h->wpayload, p, n < sizeof(h->wpayload) ? n : sizeof(h->wpayload));
    return h->write_ret;
}

static void hs_frame(hs_t *h, uint8_t type, uint32_t len, size_t have)
{
    memset(h, 0, sizeof(*h));
    h->in[0] = type;
    h->in[1] = (uint8_t)(len >> 24);
    h->in[2] = (uint8_t)(len >> 16);
    h->in[3] = (uint8_t)(len >> 8);
    h->in[4] = (uint8_t)len;
    for (size_t i = 0; i < have; i++) h->in[5 + i] = (uint8_t)i;
    h->in_len = 5 + have;
    h->write_ret = 6;
}

static bool finish(hs_t *h)
{
    const ml_derp_hs_ops_t ops = { .ctx = h, .read = hs_read, .write_frame = hs_write };
    return ml_derp_hs_finish(&ops);
}

static void test_handshake(void)
{
    hs_t h;

    /* Made: a ServerInfo frame of length above zero read whole (here in
     * three chunks), then NotePreferred written. */
    hs_frame(&h, 0x03, 150, 150);
    CHECK(finish(&h));
    CHECK(h.in_pos == 155 && h.writes == 1 && h.wtype == 0x07 && h.wlen == 1 &&
          h.wpayload[0] == 0x01);
    hs_frame(&h, 0x03, 1, 1);
    CHECK(finish(&h));

    /* Not made: another type, length zero, the header or any part of the
     * payload not read, the NotePreferred write failing. None writes after a
     * failed read. */
    hs_frame(&h, 0x04, 10, 10);
    CHECK(!finish(&h) && h.writes == 0);
    hs_frame(&h, 0x03, 0, 0);
    CHECK(!finish(&h) && h.writes == 0);
    for (int k = 1; k <= 4; k++) {
        hs_frame(&h, 0x03, 150, 150);
        h.fail_read_at = k;
        CHECK(!finish(&h) && h.writes == 0);
    }
    hs_frame(&h, 0x03, 150, 149);   /* one byte short */
    CHECK(!finish(&h) && h.writes == 0);
    hs_frame(&h, 0x03, 150, 150);
    h.write_ret = -1;
    CHECK(!finish(&h) && h.writes == 1);
}

/* ---- Lost ---- */

static void test_lost(void)
{
    /* Lost once 130 s pass with no frame read, and not before. */
    CHECK(!ml_derp_idle_lost(1000, 1000));
    CHECK(!ml_derp_idle_lost(1000 + 129999, 1000));
    CHECK(ml_derp_idle_lost(1000 + 130000, 1000));
    CHECK(ml_derp_idle_lost(1000 + 500000, 1000));
    /* A frame read moves the time on. */
    CHECK(!ml_derp_idle_lost(1000 + 130000, 1000 + 60000));

    /* A frame read keeps the connection and moves its time on; none read
     * changes nothing; a read that fails loses it. */
    uint64_t last = 1000;
    CHECK(!ml_derp_read_lost(1, 5000, &last) && last == 5000);
    CHECK(!ml_derp_read_lost(0, 9000, &last) && last == 5000);
    CHECK(ml_derp_read_lost(-1, 9000, &last) && last == 5000);
    CHECK(ml_derp_read_lost(-0x7200, 9000, &last));
}

/* ---- The connection while it is up ---- */

typedef struct {
    int writes[16];   /* write_next's results in turn; after them 0 */
    int n_writes, w;
    int reads[16];    /* read_frame's results in turn; after them 0 */
    int n_reads, r;
    uint64_t now;
    uint64_t step;    /* the time moves on this much at each read */
    int lost;
} io_t;

static int io_write(void *ctx)
{
    io_t *t = ctx;
    return t->w < t->n_writes ? t->writes[t->w++] : 0;
}

static int io_read(void *ctx)
{
    io_t *t = ctx;
    t->now += t->step;
    return t->r < t->n_reads ? t->reads[t->r++] : 0;
}

static uint64_t io_now(void *ctx)
{
    return ((io_t *)ctx)->now;
}

static void io_lost(void *ctx)
{
    ((io_t *)ctx)->lost++;
}

static bool io_pass(io_t *t, uint64_t *last)
{
    const ml_derp_io_ops_t ops = { .ctx = t, .write_next = io_write, .read_frame = io_read,
                                   .now_ms = io_now, .lost = io_lost };
    return ml_derp_io_pass(&ops, last);
}

static void test_io(void)
{
    io_t t;
    uint64_t last;

    /* Kept: writes and frames, each frame moving the last read's time on. */
    memset(&t, 0, sizeof(t));
    t.now = 1000;
    t.step = 10;
    t.n_writes = 3; t.writes[0] = 1; t.writes[1] = 1; t.writes[2] = 1;
    t.n_reads = 2; t.reads[0] = 1; t.reads[1] = 1;
    last = 500;
    CHECK(io_pass(&t, &last) && t.lost == 0 && t.w == 3 && t.r == 2 && last == 1020);
    /* At most 8 writes and 4 frames a pass. */
    memset(&t, 0, sizeof(t));
    t.n_writes = 12; for (int i = 0; i < 12; i++) t.writes[i] = 1;
    t.n_reads = 6; for (int i = 0; i < 6; i++) t.reads[i] = 1;
    last = 0;
    CHECK(io_pass(&t, &last) && t.w == 8 && t.r == 4);

    /* A write that fails, the first or a later one: lost once, nothing read. */
    for (int k = 0; k < 3; k++) {
        memset(&t, 0, sizeof(t));
        t.n_writes = 3; t.writes[0] = 1; t.writes[1] = 1; t.writes[2] = 1;
        t.writes[k] = -1;
        t.n_reads = 1; t.reads[0] = 1;
        last = 0;
        CHECK(!io_pass(&t, &last) && t.lost == 1 && t.w == k + 1 && t.r == 0);
    }
    /* A read that fails (a read error, the transport closed, or a Pong written
     * in answer that failed: read_frame's -1), the first or after frames. */
    for (int k = 0; k < 3; k++) {
        memset(&t, 0, sizeof(t));
        t.now = 5000;
        t.n_reads = 3; t.reads[0] = 1; t.reads[1] = 1; t.reads[2] = 1;
        t.reads[k] = -1;
        last = 4000;
        CHECK(!io_pass(&t, &last) && t.lost == 1 && t.r == k + 1);
    }

    /* No frame read for 130 s: lost at the pass that finds it, not before. */
    memset(&t, 0, sizeof(t));
    last = 1000;
    t.now = 1000 + 129999;
    CHECK(io_pass(&t, &last) && t.lost == 0);
    t.now = 1000 + 130000;
    t.r = 0;
    CHECK(!io_pass(&t, &last) && t.lost == 1);
    /* A frame read at the last moment keeps it. */
    memset(&t, 0, sizeof(t));
    last = 1000;
    t.now = 1000 + 130000;
    t.n_reads = 1; t.reads[0] = 1;
    CHECK(io_pass(&t, &last) && t.lost == 0 && last == 1000 + 130000);
}

/* ---- The run's state ---- */

typedef struct {
    int calls;
    microlink_state_t last;
} cb_t;

static void on_change(void *ctx, microlink_state_t s)
{
    cb_t *c = ctx;
    c->calls++;
    c->last = s;
}

static void test_state(void)
{
    cb_t cb = {0};
    microlink_state_t st;
    int attempts;

    /* Before the long poll, nothing, whatever the DERP event. */
    static const microlink_state_t before[] = {ML_STATE_REGISTERING, ML_STATE_NEEDS_LOGIN,
                                               ML_STATE_AUTH_FAILED, ML_STATE_CONNECTING};
    for (size_t i = 0; i < sizeof(before) / sizeof(before[0]); i++) {
        for (int up = 0; up <= 1; up++) {
            st = before[i];
            attempts = 3;
            CHECK(!ml_long_poll_pass(false, up, &st, &attempts, on_change, &cb));
            CHECK(st == before[i] && attempts == 3 && cb.calls == 0);
        }
    }

    /* In the long poll: connected while the event is set, reconnecting while
     * clear, whatever the state was, NEEDS_LOGIN among them. */
    static const microlink_state_t from[] = {ML_STATE_REGISTERING, ML_STATE_NEEDS_LOGIN,
                                             ML_STATE_AUTH_FAILED, ML_STATE_RECONNECTING,
                                             ML_STATE_CONNECTED};
    for (size_t i = 0; i < sizeof(from) / sizeof(from[0]); i++) {
        st = from[i];
        attempts = 4;
        memset(&cb, 0, sizeof(cb));
        bool changed = ml_long_poll_pass(true, true, &st, &attempts, on_change, &cb);
        CHECK(st == ML_STATE_CONNECTED);
        CHECK(changed == (from[i] != ML_STATE_CONNECTED));
        CHECK(cb.calls == (changed ? 1 : 0));
        /* Zeroed at the entry into connected only. */
        CHECK(attempts == (changed ? 0 : 4));

        st = from[i];
        attempts = 4;
        memset(&cb, 0, sizeof(cb));
        changed = ml_long_poll_pass(true, false, &st, &attempts, on_change, &cb);
        CHECK(st == ML_STATE_RECONNECTING && attempts == 4);
        CHECK(changed == (from[i] != ML_STATE_RECONNECTING));
        CHECK(cb.calls == (changed ? 1 : 0) && (!changed || cb.last == ML_STATE_RECONNECTING));
    }

    /* Passes in order: the callback at each change and at no other pass;
     * attempts zeroed at each entry into connected. */
    static const bool ups[] = {false, false, true, true, true, false, true, true};
    static const int calls_after[] = {1, 1, 2, 2, 2, 3, 4, 4};
    st = ML_STATE_REGISTERING;
    attempts = 2;
    memset(&cb, 0, sizeof(cb));
    for (size_t i = 0; i < sizeof(ups) / sizeof(ups[0]); i++) {
        if (i == 5) attempts = 7;   /* the control connection's attempts meanwhile */
        ml_long_poll_pass(true, ups[i], &st, &attempts, on_change, &cb);
        CHECK(cb.calls == calls_after[i]);
        CHECK(st == (ups[i] ? ML_STATE_CONNECTED : ML_STATE_RECONNECTING));
        CHECK(cb.last == st);
    }
    CHECK(attempts == 0);
    /* No callback given: the state still follows. */
    st = ML_STATE_CONNECTED;
    CHECK(ml_long_poll_pass(true, false, &st, &attempts, NULL, NULL) &&
          st == ML_STATE_RECONNECTING);
}

int main(void)
{
    test_list();
    test_attempts();
    test_stop();
    test_empty_list();
    test_map_followed();
    test_lock();
    test_handshake();
    test_lost();
    test_io();
    test_state();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_derp_link: all passed\n");
    return 0;
}
