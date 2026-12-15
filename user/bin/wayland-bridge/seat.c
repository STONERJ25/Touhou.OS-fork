/* The seat: wl_pointer and wl_keyboard fed by Fairies' input, the pointer's image (wl_pointer.set_cursor and wp_cursor_shape_v1).
 *
 * Keys: Fairies' codes are PS/2 set-1 codes, which are Linux's evdev codes (what wl_keyboard.key carries) for every key without the 0x80 bit; the
 * eighteen E0 keys go through a table. Fairies' repeats are dropped: Wayland clients repeat by themselves, at the rate and delay of repeat_info, which
 * say what the kernel does for the USB keyboards (500 ms, then one every 33 ms). The keymap is the hand-written US one (keymap.h), written once into a
 * file beside the socket and handed to every keyboard as a read-only descriptor; the bridge keeps the modifier masks itself (Shift 1, Lock 2,
 * Control 4, Mod1 8, Mod2 16, Mod4 64), from the bits Fairies puts in every key and pointer event plus Num Lock, which it follows by the key.
 * fairyd gives the keyboard to toplevel windows only (popups never take the focus): the keys of a toplevel go to the topmost popup over it that
 * holds a grab (a menu), else to the toplevel (keyboard_target).
 *
 * The pointer: a client sets its image with a cursor surface (every measured toolkit does); the image is handed to fairyd for the window under the
 * pointer (FM_SET_CURSOR_IMAGE, premultiplied ARGB with its hot spot), and a null surface hides the pointer. wp_cursor_shape_v1's names map onto
 * Fairies' own shapes. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "bridge.h"
#include "keymap.h"

#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111
#define BTN_MIDDLE 0x112

enum { PTR_ENTER = 0, PTR_LEAVE, PTR_MOTION, PTR_BUTTON, PTR_AXIS, PTR_FRAME, PTR_AXIS_SOURCE, PTR_AXIS_STOP, PTR_AXIS_DISCRETE, PTR_AXIS_VALUE120 };
enum { KB_KEYMAP = 0, KB_ENTER, KB_LEAVE, KB_KEY, KB_MODIFIERS, KB_REPEAT_INFO };

void noop_handle(Client *c, Obj *o, int op, Arg *a) { (void)c; (void)o; (void)op; (void)a; }
void destroy_on_0(Client *c, Obj *o, int op, Arg *a) { (void)a; if (op == 0) obj_destroy(c, o); }

/* ---------------------------------------------------------------- input serials: what set_selection, grabs and moves are checked against */

void input_serial_note(Client *c, uint32_t serial) {
    c->input_serials[c->input_next] = serial;
    c->input_next = (c->input_next + 1) % (int)(sizeof c->input_serials / sizeof c->input_serials[0]);
}

bool input_serial_recent(Client *c, uint32_t serial) {
    if (!serial) return false;
    for (unsigned i = 0; i < sizeof c->input_serials / sizeof c->input_serials[0]; i++) if (c->input_serials[i] == serial) return true;
    return false;
}

/* ---------------------------------------------------------------- the keymap file */

bool keymap_init(const char *path) {
    unlink(path);
    /* 0600 and then 0400: TouhouOS's open() checks the new file's own mode for the access it asks (POSIX and Linux grant the creating open its
     * access whatever the mode), so a file made read-only by the same open cannot be written through it */
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    size_t n = sizeof KEYMAP_TEXT, off = 0;                     /* with its terminating zero, as the protocol wants it */
    while (off < n) {
        ssize_t w = write(fd, KEYMAP_TEXT + off, n - off);
        if (w <= 0) { close(fd); return false; }
        off += (size_t)w;
    }
    close(fd);
    chmod(path, 0400);
    return true;
}

void keymap_fini(void) { unlink(B.keymap_path); }

static void keyboard_send_keymap(Client *c, Obj *kb) {
    int fd = open(B.keymap_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { plog("client %d: cannot open the keymap %s (errno %d)", c->num, B.keymap_path, errno); return; }
    wl_send(c, kb->id, KB_KEYMAP, "uhu", 1u, fd, (uint32_t)sizeof KEYMAP_TEXT);     /* 1: XKB text format V1 */
    if (kb->version >= 4) wl_send(c, kb->id, KB_REPEAT_INFO, "ii", 30, 500);
}

/* ---------------------------------------------------------------- helpers */

static uint32_t evdev_code(uint8_t code) {
    if (!(code & KEY_EXT)) return code;                          /* Esc 1 ... F12 88, the 102nd key 86 */
    switch (code) {
    case KEY_KPENTER: return 96;
    case KEY_RCTRL: return 97;
    case KEY_KPSLASH: return 98;
    case KEY_RALT: return 100;
    case KEY_HOME: return 102;
    case KEY_UP: return 103;
    case KEY_PAGEUP: return 104;
    case KEY_LEFT: return 105;
    case KEY_RIGHT: return 106;
    case KEY_END: return 107;
    case KEY_DOWN: return 108;
    case KEY_PAGEDOWN: return 109;
    case KEY_INSERT: return 110;
    case KEY_DELETE: return 111;
    case KEY_POWER: return 116;
    case KEY_LSUPER: return 125;
    case KEY_RSUPER: return 126;
    case KEY_MENU: return 127;
    }
    return 0;
}

static void send_modifiers(Client *c, bool force) {
    uint8_t m = B.last_mods;
    uint32_t dep = (m & MOD_SHIFT ? 1u : 0) | (m & MOD_CTRL ? 4u : 0) | (m & MOD_ALT ? 8u : 0) | (m & MOD_SUPER ? 64u : 0);
    uint32_t lock = (m & MOD_CAPS ? 2u : 0) | (B.numlock ? 16u : 0);
    if (!force && c->mods_sent && dep == c->mods_dep && lock == c->mods_lock) return;
    uint32_t serial = next_serial();
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_keyboard) wl_send(c, id, KB_MODIFIERS, "uuuuu", serial, dep, 0u, lock, 0u);
    }
    c->mods_dep = dep;
    c->mods_lock = lock;
    c->mods_sent = true;
}

static void keyboard_enter(XdgSurface *xs, Obj *only) {
    Client *c = xs->c;
    Surface *s = xs->s;
    if (!s) return;
    if (!only) data_offer_to(c);                                 /* the selection comes before the keyboard, as Wayland has it */
    uint32_t serial = next_serial();
    input_serial_note(c, serial);
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_keyboard && (!only || o == only)) wl_send(c, id, KB_ENTER, "uoa", serial, s->obj->id, 0u, (const void *)NULL);
    }
    send_modifiers(c, true);
}

static void keyboard_leave(XdgSurface *xs) {
    Client *c = xs->c;
    Surface *s = xs->s;
    if (!s) return;
    uint32_t serial = next_serial();
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_keyboard) wl_send(c, id, KB_LEAVE, "uo", serial, s->obj->id);
    }
}

static void pointer_frame_all(Client *c) {
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_pointer && o->version >= 5) wl_send(c, id, PTR_FRAME, "");
    }
}

static void pointer_enter(Client *c, Surface *s, int32_t fx, int32_t fy) {
    uint32_t serial = next_serial();
    input_serial_note(c, serial);
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_pointer) wl_send(c, id, PTR_ENTER, "uoff", serial, s->obj->id, fx, fy);
    }
    pointer_frame_all(c);
}

static void pointer_leave(Client *c, Surface *s) {
    uint32_t serial = next_serial();
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_pointer) wl_send(c, id, PTR_LEAVE, "uo", serial, s->obj->id);
    }
    pointer_frame_all(c);
}

/* ---------------------------------------------------------------- the keyboard */

static void keyboard_to(XdgSurface *target) {
    if (B.kbd_xs == target) return;
    if (B.kbd_xs) keyboard_leave(B.kbd_xs);
    B.kbd_xs = target;
    if (target) keyboard_enter(target, NULL);
}

void seat_focus(Toplevel *tl, bool gained) {
    if (gained) {
        B.focus_tl = tl;
        keyboard_to(keyboard_target(tl));
    } else if (B.focus_tl == tl) {
        B.focus_tl = NULL;
        keyboard_to(NULL);
    }
}

void seat_keyboard_moved(Toplevel *tl) {
    if (tl && B.focus_tl == tl) keyboard_to(keyboard_target(tl));
}

void seat_key(Toplevel *tl, const FeKey *k) {
    B.last_mods = k->mods;
    if (k->code == KEY_NUMLOCK && k->down == 1) B.numlock = !B.numlock;
    if (k->down == 2) return;                                    /* a repeat: the client makes its own */
    uint32_t code = evdev_code(k->code);
    if (!code) return;
    if (B.focus_tl != tl) seat_focus(tl, true);
    XdgSurface *xs = keyboard_target(tl);
    if (!xs) return;
    keyboard_to(xs);
    Client *c = xs->c;
    uint32_t serial = next_serial(), t = now_ms();
    input_serial_note(c, serial);
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_keyboard) wl_send(c, id, KB_KEY, "uuuu", serial, t, code, k->down ? 1u : 0u);
    }
    send_modifiers(c, false);
}

/* ---------------------------------------------------------------- the pointer */

void seat_pointer(XdgSurface *xs, const FePointer *p) {
    Client *c = xs->c;
    if (!xs->s) return;
    B.last_mods = p->mods;
    int gx = xs->geom_set ? xs->geom.x : 0, gy = xs->geom_set ? xs->geom.y : 0;
    int x = p->x + gx, y = p->y + gy;                            /* in the window's root surface */
    Surface *s = xs->s;
    int sx = x, sy = y;
    if (xs->s->nstack > 1) sub_hit(xs->s, x, y, &s, &sx, &sy);    /* a subsurface under the pointer has it */
    int32_t fx = sx * 256, fy = sy * 256;                        /* surface coordinates, 24.8 fixed point */
    if (p->kind == FP_LEAVE) {
        if (B.ptr_xs == xs) { if (B.ptr_surf) pointer_leave(c, B.ptr_surf); B.ptr_xs = NULL; B.ptr_surf = NULL; }
        return;
    }
    bool held = p->buttons != 0 && p->kind != FP_PRESS;          /* an implicit grab keeps the surface the press went to */
    if (B.ptr_xs != xs || (B.ptr_surf != s && !held)) {
        if (B.ptr_xs && B.ptr_surf) pointer_leave(B.ptr_xs->c, B.ptr_surf);
        B.ptr_xs = xs;
        B.ptr_surf = s;
        B.cursor_surf = NULL;                                    /* a new enter: the client sets its pointer again */
        pointer_enter(c, s, fx, fy);
        B.ptr_fx = fx;
        B.ptr_fy = fy;
        if (p->kind == FP_ENTER || p->kind == FP_MOVE) return;   /* enter carries the position */
    } else if (p->kind == FP_ENTER) {
        return;
    }
    if (held && B.ptr_surf != s) {                               /* keep the coordinates in the grabbed surface's own system */
        s = B.ptr_surf;
        int ox = 0, oy = 0;
        for (Surface *q = s; q && q->sub; q = q->sub->parent) { ox += q->sub->x; oy += q->sub->y; }
        fx = (x - ox) * 256;
        fy = (y - oy) * 256;
    }
    uint32_t t = now_ms();
    /* fairyd sends motion at most every 8 ms, so the last one before a press may not have come: the client (which places a menu at the pointer)
     * hears the press's own position first */
    bool catch_up = p->kind != FP_MOVE && (fx != B.ptr_fx || fy != B.ptr_fy);
    B.ptr_fx = fx;
    B.ptr_fy = fy;
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (!o || o->iface != &if_wl_pointer) continue;
        if (catch_up) {
            wl_send(c, id, PTR_MOTION, "uff", t, fx, fy);
            if (o->version >= 5) wl_send(c, id, PTR_FRAME, "");
        }
        switch (p->kind) {
        case FP_MOVE:
            wl_send(c, id, PTR_MOTION, "uff", t, fx, fy);
            break;
        case FP_PRESS: case FP_RELEASE: {
            uint32_t btn = p->button & 1 ? BTN_LEFT : p->button & 2 ? BTN_RIGHT : p->button & 4 ? BTN_MIDDLE : 0;
            uint32_t serial = next_serial();
            input_serial_note(c, serial);
            if (btn) wl_send(c, id, PTR_BUTTON, "uuuu", serial, t, btn, p->kind == FP_PRESS ? 1u : 0u);
            break;
        }
        case FP_WHEEL: {
            int32_t notches = -p->wheel;                         /* Fairies: positive is up; Wayland: positive is down */
            if (o->version >= 5) wl_send(c, id, PTR_AXIS_SOURCE, "u", 0u);   /* a wheel */
            if (o->version >= 8) wl_send(c, id, PTR_AXIS_VALUE120, "ui", 0u, notches * 120);
            else if (o->version >= 5) wl_send(c, id, PTR_AXIS_DISCRETE, "ui", 0u, notches);
            wl_send(c, id, PTR_AXIS, "uuf", t, 0u, notches * 10 * 256);
            break;
        }
        }
        if (o->version >= 5) wl_send(c, id, PTR_FRAME, "");
    }
}

void seat_forget(XdgSurface *xs) {
    if (B.ptr_xs == xs) {
        if (B.ptr_surf && xs->s) pointer_leave(xs->c, B.ptr_surf);
        B.ptr_xs = NULL;
        B.ptr_surf = NULL;
        B.cursor_surf = NULL;
    }
    if (B.kbd_xs == xs) {
        keyboard_leave(xs);
        B.kbd_xs = NULL;
        Toplevel *tl = root_toplevel(xs);
        if (tl && B.focus_tl == tl && tl->xs != xs && tl->xs && tl->xs->win) {   /* a menu went: the keyboard goes back down */
            XdgSurface *next = keyboard_target(tl);
            if (next != xs) keyboard_to(next);
        }
    }
    if (B.focus_tl && B.focus_tl->xs == xs) B.focus_tl = NULL;
}

void seat_forget_surface(Surface *s) {
    if (B.ptr_surf == s) { B.ptr_surf = NULL; B.ptr_xs = NULL; }   /* the surface is going: no leave event can name it */
    if (B.ptr_xs && B.ptr_xs->s == s) { B.ptr_xs = NULL; B.ptr_surf = NULL; }
    if (B.kbd_xs && B.kbd_xs->s == s) B.kbd_xs = NULL;
    if (B.cursor_surf == s) B.cursor_surf = NULL;
}

/* ---------------------------------------------------------------- the pointer's image */

/* The window under the pointer, if it is this client's. */
static FairyWindow *pointer_window(Client *c) {
    return B.ptr_xs && B.ptr_xs->c == c && B.ptr_xs->win ? B.ptr_xs->win : NULL;
}

/* The cursor surface's image (kept by sub_store at every commit: set_cursor may come before or after it) to the window under the pointer. */
static void cursor_upload(Surface *s) {
    FairyWindow *win = pointer_window(s->c);
    if (!win) return;
    if (!s->has_buffer || !s->store) { fairy_window_set_cursor(win, FC_NONE); return; }
    int w = s->store_w < FAIRY_CURSOR_MAX ? s->store_w : FAIRY_CURSOR_MAX, h = s->store_h < FAIRY_CURSOR_MAX ? s->store_h : FAIRY_CURSOR_MAX;
    uint32_t *img = malloc((size_t)w * (size_t)h * 4);
    if (!img) return;
    for (int y = 0; y < h; y++) memcpy(img + (size_t)y * w, s->store + (size_t)y * s->store_w, (size_t)w * 4);
    int sc = s->scale > 0 ? s->scale : 1;
    if (fairy_window_set_cursor_image(win, img, w, h, B.cursor_hx * sc, B.cursor_hy * sc, sc) < 0) fairy_window_set_cursor(win, FC_ARROW);
    free(img);
}

void seat_cursor_committed(Surface *s, Buffer *b) {
    if (b) sub_store(s, b);
    if (s == B.cursor_surf && B.ptr_xs && B.ptr_xs->c == s->c) cursor_upload(s);
}

static void pointer_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 1) { obj_destroy(c, o); return; }
    Surface *s = NULL;                                           /* set_cursor(serial, surface, hotspot x, y) */
    if (a[1].u) {
        s = surface_from(c, a[1].u);
        if (!s) return;
        if (s->xs || s->sub) { post_error(c, o->id, 0, "wl_surface@%u already has another role", a[1].u); return; }
        s->cursor = true;
    }
    FairyWindow *win = pointer_window(c);
    if (!win) return;                                            /* not the pointer's client (any more): Wayland ignores it */
    B.cursor_surf = s;
    B.cursor_serial = s ? s->obj->serial : 0;
    B.cursor_hx = a[2].i;
    B.cursor_hy = a[3].i;
    if (!s) { fairy_window_set_cursor(win, FC_NONE); return; }
    if (s->has_buffer && s->store) cursor_upload(s);             /* else its image comes with its next commit (seat_cursor_committed) */
}

/* wp_cursor_shape_v1: the names of the CSS cursors onto Fairies' shapes */
static void cursor_shape_device_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) { obj_destroy(c, o); return; }
    uint32_t shape = a[1].u;                                     /* set_shape(serial, shape) */
    if (shape < 1 || shape > 34) { post_error(c, o->id, 1, "shape %u", shape); return; }
    static const unsigned char map[35] = {
        [1] = FC_ARROW, [2] = FC_ARROW, [3] = FC_ARROW, [4] = FC_HAND, [5] = FC_BUSY, [6] = FC_BUSY, [7] = FC_CROSS, [8] = FC_CROSS,
        [9] = FC_TEXT, [10] = FC_TEXT, [11] = FC_ARROW, [12] = FC_ARROW, [13] = FC_MOVE, [14] = FC_ARROW, [15] = FC_ARROW, [16] = FC_MOVE,
        [17] = FC_MOVE, [18] = FC_RESIZE_H, [19] = FC_RESIZE_V, [20] = FC_RESIZE_NESW, [21] = FC_RESIZE_NWSE, [22] = FC_RESIZE_V,
        [23] = FC_RESIZE_NWSE, [24] = FC_RESIZE_NESW, [25] = FC_RESIZE_H, [26] = FC_RESIZE_H, [27] = FC_RESIZE_V, [28] = FC_RESIZE_NESW,
        [29] = FC_RESIZE_NWSE, [30] = FC_RESIZE_H, [31] = FC_RESIZE_V, [32] = FC_MOVE, [33] = FC_ARROW, [34] = FC_ARROW };
    FairyWindow *win = pointer_window(c);
    if (win) { B.cursor_surf = NULL; fairy_window_set_cursor(win, map[shape]); }
}

static void cursor_shape_manager_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) { obj_destroy(c, o); return; }
    if (op == 1 && !arg_obj(c, a[1].u, &if_wl_pointer, false)) return;
    obj_new(c, a[0].u, &if_wp_cursor_shape_device_v1, o->version, cursor_shape_device_handle, NULL, NULL);
}

void cursor_shape_manager_bind(Client *c, Obj *o) { (void)c; o->handle = cursor_shape_manager_handle; }

/* ---------------------------------------------------------------- the objects */

static void seat_handle(Client *c, Obj *o, int op, Arg *a) {
    switch (op) {
    case 0: obj_new(c, a[0].u, &if_wl_pointer, o->version, pointer_handle, NULL, NULL); break;
    case 1: {
        Obj *kb = obj_new(c, a[0].u, &if_wl_keyboard, o->version, destroy_on_0, NULL, NULL);
        if (!kb) return;
        keyboard_send_keymap(c, kb);
        if (B.kbd_xs && B.kbd_xs->c == c) keyboard_enter(B.kbd_xs, kb);   /* asked for after its window got the focus */
        break;
    }
    case 2: obj_new(c, a[0].u, &if_wl_touch, o->version, destroy_on_0, NULL, NULL); break;   /* no touch capability: it stays silent */
    case 3: obj_destroy(c, o); break;
    }
}

void seat_bind(Client *c, Obj *o) {
    o->handle = seat_handle;
    wl_send(c, o->id, 0, "u", 3u);                               /* capabilities: pointer and keyboard */
    if (o->version >= 2) wl_send(c, o->id, 1, "s", "seat0");
}
