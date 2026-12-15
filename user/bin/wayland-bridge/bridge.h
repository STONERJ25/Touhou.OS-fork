/* wayland-bridge (its log tag is Parsee, the bridge princess): a Wayland compositor that is itself a client of Fairies (docs/WAYLAND.md, phases W1, W2).
 *
 * Linux programs speak Wayland on $XDG_RUNTIME_DIR/wayland-0; the bridge answers them and shows each xdg_toplevel as a Fairies window, copying the
 * client's shared-memory buffer into the window's own buffer on every commit. Input from Fairies goes back as wl_pointer and wl_keyboard events.
 * Written from the protocol's specification (wayland.xml, xdg-shell.xml, xdg-decoration-unstable-v1.xml and KDE's server-decoration.xml, as text)
 * and the wire format of the Wayland documentation; no compositor's code.
 *
 *   wire.c    connections, the object maps, reading and writing messages, protocol errors
 *   proto.c   the interface tables, written by hand (the probe's tables in tools/wayland-probe.py are their model)
 *   core.c    wl_display, wl_registry, wl_compositor, wl_surface, wl_region, wl_shm and its pools and buffers, wl_output
 *   xdg.c     xdg_wm_base, xdg_surface, xdg_toplevel (Fairies windows: sizes, states, the copy), xdg_positioner and xdg_popup (popup windows
 *             placed by the positioner's rules, grabs), both decoration protocols, xdg-activation
 *   sub.c     wl_subcompositor and wl_subsurface: subsurfaces composited into their root's window
 *   seat.c    wl_seat, wl_pointer (cursor images and wp_cursor_shape), wl_keyboard (the hand-written keymap), Fairies input
 *   data.c    wl_data_device_manager: the clipboard between clients, and both ways with the Fairies clipboard
 *   main.c    the socket, the poll loop, Fairies' events, the 60 Hz clock of the frame callbacks */
#ifndef WAYLAND_BRIDGE_H
#define WAYLAND_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <poll.h>
#include <fairy.h>

/* ---------------------------------------------------------------- interface tables (proto.c) */

/* A request or event: its name and signature, one letter an argument: i int, u uint, f fixed 24.8, s string, o object, n new object (of `type`),
 * a array, h file descriptor; '?' before s or o makes it nullable; N is wl_registry.bind's untyped new object (interface string, version, id). */
typedef struct Iface Iface;
typedef struct { const char *name; const char *sig; const Iface *type; } WlMsg;
struct Iface { const char *name; uint32_t version; int nreq; const WlMsg *req; int nev; const WlMsg *ev; };

extern const Iface if_wl_display, if_wl_registry, if_wl_callback, if_wl_compositor, if_wl_surface, if_wl_region, if_wl_shm, if_wl_shm_pool,
    if_wl_buffer, if_wl_output, if_wl_seat, if_wl_pointer, if_wl_keyboard, if_wl_touch, if_wl_data_device_manager, if_wl_data_device,
    if_wl_data_source, if_wl_data_offer, if_xdg_wm_base, if_xdg_positioner, if_xdg_surface, if_xdg_toplevel, if_xdg_popup,
    if_zxdg_decoration_manager_v1, if_zxdg_toplevel_decoration_v1, if_org_kde_kwin_server_decoration_manager, if_org_kde_kwin_server_decoration,
    if_wl_subcompositor, if_wl_subsurface, if_wp_cursor_shape_manager_v1, if_wp_cursor_shape_device_v1, if_zxdg_output_manager_v1,
    if_zxdg_output_v1, if_xdg_activation_v1, if_xdg_activation_token_v1;

/* ---------------------------------------------------------------- connections and objects (wire.c) */

#define MAX_ARGS     12
#define MSG_MAX      4096                   /* the largest message, as libwayland limits it */
#define IN_CAP       (MSG_MAX * 4)
#define FDS_IN_MAX   64                     /* descriptors received and not yet used by a message */
#define FDS_OUT_MAX  28                     /* descriptors queued for one sendmsg */
#define OUT_CAP      (1u << 20)             /* a client that lets this much pile up (it does not read) is disconnected */
#define OBJ_ID_MAX   (1u << 20)             /* client object ids are dense (each new one at most one past the highest so far): this caps a client's map */
#define SERVER_ID0   0xff000000u

typedef union {
    int32_t i;
    uint32_t u;                             /* also o and n: an object id */
    const char *s;                          /* NULL: a null string */
    struct { uint32_t len; const void *data; } a;
    int h;                                  /* a descriptor; a handler that keeps it sets it to -1, otherwise it is closed after the call */
} Arg;

typedef struct Client Client;
typedef struct Obj Obj;
typedef void (*Handler)(Client *c, Obj *o, int op, Arg *a);

struct Obj {
    uint32_t id, version;
    const Iface *iface;
    Handler handle;
    void (*destroy)(Client *c, Obj *o);     /* frees data and undoes links; may be NULL */
    void *data;
    uint64_t serial;                        /* unique in the bridge's life: tells an object from a later one with the same id */
};

struct Client {
    int fd, num, pid;
    uint32_t uid;
    uint8_t in[IN_CAP];
    size_t in_len;
    int fds[FDS_IN_MAX];
    int nfds;
    uint8_t *out;
    size_t out_len, out_cap;
    int ofds[FDS_OUT_MAX];
    int nofds;
    Obj **objs;                             /* indexed by id; [0] unused */
    uint32_t cap, max_id, nobjs;
    Obj **sobjs;                            /* the bridge's own objects, ids SERVER_ID0 + index */
    uint32_t scap;
    uint32_t input_serials[16];             /* serials of the input events it was sent lately (set_selection, popup grabs, move) */
    int input_next;
    uint64_t pool_bytes;                    /* what this client's pools map in the bridge */
    uint32_t mods_dep, mods_lock;           /* the modifiers its keyboards last heard */
    bool mods_sent;
    bool dead;                              /* to be torn down by the main loop (never in the middle of a request) */
    char why[96];
    uint32_t nreq;                          /* requests handled, for the log */
    Client *next;
};

Obj  *obj_get(Client *c, uint32_t id);
Obj  *obj_new(Client *c, uint32_t id, const Iface *iface, uint32_t version, Handler h, void *data, void (*destroy)(Client *, Obj *));
Obj  *obj_new_server(Client *c, const Iface *iface, uint32_t version, Handler h, void *data, void (*destroy)(Client *, Obj *));
void  obj_destroy(Client *c, Obj *o);       /* runs its destroy function, frees the id and sends wl_display.delete_id */
Obj  *arg_obj(Client *c, uint32_t id, const Iface *want, bool nullable);   /* NULL and a protocol error when it is missing or of another kind */
void  wl_send(Client *c, uint32_t id, int op, const char *sig, ...);       /* queues an event; sig as in the tables, without '?' or N */
void  post_error(Client *c, uint32_t obj, uint32_t code, const char *fmt, ...);   /* wl_display.error, then the end of the connection */
void  client_new(int fd);
void  client_read(Client *c);
void  client_dispatch(Client *c);
void  client_flush(Client *c);
void  client_free(Client *c);

enum { WL_DISPLAY_INVALID_OBJECT = 0, WL_DISPLAY_INVALID_METHOD = 1, WL_DISPLAY_NO_MEMORY = 2, WL_DISPLAY_IMPLEMENTATION = 3 };

/* ---------------------------------------------------------------- surfaces (core.c) and toplevels (xdg.c) */

typedef struct { int32_t x, y, w, h; } Rect;

typedef struct Pool {
    int refs;                               /* the pool object and every buffer made from it */
    int fd;
    uint8_t *map;
    size_t size;
    Client *c;
} Pool;

typedef struct Buffer {
    Pool *pool;
    int32_t offset, w, h, stride;
    uint32_t format;
} Buffer;

struct XdgSurface;
struct Sub;
typedef struct Surface {
    Client *c;
    Obj *obj;
    /* pending state, applied by commit */
    bool p_attached;
    uint32_t p_buf_id;
    uint64_t p_buf_serial;
    bool p_scale_set;
    int32_t p_scale;
    bool p_damage, p_bdamage;
    Rect p_dmg, p_bdmg;                     /* bounding boxes: surface coordinates, buffer coordinates */
    uint32_t *p_cbs;
    int p_ncbs, p_capcbs;
    bool p_input_set;                       /* set_input_region: the bounding box of its rectangles (whole surface when not set or null) */
    Rect p_input;
    /* current state */
    int32_t scale;
    bool has_buffer;
    int buf_w, buf_h;
    uint32_t *cbs;                          /* frame callbacks committed, answered at the next tick */
    int ncbs, capcbs;
    bool input_set;
    Rect input;
    struct XdgSurface *xs;
    int kde_mode;                           /* org_kde_kwin_server_decoration: 0 none negotiated, 1 client, 2 server */
    bool cursor;                            /* given to wl_pointer.set_cursor */
    /* subsurfaces (sub.c) */
    struct Sub *sub;                        /* this surface is a subsurface */
    struct Surface **stack;                 /* this surface has subsurfaces: them and itself, bottom first */
    int nstack;
    uint32_t *store;                        /* its pixels, kept while subsurfaces are involved: premultiplied ARGB, buf_w x buf_h */
    int store_w, store_h;
} Surface;

typedef struct Sub {
    Surface *s, *parent;
    Obj *obj;                               /* its wl_subsurface (whose data is cleared when the surface goes first) */
    bool sync;
    int x, y, px, py;                       /* position in the parent's coordinates, current and pending (applied by the parent's commit) */
    uint32_t *cache;                        /* a synchronized subsurface's committed pixels, shown at its parent's next commit */
    int cache_w, cache_h, cache_scale;
    bool cached;
} Sub;

typedef struct Toplevel Toplevel;
typedef struct Popup Popup;
typedef struct XdgSurface {
    Client *c;
    Obj *obj;
    uint32_t wm_id;                         /* the xdg_wm_base that made it (its errors are posted there) */
    Surface *s;
    int role;                               /* 0 none yet, 1 toplevel, 2 popup */
    Toplevel *tl;
    Popup *pp;
    bool initial_sent;                      /* the first configure went out (after the first commit) */
    uint32_t sent_serial, acked_serial;
    bool acked_any;
    bool p_geom_set, geom_set;
    Rect p_geom, geom;
    /* the Fairies window that shows it (a toplevel's or a popup's) */
    FairyWindow *win;
    uint32_t win_id;
    int buf_w, buf_h;                       /* the logical size of the Fairies buffer */
    uint32_t frames;                        /* buffers shown */
    uint32_t create_retry;                  /* fairyd made no window (it has 128 at most): not asked again before this time (now_ms) */
} XdgSurface;

struct Toplevel {
    Client *c;
    Obj *obj;
    XdgSurface *xs;
    Obj *deco;                              /* its zxdg_toplevel_decoration_v1, if any */
    int deco_mode;                          /* asked with xdg-decoration: 0 nothing, 1 client side, 2 server side */
    bool deco_pending;                      /* a decoration configure is owed with the next configure */
    char title[64], app_id[64];
    int32_t min_w, min_h, max_w, max_h, sent_min_w, sent_min_h;
    unsigned want_state;                    /* maximized or minimized asked before the window exists */
    int fcw, fch;                           /* the content size fairyd gives the window */
    unsigned fstate;
    bool focused;
    int ox, oy;                             /* outer position, from fairyd's window list */
    bool have_pos;
    bool cfg_valid, want_cfg;
    int cfg_w, cfg_h;
    uint32_t cfg_states;
    bool minimized;                         /* from fairyd's window list: frame callbacks wait */
    Toplevel *next;                         /* B.toplevels */
};

/* xdg_positioner's rules (xdg-shell): where a popup goes relative to its parent's window geometry */
typedef struct {
    int32_t w, h;
    Rect anchor_rect;
    uint32_t anchor, gravity, constraint;
    int32_t off_x, off_y;
    bool reactive;
    int32_t parent_w, parent_h;
} Positioner;

struct Popup {
    Client *c;
    Obj *obj;
    XdgSurface *xs;
    XdgSurface *parent;                     /* a toplevel's or a popup's xdg_surface; NULL once it is gone */
    Positioner pos;
    Rect place;                             /* where the positioner put it, relative to the parent's window geometry */
    int sx, sy;                             /* its window geometry's top-left corner on the screen */
    bool grab;                              /* xdg_popup.grab: it takes the keyboard while it is up */
    bool done;                              /* popup_done sent: it waits for the client to destroy it */
    bool placed;                            /* a configure with this placement went out */
    uint32_t reposition_token;
    bool reposition_pending;
    Popup *next;                            /* B.popups, oldest first */
};

void  surface_fire_frames(Surface *s, uint32_t ms);
void  xdg_surface_commit(XdgSurface *xs, bool attached, Buffer *b, Rect bdmg, bool dmg_any);
void  xdg_surface_orphan(XdgSurface *xs);    /* its wl_surface is being destroyed */
void  xdg_show_composite(XdgSurface *xs);    /* its surface tree changed (a subsurface): draw the window again from the stores */
void  surface_send_enter(Surface *s);
void  toplevel_fairy_configure(Toplevel *tl, const FeConfigure *cf);
void  toplevel_fairy_close(Toplevel *tl);
void  toplevel_fairy_focus(Toplevel *tl, bool gained);
void  toplevel_window_list(const FeWindows *list);
bool  toplevel_hidden(Toplevel *tl);
void  popup_fairy_close(Popup *pp);         /* fairyd closed its window (a click elsewhere): popup_done for it and those above it */
XdgSurface *keyboard_target(Toplevel *tl);  /* the topmost grabbing popup over tl, or tl's own surface */
Toplevel   *root_toplevel(XdgSurface *xs);  /* a popup's toplevel (walking the parents), or xs's own */
bool  xdg_screen_origin(XdgSurface *xs, int *x, int *y);   /* where its window geometry's top-left corner is on the screen */
void  output_send_all(Client *c, Obj *o);
void  xdg_activation_bind(Client *c, Obj *o);

/* buffers into pixels (core.c): one row of a client's buffer as premultiplied ARGB (XRGB8888 gets alpha 255) */
void  buffer_read_row(const Buffer *b, int y, int x0, int n, uint32_t *out);

/* subsurfaces (sub.c) */
void  subcompositor_bind(Client *c, Obj *o);
bool  sub_commit(Surface *s, Buffer *b);    /* a subsurface's commit: true when it was one (handled here) */
void  sub_parent_committed(Surface *s);     /* s committed: apply its children's pending positions and cached pixels */
void  sub_store(Surface *s, Buffer *b);     /* keep s's pixels (it is a subsurface or has some) */
Surface *sub_root(Surface *s);              /* the surface at the bottom of s's tree */
void  sub_surface_gone(Surface *s);         /* s is being destroyed: unlink it from its tree */
void  sub_compose(Surface *root, uint32_t *dst, int dw, int dh, int dstride, int ws, Rect g);   /* the tree into a window buffer */
bool  sub_hit(Surface *root, int x, int y, Surface **out, int *sx, int *sy);   /* the subsurface under (x, y) of the root's coordinates */

/* ---------------------------------------------------------------- the seat (seat.c) */

void  seat_bind(Client *c, Obj *o);
void  seat_key(Toplevel *tl, const FeKey *k);
void  seat_pointer(XdgSurface *xs, const FePointer *p);
void  seat_focus(Toplevel *tl, bool gained);
void  seat_keyboard_moved(Toplevel *tl);    /* a grabbing popup over tl came or went: the keyboard goes to keyboard_target(tl) */
void  seat_forget(XdgSurface *xs);          /* its window is going: drop it as the pointer or keyboard focus */
void  seat_forget_surface(Surface *s);
void  seat_cursor_committed(Surface *s, Buffer *b);   /* the cursor surface has a new image */
void  cursor_shape_manager_bind(Client *c, Obj *o);
void  input_serial_note(Client *c, uint32_t serial);
bool  input_serial_recent(Client *c, uint32_t serial);
bool  keymap_init(const char *path);
void  keymap_fini(void);

/* ---------------------------------------------------------------- the clipboard (data.c) */

void  data_device_manager_bind(Client *c, Obj *o);
void  data_offer_to(Client *c);             /* c has the keyboard now: the selection goes to it */
void  data_native_changed(void);            /* fairyd says another client set the Fairies clipboard */
void  data_client_gone(Client *c);
int   data_poll_fill(struct pollfd *pf, int max);   /* the pipes the clipboard reads and writes; returns how many */
void  data_poll_done(struct pollfd *pf, int n);

/* ---------------------------------------------------------------- the bridge (main.c) */

typedef struct {
    FairyDisplay *fd;
    int scale, screen_w, screen_h, work_x, work_y, work_w, work_h;
    int listen_fd;
    char sock_path[108], keymap_path[120];
    Client *clients;
    int nclients, next_num;
    uint32_t serial;
    uint64_t obj_serial;
    Toplevel *toplevels;
    Popup *popups;
    XdgSurface *ptr_xs;                     /* the window the pointer is over */
    Surface *ptr_surf;                      /* the surface under it there (a subsurface, or the window's own) */
    int32_t ptr_fx, ptr_fy;                 /* the last position it was told (24.8 fixed point, in ptr_surf's coordinates) */
    XdgSurface *kbd_xs;                     /* the surface with the keyboard */
    Toplevel *focus_tl;                     /* the toplevel whose Fairies window has the focus */
    Surface *cursor_surf;                   /* the pointer focus's cursor surface */
    uint64_t cursor_serial;                 /* (its object serial: the surface may be gone) */
    int cursor_hx, cursor_hy;
    bool numlock;
    uint8_t last_mods;                      /* Fairies' modifier bits as the last key or pointer event had them */
    long start_ms;
    bool frames_waiting;                    /* a surface has committed frame callbacks */
    uint32_t uid;
} Bridge;
extern Bridge B;

uint32_t next_serial(void);
uint32_t now_ms(void);
void     plog(const char *fmt, ...);        /* a line in the kernel log under the tag Parsee */

/* globals and the registry (core.c) */
void  registry_send_globals(Client *c, Obj *reg);
void  registry_bind(Client *c, uint32_t name, const char *iface, uint32_t version, uint32_t id);
void  display_handle(Client *c, Obj *o, int op, Arg *a);
void  xdg_wm_base_bind(Client *c, Obj *o);
void  decoration_manager_bind(Client *c, Obj *o);
void  kde_decoration_manager_bind(Client *c, Obj *o);
void  compositor_bind(Client *c, Obj *o);
void  shm_bind(Client *c, Obj *o);
void  output_bind(Client *c, Obj *o);
void  xdg_output_manager_bind(Client *c, Obj *o);
Surface *surface_from(Client *c, uint32_t id);   /* a wl_surface argument, or NULL and a protocol error */
void  noop_handle(Client *c, Obj *o, int op, Arg *a);
void  destroy_on_0(Client *c, Obj *o, int op, Arg *a);   /* a handler for objects whose only request (opcode 0) destroys them */

#endif
