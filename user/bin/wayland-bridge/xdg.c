/* xdg-shell, the decorations and xdg-activation: an xdg_toplevel becomes a Fairies window, an xdg_popup an FW_POPUP window.
 *
 * The window is made when the first buffer arrives after the first configure (no empty frame flashes), with HakureiDE's frame when the client agreed
 * to server-side decorations (xdg-decoration or KDE's protocol) and without one otherwise, which is Wayland's default. Each commit copies the
 * damaged part of the buffer, cut to the client's window geometry (shadows and the transparent margin of a client that draws its own frame are left
 * out), into the window's own buffer as opaque pixels. A surface with subsurfaces is drawn from the stores of its tree instead (sub.c).
 *
 * Sizes: in Wayland the compositor suggests and the client decides; in Fairies the server decides. fairyd's FE_CONFIGURE (the user dragged the frame
 * or maximized the window) becomes xdg_toplevel.configure, one in flight at a time and newer ones coalesced. When the client, having caught up with
 * every configure, commits another size (its own choice: a minimum, a fixed size, a key that grows it), the Fairies window follows it (FM_MOVE with
 * the new content size at the window's current place, which fairyd's window list tells). A client that draws its own title bar moves and resizes its
 * window through FM_BEGIN_MOVE and FM_BEGIN_RESIZE (xdg_toplevel.move and resize).
 *
 * Popups (menus, tooltips) are placed here as xdg-shell describes it: the anchor point on the anchor rectangle, the popup on the side the gravity names,
 * the offset added, then for each axis the adjustments the client allows, in the specification's order (flip, slide, resize), against fairyd's work
 * area. fairyd closes popup windows when the user clicks elsewhere: that is popup_done for the popup and every popup above it, topmost first. A popup
 * with a grab takes the keyboard while it is up (fairyd keeps the focus on the toplevel, and seat.c gives its keys to keyboard_target()). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bridge.h"

enum { WM_ROLE = 0, WM_NOT_THE_TOPMOST_POPUP = 2, WM_INVALID_POPUP_PARENT = 3, WM_INVALID_SURFACE_STATE = 4, WM_INVALID_POSITIONER = 5 };
enum { XS_NOT_CONSTRUCTED = 1, XS_ALREADY_CONSTRUCTED = 2, XS_UNCONFIGURED_BUFFER = 3, XS_INVALID_SERIAL = 4, XS_INVALID_SIZE = 5 };
enum { TL_INVALID_RESIZE_EDGE = 0, TL_INVALID_SIZE = 2 };
enum { POS_INVALID_INPUT = 0 };
enum { POPUP_INVALID_GRAB = 0 };
enum { DECO_UNCONFIGURED_BUFFER = 0, DECO_ALREADY_CONSTRUCTED = 1, DECO_ORPHANED = 2, DECO_INVALID_MODE = 3 };
enum { ST_MAXIMIZED = 1, ST_ACTIVATED = 4 };
enum { CFG_NORMAL, CFG_INITIAL, CFG_FORCE };
enum { SLIDE_X = 1, SLIDE_Y = 2, FLIP_X = 4, FLIP_Y = 8, RESIZE_X = 16, RESIZE_Y = 32 };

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

static void popup_dismiss(Popup *pp);
static void popups_of_dismiss(XdgSurface *parent);

/* ---------------------------------------------------------------- configure */

static void toplevel_configure(Toplevel *tl, int mode) {
    XdgSurface *xs = tl->xs;
    if (!xs || !xs->s || tl->c->dead) return;
    if (mode != CFG_INITIAL && !xs->initial_sent) return;
    Client *c = tl->c;
    int w = xs->win ? tl->fcw : 0, h = xs->win ? tl->fch : 0;
    uint32_t states[2], mask = 0;
    int n = 0;
    if (xs->win && tl->fstate == FS_MAXIMIZED) states[n++] = ST_MAXIMIZED;
    if (xs->win && tl->focused) states[n++] = ST_ACTIVATED;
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
            if (!tl->xs || !tl->xs->win || tl->xs->win_id != e->id) continue;
            tl->ox = e->x;
            tl->oy = e->y;
            tl->have_pos = true;
            bool was = tl->minimized;
            tl->minimized = e->state == FS_MINIMIZED;
            if (was && !tl->minimized) B.frames_waiting = true;  /* held frame callbacks go out at the next tick */
        }
    }
}

Toplevel *root_toplevel(XdgSurface *xs) {
    for (int depth = 0; xs && depth < 64; depth++) {
        if (xs->role == 1) return xs->tl;
        if (xs->role != 2 || !xs->pp) return NULL;
        xs = xs->pp->parent;
    }
    return NULL;
}

XdgSurface *keyboard_target(Toplevel *tl) {
    XdgSurface *best = tl ? tl->xs : NULL;
    for (Popup *pp = B.popups; pp; pp = pp->next)           /* oldest first: the last match is the topmost */
        if (pp->grab && !pp->done && pp->xs && pp->xs->win && root_toplevel(pp->xs) == tl) best = pp->xs;
    return best;
}

bool xdg_screen_origin(XdgSurface *xs, int *x, int *y) {
    *x = *y = 0;
    if (!xs || !xs->win) return false;
    if (xs->role == 2 && xs->pp) { *x = xs->pp->sx; *y = xs->pp->sy; return true; }
    if (xs->role == 1 && xs->tl) {
        int l = 0, t = 0;
        fairy_window_decor(xs->win, &l, &t, NULL, NULL);
        *x = xs->tl->ox + l;
        *y = xs->tl->oy + t;
        return true;
    }
    return false;
}

/* ---------------------------------------------------------------- the window and the copy */

static void view_unmap(XdgSurface *xs, const char *what) {
    seat_forget(xs);
    popups_of_dismiss(xs);
    if (xs->win) {
        plog("client %d: the %s closes after %u frames", xs->c->num, what, xs->frames);
        fairy_window_destroy(xs->win);
        xs->win = NULL;
        xs->win_id = 0;
    }
    xs->buf_w = xs->buf_h = 0;
    xs->frames = 0;
    xs->initial_sent = false;                               /* unmapped: the next commit starts over with an initial configure */
    xs->acked_any = false;
    xs->sent_serial = xs->acked_serial = 0;
}

static void toplevel_unmap(Toplevel *tl) {
    if (!tl->xs) return;
    char what[96];
    snprintf(what, sizeof what, "window \"%s\"", title_of(tl));
    view_unmap(tl->xs, what);
    tl->cfg_valid = tl->want_cfg = false;
    tl->minimized = false;
}

static bool window_create(Toplevel *tl, int w, int h, int ws) {
    XdgSurface *xs = tl->xs;
    unsigned flags = FW_RESIZABLE;
    if (tl->min_w > 0 && tl->min_w == tl->max_w && tl->min_h > 0 && tl->min_h == tl->max_h) flags = 0;   /* a fixed size */
    int mode = tl->deco_mode ? tl->deco_mode : xs->s->kde_mode;
    if (mode != 2) flags |= FW_NO_DECOR;
    if (ws > 1) flags |= FW_HIDPI;
    FairyWindow *win = fairy_window_create(B.fd, w, h, title_of(tl), flags);
    if (!win) { plog("client %d: fairyd made no window for \"%s\" (%dx%d)", tl->c->num, title_of(tl), w, h); return false; }
    fairy_window_set_user(win, xs);
    xs->win = win;
    xs->win_id = fairy_window_id(win);
    xs->buf_w = w;
    xs->buf_h = h;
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
    plog("client %d: window %u \"%s\", %dx%d, %s%s", tl->c->num, xs->win_id, title_of(tl), w, h,
         mode == 2 ? "with a frame" : "without a frame", ws > 1 ? ", hi-dpi" : "");
    if (tl->want_state) { fairy_window_set_state(win, tl->want_state); tl->want_state = 0; }
    return true;
}

/* Copies the rectangle d of the buffer (buffer pixels) into the window: the window shows the geometry g (surface units) of a buffer at scale sc. */
static void copy_buffer(XdgSurface *xs, Buffer *b, int sc, Rect g, Rect d) {
    int bw, bh, stride;
    uint32_t *dst = fairy_window_pixels(xs->win, &bw, &bh, &stride);
    int ws = fairy_window_scale(xs->win);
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
    fairy_window_commit(xs->win, lx0, ly0, lx1 - lx0, ly1 - ly0);
}

/* The window geometry of a buffer at scale sc, cut to the surface. */
static Rect geometry_of(XdgSurface *xs, Buffer *b, int sc) {
    int lw = b->w / sc, lh = b->h / sc;
    Rect g = xs->geom_set ? xs->geom : (Rect){ 0, 0, lw, lh };
    int64_t gx0 = g.x < 0 ? 0 : g.x, gy0 = g.y < 0 ? 0 : g.y;
    int64_t gx1 = (int64_t)g.x + g.w > lw ? lw : (int64_t)g.x + g.w, gy1 = (int64_t)g.y + g.h > lh ? lh : (int64_t)g.y + g.h;
    if (gx1 <= gx0 || gy1 <= gy0) { gx0 = gy0 = 0; gx1 = lw; gy1 = lh; }
    return (Rect){ (int32_t)gx0, (int32_t)gy0, (int32_t)(gx1 - gx0), (int32_t)(gy1 - gy0) };
}

/* The new pixels into the window: a plain copy, or for a surface with subsurfaces the whole tree from its stores. */
static void view_fill(XdgSurface *xs, Buffer *b, int sc, Rect g, Rect d, bool full) {
    Surface *s = xs->s;
    if (s->nstack > 1) {
        sub_store(s, b);
        xdg_show_composite(xs);
        return;
    }
    copy_buffer(xs, b, sc, g, full ? (Rect){ 0, 0, b->w, b->h } : d);
}

void xdg_show_composite(XdgSurface *xs) {
    if (!xs || !xs->win || !xs->s) return;
    Surface *s = xs->s;
    int sc = s->scale > 0 ? s->scale : 1;
    Rect g = xs->geom_set ? xs->geom : (Rect){ 0, 0, s->buf_w / sc, s->buf_h / sc };
    if (g.w < 1 || g.h < 1) return;
    int bw, bh, stride;
    uint32_t *dst = fairy_window_pixels(xs->win, &bw, &bh, &stride);
    sub_compose(s, dst, bw, bh, stride, fairy_window_scale(xs->win), g);
    fairy_window_commit(xs->win, 0, 0, 0, 0);
}

static void toplevel_show(Toplevel *tl, Buffer *b, Rect dmg, bool any) {
    XdgSurface *xs = tl->xs;
    Surface *s = xs->s;
    int sc = s->scale > 0 ? s->scale : 1;
    if (b->w / sc < 1 || b->h / sc < 1) return;
    Rect g = geometry_of(xs, b, sc);
    int ws = (sc == B.scale && B.scale > 1) ? B.scale : 1;
    bool full = !any;
    if (!xs->win) {
        if (xs->create_retry && (int32_t)(now_ms() - xs->create_retry) < 0) return;
        if (!window_create(tl, g.w, g.h, ws)) { xs->create_retry = now_ms() + 10000; if (!xs->create_retry) xs->create_retry = 1; return; }
        xs->create_retry = 0;
        full = true;
    } else if (g.w != xs->buf_w || g.h != xs->buf_h) {
        if (fairy_window_resize(xs->win, g.w, g.h) < 0) { plog("client %d: no buffer of %dx%d for its window", tl->c->num, g.w, g.h); return; }
        xs->buf_w = g.w;
        xs->buf_h = g.h;
        full = true;
    }
    if ((g.w != tl->fcw || g.h != tl->fch) && tl->fstate == FS_NORMAL && xs->acked_serial == xs->sent_serial && !tl->want_cfg) {
        plog("client %d: the window \"%s\" takes the size the client chose, %dx%d (was %dx%d)", tl->c->num, title_of(tl), g.w, g.h, tl->fcw, tl->fch);
        fairy_window_move(xs->win, tl->ox, tl->oy, g.w, g.h);
        tl->fcw = g.w;
        tl->fch = g.h;
    }
    view_fill(xs, b, sc, g, dmg, full);
    if (++xs->frames == 1) plog("client %d: the first frame of \"%s\": buffer %dx%d at scale %d, window geometry %d,%d %dx%d", tl->c->num, title_of(tl),
                                b->w, b->h, sc, g.x, g.y, g.w, g.h);
}

/* ---------------------------------------------------------------- popups */

static int side_x(uint32_t a) { return a == 3 || a == 5 || a == 6 ? -1 : a == 4 || a == 7 || a == 8 ? 1 : 0; }   /* left, right */
static int side_y(uint32_t a) { return a == 1 || a == 5 || a == 7 ? -1 : a == 2 || a == 6 || a == 8 ? 1 : 0; }   /* top, bottom */

/* One axis of the positioner: the anchor point on the anchor rectangle, the popup on the gravity's side of it, the offset. */
static int axis_place(int a_lo, int a_len, int aside, int gside, int size, int off) {
    int ap = aside < 0 ? a_lo : aside > 0 ? a_lo + a_len : a_lo + a_len / 2;
    int p = gside < 0 ? ap - size : gside > 0 ? ap : ap - size / 2;
    return p + off;
}

/* The adjustments the client allows on one axis, in xdg-shell's order: flip (keep the flipped place only if it fits), slide, resize. */
static void axis_constrain(int *p, int *size, int lo, int hi, int a_lo, int a_len, int aside, int gside, int off, bool flip, bool slide, bool resize) {
    if (*p >= lo && *p + *size <= hi) return;
    if (flip) {
        int q = axis_place(a_lo, a_len, -aside, -gside, *size, -off);
        if (q >= lo && q + *size <= hi) { *p = q; return; }
    }
    if (slide) {
        if (*p + *size > hi) *p = hi - *size;
        if (*p < lo) *p = lo;
        if (*p >= lo && *p + *size <= hi) return;
    }
    if (resize) {
        int a = *p > lo ? *p : lo, b = *p + *size < hi ? *p + *size : hi;
        if (b > a) { *p = a; *size = b - a; }
    }
}

static void popup_place(Popup *pp) {
    Positioner *ps = &pp->pos;
    int px = 0, py = 0;
    xdg_screen_origin(pp->parent, &px, &py);
    int lo_x = B.work_x - px, hi_x = B.work_x + B.work_w - px, lo_y = B.work_y - py, hi_y = B.work_y + B.work_h - py;
    int w = ps->w, h = ps->h;
    int ax = side_x(ps->anchor), ay = side_y(ps->anchor), gx = side_x(ps->gravity), gy = side_y(ps->gravity);
    int x = axis_place(ps->anchor_rect.x, ps->anchor_rect.w, ax, gx, w, ps->off_x);
    int y = axis_place(ps->anchor_rect.y, ps->anchor_rect.h, ay, gy, h, ps->off_y);
    axis_constrain(&x, &w, lo_x, hi_x, ps->anchor_rect.x, ps->anchor_rect.w, ax, gx, ps->off_x, ps->constraint & FLIP_X, ps->constraint & SLIDE_X,
                   ps->constraint & RESIZE_X);
    axis_constrain(&y, &h, lo_y, hi_y, ps->anchor_rect.y, ps->anchor_rect.h, ay, gy, ps->off_y, ps->constraint & FLIP_Y, ps->constraint & SLIDE_Y,
                   ps->constraint & RESIZE_Y);
    pp->place = (Rect){ x, y, w, h };
    pp->sx = px + x;
    pp->sy = py + y;
}

static void popup_configure(Popup *pp) {
    XdgSurface *xs = pp->xs;
    if (!xs || pp->done || pp->c->dead) return;
    wl_send(pp->c, pp->obj->id, 0, "iiii", pp->place.x, pp->place.y, pp->place.w, pp->place.h);
    uint32_t serial = next_serial();
    wl_send(pp->c, xs->obj->id, 0, "u", serial);
    xs->sent_serial = serial;
    pp->placed = true;
}

static void popup_show(Popup *pp, Buffer *b, Rect dmg, bool any) {
    XdgSurface *xs = pp->xs;
    Surface *s = xs->s;
    int sc = s->scale > 0 ? s->scale : 1;
    if (b->w / sc < 1 || b->h / sc < 1) return;
    Rect g = geometry_of(xs, b, sc);
    int ws = (sc == B.scale && B.scale > 1) ? B.scale : 1;
    bool full = !any;
    if (!xs->win) {
        if (!pp->parent || !pp->parent->win) return;         /* its parent is not on the screen (any more) */
        unsigned flags = FW_POPUP | FW_NO_DECOR | FW_SKIP_TASKS | (ws > 1 ? FW_HIDPI : 0);
        FairyWindow *win = fairy_window_create_at(B.fd, pp->sx, pp->sy, g.w, g.h, "", flags, pp->parent->win);
        if (!win) { plog("client %d: fairyd made no popup window (%dx%d)", pp->c->num, g.w, g.h); return; }
        fairy_window_set_user(win, xs);
        xs->win = win;
        xs->win_id = fairy_window_id(win);
        xs->buf_w = g.w;
        xs->buf_h = g.h;
        full = true;
        plog("client %d: popup %u at %d,%d (%d,%d from its parent), %dx%d%s", pp->c->num, xs->win_id, pp->sx, pp->sy, pp->place.x, pp->place.y,
             g.w, g.h, pp->grab ? ", with a grab" : "");
        if (pp->grab) seat_keyboard_moved(root_toplevel(xs));
    } else if (g.w != xs->buf_w || g.h != xs->buf_h || pp->reposition_pending) {
        if ((g.w != xs->buf_w || g.h != xs->buf_h) && fairy_window_resize(xs->win, g.w, g.h) < 0) return;
        fairy_window_move(xs->win, pp->sx, pp->sy, g.w, g.h);
        xs->buf_w = g.w;
        xs->buf_h = g.h;
        pp->reposition_pending = false;
        full = true;
    }
    view_fill(xs, b, sc, g, dmg, full);
    xs->frames++;
}

/* popup_done for pp and every popup above it (its children, theirs, ...), topmost first; their windows go at once. */
static void popup_dismiss(Popup *pp) {
    if (!pp || pp->done) return;
    for (int round = 0; round < 64; round++) {               /* children first: the newest popup whose parent is pp, until none is left */
        Popup *child = NULL;
        for (Popup *q = B.popups; q; q = q->next) if (!q->done && q->parent == pp->xs && q->xs) child = q;
        if (!child) break;
        popup_dismiss(child);
    }
    pp->done = true;
    Toplevel *root = root_toplevel(pp->xs);
    if (pp->xs && pp->xs->win) {
        seat_forget(pp->xs);
        fairy_window_destroy(pp->xs->win);
        pp->xs->win = NULL;
        pp->xs->win_id = 0;
    }
    if (!pp->c->dead) wl_send(pp->c, pp->obj->id, 1, "");     /* popup_done */
    if (pp->grab && root) seat_keyboard_moved(root);
}

void popup_fairy_close(Popup *pp) {
    plog("client %d: popup %u dismissed", pp->c->num, pp->xs ? pp->xs->win_id : 0);
    popup_dismiss(pp);
}

static void popups_of_dismiss(XdgSurface *parent) {
    for (int round = 0; round < 256; round++) {
        Popup *child = NULL;
        for (Popup *q = B.popups; q; q = q->next) if (!q->done && q->parent == parent) child = q;
        if (!child) return;
        popup_dismiss(child);
    }
}

static void popup_destroy(Client *c, Obj *o) {
    (void)c;
    Popup *pp = o->data;
    Toplevel *root = root_toplevel(pp->xs);
    popups_of_dismiss(pp->xs);                               /* a client should destroy the topmost first; the ones above go with it anyway */
    if (pp->xs) {
        if (pp->xs->win) {
            seat_forget(pp->xs);
            fairy_window_destroy(pp->xs->win);
            pp->xs->win = NULL;
            pp->xs->win_id = 0;
        }
        pp->xs->pp = NULL;
        pp->xs->role = 0;
    }
    for (Popup **pp2 = &B.popups; *pp2; pp2 = &(*pp2)->next)
        if (*pp2 == pp) { *pp2 = pp->next; break; }
    for (Popup *q = B.popups; q; q = q->next) if (q->parent == pp->xs) q->parent = NULL;
    if (pp->grab && root) seat_keyboard_moved(root);
    free(pp);
}

static void popup_handle(Client *c, Obj *o, int op, Arg *a) {
    Popup *pp = o->data;
    switch (op) {
    case 0: obj_destroy(c, o); break;
    case 1:                                                  /* grab(seat, serial) */
        if (!arg_obj(c, a[0].u, &if_wl_seat, false)) return;
        if (pp->xs && pp->xs->initial_sent) { post_error(c, o->id, POPUP_INVALID_GRAB, "grab after the popup was mapped"); return; }
        if (!input_serial_recent(c, a[1].u)) plog("client %d: a popup grab with serial %u, not one of its recent input events (kept)", c->num, a[1].u);
        pp->grab = true;
        break;
    case 2: {                                                /* reposition(positioner, token) */
        Obj *po = arg_obj(c, a[0].u, &if_xdg_positioner, false);
        if (!po) return;
        Positioner *ps = po->data;
        if (ps->w <= 0 || ps->h <= 0 || ps->anchor_rect.w <= 0 || ps->anchor_rect.h <= 0) { post_error(c, 1, WL_DISPLAY_INVALID_OBJECT, "an incomplete positioner"); return; }
        pp->pos = *ps;
        if (pp->done) return;
        popup_place(pp);
        if (o->version >= 3) wl_send(c, o->id, 2, "u", a[1].u);   /* repositioned */
        pp->reposition_pending = true;
        popup_configure(pp);
        break;
    }
    }
}

/* ---------------------------------------------------------------- commits */

void xdg_surface_commit(XdgSurface *xs, bool attached, Buffer *b, Rect dmg, bool any) {
    Client *c = xs->c;
    if (xs->p_geom_set) { xs->geom = xs->p_geom; xs->geom_set = true; xs->p_geom_set = false; }
    if (xs->role == 0) {
        if (attached && b) post_error(c, xs->obj->id, XS_NOT_CONSTRUCTED, "a buffer on an xdg_surface that has no role yet");
        return;
    }
    if (xs->role == 2) {
        Popup *pp = xs->pp;
        if (!pp || pp->done) return;
        if (!xs->initial_sent) {
            if (attached && b) { post_error(c, xs->obj->id, XS_UNCONFIGURED_BUFFER, "a buffer was attached before the first configure"); return; }
            xs->initial_sent = true;
            surface_send_enter(xs->s);
            if (!pp->parent || !pp->parent->win) { popup_dismiss(pp); return; }   /* nothing on the screen to put it next to */
            popup_place(pp);
            popup_configure(pp);
            return;
        }
        if (!attached) return;
        if (!b) { popup_dismiss(pp); return; }
        if (!xs->acked_any) { post_error(c, xs->obj->id, XS_UNCONFIGURED_BUFFER, "a buffer before the first configure was acknowledged"); return; }
        popup_show(pp, b, dmg, any);
        return;
    }
    if (!xs->tl) return;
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
    if (xs->pp) popup_dismiss(xs->pp);
    xs->s = NULL;
}

/* ---------------------------------------------------------------- xdg_toplevel */

static void toplevel_destroy(Client *c, Obj *o) {
    (void)c;
    Toplevel *tl = o->data;
    toplevel_unmap(tl);
    for (Toplevel **pp = &B.toplevels; *pp; pp = &(*pp)->next)
        if (*pp == tl) { *pp = tl->next; break; }
    if (B.focus_tl == tl) B.focus_tl = NULL;
    if (tl->xs) { tl->xs->tl = NULL; tl->xs->role = 0; }
    if (tl->deco) tl->deco->data = NULL;
    free(tl);
}

static void toplevel_handle(Client *c, Obj *o, int op, Arg *a) {
    Toplevel *tl = o->data;
    XdgSurface *xs = tl->xs;
    switch (op) {
    case 0: obj_destroy(c, o); break;
    case 1: if (a[0].u) arg_obj(c, a[0].u, &if_xdg_toplevel, false); break;    /* set_parent: dialogs come with FM_SET_PARENT (later) */
    case 2:
        title_copy(tl->title, sizeof tl->title, a[0].s);
        if (xs && xs->win) fairy_window_set_title(xs->win, tl->title);
        break;
    case 3: title_copy(tl->app_id, sizeof tl->app_id, a[0].s); break;
    case 4: break;                                           /* show_window_menu: Fairies has none to show */
    case 5:                                                  /* move(seat, serial) */
        if (!arg_obj(c, a[0].u, &if_wl_seat, false)) return;
        if (xs && xs->win && input_serial_recent(c, a[1].u)) { plog("client %d: \"%s\" asks to be moved", c->num, title_of(tl)); fairy_window_begin_move(xs->win); }
        break;
    case 6: {                                                /* resize(seat, serial, edges) */
        if (!arg_obj(c, a[0].u, &if_wl_seat, false)) return;
        uint32_t e = a[2].u;
        if (e == 0 || e == 3 || e == 7 || e == 11 || e > 10) { post_error(c, o->id, TL_INVALID_RESIZE_EDGE, "resize edge %u", e); return; }
        if (xs && xs->win && input_serial_recent(c, a[1].u)) fairy_window_begin_resize(xs->win, e);
        break;
    }
    case 7: case 8:
        if (a[0].i < 0 || a[1].i < 0) { post_error(c, o->id, TL_INVALID_SIZE, "a negative size %dx%d", a[0].i, a[1].i); break; }
        if (op == 7) { tl->max_w = a[0].i; tl->max_h = a[1].i; break; }
        tl->min_w = a[0].i;
        tl->min_h = a[1].i;
        if (xs && xs->win && (tl->min_w != tl->sent_min_w || tl->min_h != tl->sent_min_h)) {   /* GTK repeats it every frame */
            fairy_window_set_minsize(xs->win, tl->min_w > 0 ? tl->min_w : 1, tl->min_h > 0 ? tl->min_h : 1);
            tl->sent_min_w = tl->min_w;
            tl->sent_min_h = tl->min_h;
        }
        break;
    case 9: case 10: case 13: {
        unsigned st = op == 9 ? FS_MAXIMIZED : op == 10 ? FS_NORMAL : FS_MINIMIZED;
        if (xs && xs->win) fairy_window_set_state(xs->win, st);
        else if (st != FS_NORMAL) tl->want_state = st;
        else tl->want_state = 0;
        if (op != 13) toplevel_configure(tl, CFG_FORCE);         /* the answer to (un)maximize is a configure, whatever fairyd decides */
        break;
    }
    case 11: if (a[0].u) arg_obj(c, a[0].u, &if_wl_output, false); /* fall through */
    case 12: toplevel_configure(tl, CFG_FORCE); break;           /* fullscreen: not in Fairies yet (W4); the configure says so */
    }
}

/* ---------------------------------------------------------------- xdg_positioner */

static void positioner_handle(Client *c, Obj *o, int op, Arg *a) {
    Positioner *ps = o->data;
    switch (op) {
    case 0: obj_destroy(c, o); break;
    case 1:
        if (a[0].i <= 0 || a[1].i <= 0) { post_error(c, o->id, POS_INVALID_INPUT, "a size of %dx%d", a[0].i, a[1].i); return; }
        ps->w = a[0].i; ps->h = a[1].i;
        break;
    case 2:
        if (a[2].i < 0 || a[3].i < 0) { post_error(c, o->id, POS_INVALID_INPUT, "an anchor rectangle of %dx%d", a[2].i, a[3].i); return; }
        ps->anchor_rect = (Rect){ a[0].i, a[1].i, a[2].i, a[3].i };
        break;
    case 3: if (a[0].u > 8) { post_error(c, o->id, POS_INVALID_INPUT, "anchor %u", a[0].u); return; } ps->anchor = a[0].u; break;
    case 4: if (a[0].u > 8) { post_error(c, o->id, POS_INVALID_INPUT, "gravity %u", a[0].u); return; } ps->gravity = a[0].u; break;
    case 5: ps->constraint = a[0].u; break;
    case 6: ps->off_x = a[0].i; ps->off_y = a[1].i; break;
    case 7: ps->reactive = true; break;
    case 8: ps->parent_w = a[0].i; ps->parent_h = a[1].i; break;
    case 9: break;                                           /* set_parent_configure */
    }
}

static void positioner_destroy(Client *c, Obj *o) { (void)c; free(o->data); }

/* ---------------------------------------------------------------- xdg_surface */

static void xdg_surface_destroy(Client *c, Obj *o) {
    XdgSurface *xs = o->data;
    if (xs->tl) {                                           /* the client should have destroyed the role first; the window goes anyway */
        Toplevel *tl = xs->tl;
        toplevel_unmap(tl);
        tl->xs = NULL;
        xs->tl = NULL;
        (void)c;
    }
    if (xs->pp) {
        Popup *pp = xs->pp;
        popup_dismiss(pp);
        pp->xs = NULL;
        xs->pp = NULL;
    }
    for (Popup *q = B.popups; q; q = q->next) if (q->parent == xs) q->parent = NULL;
    seat_forget(xs);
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
        if (!xs->s) { post_error(c, o->id, XS_NOT_CONSTRUCTED, "its wl_surface is gone"); return; }
        Obj *parent = NULL;
        if (a[1].u && !(parent = arg_obj(c, a[1].u, &if_xdg_surface, true))) return;
        Obj *po = arg_obj(c, a[2].u, &if_xdg_positioner, false);
        if (!po) return;
        Positioner *ps = po->data;
        if (ps->w <= 0 || ps->h <= 0 || ps->anchor_rect.w <= 0 || ps->anchor_rect.h <= 0) {
            post_error(c, xs->wm_id, WM_INVALID_POSITIONER, "a positioner without a size or an anchor rectangle");
            return;
        }
        Popup *pp = calloc(1, sizeof *pp);
        if (!pp) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        pp->c = c;
        pp->xs = xs;
        pp->parent = parent ? parent->data : NULL;
        pp->pos = *ps;
        pp->obj = obj_new(c, a[0].u, &if_xdg_popup, o->version, popup_handle, pp, popup_destroy);
        if (!pp->obj) { free(pp); return; }
        xs->role = 2;
        xs->pp = pp;
        Popup **tail = &B.popups;
        while (*tail) tail = &(*tail)->next;
        *tail = pp;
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
    case 1: {
        Positioner *ps = calloc(1, sizeof *ps);
        if (!ps) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        if (!obj_new(c, a[0].u, &if_xdg_positioner, o->version, positioner_handle, ps, positioner_destroy)) free(ps);
        break;
    }
    case 2: {
        Surface *s = surface_from(c, a[1].u);
        if (!s) return;
        if (s->xs || s->cursor || s->sub) { post_error(c, o->id, WM_ROLE, "wl_surface@%u already has a role", a[1].u); return; }
        if (s->has_buffer) { post_error(c, o->id, WM_INVALID_SURFACE_STATE, "wl_surface@%u already has a buffer", a[1].u); return; }
        XdgSurface *xs = calloc(1, sizeof *xs);
        if (!xs) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        xs->c = c;
        xs->s = s;
        xs->wm_id = o->id;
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
    if (tl->xs && tl->xs->win) plog("client %d: decoration mode %d asked for a window already shown; its frame stays as it was made", c->num, tl->deco_mode);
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

/* ---------------------------------------------------------------- xdg-activation: a program asks for another window (its own) to come forward */

typedef struct { uint32_t sid; uint64_t sserial; bool committed; char token[24]; } Token;

static uint32_t g_token_counter;

static void token_destroy(Client *c, Obj *o) { (void)c; free(o->data); }

static void token_handle(Client *c, Obj *o, int op, Arg *a) {
    Token *t = o->data;
    switch (op) {
    case 0: if (!arg_obj(c, a[1].u, &if_wl_seat, false)) return; break;     /* set_serial(serial, seat) */
    case 1: break;                                               /* set_app_id */
    case 2: { Surface *s = surface_from(c, a[0].u); if (s) { t->sid = s->obj->id; t->sserial = s->obj->serial; } break; }
    case 3:                                                      /* commit: a token that names nothing secret, only a number */
        if (t->committed) return;
        t->committed = true;
        snprintf(t->token, sizeof t->token, "parsee-%u-%u", (unsigned)now_ms(), ++g_token_counter);
        wl_send(c, o->id, 0, "s", t->token);
        break;
    case 4: obj_destroy(c, o); break;
    }
}

static void activation_handle(Client *c, Obj *o, int op, Arg *a) {
    switch (op) {
    case 0: obj_destroy(c, o); break;
    case 1: {
        Token *t = calloc(1, sizeof *t);
        if (!t) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        if (!obj_new(c, a[0].u, &if_xdg_activation_token_v1, 1, token_handle, t, token_destroy)) free(t);
        break;
    }
    case 2: {                                                    /* activate(token, surface): a token of ours, for a toplevel on the screen */
        Surface *s = surface_from(c, a[1].u);
        if (!s) return;
        if (strncmp(a[0].s, "parsee-", 7)) { plog("client %d: activation with a token not ours, ignored", c->num); return; }
        XdgSurface *xs = s->xs;
        Toplevel *tl = xs ? root_toplevel(xs) : NULL;
        if (tl && tl->xs && tl->xs->win) {
            plog("client %d: \"%s\" comes forward (xdg-activation)", c->num, title_of(tl));
            fairy_window_activate(B.fd, tl->xs->win_id);
        }
        break;
    }
    }
}

void xdg_activation_bind(Client *c, Obj *o) { (void)c; o->handle = activation_handle; }
