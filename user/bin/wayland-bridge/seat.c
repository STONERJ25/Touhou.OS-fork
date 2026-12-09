/* The seat: wl_pointer and wl_keyboard fed by Fairies' input, and wl_data_device_manager (GTK 3 and 4 will not take input without it; it stays
 * inert until the clipboard phase).
 *
 * Keys: Fairies' codes are PS/2 set-1 codes, which are Linux's evdev codes (what wl_keyboard.key carries) for every key without the 0x80 bit; the
 * eighteen E0 keys go through a table. Fairies' repeats are dropped: Wayland clients repeat by themselves, at the rate and delay of repeat_info, which
 * say what the kernel does for the USB keyboards (500 ms, then one every 33 ms). The keymap is the hand-written US one (keymap.h), written once into a
 * file beside the socket and handed to every keyboard as a read-only descriptor; the bridge keeps the modifier masks itself (Shift 1, Lock 2,
 * Control 4, Mod1 8, Mod2 16, Mod4 64), from the bits Fairies puts in every key and pointer event plus Num Lock, which it follows by the key. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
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

static void noop_handle(Client *c, Obj *o, int op, Arg *a) { (void)c; (void)o; (void)op; (void)a; }
static void destroy_on_0(Client *c, Obj *o, int op, Arg *a) { (void)a; if (op == 0) obj_destroy(c, o); }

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

static Surface *tl_surface(Toplevel *tl) { return tl && tl->xs ? tl->xs->s : NULL; }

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

static void keyboard_enter(Toplevel *tl, Obj *only) {
    Client *c = tl->c;
    Surface *s = tl_surface(tl);
    if (!s) return;
    uint32_t serial = next_serial();
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_keyboard && (!only || o == only)) wl_send(c, id, KB_ENTER, "uoa", serial, s->obj->id, 0u, (const void *)NULL);
    }
    send_modifiers(c, true);
}

static void keyboard_leave(Toplevel *tl) {
    Client *c = tl->c;
    Surface *s = tl_surface(tl);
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

static void pointer_enter(Toplevel *tl, int32_t fx, int32_t fy) {
    Client *c = tl->c;
    Surface *s = tl_surface(tl);
    if (!s) return;
    uint32_t serial = next_serial();
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_pointer) wl_send(c, id, PTR_ENTER, "uoff", serial, s->obj->id, fx, fy);
    }
    pointer_frame_all(c);
}

static void pointer_leave(Toplevel *tl) {
    Client *c = tl->c;
    Surface *s = tl_surface(tl);
    if (!s) return;
    uint32_t serial = next_serial();
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_pointer) wl_send(c, id, PTR_LEAVE, "uo", serial, s->obj->id);
    }
    pointer_frame_all(c);
}

/* ---------------------------------------------------------------- input from Fairies */

void seat_focus(Toplevel *tl, bool gained) {
    if (gained) {
        if (B.kbd_tl == tl) return;
        if (B.kbd_tl) keyboard_leave(B.kbd_tl);
        B.kbd_tl = tl;
        keyboard_enter(tl, NULL);
    } else if (B.kbd_tl == tl) {
        keyboard_leave(tl);
        B.kbd_tl = NULL;
    }
}

void seat_key(Toplevel *tl, const FeKey *k) {
    B.last_mods = k->mods;
    if (k->code == KEY_NUMLOCK && k->down == 1) B.numlock = !B.numlock;
    if (k->down == 2) return;                                    /* a repeat: the client makes its own */
    uint32_t code = evdev_code(k->code);
    if (!code) return;
    if (B.kbd_tl != tl) seat_focus(tl, true);
    Client *c = tl->c;
    uint32_t serial = next_serial(), t = now_ms();
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (o && o->iface == &if_wl_keyboard) wl_send(c, id, KB_KEY, "uuuu", serial, t, code, k->down ? 1u : 0u);
    }
    send_modifiers(c, false);
}

void seat_pointer(Toplevel *tl, const FePointer *p) {
    Client *c = tl->c;
    XdgSurface *xs = tl->xs;
    if (!xs || !xs->s) return;
    B.last_mods = p->mods;
    int gx = xs->geom_set ? xs->geom.x : 0, gy = xs->geom_set ? xs->geom.y : 0;
    int32_t fx = (int32_t)((p->x + gx) * 256), fy = (int32_t)((p->y + gy) * 256);   /* surface coordinates, 24.8 fixed point */
    if (p->kind == FP_LEAVE) {
        if (B.ptr_tl == tl) { pointer_leave(tl); B.ptr_tl = NULL; }
        return;
    }
    if (B.ptr_tl != tl) {
        if (B.ptr_tl) pointer_leave(B.ptr_tl);
        B.ptr_tl = tl;
        pointer_enter(tl, fx, fy);
        if (p->kind == FP_ENTER || p->kind == FP_MOVE) return;   /* enter carries the position */
    } else if (p->kind == FP_ENTER) {
        return;
    }
    uint32_t t = now_ms();
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *o = c->objs[id];
        if (!o || o->iface != &if_wl_pointer) continue;
        switch (p->kind) {
        case FP_MOVE:
            wl_send(c, id, PTR_MOTION, "uff", t, fx, fy);
            break;
        case FP_PRESS: case FP_RELEASE: {
            uint32_t btn = p->button & 1 ? BTN_LEFT : p->button & 2 ? BTN_RIGHT : p->button & 4 ? BTN_MIDDLE : 0;
            if (btn) wl_send(c, id, PTR_BUTTON, "uuuu", next_serial(), t, btn, p->kind == FP_PRESS ? 1u : 0u);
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

void seat_forget(Toplevel *tl) {
    if (B.ptr_tl == tl) { pointer_leave(tl); B.ptr_tl = NULL; }
    if (B.kbd_tl == tl) { keyboard_leave(tl); B.kbd_tl = NULL; }
}

void seat_forget_surface(Surface *s) {
    if (B.ptr_tl && tl_surface(B.ptr_tl) == s) B.ptr_tl = NULL;     /* the surface is going: no leave event can name it */
    if (B.kbd_tl && tl_surface(B.kbd_tl) == s) B.kbd_tl = NULL;
}

/* ---------------------------------------------------------------- the objects */

static void pointer_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 1) { obj_destroy(c, o); return; }
    Surface *s = NULL;                                           /* set_cursor(serial, surface, hotspot x, y) */
    if (a[1].u) {
        s = surface_from(c, a[1].u);
        if (!s) return;
        if (s->xs) { post_error(c, o->id, 0, "wl_surface@%u already has another role", a[1].u); return; }
        s->cursor = true;
    }
    if (B.ptr_tl && B.ptr_tl->c == c && B.ptr_tl->win) fairy_window_set_cursor(B.ptr_tl->win, s ? FC_ARROW : FC_NONE);   /* images: W2 */
}

static void seat_handle(Client *c, Obj *o, int op, Arg *a) {
    switch (op) {
    case 0: obj_new(c, a[0].u, &if_wl_pointer, o->version, pointer_handle, NULL, NULL); break;
    case 1: {
        Obj *kb = obj_new(c, a[0].u, &if_wl_keyboard, o->version, destroy_on_0, NULL, NULL);
        if (!kb) return;
        keyboard_send_keymap(c, kb);
        if (B.kbd_tl && B.kbd_tl->c == c) keyboard_enter(B.kbd_tl, kb);   /* asked for after its window got the focus */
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

/* ---------------------------------------------------------------- wl_data_device_manager: inert until the clipboard phase */

static void data_source_handle(Client *c, Obj *o, int op, Arg *a) { (void)a; if (op == 1) obj_destroy(c, o); }
static void data_device_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0 || op == 1) {                                    /* start_drag, set_selection: their objects are checked, nothing else yet */
        if (op == 0 && a[0].u) arg_obj(c, a[0].u, &if_wl_data_source, true);
        if (op == 1 && a[0].u) arg_obj(c, a[0].u, &if_wl_data_source, true);
        return;
    }
    obj_destroy(c, o);
}

static void ddm_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) obj_new(c, a[0].u, &if_wl_data_source, o->version, data_source_handle, NULL, NULL);
    else if (arg_obj(c, a[1].u, &if_wl_seat, false)) obj_new(c, a[0].u, &if_wl_data_device, o->version, data_device_handle, NULL, NULL);
}

void data_device_manager_bind(Client *c, Obj *o) { (void)c; o->handle = ddm_handle; (void)noop_handle; }
