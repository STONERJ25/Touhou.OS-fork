/*
 * Web storage (the WHATWG HTML standard, 12.2 "Web storage"): a localStorage area per origin, kept on disk, and a sessionStorage
 * area per origin, kept while the browser runs (it has one window and no tabs: one top-level browsing session). The page's
 * Storage objects (dom_prelude.h) reach the areas through natives (domapi.c); this file keeps them.
 *
 * Items are UTF-16 code units, as JavaScript strings are. (The natives in domapi.c hand strings over through UTF-8, the one form
 * libjs copies every string into, so a lone surrogate arrives here as U+FFFD; the file format keeps one should that change.)
 * The quota counts what the items take as UTF-16: keys and values, two bytes per unit, 5 MiB per origin
 * (BR_STORAGE_QUOTA, $BROWSER_STORAGE_QUOTA), and all the stores the browser holds together ten times that (BR_STORAGE_ORIGINS:
 * every port and subdomain is an origin of its own); a setItem past either fails with QuotaExceededError and changes nothing.
 *
 * On disk: one file per origin in ~/.config/kyouko/storage ($BROWSER_STORAGE_DIR for tests), named by the origin with every
 * byte outside [a-z0-9.-] written as %XX ("https%3A%2F%2Fexample.org.json"), holding one JSON object of strings
 * ({"counter":"3"}) with every code unit outside printable ASCII as \uXXXX. JSON because a person can read and repair it with any
 * editor, because it can hold any JavaScript string (a lone surrogate as a \uD800 escape), and because it needs no format of our own; one file per origin
 * so that one site's store cannot damage another's and forgetting a site is deleting its file. A store is written whole to a
 * new file that is then renamed over the old one: a crash leaves the old store or the new one, never half of one. It is
 * written after every entry into JavaScript that changed it (brs_leave), so a browser that is killed loses nothing that a
 * finished script stored.
 */
#include "core.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct BrItem { uint16_t *k, *v; size_t kl, vl; } BrItem;

struct BrStore {
    struct BrStore *next;
    char origin[300];
    bool local, dirty, loaded;
    BrItem *items;
    size_t n, cap;
    int *slots;                      /* open addressing: indexes into items, -1 empty */
    size_t nslots;
    size_t bytes;                    /* what the items take (UTF-16 bytes) */
};

size_t brst_quota(void) {
    const char *q = getenv("BROWSER_STORAGE_QUOTA");
    return q && atol(q) > 0 ? (size_t)atol(q) : BR_STORAGE_QUOTA;
}

/* ---------------------------------------------------------------- the index */

static uint32_t hash16(const uint16_t *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= s[i]; h *= 16777619u; }
    return h;
}

static bool same(const BrItem *it, const uint16_t *k, size_t kl) { return it->kl == kl && (kl == 0 || memcmp(it->k, k, kl * 2) == 0); }

static bool reindex(BrStore *s, size_t want) {
    size_t ns = 16;
    while (ns < want * 2) ns *= 2;
    int *sl = malloc(ns * sizeof *sl);
    if (!sl) return false;
    for (size_t i = 0; i < ns; i++) sl[i] = -1;
    for (size_t i = 0; i < s->n; i++) {
        size_t j = hash16(s->items[i].k, s->items[i].kl) & (ns - 1);
        while (sl[j] >= 0) j = (j + 1) & (ns - 1);
        sl[j] = (int)i;
    }
    free(s->slots);
    s->slots = sl;
    s->nslots = ns;
    return true;
}

static long find(const BrStore *s, const uint16_t *k, size_t kl) {
    if (!s->nslots) return -1;
    size_t j = hash16(k, kl) & (s->nslots - 1);
    while (s->slots[j] >= 0) {
        if (same(&s->items[s->slots[j]], k, kl)) return s->slots[j];
        j = (j + 1) & (s->nslots - 1);
    }
    return -1;
}

static void free_items(BrStore *s) {
    for (size_t i = 0; i < s->n; i++) { free(s->items[i].k); free(s->items[i].v); }
    free(s->items);
    free(s->slots);
    s->items = NULL;
    s->slots = NULL;
    s->n = s->cap = s->nslots = 0;
    s->bytes = 0;
}

static uint16_t *dup16(const uint16_t *p, size_t n) {
    uint16_t *d = malloc(n ? n * 2 : 1);
    if (d && n) memcpy(d, p, n * 2);
    return d;
}

/* adds or replaces without the quota check (loading) or with it (a page); 0 or -1 (quota, or out of memory: -2) */
static int put(BrStore *s, const uint16_t *k, size_t kl, const uint16_t *v, size_t vl, bool check) {
    long at = find(s, k, kl);
    size_t old = at >= 0 ? (s->items[at].kl + s->items[at].vl) * 2 : 0;
    size_t now = s->bytes - old + (kl + vl) * 2;
    if (check && now > brst_quota()) return -1;
    uint16_t *nv = dup16(v, vl);
    if (!nv) return -2;
    if (at >= 0) {
        free(s->items[at].v);
        s->items[at].v = nv;
        s->items[at].vl = vl;
    } else {
        uint16_t *nk = dup16(k, kl);
        if (!nk) { free(nv); return -2; }
        if (s->n == s->cap) {
            size_t nc = s->cap ? s->cap * 2 : 16;
            BrItem *ni = realloc(s->items, nc * sizeof *ni);
            if (!ni) { free(nk); free(nv); return -2; }
            s->items = ni;
            s->cap = nc;
        }
        s->items[s->n].k = nk;
        s->items[s->n].kl = kl;
        s->items[s->n].v = nv;
        s->items[s->n].vl = vl;
        s->n++;
        if (s->n * 2 > s->nslots) { if (!reindex(s, s->n)) return -2; }
        else {
            size_t j = hash16(k, kl) & (s->nslots - 1);
            while (s->slots[j] >= 0) j = (j + 1) & (s->nslots - 1);
            s->slots[j] = (int)(s->n - 1);
        }
    }
    s->bytes = now;
    return 0;
}

/* ---------------------------------------------------------------- the file */

static bool store_dir(char *out, size_t cap) {
    const char *d = getenv("BROWSER_STORAGE_DIR");
    if (d && *d) { snprintf(out, cap, "%s", d); return true; }
    const char *home = getenv("HOME");
    if (!home || !*home) return false;
    snprintf(out, cap, "%s/.config/kyouko/storage", home);
    return true;
}

static void make_dirs(const char *path) {
    char p[1024];
    snprintf(p, sizeof p, "%s", path);
    for (char *q = p + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(p, 0700); *q = '/'; }
    mkdir(p, 0700);
}

static bool file_of(const BrStore *s, char *out, size_t cap) {
    char dir[700];
    if (!store_dir(dir, sizeof dir)) return false;
    char name[1000];
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)s->origin; *p && o + 4 < sizeof name; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '.' || *p == '-') name[o++] = (char)*p;
        else o += (size_t)snprintf(name + o, sizeof name - o, "%%%02X", *p);
    }
    name[o] = 0;
    snprintf(out, cap, "%s/%s.json", dir, name);
    return true;
}

/* the minimal JSON this file holds: an object whose values are strings */
static void skip_ws(const char **p, const char *e) { while (*p < e && (**p == ' ' || **p == '\n' || **p == '\r' || **p == '\t')) (*p)++; }

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static uint16_t *json_string(const char **p, const char *e, size_t *len) {
    if (*p >= e || **p != '"') return NULL;
    (*p)++;
    size_t cap = 16, n = 0;
    uint16_t *b = malloc(cap * 2);
    while (b && *p < e && **p != '"') {
        uint32_t c = (unsigned char)*(*p)++;
        if (c == '\\') {
            if (*p >= e) { free(b); return NULL; }
            char x = *(*p)++;
            if (x == 'u') {
                if (e - *p < 4) { free(b); return NULL; }
                int v = 0;
                for (int i = 0; i < 4; i++) { int h = hexv((*p)[i]); if (h < 0) { free(b); return NULL; } v = v * 16 + h; }
                *p += 4;
                c = (uint32_t)v;
            } else c = x == 'n' ? '\n' : x == 't' ? '\t' : x == 'r' ? '\r' : x == 'b' ? '\b' : x == 'f' ? '\f' : (unsigned char)x;
        } else if (c >= 0x80) {                                      /* UTF-8 that a person typed into the file */
            int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
            c &= extra == 3 ? 0x07 : extra == 2 ? 0x0F : 0x1F;
            for (int i = 0; i < extra && *p < e; i++) c = c << 6 | ((unsigned char)*(*p)++ & 0x3F);
        }
        if (n + 2 > cap) { cap *= 2; uint16_t *nb = realloc(b, cap * 2); if (!nb) { free(b); return NULL; } b = nb; }
        if (c >= 0x10000) { c -= 0x10000; b[n++] = (uint16_t)(0xD800 | (c >> 10)); b[n++] = (uint16_t)(0xDC00 | (c & 0x3FF)); }
        else b[n++] = (uint16_t)c;
    }
    if (!b || *p >= e) { free(b); return NULL; }
    (*p)++;
    *len = n;
    return b;
}

static void load(BrCore *c, BrStore *s) {
    s->loaded = true;
    char path[1200];
    if (!file_of(s, path, sizeof path)) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    char *text = size > 0 && (size_t)size < brst_quota() * 4 + 4096 ? malloc((size_t)size) : NULL;
    size_t got = text ? fread(text, 1, (size_t)size, f) : 0;
    fclose(f);
    if (!text) return;
    const char *p = text, *e = text + got;
    bool ok = false;
    skip_ws(&p, e);
    if (p < e && *p == '{') {
        p++;
        skip_ws(&p, e);
        ok = p < e && *p == '}';
        while (!ok && p < e) {
            size_t kl, vl;
            uint16_t *k = json_string(&p, e, &kl);
            skip_ws(&p, e);
            if (!k || p >= e || *p != ':') { free(k); break; }
            p++;
            skip_ws(&p, e);
            uint16_t *v = json_string(&p, e, &vl);
            if (!v) { free(k); break; }
            put(s, k, kl, v, vl, false);
            free(k);
            free(v);
            skip_ws(&p, e);
            if (p < e && *p == ',') { p++; skip_ws(&p, e); continue; }
            ok = p < e && *p == '}';
            break;
        }
    }
    free(text);
    if (!ok) {
        char line[1400];
        snprintf(line, sizeof line, "localStorage of %s: %s is not the JSON object it should be; the page starts with what could be read", s->origin, path);
        core_log(c, 1, line);
    }
}

static bool save(BrStore *s) {
    char path[1200], tmp[1300], dir[700];
    if (!file_of(s, path, sizeof path) || !store_dir(dir, sizeof dir)) return false;
    if (s->n == 0) { unlink(path); return true; }                     /* an empty store is no file */
    make_dirs(dir);
    snprintf(tmp, sizeof tmp, "%s.%ld.new", path, (long)getpid());    /* (two browsers at once write files of their own: review F21) */
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    fputc('{', f);
    for (size_t i = 0; i < s->n; i++) {
        for (int part = 0; part < 2; part++) {
            const uint16_t *u = part ? s->items[i].v : s->items[i].k;
            size_t l = part ? s->items[i].vl : s->items[i].kl;
            fputs(part ? ":\"" : (i ? ",\n\"" : "\""), f);
            for (size_t q = 0; q < l; q++) {
                uint16_t ch = u[q];
                if (ch == '"' || ch == '\\') { fputc('\\', f); fputc(ch, f); }
                else if (ch >= 0x20 && ch < 0x7F) fputc(ch, f);
                else fprintf(f, "\\u%04X", ch);
            }
            fputc('"', f);
        }
    }
    fputs("}\n", f);
    bool ok = fflush(f) == 0 && !ferror(f);
    if (fclose(f) != 0) ok = false;
    if (!ok || rename(tmp, path) != 0) { unlink(tmp); return false; }
    return true;
}

/* ---------------------------------------------------------------- the API */

BrStore *brst_get(BrCore *c, const char *origin, bool local) {
    for (BrStore *s = c->stores; s; s = s->next)
        if (s->local == local && !strcmp(s->origin, origin)) return s;
    BrStore *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    snprintf(s->origin, sizeof s->origin, "%s", origin);
    s->local = local;
    s->next = c->stores;
    c->stores = s;
    if (local) load(c, s);
    return s;
}

size_t brst_length(const BrStore *s) { return s->n; }

bool brst_key(const BrStore *s, size_t i, const uint16_t **k, size_t *kl) {
    if (i >= s->n) return false;
    *k = s->items[i].k;
    *kl = s->items[i].kl;
    return true;
}

bool brst_item(const BrStore *s, const uint16_t *k, size_t kl, const uint16_t **v, size_t *vl) {
    long at = find(s, k, kl);
    if (at < 0) return false;
    *v = s->items[at].v;
    *vl = s->items[at].vl;
    return true;
}

int brst_set(BrCore *c, BrStore *s, const uint16_t *k, size_t kl, const uint16_t *v, size_t vl) {
    long at = find(s, k, kl);
    if (at >= 0 && s->items[at].vl == vl && (vl == 0 || !memcmp(s->items[at].v, v, vl * 2))) return 0;   /* the same value: nothing changes */
    size_t old = at >= 0 ? (s->items[at].kl + s->items[at].vl) * 2 : 0, all = 0;
    for (BrStore *t = c->stores; t; t = t->next) all += t->bytes;      /* review F21: every port and subdomain is an origin of its own, so
                                                                          * the stores together have a quota too, ten origins' worth */
    if (all - old + (kl + vl) * 2 > brst_quota() * BR_STORAGE_ORIGINS) return -1;
    int rc = put(s, k, kl, v, vl, true);
    if (rc == 0 && s->local) { s->dirty = true; c->stores_dirty = true; }
    return rc;
}

void brst_remove(BrCore *c, BrStore *s, const uint16_t *k, size_t kl) {
    long at = find(s, k, kl);
    if (at < 0) return;
    s->bytes -= (s->items[at].kl + s->items[at].vl) * 2;
    free(s->items[at].k);
    free(s->items[at].v);
    s->items[at] = s->items[--s->n];
    reindex(s, s->n);
    if (s->local) { s->dirty = true; c->stores_dirty = true; }
}

void brst_clear(BrCore *c, BrStore *s) {
    if (!s->n) return;
    free_items(s);
    if (s->local) { s->dirty = true; c->stores_dirty = true; }
}

void brst_flush(BrCore *c) {
    if (!c->stores_dirty) return;
    c->stores_dirty = false;
    for (BrStore *s = c->stores; s; s = s->next) {
        if (!s->dirty) continue;
        s->dirty = false;
        if (!save(s)) {
            char line[400];
            snprintf(line, sizeof line, "localStorage of %s could not be written (%s): it stays in memory until the browser ends", s->origin, strerror(errno));
            core_log(c, 2, line);
        }
    }
}

void brst_free_all(BrCore *c) {
    brst_flush(c);
    while (c->stores) {
        BrStore *s = c->stores;
        c->stores = s->next;
        free_items(s);
        free(s);
    }
}
