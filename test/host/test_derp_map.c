/*
 * Tests for a network map's DERP part (components/microlink/src/ml_derp_map_json.c):
 * map bodies, full or streamed, given as JSON as the control plane sends
 * them, committed to the DERP map under its lock.
 */
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "ml_derp_link.h"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static ml_derp_region_t *regions;
static ml_derp_node_t *nodes;
static uint16_t count;
static uint16_t home;
static int locks, unlocks, held;

static void lk(void *ctx) { (void)ctx; locks++; held = 1; }
static void ul(void *ctx) { (void)ctx; unlocks++; held = 0; }

static const ml_derp_map_t M = {
    .regions = &regions, .nodes = &nodes, .count = &count, .home = &home,
    .lock = { .ctx = NULL, .lock = lk, .unlock = ul },
};

#define DEFAULT_REGION 9

static void commit(const char *json)
{
    cJSON *j = cJSON_Parse(json);
    CHECK(j != NULL);
    ml_derp_map_commit_json(&M, j, DEFAULT_REGION);
    cJSON_Delete(j);
}

static void reset(void)
{
    ml_derp_map_clear(&M);
    locks = unlocks = held = 0;
}

static const char *pick(int i, int *len)
{
    static ml_derp_pick_t p;
    *len = ml_derp_choose(&M, i, &p);
    return *len > 0 ? p.hostname : NULL;
}

static const char *FULL =
    "{\"Node\":{\"HomeDERP\":2},"
    " \"DERPMap\":{\"Regions\":{"
    "  \"1\":{\"RegionID\":1,\"RegionCode\":\"nyc\",\"Nodes\":["
    "    {\"HostName\":\"n1a\"},{\"HostName\":\"n1b\"}]},"
    "  \"2\":{\"RegionID\":2,\"RegionCode\":\"sfo\",\"Nodes\":["
    "    {\"HostName\":\"s2a\",\"DERPPort\":8443},{\"HostName\":\"s2s\",\"STUNOnly\":true},"
    "    {\"HostName\":\"s2b\"}]},"
    "  \"3\":{\"RegionID\":3,\"Avoid\":true,\"Nodes\":[{\"HostName\":\"x3\"}]}}}}";

static void test_full(void)
{
    reset();
    commit(FULL);
    CHECK(count == 3 && home == 2);
    CHECK(locks == 1 && unlocks == 1 && !held);   /* one change, under the lock */
    int len;
    ml_derp_pick_t p;
    CHECK(ml_derp_choose(&M, 0, &p) == 2 && strcmp(p.hostname, "s2a") == 0 &&
          p.derp_port == 8443 && p.region_id == 2);
    CHECK(strcmp(pick(1, &len), "s2b") == 0);
    CHECK(regions[2].avoid && regions[1].nodes[1].stun_only);
}

static void test_home(void)
{
    /* HomeDERP; else the legacy DERP string's region; else the default. */
    reset();
    commit("{\"Node\":{\"HomeDERP\":7}}");
    CHECK(home == 7 && count == 0);
    commit("{\"Node\":{\"DERP\":\"127.3.3.40:4\"}}");
    CHECK(home == 4);
    commit("{\"Node\":{\"HomeDERP\":0,\"DERP\":\"127.3.3.40:5\"}}");
    CHECK(home == 5);
    commit("{\"Node\":{}}");
    CHECK(home == DEFAULT_REGION);
    commit("{\"Node\":{\"DERP\":\"127.3.3.40:0\"}}");
    CHECK(home == DEFAULT_REGION);
}

static void test_each_map(void)
{
    int len;
    /* A full map, then streamed maps each replacing what an earlier gave:
     * regions alone, the node alone, both, and neither. */
    reset();
    commit(FULL);
    commit("{\"DERPMap\":{\"Regions\":{\"2\":{\"RegionID\":2,\"Nodes\":["
           "{\"HostName\":\"t2a\"}]}}}}");
    CHECK(count == 1 && home == 2 && strcmp(pick(0, &len), "t2a") == 0 && len == 1);
    commit("{\"Node\":{\"HomeDERP\":1}}");
    CHECK(home == 1 && count == 1);
    /* Home region 1 is not in the regions: every region's nodes. */
    CHECK(strcmp(pick(0, &len), "t2a") == 0);
    locks = 0;
    commit("{\"PeersChanged\":[]}");
    CHECK(locks == 0 && home == 1 && count == 1);       /* neither: no change */
    commit("{\"DERPMap\":{}}");
    CHECK(locks == 0 && count == 1);                     /* a DERPMap with no Regions */
    commit(FULL);
    CHECK(count == 3 && home == 2 && strcmp(pick(0, &len), "s2a") == 0);
    /* An empty region list replaces it: no node. */
    commit("{\"DERPMap\":{\"Regions\":{}}}");
    CHECK(count == 0 && pick(0, &len) == NULL && len == 0);
}

static void test_many(void)
{
    /* Every region and node a map gives is kept: a home region that is the
     * 33rd, behind 32 marked to avoid, with 17 nodes, reaches its 17th. */
    reset();
    static char json[16384];
    int n = snprintf(json, sizeof(json), "{\"Node\":{\"HomeDERP\":33},\"DERPMap\":{\"Regions\":{");
    for (int r = 1; r <= 33; r++) {
        n += snprintf(json + n, sizeof(json) - (size_t)n,
                      "%s\"%d\":{\"RegionID\":%d,%s\"Nodes\":[", r > 1 ? "," : "", r, r,
                      r < 33 ? "\"Avoid\":true," : "");
        int k = r < 33 ? 1 : 17;
        for (int i = 0; i < k; i++) {
            n += snprintf(json + n, sizeof(json) - (size_t)n, "%s{\"HostName\":\"r%d-%d\"}",
                          i ? "," : "", r, i);
        }
        n += snprintf(json + n, sizeof(json) - (size_t)n, "]}");
    }
    snprintf(json + n, sizeof(json) - (size_t)n, "}}}");
    commit(json);
    int len;
    CHECK(count == 33 && home == 33 && regions[32].node_count == 17);
    CHECK(strcmp(pick(0, &len), "r33-0") == 0 && len == 17);
    CHECK(strcmp(pick(16, &len), "r33-16") == 0);
    CHECK(strcmp(pick(17, &len), "r33-0") == 0);   /* after the last, the first */
    /* A later map replaces it, the old storage freed (the sanitizer's leak
     * check at exit sees any that is not). */
    commit(FULL);
    CHECK(count == 3 && strcmp(pick(0, &len), "s2a") == 0);
}

int main(void)
{
    test_full();
    test_home();
    test_each_map();
    test_many();
    reset();   /* the map's storage freed */
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_derp_map: all passed\n");
    return 0;
}
