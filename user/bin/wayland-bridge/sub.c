/* Subsurfaces (wl_subcompositor, wl_subsurface): composited by the bridge into the window of the tree's root.
 *
 * Buffers are released at once (xdg.c), so a surface that is part of a tree keeps its last pixels itself (`store`, premultiplied ARGB). The window is
 * then drawn from the stores, bottom first: the root opaque, every other surface blended over it at its position (nearest neighbour from its own
 * buffer scale to the window's). A synchronized subsurface's commit is cached and shown when its parent commits; a desynchronized one is shown at
 * once. Positions take effect at the parent's commit, as wayland.xml says; the stacking order (place_above, place_below) at once, a simplification.
 * The pointer goes to the topmost surface under it whose input region (its bounding box: region.c keeps no more) holds the point. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bridge.h"

enum { SUBCOMP_BAD_SURFACE = 0, SUBCOMP_BAD_PARENT = 1 };
enum { SUB_BAD_SURFACE = 0 };

void sub_store(Surface *s, Buffer *b) {
    if (!b) return;
    size_t n = (size_t)b->w * (size_t)b->h;
    if (s->store_w * s->store_h != (int)n || !s->store) {
        uint32_t *p = realloc(s->store, n * 4);
        if (!p) return;
        s->store = p;
    }
    s->store_w = b->w;
    s->store_h = b->h;
    for (int y = 0; y < b->h; y++) buffer_read_row(b, y, 0, b->w, s->store + (size_t)y * b->w);
}

Surface *sub_root(Surface *s) {
    for (int depth = 0; s && s->sub && s->sub->parent && depth < 64; depth++) s = s->sub->parent;
    return s;
}

static bool effectively_sync(Surface *s) {                      /* a subsurface is synchronized when it or any parent is */
    for (int depth = 0; s && s->sub && depth < 64; depth++) {
        if (s->sub->sync) return true;
        s = s->sub->parent;
    }
    return false;
}

static void recompose_root(Surface *s) {
    Surface *root = sub_root(s);
    if (root && root->xs) xdg_show_composite(root->xs);
}

bool sub_commit(Surface *s, Buffer *b) {
    Sub *sb = s->sub;
    if (!sb) return false;
    if (effectively_sync(s)) {                                   /* shown when the parent commits */
        if (b) {
            size_t n = (size_t)b->w * (size_t)b->h;
            uint32_t *p = realloc(sb->cache, n * 4);
            if (!p) return true;
            sb->cache = p;
            for (int y = 0; y < b->h; y++) buffer_read_row(b, y, 0, b->w, p + (size_t)y * b->w);
            sb->cache_w = b->w;
            sb->cache_h = b->h;
            sb->cache_scale = s->scale;
            sb->cached = true;
        }
        return true;
    }
    if (b) sub_store(s, b);
    recompose_root(s);
    return true;
}

void sub_parent_committed(Surface *p) {
    for (int i = 0; i < p->nstack; i++) {
        Surface *k = p->stack[i];
        if (k == p || !k->sub) continue;
        k->sub->x = k->sub->px;
        k->sub->y = k->sub->py;
        if (k->sub->cached) {                                    /* its cached pixels become its own */
            free(k->store);
            k->store = k->sub->cache;
            k->store_w = k->sub->cache_w;
            k->store_h = k->sub->cache_h;
            k->sub->cache = NULL;
            k->sub->cached = false;
        }
        if (k->nstack > 1) sub_parent_committed(k);
    }
}

static int stack_index(Surface *p, Surface *k) {
    for (int i = 0; i < p->nstack; i++) if (p->stack[i] == k) return i;
    return -1;
}

static bool stack_insert(Surface *p, Surface *k, int at) {
    if (p->nstack == 0) {                                        /* the parent itself is part of the order */
        p->stack = malloc(8 * sizeof *p->stack);
        if (!p->stack) return false;
        p->stack[0] = p;
        p->nstack = 1;
        if (at > 0) at = 1;
    }
    Surface **n = realloc(p->stack, (size_t)(p->nstack + 1) * sizeof *n);
    if (!n) return false;
    p->stack = n;
    if (at < 0 || at > p->nstack) at = p->nstack;
    memmove(p->stack + at + 1, p->stack + at, (size_t)(p->nstack - at) * sizeof *n);
    p->stack[at] = k;
    p->nstack++;
    return true;
}

static void stack_remove(Surface *p, Surface *k) {
    int i = stack_index(p, k);
    if (i < 0) return;
    memmove(p->stack + i, p->stack + i + 1, (size_t)(p->nstack - i - 1) * sizeof *p->stack);
    p->nstack--;
    if (p->nstack == 1) { free(p->stack); p->stack = NULL; p->nstack = 0; }
}

void sub_surface_gone(Surface *s) {
    if (s->sub) {
        if (s->sub->obj) s->sub->obj->data = NULL;
        Surface *p = s->sub->parent;
        if (p) { stack_remove(p, s); recompose_root(p); }
        free(s->sub->cache);
        free(s->sub);
        s->sub = NULL;
    }
    for (int i = 0; i < s->nstack; i++)                          /* its own children lose their parent: not shown until a new one */
        if (s->stack[i] != s && s->stack[i]->sub) s->stack[i]->sub->parent = NULL;
    free(s->stack);
    s->stack = NULL;
    s->nstack = 0;
}

/* ---------------------------------------------------------------- composition */

static void draw_tree(Surface *s, int ox, int oy, uint32_t *dst, int dw, int dh, int dstride, int ws, Rect g, bool root) {
    int n = s->nstack ? s->nstack : 1;
    for (int i = 0; i < n; i++) {
        Surface *k = s->nstack ? s->stack[i] : s;
        if (k != s) {
            if (k->sub) draw_tree(k, ox + k->sub->x, oy + k->sub->y, dst, dw, dh, dstride, ws, g, false);
            continue;
        }
        if (!k->store || !k->has_buffer) continue;
        int sc = k->scale > 0 ? k->scale : 1;
        int x0 = (ox - g.x) * ws, y0 = (oy - g.y) * ws;          /* the surface's top-left corner in window pixels */
        int w = k->store_w * ws / sc, h = k->store_h * ws / sc;
        int ax = x0 < 0 ? 0 : x0, ay = y0 < 0 ? 0 : y0, bx = x0 + w > dw ? dw : x0 + w, by = y0 + h > dh ? dh : y0 + h;
        for (int y = ay; y < by; y++) {
            const uint32_t *srow = k->store + (size_t)((y - y0) * sc / ws) * (size_t)k->store_w;
            uint32_t *drow = dst + (size_t)y * (size_t)dstride;
            for (int x = ax; x < bx; x++) {
                uint32_t p = srow[(x - x0) * sc / ws];
                if (root) { drow[x] = p & 0xFFFFFF; continue; }  /* the root is opaque: Fairies has no alpha */
                uint32_t a = p >> 24;
                if (a == 255) { drow[x] = p & 0xFFFFFF; continue; }
                if (!a) continue;
                uint32_t d = drow[x], kk = 255 - a;
                uint32_t r = ((p >> 16) & 255) + ((d >> 16) & 255) * kk / 255, gg = ((p >> 8) & 255) + ((d >> 8) & 255) * kk / 255,
                         bl = (p & 255) + (d & 255) * kk / 255;
                drow[x] = (r > 255 ? 255 : r) << 16 | (gg > 255 ? 255 : gg) << 8 | (bl > 255 ? 255 : bl);
            }
        }
        root = false;
    }
}

void sub_compose(Surface *root, uint32_t *dst, int dw, int dh, int dstride, int ws, Rect g) {
    draw_tree(root, 0, 0, dst, dw, dh, dstride, ws, g, true);
}

static bool hit_tree(Surface *s, int ox, int oy, int x, int y, Surface **out, int *sx, int *sy) {
    int n = s->nstack ? s->nstack : 1;
    for (int i = n - 1; i >= 0; i--) {                           /* topmost first */
        Surface *k = s->nstack ? s->stack[i] : s;
        if (k != s) {
            if (k->sub && hit_tree(k, ox + k->sub->x, oy + k->sub->y, x, y, out, sx, sy)) return true;
            continue;
        }
        if (!k->has_buffer) continue;
        int sc = k->scale > 0 ? k->scale : 1;
        int lx = x - ox, ly = y - oy;
        if (lx < 0 || ly < 0 || lx >= k->buf_w / sc || ly >= k->buf_h / sc) continue;
        if (k->input_set && (lx < k->input.x || ly < k->input.y || lx >= k->input.x + k->input.w || ly >= k->input.y + k->input.h)) continue;
        *out = k;
        *sx = lx;
        *sy = ly;
        return true;
    }
    return false;
}

bool sub_hit(Surface *root, int x, int y, Surface **out, int *sx, int *sy) {
    *out = root;
    *sx = x;
    *sy = y;
    return hit_tree(root, 0, 0, x, y, out, sx, sy);
}

/* ---------------------------------------------------------------- the objects */

static void subsurface_destroy(Client *c, Obj *o) {
    (void)c;
    Surface *s = o->data;
    if (!s || !s->sub) return;
    Surface *p = s->sub->parent;
    if (p) { stack_remove(p, s); recompose_root(p); }
    free(s->sub->cache);
    free(s->sub);
    s->sub = NULL;
}

static void subsurface_handle(Client *c, Obj *o, int op, Arg *a) {
    Surface *s = o->data;
    Sub *sb = s ? s->sub : NULL;
    if (op == 0) { obj_destroy(c, o); return; }
    if (!sb) return;                                             /* its surface is gone: the requests do nothing */
    switch (op) {
    case 1: sb->px = a[0].i; sb->py = a[1].i; break;
    case 2: case 3: {                                            /* place_above / place_below(sibling) */
        Surface *ref = surface_from(c, a[0].u);
        if (!ref) return;
        Surface *p = sb->parent;
        if (!p || ref == s || stack_index(p, ref) < 0) { post_error(c, o->id, SUB_BAD_SURFACE, "wl_surface@%u is neither the parent nor a sibling", a[0].u); return; }
        stack_remove(p, s);
        int at = stack_index(p, ref);
        if (at < 0) at = p->nstack;                              /* (the stack collapsed to the parent alone) */
        stack_insert(p, s, op == 2 ? at + 1 : at);
        recompose_root(p);
        break;
    }
    case 4: sb->sync = true; break;
    case 5:
        sb->sync = false;
        if (sb->cached && !effectively_sync(s)) {                /* cached pixels apply when it leaves the synchronized mode */
            free(s->store);
            s->store = sb->cache;
            s->store_w = sb->cache_w;
            s->store_h = sb->cache_h;
            sb->cache = NULL;
            sb->cached = false;
            recompose_root(s);
        }
        break;
    }
}

static void subcompositor_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) { obj_destroy(c, o); return; }
    Surface *s = surface_from(c, a[1].u), *p = s ? surface_from(c, a[2].u) : NULL;     /* get_subsurface(id, surface, parent) */
    if (!s || !p) return;
    if (s == p || s->xs || s->cursor || s->sub) { post_error(c, o->id, SUBCOMP_BAD_SURFACE, "wl_surface@%u cannot become a subsurface", a[1].u); return; }
    for (Surface *q = p; q; q = q->sub ? q->sub->parent : NULL)
        if (q == s) { post_error(c, o->id, SUBCOMP_BAD_PARENT, "wl_surface@%u is under wl_surface@%u already", a[2].u, a[1].u); return; }
    Sub *sb = calloc(1, sizeof *sb);
    if (!sb) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
    sb->s = s;
    sb->parent = p;
    sb->sync = true;
    if (!stack_insert(p, s, -1)) { free(sb); post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
    sb->obj = obj_new(c, a[0].u, &if_wl_subsurface, 1, subsurface_handle, s, subsurface_destroy);
    if (!sb->obj) { stack_remove(p, s); free(sb); return; }
    s->sub = sb;
}

void subcompositor_bind(Client *c, Obj *o) { (void)c; o->handle = subcompositor_handle; }
