/* xdg-shell and the decorations: an xdg_toplevel becomes a Fairies window.
 *
 * The window is made when the first buffer arrives after the first configure (no empty frame flashes), with HakureiDE's frame when the client agreed
 * to server-side decorations (xdg-decoration or KDE's protocol) and without one otherwise, which is Wayland's default. Each commit copies the
 * damaged part of the buffer, cut to the client's window geometry (shadows and the transparent margin of a client that draws its own frame are left
 * out), into the window's own buffer as opaque pixels.
 *
 * Sizes: in Wayland the compositor suggests and the client decides; in Fairies the server decides. fairyd's FE_CONFIGURE (the user dragged the frame
 * or maximized the window) becomes xdg_toplevel.configure, one in flight at a time and newer ones coalesced. When the client, having caught up with
 * every configure, commits another size (its own choice: a minimum, a fixed size, a key that grows it), the Fairies window follows it (FM_MOVE with
 * the new content size at the window's current place, which fairyd's window list tells). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bridge.h"

enum { WM_ROLE = 0, WM_INVALID_SURFACE_STATE = 4 };
enum { XS_NOT_CONSTRUCTED = 1, XS_ALREADY_CONSTRUCTED = 2, XS_UNCONFIGURED_BUFFER = 3, XS_INVALID_SERIAL = 4, XS_INVALID_SIZE = 5 };
enum { TL_INVALID_SIZE = 2 };
enum { POS_INVALID_INPUT = 0 };
enum { DECO_UNCONFIGURED_BUFFER = 0, DECO_ALREADY_CONSTRUCTED = 1, DECO_ORPHANED = 2, DECO_INVALID_MODE = 3 };
enum { ST_MAXIMIZED = 1, ST_ACTIVATED = 4 };
enum { CFG_NORMAL, CFG_INITIAL, CFG_FORCE };

static void title_copy(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;      /* do not cut a character in two */
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static const char *title_of(Toplevel *tl) { return tl->title[0] ? tl->title : tl->app_id[0] ? tl->app_id : "Wayland"; }

/* ---------------------------------------------------------------- configure */

static void toplevel_configure(Toplevel *tl, int mode) {
    XdgSurface *xs = tl->xs;
    if (!xs || !xs->s || tl->c->dead) return;
    if (mode != CFG_INITIAL && !xs->initial_sent) return;
    Client *c = tl->c;
    int w = tl->win ? tl->fcw : 0, h = tl->win ? tl->fch : 0;
    uint32_t states[2], mask = 0;
    int n = 0;
    if (tl->win && tl->fstate == FS_MAXIMIZED) states[n++] = ST_MAXIMIZED;
    if (tl->win && tl->focused) states[n++] = ST_ACTIVATED;
    for (int i = 0; i < n; i++) mask |= 1u << states[i];
    if (mode == CFG_NORMAL && tl->cfg_valid && w == tl->cfg_w && h == tl->cfg_h && mask == tl->cfg_states && !tl->deco_pending) return;
    if (mode != CFG_INITIAL && xs->sent_serial != xs->acked_serial) { tl->want_cfg = true; return; }     /* one in flight: coalesce */
    tl->want_cfg = false;
    if (mode == CFG_INITIAL) {
        if (tl->obj->version >= 4) {                             /* configure_bounds: the work area less a frame */
            int deco = (tl->deco_mode ? tl->deco_mode : xs->s->kde_mode) == 2;
            wl_send(c, tl->obj->id, 2, "ii", B.work_w - (deco ? 8 : 0), B.work_h - (deco ? 30 : 0));
        }
        if (tl->obj->version >= 5) {                             /* wm_capabilities: maximize and minimize (no window menu, no fullscreen yet) */
            uint32_t caps[2] = { 2, 4 };
            wl_send(c, tl->obj->id, 3, "a", 8u, caps);
        }
    }
    if (tl->deco) wl_send(c, tl->deco->id, 0, "u", (uint32_t)(tl->deco_mode == 1 ? 1 : 2));
    wl_send(c, tl->obj->id, 0, "iia", w, h, (uint32_t)(n * 4), states);
    uint32_t serial = next_serial();
    wl_send(c, xs->obj->id, 0, "u", serial);
    xs->sent_serial = serial;
    tl->cfg_valid = true;
    tl->cfg_w = w;
    tl->cfg_h = h;
    tl->cfg_states = mask;
    tl->deco_pending = false;
}

void toplevel_fairy_configure(Toplevel *tl, const FeConfigure *cf) {
    if (cf->w > 0 && cf->h > 0) { tl->fcw = cf->w; tl->fch = cf->h; }
    if (cf->state != FS_MINIMIZED) tl->fstate = cf->state;
    tl->focused = cf->focused != 0;
    toplevel_configure(tl, CFG_NORMAL);
}

void toplevel_fairy_focus(Toplevel *tl, bool gained) {
    tl->focused = gained;
    toplevel_configure(tl, CFG_NORMAL);
}

void toplevel_fairy_close(Toplevel *tl) {
    plog("client %d: the window \"%s\" is asked to close", tl->c->num, title_of(tl));
    wl_send(tl->c, tl->obj->id, 1, "");
}

bool toplevel_hidden(Toplevel *tl) { return tl->minimized; }

void toplevel_window_list(const FeWindows *list) {
    for (uint32_t i = 0; i < list->count && i < FAIRY_MAX_LIST; i++) {
        const FeWinInfo *e = &list->win[i];
        for (Toplevel *tl = B.toplevels; tl; tl = tl->next) {
            if (!tl->win || tl->win_id != e->id) continue;
            tl->ox = e->x;
            tl->oy = e->y;
            tl->have_pos = true;
            bool was = tl->minimized;
            tl->minimized = e->state == FS_MINIMIZED;
            if (was && !tl->minimized) B.frames_waiting = true;  /* held frame callbacks go out at the next tick */
        }
    }
}

/* ---------------------------------------------------------------- the window and the copy */

static void toplevel_unmap(Toplevel *tl) {
    seat_forget(tl);
    if (tl->win) {
        plog("client %d: the window \"%s\" closes after %u frames", tl->c->num, title_of(tl), tl->frames);
        fairy_window_destroy(tl->win);
        tl->win = NULL;
        tl->win_id = 0;
    }
    tl->buf_w = tl->buf_h = 0;
    tl->cfg_valid = tl->want_cfg = false;
    tl->minimized = false;
    tl->frames = 0;
    if (tl->xs) {                                                /* unmapped: the next commit starts over with an initial configure */
        tl->xs->initial_sent = false;
        tl->xs->acked_any = false;
        tl->xs->sent_serial = tl->xs->acked_serial = 0;
    }
}

static bool window_create(Toplevel *tl, int w, int h, int ws) {
    unsigned flags = FW_RESIZABLE;
    if (tl->min_w > 0 && tl->min_w == tl->max_w && tl->min_h > 0 && tl->min_h == tl->max_h) flags = 0;   /* a fixed size */
    int mode = tl->deco_mode ? tl->deco_mode : tl->xs->s->kde_mode;
    if (mode != 2) flags |= FW_NO_DECOR;
    if (ws > 1) flags |= FW_HIDPI;
    FairyWindow *win = fairy_window_create(B.fd, w, h, title_of(tl), flags);
    if (!win) { plog("client %d: fairyd made no window for \"%s\" (%dx%d)", tl->c->num, title_of(tl), w, h); return false; }
    fairy_window_set_user(win, tl);
    tl->win = win;
    tl->win_id = fairy_window_id(win);
    tl->buf_w = w;
    tl->buf_h = h;
    tl->fcw = w;
    tl->fch = h;
    tl->fstate = FS_NORMAL;
    fairy_window_geometry(win, &tl->ox, &tl->oy, NULL, NULL);
    tl->have_pos = true;
    if (tl->min_w > 0 || tl->min_h > 0) {
        fairy_window_set_minsize(win, tl->min_w > 0 ? tl->min_w : 1, tl->min_h > 0 ? tl->min_h : 1);
        tl->sent_min_w = tl->min_w;
        tl->sent_min_h = tl->min_h;
    }
    plog("client %d: window %u \"%s\", %dx%d, %s%s", tl->c->num, tl->win_id, title_of(tl), w, h,
         mode == 2 ? "with a frame" : "without a frame", ws > 1 ? ", hi-dpi" : "");
    if (tl->want_state) { fairy_window_set_state(win, tl->want_state); tl->want_state = 0; }
    return true;
}

/* Copies the rectangle d of the buffer (buffer pixels) into the window: the window shows the geometry g (surface units) of a buffer at scale sc. */
static void copy_buffer(Toplevel *tl, Buffer *b, int sc, Rect g, Rect d) {
    int bw, bh, stride;
    uint32_t *dst = fairy_window_pixels(tl->win, &bw, &bh, &stride);
    int ws = fairy_window_scale(tl->win);
    const uint8_t *src = b->pool->map + b->offset;
    int64_t ox = (int64_t)g.x * sc, oy = (int64_t)g.y * sc;     /* the window's top-left corner in buffer pixels */
    int64_t x0 = ((int64_t)d.x - ox) * ws / sc, y0 = ((int64_t)d.y - oy) * ws / sc;
    int64_t x1 = (((int64_t)d.x + d.w - ox) * ws + sc - 1) / sc, y1 = (((int64_t)d.y + d.h - oy) * ws + sc - 1) / sc;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > bw) x1 = bw;
    if (y1 > bh) y1 = bh;
    if (x0 >= x1 || y0 >= y1) return;
    for (int64_t y = y0; y < y1; y++) {
        int64_t sy = oy + (ws == sc ? y : y * sc / ws);
        if (sy >= b->h) break;
        const uint8_t *row = src + (size_t)sy * (size_t)b->stride;
        uint32_t *drow = dst + (size_t)y * (size_t)stride;
        if (ws == sc) {
            int64_t n = x1 - x0;
            if (ox + x0 + n > b->w) n = b->w - (ox + x0);
            if (n <= 0) continue;
            memcpy(drow + x0, row + (size_t)(ox + x0) * 4, (size_t)n * 4);
            for (int64_t x = x0; x < x0 + n; x++) drow[x] &= 0x00FFFFFFu;     /* opaque: Fairies has no alpha */
        } else {
            for (int64_t x = x0; x < x1; x++) {
                int64_t sx = ox + x * sc / ws;
                if (sx >= b->w) break;
                uint32_t p;
                memcpy(&p, row + (size_t)sx * 4, 4);
                drow[x] = p & 0x00FFFFFFu;
            }
        }
    }
    int lx0 = (int)(x0 / ws), ly0 = (int)(y0 / ws), lx1 = (int)((x1 + ws - 1) / ws), ly1 = (int)((y1 + ws - 1) / ws);
    fairy_window_commit(tl->win, lx0, ly0, lx1 - lx0, ly1 - ly0);
}

static void toplevel_show(Toplevel *tl, Buffer *b, Rect dmg, bool any) {
    XdgSurface *xs = tl->xs;
    Surface *s = xs->s;
    int sc = s->scale > 0 ? s->scale : 1;
    int lw = b->w / sc, lh = b->h / sc;
    if (lw < 1 || lh < 1) return;
    Rect g = xs->geom_set ? xs->geom : (Rect){ 0, 0, lw, lh };
    int64_t gx0 = g.x < 0 ? 0 : g.x, gy0 = g.y < 0 ? 0 : g.y;   /* the geometry, cut to the surface */
    int64_t gx1 = (int64_t)g.x + g.w > lw ? lw : (int64_t)g.x + g.w, gy1 = (int64_t)g.y + g.h > lh ? lh : (int64_t)g.y + g.h;
    if (gx1 <= gx0 || gy1 <= gy0) { gx0 = gy0 = 0; gx1 = lw; gy1 = lh; }
    g = (Rect){ (int32_t)gx0, (int32_t)gy0, (int32_t)(gx1 - gx0), (int32_t)(gy1 - gy0) };
    int ws = (sc == B.scale && B.scale > 1) ? B.scale : 1;
    bool full = !any;
    if (!tl->win) {
        if (tl->create_retry && (int32_t)(now_ms() - tl->create_retry) < 0) return;
        if (!window_create(tl, g.w, g.h, ws)) { tl->create_retry = now_ms() + 10000; if (!tl->create_retry) tl->create_retry = 1; return; }
        tl->create_retry = 0;
        full = true;
    } else if (g.w != tl->buf_w || g.h != tl->buf_h) {
        if (fairy_window_resize(tl->win, g.w, g.h) < 0) { plog("client %d: no buffer of %dx%d for its window", tl->c->num, g.w, g.h); return; }
        tl->buf_w = g.w;
        tl->buf_h = g.h;
        full = true;
    }
    if ((g.w != tl->fcw || g.h != tl->fch) && tl->fstate == FS_NORMAL && xs->acked_serial == xs->sent_serial && !tl->want_cfg) {
        plog("client %d: the window \"%s\" takes the size the client chose, %dx%d (was %dx%d)", tl->c->num, title_of(tl), g.w, g.h, tl->fcw, tl->fch);
        fairy_window_move(tl->win, tl->ox, tl->oy, g.w, g.h);
        tl->fcw = g.w;
        tl->fch = g.h;
    }
    copy_buffer(tl, b, sc, g, full ? (Rect){ 0, 0, b->w, b->h } : dmg);
    if (++tl->frames == 1) plog("client %d: the first frame of \"%s\": buffer %dx%d at scale %d, window geometry %d,%d %dx%d", tl->c->num, title_of(tl),
                                b->w, b->h, sc, g.x, g.y, g.w, g.h);
}

void xdg_surface_commit(XdgSurface *xs, bool attached, Buffer *b, Rect dmg, bool any) {
    Client *c = xs->c;
    if (xs->p_geom_set) { xs->geom = xs->p_geom; xs->geom_set = true; xs->p_geom_set = false; }
    if (xs->role == 0) {
        if (attached && b) post_error(c, xs->obj->id, XS_NOT_CONSTRUCTED, "a buffer on an xdg_surface that has no role yet");
        return;
    }
    if (xs->role == 2 || !xs->tl) return;                       /* popups are dismissed in W1 */
    Toplevel *tl = xs->tl;
    if (!xs->initial_sent) {
        if (attached && b) { post_error(c, xs->obj->id, XS_UNCONFIGURED_BUFFER, "a buffer was attached before the first configure"); return; }
        xs->initial_sent = true;
        surface_send_enter(xs->s);
        toplevel_configure(tl, CFG_INITIAL);
        return;
    }
    if (!attached) return;
    if (!b) { toplevel_unmap(tl); return; }                     /* a null buffer unmaps the window */
    if (!xs->acked_any) { post_error(c, xs->obj->id, XS_UNCONFIGURED_BUFFER, "a buffer before the first configure was acknowledged"); return; }
    toplevel_show(tl, b, dmg, any);
}

void xdg_surface_orphan(XdgSurface *xs) {
    if (xs->tl) toplevel_unmap(xs->tl);
    xs->s = NULL;
}

/* ---------------------------------------------------------------- xdg_toplevel */

static void toplevel_destroy(Client *c, Obj *o) {
    (void)c;
    Toplevel *tl = o->data;
    toplevel_unmap(tl);
    for (Toplevel **pp = &B.toplevels; *pp; pp = &(*pp)->next)
        if (*pp == tl) { *pp = tl->next; break; }
    if (tl->xs) { tl->xs->tl = NULL; tl->xs->role = 0; }
    if (tl->deco) tl->deco->data = NULL;
    free(tl);
}

static void toplevel_handle(Client *c, Obj *o, int op, Arg *a) {
    Toplevel *tl = o->data;
    switch (op) {
    case 0: obj_destroy(c, o); break;
    case 1: if (a[0].u) arg_obj(c, a[0].u, &if_xdg_toplevel, false); break;    /* set_parent: dialogs come with FM_SET_PARENT (later) */
    case 2:
        title_copy(tl->title, sizeof tl->title, a[0].s);
        if (tl->win) fairy_window_set_title(tl->win, tl->title);
        break;
    case 3: title_copy(tl->app_id, sizeof tl->app_id, a[0].s); break;
    case 4: case 5: case 6: break;                               /* window menu, move, resize: for frames drawn by the client (FM_BEGIN_MOVE, later) */
    case 7: case 8:
        if (a[0].i < 0 || a[1].i < 0) { post_error(c, o->id, TL_INVALID_SIZE, "a negative size %dx%d", a[0].i, a[1].i); break; }
        if (op == 7) { tl->max_w = a[0].i; tl->max_h = a[1].i; break; }
        tl->min_w = a[0].i;
        tl->min_h = a[1].i;
        if (tl->win && (tl->min_w != tl->sent_min_w || tl->min_h != tl->sent_min_h)) {   /* GTK repeats it every frame */
            fairy_window_set_minsize(tl->win, tl->min_w > 0 ? tl->min_w : 1, tl->min_h > 0 ? tl->min_h : 1);
            tl->sent_min_w = tl->min_w;
            tl->sent_min_h = tl->min_h;
        }
        break;
    case 9: case 10: case 13: {
        unsigned st = op == 9 ? FS_MAXIMIZED : op == 10 ? FS_NORMAL : FS_MINIMIZED;
        if (tl->win) fairy_window_set_state(tl->win, st);
        else if (st != FS_NORMAL) tl->want_state = st;
        else tl->want_state = 0;
        if (op != 13) toplevel_configure(tl, CFG_FORCE);         /* the answer to (un)maximize is a configure, whatever fairyd decides */
        break;
    }
    case 11: if (a[0].u) arg_obj(c, a[0].u, &if_wl_output, false); /* fall through */
    case 12: toplevel_configure(tl, CFG_FORCE); break;           /* fullscreen: not in Fairies yet (W4); the configure says so */
    }
}

/* ---------------------------------------------------------------- xdg_popup and xdg_positioner (W2: W1 dismisses every popup at once) */

static void popup_handle(Client *c, Obj *o, int op, Arg *a) {
    (void)a;
    if (op == 0) obj_destroy(c, o);
}

static void positioner_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) obj_destroy(c, o);
    else if (op == 1 && (a[0].i <= 0 || a[1].i <= 0)) post_error(c, o->id, POS_INVALID_INPUT, "a size of %dx%d", a[0].i, a[1].i);
    else if (op == 2 && (a[2].i < 0 || a[3].i < 0)) post_error(c, o->id, POS_INVALID_INPUT, "an anchor rectangle of %dx%d", a[2].i, a[3].i);
}

/* ---------------------------------------------------------------- xdg_surface */

static void xdg_surface_destroy(Client *c, Obj *o) {
    XdgSurface *xs = o->data;
    if (xs->tl) {                                               /* the client should have destroyed the role first; the window goes anyway */
        Toplevel *tl = xs->tl;
        toplevel_unmap(tl);
        tl->xs = NULL;
        xs->tl = NULL;
        (void)c;
    }
    if (xs->s) xs->s->xs = NULL;
    free(xs);
}

static void xdg_surface_handle(Client *c, Obj *o, int op, Arg *a) {
    XdgSurface *xs = o->data;
    switch (op) {
    case 0: obj_destroy(c, o); break;
    case 1: {                                                    /* get_toplevel */
        if (xs->role) { post_error(c, o->id, XS_ALREADY_CONSTRUCTED, "the xdg_surface already has a role"); return; }
        if (!xs->s) { post_error(c, o->id, XS_NOT_CONSTRUCTED, "its wl_surface is gone"); return; }
        Toplevel *tl = calloc(1, sizeof *tl);
        if (!tl) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        tl->c = c;
        tl->xs = xs;
        tl->obj = obj_new(c, a[0].u, &if_xdg_toplevel, o->version, toplevel_handle, tl, toplevel_destroy);
        if (!tl->obj) { free(tl); return; }
        xs->role = 1;
        xs->tl = tl;
        tl->next = B.toplevels;
        B.toplevels = tl;
        break;
    }
    case 2: {                                                    /* get_popup(id, parent, positioner) */
        if (xs->role) { post_error(c, o->id, XS_ALREADY_CONSTRUCTED, "the xdg_surface already has a role"); return; }
        if (a[1].u && !arg_obj(c, a[1].u, &if_xdg_surface, true)) return;
        if (!arg_obj(c, a[2].u, &if_xdg_positioner, false)) return;
        Obj *p = obj_new(c, a[0].u, &if_xdg_popup, o->version, popup_handle, NULL, NULL);
        if (!p) return;
        xs->role = 2;
        wl_send(c, p->id, 1, "");                                /* popup_done: menus and tooltips come in W2 */
        break;
    }
    case 3:
        if (a[2].i <= 0 || a[3].i <= 0) { post_error(c, o->id, XS_INVALID_SIZE, "a window geometry of %dx%d", a[2].i, a[3].i); return; }
        xs->p_geom = (Rect){ a[0].i, a[1].i, a[2].i, a[3].i };
        xs->p_geom_set = true;
        break;
    case 4: {                                                    /* ack_configure(serial) */
        uint32_t s = a[0].u;
        if (!xs->sent_serial || (int32_t)(s - xs->acked_serial) < 0 || (int32_t)(xs->sent_serial - s) < 0) {   /* older than the last ack, or newer than any sent */
            post_error(c, o->id, XS_INVALID_SERIAL, "serial %u was never sent (last configure %u)", s, xs->sent_serial);
            return;
        }
        xs->acked_serial = s;
        xs->acked_any = true;
        if (xs->tl && xs->tl->want_cfg && s == xs->sent_serial) toplevel_configure(xs->tl, CFG_NORMAL);
        break;
    }
    }
}

static void wm_base_handle(Client *c, Obj *o, int op, Arg *a) {
    switch (op) {
    case 0: obj_destroy(c, o); break;
    case 1: obj_new(c, a[0].u, &if_xdg_positioner, o->version, positioner_handle, NULL, NULL); break;
    case 2: {
        Surface *s = surface_from(c, a[1].u);
        if (!s) return;
        if (s->xs || s->cursor) { post_error(c, o->id, WM_ROLE, "wl_surface@%u already has a role", a[1].u); return; }
        if (s->has_buffer) { post_error(c, o->id, WM_INVALID_SURFACE_STATE, "wl_surface@%u already has a buffer", a[1].u); return; }
        XdgSurface *xs = calloc(1, sizeof *xs);
        if (!xs) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        xs->c = c;
        xs->s = s;
        xs->obj = obj_new(c, a[0].u, &if_xdg_surface, o->version, xdg_surface_handle, xs, xdg_surface_destroy);
        if (!xs->obj) { free(xs); return; }
        s->xs = xs;
        break;
    }
    case 3: break;                                               /* pong */
    }
}

void xdg_wm_base_bind(Client *c, Obj *o) { (void)c; o->handle = wm_base_handle; }

/* ---------------------------------------------------------------- xdg-decoration */

static void deco_destroy(Client *c, Obj *o) {
    (void)c;
    Toplevel *tl = o->data;
    if (tl) tl->deco = NULL;
}

static void deco_handle(Client *c, Obj *o, int op, Arg *a) {
    Toplevel *tl = o->data;
    if (op == 0) { obj_destroy(c, o); return; }
    if (!tl) { post_error(c, o->id, DECO_ORPHANED, "its xdg_toplevel is gone"); return; }
    if (op == 1) {
        if (a[0].u != 1 && a[0].u != 2) { post_error(c, o->id, DECO_INVALID_MODE, "mode %u", a[0].u); return; }
        tl->deco_mode = (int)a[0].u;
    } else {
        tl->deco_mode = 2;                                       /* unset: the bridge's preference, server-side */
    }
    if (tl->win) plog("client %d: decoration mode %d asked for a window already shown; its frame stays as it was made", c->num, tl->deco_mode);
    tl->deco_pending = true;
    toplevel_configure(tl, CFG_FORCE);
}

static void deco_mgr_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) { obj_destroy(c, o); return; }
    Obj *to = arg_obj(c, a[1].u, &if_xdg_toplevel, false);
    if (!to) return;
    Toplevel *tl = to->data;
    if (tl->deco) { post_error(c, o->id, DECO_ALREADY_CONSTRUCTED, "xdg_toplevel@%u already has a decoration object", to->id); return; }
    if (tl->xs && tl->xs->s && tl->xs->s->has_buffer) { post_error(c, o->id, DECO_UNCONFIGURED_BUFFER, "the surface already has a buffer"); return; }
    tl->deco = obj_new(c, a[0].u, &if_zxdg_toplevel_decoration_v1, o->version, deco_handle, tl, deco_destroy);
    if (!tl->deco) return;
    tl->deco_mode = 2;
    tl->deco_pending = true;
    toplevel_configure(tl, CFG_FORCE);                           /* only if the initial configure went out already */
}

void decoration_manager_bind(Client *c, Obj *o) { (void)c; o->handle = deco_mgr_handle; }

/* ---------------------------------------------------------------- KDE's server decoration (GTK 3 asks this one) */

typedef struct { uint32_t sid; uint64_t serial; } KdeDeco;

static void kde_destroy(Client *c, Obj *o) { (void)c; free(o->data); }

static void kde_handle(Client *c, Obj *o, int op, Arg *a) {
    KdeDeco *k = o->data;
    if (op == 0) { obj_destroy(c, o); return; }
    uint32_t m = a[0].u > 2 ? 2 : a[0].u;                        /* 0 none, 1 client, 2 server */
    Obj *so = obj_get(c, k->sid);
    if (so && so->serial == k->serial) ((Surface *)so->data)->kde_mode = m == 2 ? 2 : 1;
    wl_send(c, o->id, 0, "u", m);
}

static void kde_mgr_handle(Client *c, Obj *o, int op, Arg *a) {
    (void)op;
    Surface *s = surface_from(c, a[1].u);
    if (!s) return;
    KdeDeco *k = calloc(1, sizeof *k);
    if (!k) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
    k->sid = s->obj->id;
    k->serial = s->obj->serial;
    Obj *d = obj_new(c, a[0].u, &if_org_kde_kwin_server_decoration, o->version, kde_handle, k, kde_destroy);
    if (!d) { free(k); return; }
    s->kde_mode = 2;
    wl_send(c, d->id, 0, "u", 2u);                               /* mode: server */
}

void kde_decoration_manager_bind(Client *c, Obj *o) {
    o->handle = kde_mgr_handle;
    wl_send(c, o->id, 0, "u", 2u);                               /* default_mode: server */
}
