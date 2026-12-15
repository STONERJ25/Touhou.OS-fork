/* fairyd internals: the Fairies window server. */
#ifndef FAIRYD_H
#define FAIRYD_H

#include <fairy.h>
#include <kappa.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

#define MAX_WINS 128
#define BORDER   4
#define TITLE_H  22
#define DECOR_T  (BORDER + TITLE_H)
#define LAYER_DESKTOP 0
#define LAYER_NORMAL  1
#define LAYER_PANEL   2
#define LAYER_TOP     3
#define LAYER_FULL    4
#define LAYER_POPUP   5
#define LAYER_LOCK    6

typedef struct Client {
    int fd;
    uint32_t id;
    int pid;
    char name[32];
    uint8_t in[FAIRY_MSG_MAX * 2];
    size_t in_len;
    bool subscribed, is_shell, dead;
    bool clip_subscribed;                   /* FM_SUBSCRIBE_CLIPBOARD: told of every change (FE_CLIPBOARD_CHANGED) */
    uint32_t clip_files;                    /* FM_CLIPBOARD_GET_FILE answers so far (names their files) */
    struct Client *next;
} Client;

typedef struct Win {
    uint32_t id;
    Client *client;
    int x, y;                       /* outer top-left */
    int cw, ch;                     /* content size */
    uint32_t flags;
    unsigned state;
    char title[64];
    uint32_t *buf;                  /* client's pixels (shared mapping) */
    int bw, bh, bstride;                    /* buffer size in buffer pixels */
    int bscale;                             /* buffer pixels per logical pixel: S.scale for FW_HIDPI windows, else 1 */
    size_t map_len;
    int rx, ry, rcw, rch;           /* geometry to restore after maximize */
    int minw, minh;
    unsigned cursor;
    uint32_t parent;
    bool visible;
    int strut_edge, strut_size;
    uint64_t last_pointer_ms;
    char shm_path[64];                      /* the buffer's name in FAIRY_SHM_DIR (fairyd's working directory), no '/' in it */
    unsigned long shm_dev, shm_ino;         /* the file it named when mapped: it is deleted only if the name still leads there */
    bool maximized_before_min;
    uint32_t commits;                       /* new pixels from the client (COMMIT, ATTACH): the frame service's move hints look at it */
    bool pub_known, pub_clear;              /* as of the last published frame: was the window there, and unobscured */
    int pub_x, pub_y;                       /* its outer position then */
    uint32_t pub_sig;                       /* and what it looked like (framepub.c: size, state, focus, title, commits) */
    uint32_t *cimg;                         /* FM_SET_CURSOR_IMAGE: the pointer over this window, premultiplied ARGB in physical pixels */
    int cimg_w, cimg_h, cimg_hx, cimg_hy;
    uint32_t cimg_id;                       /* tells one image from the next (S.cursor_img_id) */
} Win;

typedef KRect Rect;

/* hit-test zones */
enum { Z_NONE, Z_CONTENT, Z_TITLE, Z_CLOSE, Z_MAX, Z_MIN, Z_N, Z_S, Z_E, Z_W, Z_NE, Z_NW, Z_SE, Z_SW };

typedef struct Server {
    int screen_w, screen_h;         /* logical: what clients see; the window manager works in these units */
    int scale;                      /* ui scale: physical pixels per logical pixel (1, 2, ...), see comp_init() */
    int phys_w, phys_h;             /* the part of the framebuffer in use: screen_w * scale x screen_h * scale */
    uint32_t *back;                 /* composed screen, 0x00RRGGBB, phys_w x phys_h */
    uint32_t *fb;                   /* mapped framebuffer */
    int fb_pitch;                   /* bytes */
    bool swap_rb;
    Rect dirty;                     /* bounding box of pending damage (w == 0: none) */
    Win *wins[MAX_WINS];            /* bottom to top */
    int nwins;
    Win *focus;
    Win *lock;                      /* the screen-lock window while one exists */
    Client *clients;
    uint32_t next_client, next_win;
    int cursor_x, cursor_y;         /* logical pointer position (ptr / scale) */
    int ptr_x, ptr_y;               /* the pointer in physical pixels: mouse motion counts in screen pixels */
    unsigned cursor_shape;
    int work_x, work_y, work_w, work_h;
    uint8_t buttons, mods;
    bool numlock;
    /* interaction */
    Win *grab;                      /* window receiving the pointer while a button is held */
    Win *drag_win;                  /* window being moved or resized */
    uint64_t last_title_click;
    Win *last_title_win;
    int drag_mode;                  /* 0 none, 1 move, 2 resize */
    int drag_zone;
    int drag_ox, drag_oy;           /* pointer offset inside the window at drag start */
    Rect drag_start;                /* outer rect at drag start */
    int drag_px, drag_py;
    Win *hover;
    /* alt-tab switcher */
    bool switching;
    bool super_alone;               /* the Super key went down and nothing else has been pressed since: a tap opens the launcher */
    int switch_index;
    Win *switch_list[MAX_WINS];
    int switch_n;
    /* clipboard */
    char *clip;                             /* the clipboard: up to FAIRY_CLIP_MAX bytes and a zero (NULL: empty) */
    size_t cliplen;
    uint32_t clip_serial;                   /* counts FM_CLIPBOARD_SET (the frame service tells its subscriber) */
    uint32_t cursor_serial;                 /* counts changes of the pointer's shape */
    uint32_t cursor_img_id;                 /* which window image (Win.cimg_id) the pointer shows when its shape is FC_IMAGE */
    uint32_t next_cimg_id;
    int fb_w, fb_h;                         /* the whole framebuffer: the most FM_SET_MODE can ask for */
    bool quit;
    int input_fd, fb_fd, listen_fd;
    uint64_t now_ms;
    bool list_dirty;
} Server;

extern Server S;

/* server.c */
void server_init(void);
void server_accept(void);
void server_read_client(Client *c);
void server_drop_client(Client *c);
void send_msg(Client *c, uint16_t type, uint32_t win, uint32_t serial, const void *payload, size_t plen);
void server_send_window_list(void);
void server_mark_list_dirty(void);
void server_flush_list(void);
void server_send_hotkey(uint32_t which);
bool server_have_shell(void);
void win_destroy(Win *w);

/* wm.c */
int  layer_of(const Win *w);
Rect win_outer(const Win *w);
Rect win_content(const Win *w);
bool win_button(const Win *w, int zone, Rect *out);       /* position of the close/maximize/minimize button, if the window has it */
bool win_has_decor(const Win *w);
Win *win_at(int x, int y, int *zone);
int  zone_at(const Win *w, int x, int y);
void win_insert(Win *w);
void win_raise(Win *w);
void win_focus(Win *w);
void win_set_state(Win *w, unsigned state);
void win_set_geometry(Win *w, int x, int y, int cw, int ch);
void work_area_recompute(void);
void wm_pointer_event(int x, int y, uint8_t buttons, int button_changed, bool pressed, int wheel);
bool wm_key_shortcut(uint8_t code, uint8_t down);          /* true: handled by the window manager, do not forward */
void wm_focus_fallback(void);                               /* give the focus to the topmost focusable window */
void wm_close_popups(Win *except);
void wm_place_new(Win *w, int req_x, int req_y);
void wm_request_close(Win *w);
void wm_begin_drag(Win *w, bool resize, unsigned edges);   /* FM_BEGIN_MOVE/RESIZE: a drag as the frame starts one, while a button is held */
void wm_switcher_cycle(bool backwards);
void wm_switcher_commit(void);
Win *win_by_id(uint32_t id);
void send_key_to_focus(uint8_t code, uint8_t mods, uint8_t down, uint32_t ch);

/* comp.c */
void comp_init(int w, int h, uint32_t *fb, int pitch, bool swap_rb);
void comp_damage(Rect r);
void comp_damage_win(const Win *w);
void comp_flush(void);
void comp_screenshot(const char *path);
FILE *own_file_begin(const char *path, mode_t mode, char *tmp, size_t cap);   /* fairyd's own file in /tmp, written whole: a new file under a */
void own_file_end(FILE *f, const char *tmp, const char *path);                 /* temporary name, renamed over path (no link at path followed) */
bool comp_set_mode(int w, int h);           /* a new logical screen size inside the framebuffer (FM_SET_MODE); false: unchanged */
void damage_list_add(Rect *list, int *n, int max, Rect r);   /* a short list of rectangles, merged where that wastes little */
int  comp_cursor_sprite(uint32_t *argb, int stride, int max, int *w, int *h, int *hotx, int *hoty);   /* the pointer as ARGB; 0 when hidden */
Rect rect_union(Rect a, Rect b);
Rect rect_intersect(Rect a, Rect b);
bool rect_empty(Rect r);
void cursor_move_to(int x, int y);          /* logical position */
void cursor_move_by(int dx, int dy);        /* relative motion in physical pixels (the mouse) */
void cursor_move_phys(int x, int y);        /* an absolute position in physical pixels (a tablet, the VNC server) */
void cursor_set_shape(unsigned shape);
void cursor_set_for(unsigned shape, const Win *w);   /* the same, FC_IMAGE taken from w's image (the arrow when it has none) */

/* framepub.c: the frame service for the VNC server (framepub.h) */
void framepub_subscribe(Client *c, uint32_t serial, const void *payload, size_t plen);
void framepub_request(Client *c, const void *payload, size_t plen);
void framepub_damage(Rect logical);         /* everything comp_damage() hears about (not the pointer) */
void framepub_resized(void);                /* comp_set_mode() changed the screen (or was asked for the size it has) */
void framepub_client_gone(Client *c);
void framepub_flush(void);                  /* end of a round of the main loop: answer the pending request if there is news */
bool peer_is_root(const Client *c);

#endif
