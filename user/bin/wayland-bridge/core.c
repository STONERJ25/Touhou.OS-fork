/* The core objects: wl_display, wl_registry and the globals, wl_callback, wl_compositor, wl_surface, wl_region, wl_shm with its pools and buffers,
 * wl_output.
 *
 * A pool is the client's descriptor mapped MAP_SHARED and read-only. On TouhouOS such a mapping holds its pages from the start and a later truncation
 * cannot pull them away, so the classic SIGBUS of a Linux compositor cannot happen; the price is that a sparse file costs its whole size, hence the
 * limits: 256 MiB a pool, 512 MiB a client. A buffer is a rectangle of a pool; on commit its pixels are copied into the Fairies window and it is
 * released at once (xdg.c). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "bridge.h"

#define POOL_MAX        (256u << 20)
#define CLIENT_POOL_MAX (512ull << 20)

enum { WL_SHM_INVALID_FORMAT = 0, WL_SHM_INVALID_STRIDE = 1, WL_SHM_INVALID_FD = 2 };
enum { WL_SURFACE_INVALID_SCALE = 0, WL_SURFACE_INVALID_TRANSFORM = 1, WL_SURFACE_INVALID_SIZE = 2, WL_SURFACE_INVALID_OFFSET = 3 };


/* ---------------------------------------------------------------- globals */

static void registry_handle(Client *c, Obj *o, int op, Arg *a);
static void compositor_handle(Client *c, Obj *o, int op, Arg *a);

void compositor_bind(Client *c, Obj *o) { (void)c; o->handle = compositor_handle; }

static const struct { const Iface *iface; uint32_t version; void (*bind)(Client *, Obj *); } GLOBALS[] = {
    { &if_wl_compositor, 6, compositor_bind },
    { &if_wl_shm, 1, shm_bind },
    { &if_wl_output, 4, output_bind },
    { &if_wl_seat, 9, seat_bind },
    { &if_wl_data_device_manager, 3, data_device_manager_bind },
    { &if_xdg_wm_base, 6, xdg_wm_base_bind },
    { &if_zxdg_decoration_manager_v1, 1, decoration_manager_bind },
    { &if_org_kde_kwin_server_decoration_manager, 1, kde_decoration_manager_bind },
    { &if_wl_subcompositor, 1, subcompositor_bind },
    { &if_wp_cursor_shape_manager_v1, 1, cursor_shape_manager_bind },
    { &if_zxdg_output_manager_v1, 3, xdg_output_manager_bind },
    { &if_xdg_activation_v1, 1, xdg_activation_bind },
};
#define NGLOBALS ((uint32_t)(sizeof GLOBALS / sizeof GLOBALS[0]))

void registry_send_globals(Client *c, Obj *reg) {
    for (uint32_t i = 0; i < NGLOBALS; i++) wl_send(c, reg->id, 0, "usu", i + 1, GLOBALS[i].iface->name, GLOBALS[i].version);
}

void registry_bind(Client *c, uint32_t name, const char *iface, uint32_t version, uint32_t id) {
    if (name < 1 || name > NGLOBALS) { post_error(c, 1, WL_DISPLAY_INVALID_OBJECT, "invalid global %u", name); return; }
    const Iface *g = GLOBALS[name - 1].iface;
    if (strcmp(iface, g->name)) { post_error(c, 1, WL_DISPLAY_INVALID_OBJECT, "invalid interface for global %u: have %s, wanted %s", name, iface, g->name); return; }
    if (version < 1 || version > GLOBALS[name - 1].version) {
        post_error(c, 1, WL_DISPLAY_INVALID_OBJECT, "invalid version for global %s (%u): have %u, wanted %u", g->name, name, version, GLOBALS[name - 1].version);
        return;
    }
    Obj *o = obj_new(c, id, g, version, noop_handle, NULL, NULL);
    if (o) GLOBALS[name - 1].bind(c, o);
}

static void registry_handle(Client *c, Obj *o, int op, Arg *a) {
    (void)o;
    if (op == 0) registry_bind(c, a[0].u, a[1].s, a[2].u, a[3].u);
}

void display_handle(Client *c, Obj *o, int op, Arg *a) {
    (void)o;
    if (op == 0) {                                               /* sync: answered at once, everything before it has been handled */
        Obj *cb = obj_new(c, a[0].u, &if_wl_callback, 1, noop_handle, NULL, NULL);
        if (!cb) return;
        wl_send(c, cb->id, 0, "u", next_serial());
        obj_destroy(c, cb);
    } else if (op == 1) {
        Obj *reg = obj_new(c, a[0].u, &if_wl_registry, 1, registry_handle, NULL, NULL);
        if (reg) registry_send_globals(c, reg);
    }
}

/* ---------------------------------------------------------------- wl_output */

static void output_handle(Client *c, Obj *o, int op, Arg *a) {
    (void)a;
    if (op == 0) obj_destroy(c, o);                              /* release */
}

void output_send_all(Client *c, Obj *o) {
    int pw = B.screen_w * B.scale, ph = B.screen_h * B.scale;
    wl_send(c, o->id, 0, "iiiiissi", 0, 0, pw * 254 / 960, ph * 254 / 960, 0, "TouhouOS", "Fairies", 0);   /* geometry: 96 dots an inch */
    wl_send(c, o->id, 1, "uiii", 3u, pw, ph, 60000);             /* mode: current and preferred, 60 Hz */
    if (o->version >= 2) wl_send(c, o->id, 3, "i", B.scale);
    if (o->version >= 4) {
        wl_send(c, o->id, 4, "s", "FAIRIES-1");
        wl_send(c, o->id, 5, "s", "the Fairies screen");
    }
    if (o->version >= 2) wl_send(c, o->id, 2, "");               /* done */
}

void output_bind(Client *c, Obj *o) {
    o->handle = output_handle;
    output_send_all(c, o);
}

/* ---------------------------------------------------------------- wl_shm, pools, buffers */

static void pool_unref(Pool *p) {
    if (--p->refs > 0) return;
    if (p->map) munmap(p->map, p->size);
    if (p->fd >= 0) close(p->fd);
    p->c->pool_bytes -= p->size;
    free(p);
}

static void buffer_destroy(Client *c, Obj *o) {
    (void)c;
    Buffer *b = o->data;
    pool_unref(b->pool);
    free(b);
}

static void buffer_handle(Client *c, Obj *o, int op, Arg *a) {
    (void)a;
    if (op == 0) obj_destroy(c, o);
}

static void pool_destroy(Client *c, Obj *o) { (void)c; pool_unref(o->data); }

/* Maps size bytes of fd; 0 or an error posted on object id. */
static uint8_t *pool_map(Client *c, uint32_t id, int fd, int32_t size, size_t already) {
    if (size <= 0) { post_error(c, id, WL_SHM_INVALID_STRIDE, "invalid pool size %d", size); return NULL; }
    if ((uint32_t)size > POOL_MAX) { post_error(c, id, WL_SHM_INVALID_FD, "a pool of %d bytes is over the bridge's limit of %u MiB", size, POOL_MAX >> 20); return NULL; }
    if (c->pool_bytes - already + (uint64_t)size > CLIENT_POOL_MAX) {
        post_error(c, 1, WL_DISPLAY_NO_MEMORY, "the client's pools would map %llu MiB, over the limit of %llu MiB",
                   (unsigned long long)((c->pool_bytes - already + (uint64_t)size) >> 20), CLIENT_POOL_MAX >> 20);
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) { post_error(c, id, WL_SHM_INVALID_FD, "not an open file (errno %d)", errno); return NULL; }
    if (st.st_size < size) { post_error(c, id, WL_SHM_INVALID_FD, "the file has %lld bytes, fewer than the pool's %d", (long long)st.st_size, size); return NULL; }
    void *m = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { post_error(c, id, WL_SHM_INVALID_FD, "cannot map %d bytes of the file (errno %d)", size, errno); return NULL; }
    return m;
}

static void pool_handle(Client *c, Obj *o, int op, Arg *a) {
    Pool *p = o->data;
    if (op == 0) {                                               /* create_buffer */
        int32_t off = a[1].i, w = a[2].i, h = a[3].i, stride = a[4].i;
        uint32_t fmt = a[5].u;
        if (fmt != 0 && fmt != 1) { post_error(c, o->id, WL_SHM_INVALID_FORMAT, "format 0x%x is not offered (only ARGB8888 and XRGB8888)", fmt); return; }
        if (off < 0 || w <= 0 || h <= 0 || stride <= 0 || (int64_t)stride < (int64_t)w * 4 ||
            (int64_t)off + (int64_t)stride * (h - 1) + (int64_t)w * 4 > (int64_t)p->size) {
            post_error(c, o->id, WL_SHM_INVALID_STRIDE, "a buffer %dx%d, stride %d, at %d is not inside the pool of %zu bytes", w, h, stride, off, p->size);
            return;
        }
        Buffer *b = calloc(1, sizeof *b);
        if (!b) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        b->pool = p; b->offset = off; b->w = w; b->h = h; b->stride = stride; b->format = fmt;
        p->refs++;
        if (!obj_new(c, a[0].u, &if_wl_buffer, 1, buffer_handle, b, buffer_destroy)) { pool_unref(p); free(b); }
    } else if (op == 1) {
        obj_destroy(c, o);
    } else if (op == 2) {                                        /* resize: only larger */
        int32_t size = a[0].i;
        if (size < (int32_t)p->size) { post_error(c, o->id, WL_SHM_INVALID_STRIDE, "a pool cannot shrink (%zu to %d bytes)", p->size, size); return; }
        if ((size_t)size == p->size) return;
        uint8_t *m = pool_map(c, o->id, p->fd, size, p->size);
        if (!m) return;
        munmap(p->map, p->size);
        c->pool_bytes += (size_t)size - p->size;
        p->map = m;
        p->size = (size_t)size;
    }
}

static void shm_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) {                                               /* create_pool(id, fd, size) */
        uint8_t *m = pool_map(c, o->id, a[1].h, a[2].i, 0);
        if (!m) return;
        Pool *p = calloc(1, sizeof *p);
        if (!p) { munmap(m, (size_t)a[2].i); post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        p->refs = 1; p->fd = a[1].h; p->map = m; p->size = (size_t)a[2].i; p->c = c;
        a[1].h = -1;                                             /* kept for resize */
        c->pool_bytes += p->size;
        if (!obj_new(c, a[0].u, &if_wl_shm_pool, 1, pool_handle, p, pool_destroy)) pool_unref(p);
    } else if (op == 1) {
        obj_destroy(c, o);
    }
}

void shm_bind(Client *c, Obj *o) {
    o->handle = shm_handle;
    wl_send(c, o->id, 0, "u", 0u);                               /* ARGB8888 */
    wl_send(c, o->id, 0, "u", 1u);                               /* XRGB8888: Fairies' own layout */
}

/* ---------------------------------------------------------------- zxdg_output_v1: the output's place and size in logical pixels */

static void xdg_output_manager_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) { obj_destroy(c, o); return; }
    Obj *out = arg_obj(c, a[1].u, &if_wl_output, false);        /* get_xdg_output(id, output) */
    if (!out) return;
    Obj *x = obj_new(c, a[0].u, &if_zxdg_output_v1, o->version, destroy_on_0, NULL, NULL);
    if (!x) return;
    wl_send(c, x->id, 0, "ii", 0, 0);                            /* logical_position */
    wl_send(c, x->id, 1, "ii", B.screen_w, B.screen_h);          /* logical_size */
    if (x->version >= 2) {
        wl_send(c, x->id, 3, "s", "FAIRIES-1");
        wl_send(c, x->id, 4, "s", "the Fairies screen");
    }
    if (x->version >= 3) { if (out->version >= 2) wl_send(c, out->id, 2, ""); }   /* from version 3 on, wl_output.done ends the group */
    else wl_send(c, x->id, 2, "");
}

void xdg_output_manager_bind(Client *c, Obj *o) { (void)c; o->handle = xdg_output_manager_handle; }

/* ---------------------------------------------------------------- wl_region: the bounding box of the rectangles added (input regions find the
 * subsurface under the pointer; subtracting is not followed) */

typedef struct { Rect box; bool any; } Region;

static void region_handle(Client *c, Obj *o, int op, Arg *a) {
    Region *r = o->data;
    if (op == 0) { obj_destroy(c, o); return; }
    if (op == 1 && a[2].i > 0 && a[3].i > 0) {
        Rect n = { a[0].i, a[1].i, a[2].i, a[3].i };
        if (!r->any) r->box = n;
        else {
            int x0 = r->box.x < n.x ? r->box.x : n.x, y0 = r->box.y < n.y ? r->box.y : n.y;
            int x1 = r->box.x + r->box.w > n.x + n.w ? r->box.x + r->box.w : n.x + n.w, y1 = r->box.y + r->box.h > n.y + n.h ? r->box.y + r->box.h : n.y + n.h;
            r->box = (Rect){ x0, y0, x1 - x0, y1 - y0 };
        }
        r->any = true;
    }
}

static void region_destroy(Client *c, Obj *o) { (void)c; free(o->data); }

/* ---------------------------------------------------------------- buffers as pixels */

void buffer_read_row(const Buffer *b, int y, int x0, int n, uint32_t *out) {
    const uint8_t *row = b->pool->map + b->offset + (size_t)y * (size_t)b->stride + (size_t)x0 * 4;
    memcpy(out, row, (size_t)n * 4);
    if (b->format == 1) for (int i = 0; i < n; i++) out[i] |= 0xFF000000u;   /* XRGB8888: opaque */
}

/* ---------------------------------------------------------------- wl_surface */

static bool push_id(uint32_t **v, int *n, int *cap, uint32_t id) {
    if (*n == *cap) {
        int nc = *cap ? *cap * 2 : 4;
        uint32_t *nv = realloc(*v, (size_t)nc * sizeof **v);
        if (!nv) return false;
        *v = nv;
        *cap = nc;
    }
    (*v)[(*n)++] = id;
    return true;
}

static void drop_callbacks(Client *c, uint32_t *ids, int n) {
    for (int i = 0; i < n; i++) {
        Obj *cb = obj_get(c, ids[i]);
        if (cb && cb->iface == &if_wl_callback) obj_destroy(c, cb);
    }
}

void surface_fire_frames(Surface *s, uint32_t ms) {
    Client *c = s->c;
    int n = s->ncbs;
    s->ncbs = 0;
    for (int i = 0; i < n; i++) {
        Obj *cb = obj_get(c, s->cbs[i]);
        if (!cb || cb->iface != &if_wl_callback) continue;
        wl_send(c, cb->id, 0, "u", ms);
        obj_destroy(c, cb);
    }
}

void surface_send_enter(Surface *s) {
    Client *c = s->c;
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_output) wl_send(c, s->obj->id, 0, "o", id);
    }
    if (s->obj->version >= 6) {
        wl_send(c, s->obj->id, 2, "i", B.scale);
        wl_send(c, s->obj->id, 3, "u", 0u);
    }
}

static void surface_destroy(Client *c, Obj *o) {
    Surface *s = o->data;
    seat_forget_surface(s);
    if (s->xs) { xdg_surface_orphan(s->xs); s->xs = NULL; }
    sub_surface_gone(s);
    free(s->store);
    drop_callbacks(c, s->p_cbs, s->p_ncbs);
    drop_callbacks(c, s->cbs, s->ncbs);
    free(s->p_cbs);
    free(s->cbs);
    free(s);
}

static Rect rect_union(Rect a, Rect b) {
    int64_t x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
    int64_t x1 = (int64_t)a.x + a.w > (int64_t)b.x + b.w ? (int64_t)a.x + a.w : (int64_t)b.x + b.w;
    int64_t y1 = (int64_t)a.y + a.h > (int64_t)b.y + b.h ? (int64_t)a.y + a.h : (int64_t)b.y + b.h;
    if (x1 - x0 > INT32_MAX) x1 = x0 + INT32_MAX;
    if (y1 - y0 > INT32_MAX) y1 = y0 + INT32_MAX;
    return (Rect){ (int32_t)x0, (int32_t)y0, (int32_t)(x1 - x0), (int32_t)(y1 - y0) };
}

static Rect clamp_rect(int32_t x, int32_t y, int32_t w, int32_t h) {
    /* damage is cut to a sane range first, so later arithmetic cannot overflow */
    const int32_t L = 1 << 20;
    int64_t x0 = x, y0 = y, x1 = (int64_t)x + w, y1 = (int64_t)y + h;
    if (x0 < -L) x0 = -L;
    if (y0 < -L) y0 = -L;
    if (x1 > L) x1 = L;
    if (y1 > L) y1 = L;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    return (Rect){ (int32_t)x0, (int32_t)y0, (int32_t)(x1 - x0), (int32_t)(y1 - y0) };
}

static void surface_commit(Client *c, Surface *s) {
    Obj *bo = NULL;
    Buffer *b = NULL;
    bool attached = s->p_attached;
    if (attached && s->p_buf_id) {
        bo = obj_get(c, s->p_buf_id);
        if (!bo || bo->serial != s->p_buf_serial || bo->iface != &if_wl_buffer) { bo = NULL; attached = false; }   /* destroyed since: no attach */
        else b = bo->data;
    }
    if (s->p_scale_set) { s->scale = s->p_scale; s->p_scale_set = false; }
    if (attached) {
        s->has_buffer = b != NULL;
        if (b) { s->buf_w = b->w; s->buf_h = b->h; }
    }
    Rect d = { 0, 0, 0, 0 };
    bool any = false;
    if (s->p_damage) {
        int64_t k = s->scale;
        d = clamp_rect((int32_t)(s->p_dmg.x * k), (int32_t)(s->p_dmg.y * k), (int32_t)(s->p_dmg.w * k), (int32_t)(s->p_dmg.h * k));
        any = true;
    }
    if (s->p_bdamage) { d = any ? rect_union(d, s->p_bdmg) : s->p_bdmg; any = true; }
    s->p_damage = s->p_bdamage = false;
    s->p_attached = false;
    for (int i = 0; i < s->p_ncbs; i++)
        if (!push_id(&s->cbs, &s->ncbs, &s->capcbs, s->p_cbs[i])) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
    s->p_ncbs = 0;
    if (s->ncbs) B.frames_waiting = true;
    if (s->p_input_set) { s->input_set = s->p_input.w >= 0; s->input = s->p_input; s->p_input_set = false; }
    if (s->nstack > 1) sub_parent_committed(s);                 /* its subsurfaces' positions and their cached pixels apply now */
    if (s->cursor) { if (attached) seat_cursor_committed(s, b); }
    else if (s->sub) sub_commit(s, attached ? b : NULL);
    else if (s->xs) {
        xdg_surface_commit(s->xs, attached, b, d, any);
        if (!attached && s->nstack > 1) xdg_show_composite(s->xs);
    }
    if (bo && !c->dead && obj_get(c, bo->id) == bo) wl_send(c, bo->id, 0, "");   /* wl_buffer.release: its pixels are copied (or not needed) */
}

static void surface_handle(Client *c, Obj *o, int op, Arg *a) {
    Surface *s = o->data;
    switch (op) {
    case 0: obj_destroy(c, o); break;
    case 1: {                                                    /* attach(buffer, x, y) */
        Obj *bo = NULL;
        if (a[0].u) { bo = arg_obj(c, a[0].u, &if_wl_buffer, false); if (!bo) return; }
        if (o->version >= 5 && (a[1].i || a[2].i)) { post_error(c, o->id, WL_SURFACE_INVALID_OFFSET, "attach with an offset (%d, %d): use wl_surface.offset", a[1].i, a[2].i); return; }
        s->p_attached = true;
        s->p_buf_id = bo ? bo->id : 0;
        s->p_buf_serial = bo ? bo->serial : 0;
        break;
    }
    case 2: case 9: {                                            /* damage (surface coordinates), damage_buffer (buffer coordinates) */
        if (a[2].i <= 0 || a[3].i <= 0) break;
        Rect r = clamp_rect(a[0].i, a[1].i, a[2].i, a[3].i);
        if (op == 2) { s->p_dmg = s->p_damage ? rect_union(s->p_dmg, r) : r; s->p_damage = true; }
        else { s->p_bdmg = s->p_bdamage ? rect_union(s->p_bdmg, r) : r; s->p_bdamage = true; }
        break;
    }
    case 3: {                                                    /* frame */
        Obj *cb = obj_new(c, a[0].u, &if_wl_callback, 1, noop_handle, NULL, NULL);
        if (cb && !push_id(&s->p_cbs, &s->p_ncbs, &s->p_capcbs, cb->id)) post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory");
        break;
    }
    case 4: case 5: {                                            /* set_opaque_region, set_input_region */
        Obj *ro = a[0].u ? arg_obj(c, a[0].u, &if_wl_region, false) : NULL;
        if (a[0].u && !ro) return;
        if (op == 5) {
            Region *r = ro ? ro->data : NULL;
            s->p_input = r && r->any ? r->box : r ? (Rect){ 0, 0, 0, 0 } : (Rect){ 0, 0, -1, -1 };   /* w < 0: the whole surface */
            s->p_input_set = true;
        }
        break;
    }
    case 6: surface_commit(c, s); break;
    case 7:
        if (a[0].i < 0 || a[0].i > 7) post_error(c, o->id, WL_SURFACE_INVALID_TRANSFORM, "transform %d", a[0].i);
        break;
    case 8:
        if (a[0].i < 1) { post_error(c, o->id, WL_SURFACE_INVALID_SCALE, "scale %d", a[0].i); break; }
        s->p_scale = a[0].i > 8 ? 8 : a[0].i;
        s->p_scale_set = true;
        break;
    case 10: break;                                              /* offset: the bridge has no use for it yet */
    }
}

Surface *surface_from(Client *c, uint32_t id) {
    Obj *o = arg_obj(c, id, &if_wl_surface, false);
    return o ? o->data : NULL;
}

static void compositor_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) {
        Surface *s = calloc(1, sizeof *s);
        if (!s) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        s->c = c;
        s->scale = 1;
        s->obj = obj_new(c, a[0].u, &if_wl_surface, o->version, surface_handle, s, surface_destroy);
        if (!s->obj) free(s);
    } else if (op == 1) {
        Region *r = calloc(1, sizeof *r);
        if (!r) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        if (!obj_new(c, a[0].u, &if_wl_region, 1, region_handle, r, region_destroy)) free(r);
    }
}
