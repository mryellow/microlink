/**
 * @file ml_derp_map_json.c
 * @brief A network map's DERP part: its regions and the home region its own
 *        node names, committed together under the DERP map's lock
 *        (ml_derp_link.h). Apart from ml_derp_link.c since it needs cJSON.
 */
#include "ml_derp_link.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"

static const char *TAG = "ml_derp_map";

/* Fills regions and nodes, allocated to the counts below, from a DERPMap's
 * Regions, in the map's order. */
static void count_regions(const cJSON *regions, uint16_t *n_regions, size_t *n_nodes) {
    *n_regions = 0;
    *n_nodes = 0;
    const cJSON *region_obj;
    cJSON_ArrayForEach(region_obj, regions) {
        (*n_regions)++;
        const cJSON *nodes = cJSON_GetObjectItem(region_obj, "Nodes");
        const cJSON *node_obj;
        cJSON_ArrayForEach(node_obj, nodes) {
            (*n_nodes)++;
        }
    }
}

static void fill_regions(const cJSON *regions, ml_derp_region_t *rs, ml_derp_node_t *ns) {
    uint16_t ri = 0;
    size_t ni = 0;
    const cJSON *region_obj;
    cJSON_ArrayForEach(region_obj, regions) {
        ml_derp_region_t *r = &rs[ri++];
        memset(r, 0, sizeof(*r));
        r->nodes = &ns[ni];

        const cJSON *rid = cJSON_GetObjectItem(region_obj, "RegionID");
        if (rid) r->region_id = (uint16_t)rid->valuedouble;

        const cJSON *rcode = cJSON_GetObjectItem(region_obj, "RegionCode");
        if (rcode && rcode->valuestring) {
            strncpy(r->code, rcode->valuestring, sizeof(r->code) - 1);
        }

        const cJSON *avoid = cJSON_GetObjectItem(region_obj, "Avoid");
        if (avoid && cJSON_IsTrue(avoid)) r->avoid = true;

        const cJSON *nodes = cJSON_GetObjectItem(region_obj, "Nodes");
        const cJSON *node_obj;
        cJSON_ArrayForEach(node_obj, nodes) {
            ml_derp_node_t *n = &ns[ni++];
            memset(n, 0, sizeof(*n));
            r->node_count++;

            const cJSON *hn = cJSON_GetObjectItem(node_obj, "HostName");
            if (hn && hn->valuestring) {
                strncpy(n->hostname, hn->valuestring, sizeof(n->hostname) - 1);
            }
            const cJSON *ip4 = cJSON_GetObjectItem(node_obj, "IPv4");
            if (ip4 && ip4->valuestring) {
                strncpy(n->ipv4, ip4->valuestring, sizeof(n->ipv4) - 1);
            }
            const cJSON *ip6 = cJSON_GetObjectItem(node_obj, "IPv6");
            if (ip6 && ip6->valuestring) {
                strncpy(n->ipv6, ip6->valuestring, sizeof(n->ipv6) - 1);
            }
            const cJSON *sp = cJSON_GetObjectItem(node_obj, "STUNPort");
            if (sp) n->stun_port = (uint16_t)sp->valuedouble;
            const cJSON *dp = cJSON_GetObjectItem(node_obj, "DERPPort");
            if (dp) n->derp_port = (uint16_t)dp->valuedouble;
            const cJSON *so = cJSON_GetObjectItem(node_obj, "STUNOnly");
            if (so && cJSON_IsTrue(so)) n->stun_only = true;
        }

        ESP_LOGI(TAG, "  DERP region %d (%s): %d nodes%s",
                 r->region_id, r->code, r->node_count, r->avoid ? " [avoid]" : "");
        for (int k = 0; k < r->node_count; k++) {
            ESP_LOGI(TAG, "    node: %s (v4=%s v6=%s stun=%d derp=%d%s)",
                     r->nodes[k].hostname,
                     r->nodes[k].ipv4[0] ? r->nodes[k].ipv4 : "-",
                     r->nodes[k].ipv6[0] ? r->nodes[k].ipv6 : "-",
                     r->nodes[k].stun_port ? r->nodes[k].stun_port : 3478,
                     r->nodes[k].derp_port ? r->nodes[k].derp_port : 443,
                     r->nodes[k].stun_only ? " stun-only" : "");
        }
    }
    ESP_LOGI(TAG, "DERPMap: parsed %d regions", ri);
}

uint16_t ml_derp_home_of(const cJSON *node, uint16_t default_region) {
    const cJSON *home_derp = cJSON_GetObjectItem(node, "HomeDERP");
    if (home_derp && cJSON_IsNumber(home_derp) && home_derp->valueint > 0) {
        ESP_LOGI(TAG, "Home DERP region: %d (from server, HomeDERP)", home_derp->valueint);
        return (uint16_t)home_derp->valueint;
    }
    const cJSON *self_derp = cJSON_GetObjectItem(node, "DERP");
    if (self_derp && self_derp->valuestring) {
        ESP_LOGI(TAG, "Self-Node DERP: %s", self_derp->valuestring);
        const char *colon = strrchr(self_derp->valuestring, ':');
        if (colon) {
            int region = atoi(colon + 1);
            if (region > 0) {
                ESP_LOGI(TAG, "Home DERP region: %d (from server, legacy DERP)", region);
                return (uint16_t)region;
            }
        }
    }
    ESP_LOGI(TAG, "Home DERP region: %d (default)", default_region);
    return default_region;
}

typedef struct {
    const ml_derp_map_t *m;
    bool has_regions;
    ml_derp_region_t *regions;  /* the new list, and the old after apply */
    ml_derp_node_t *nodes;
    uint16_t count;
    bool has_home;
    uint16_t home;
} change_t;

/* Under the lock: the new regions in, the old handed back to be freed. */
static void apply(void *ctx) {
    change_t *c = (change_t *)ctx;
    if (c->has_regions) {
        ml_derp_region_t *old_r = *c->m->regions;
        ml_derp_node_t *old_n = *c->m->nodes;
        *c->m->regions = c->regions;
        *c->m->nodes = c->nodes;
        *c->m->count = c->count;
        c->regions = old_r;
        c->nodes = old_n;
    }
    if (c->has_home) *c->m->home = c->home;
}

void ml_derp_map_commit_json(const ml_derp_map_t *m, const cJSON *map, uint16_t default_region) {
    change_t c = { .m = m };
    const cJSON *derp_map = cJSON_GetObjectItem(map, "DERPMap");
    const cJSON *regions = derp_map ? cJSON_GetObjectItem(derp_map, "Regions") : NULL;
    if (regions) {
        size_t n_nodes;
        count_regions(regions, &c.count, &n_nodes);
        c.regions = calloc(c.count ? c.count : 1, sizeof(*c.regions));
        c.nodes = calloc(n_nodes ? n_nodes : 1, sizeof(*c.nodes));
        if (!c.regions || !c.nodes) {
            ESP_LOGE(TAG, "DERPMap: no memory for %u regions and %u nodes; map not taken",
                     (unsigned)c.count, (unsigned)n_nodes);
            free(c.regions);
            free(c.nodes);
            return;   /* neither the regions nor the home region change */
        }
        fill_regions(regions, c.regions, c.nodes);
        c.has_regions = true;
    }
    const cJSON *node = cJSON_GetObjectItem(map, "Node");
    if (node) {
        c.has_home = true;
        c.home = ml_derp_home_of(node, default_region);
    }
    if (!c.has_regions && !c.has_home) return;
    ml_derp_map_change(m, apply, &c);
    if (c.has_regions) {
        free(c.regions);   /* the old list: no lock holder keeps a pointer into it */
        free(c.nodes);
    }
}
