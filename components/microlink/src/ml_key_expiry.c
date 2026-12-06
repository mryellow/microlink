/* The node key's expiry from the run's network maps (ml_key_expiry.h). */
#include "ml_key_expiry.h"

#include <string.h>

/* n digits from *p into *v; false where any is not a digit. */
static bool digits(const char **p, int n, int *v) {
    int x = 0;
    for (int i = 0; i < n; i++) {
        char c = (*p)[i];
        if (c < '0' || c > '9') return false;
        x = x * 10 + (c - '0');
    }
    *p += n;
    *v = x;
    return true;
}

static bool leap(int y) {
    return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
}

/* Days from 1970-01-01 to y-m-d, proleptic Gregorian (H. Hinnant's
 * days_from_civil). */
static int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

bool ml_key_expiry_parse(const char *s, int64_t *out) {
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (s == NULL) return false;
    const char *p = s;
    int yr, mo, dy, hr, mn, sc;
    if (!digits(&p, 4, &yr) || *p++ != '-' || !digits(&p, 2, &mo) || *p++ != '-' ||
        !digits(&p, 2, &dy) || (*p != 'T' && *p != 't')) {
        return false;
    }
    p++;
    if (!digits(&p, 2, &hr) || *p++ != ':' || !digits(&p, 2, &mn) || *p++ != ':' ||
        !digits(&p, 2, &sc)) {
        return false;
    }
    if (*p == '.') {
        p++;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') p++;
    }
    int off = 0;
    if (*p == 'Z' || *p == 'z') {
        p++;
    } else if (*p == '+' || *p == '-') {
        int sign = *p++ == '-' ? -1 : 1, oh, om;
        if (!digits(&p, 2, &oh) || *p++ != ':' || !digits(&p, 2, &om) || oh > 23 || om > 59) {
            return false;
        }
        off = sign * (oh * 3600 + om * 60);
    } else {
        return false;
    }
    if (*p != 0 || mo < 1 || mo > 12 || dy < 1 ||
        dy > mdays[mo - 1] + (mo == 2 && leap(yr)) || hr > 23 || mn > 59 || sc > 59) {
        return false;
    }
    *out = days_from_civil(yr, mo, dy) * 86400 + hr * 3600 + mn * 60 + sc - off;
    return true;
}

void ml_key_expiry_clear(ml_key_expiry_t *e) {
    e->kind = MICROLINK_KEY_EXPIRY_UNKNOWN;
    e->at = 0;
}

bool ml_key_expiry_from_map(const cJSON *map, ml_key_expiry_t *e) {
    const cJSON *node = cJSON_GetObjectItemCaseSensitive(map, "Node");
    if (!cJSON_IsObject(node)) return false;
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(node, "KeyExpiry");
    int64_t at;
    if (k == NULL) {
        e->kind = MICROLINK_KEY_EXPIRY_NONE;  /* left out: the key does not expire */
        e->at = 0;
    } else if (cJSON_IsString(k) && ml_key_expiry_parse(k->valuestring, &at)) {
        e->kind = MICROLINK_KEY_EXPIRY_AT;
        e->at = at;
    } else {
        e->kind = MICROLINK_KEY_EXPIRY_UNKNOWN;
        e->at = 0;
    }
    return true;
}

void ml_key_expiry_run_start(const ml_key_expiry_store_t *s) {
    s->lock(s->ctx);
    ml_key_expiry_clear(s->e);
    s->unlock(s->ctx);
}

bool ml_key_expiry_take_map(const ml_key_expiry_store_t *s, const cJSON *map) {
    ml_key_expiry_t e;
    if (!ml_key_expiry_from_map(map, &e)) return false;
    s->lock(s->ctx);
    *s->e = e;
    s->unlock(s->ctx);
    return true;
}

microlink_key_expiry_t ml_key_expiry_get(const ml_key_expiry_store_t *s, int64_t *at) {
    s->lock(s->ctx);
    ml_key_expiry_t e = *s->e;
    s->unlock(s->ctx);
    if (at) *at = e.kind == MICROLINK_KEY_EXPIRY_AT ? e.at : 0;
    return e.kind;
}
