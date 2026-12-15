/* wl_raw: a Wayland client that speaks the protocol directly, with no library (docs/WAYLAND.md, phase W1): the bridge's test client.
 *
 *   wl_raw [--title T] [--size WxH] [--no-deco] [--shadow N] [--scale N] [--seconds S] [--bad KIND]
 *
 * It opens one window (xdg_toplevel, server-side decorations through xdg-decoration unless --no-deco), draws a pattern into wl_shm buffers (four
 * coloured quadrants inside a dark 2-pixel border, a black 6x6 square where each click landed) and reports on the kernel log (tag wl_raw) and on
 * stdout what it hears: configures, keys with their evdev codes, modifiers, pointer enter/motion/buttons/wheel, frame callbacks, buffer releases.
 * Keys: c changes the colours, g grows the window by 40x30 on its own (the size is the client's choice, which the bridge must follow), a animates 60
 * frames through frame callbacks and reports how long they took, q quits. The close button (xdg_toplevel.close) ends it with status 0.
 *   --shadow N   a transparent margin of N pixels around the pattern, cut away with xdg_surface.set_window_geometry (what GTK does for its shadows)
 *   --scale N    buffers at N times the size (wl_surface.set_buffer_scale)
 *   --bad KIND   break the protocol once the window is up, and report the error the bridge answers with (status 3): object (a request to an
 *                object that does not exist), opcode (an opcode wl_compositor does not have), pool (a buffer outside its pool), huge (a 1 GiB sparse
 *                pool), garbage (a message whose size is not a multiple of 4), string (a title without its terminating zero), unconfigured (a
 *                buffer before the first configure), noread (100000 wl_display.sync requests and no reading: the bridge must cut it off);
 *                W2's: positioner (a popup with a positioner that has no size), subself (a surface as its own subsurface), shape (cursor shape
 *                99), edge (an interactive resize by edge 3)
 * Phase W2's cases, the ones GTK does not reach or not in a way a test can see:
 *   --popup       a right click opens a 120x80 popup (green) at the click, with a grab; it reports its configure, the keyboard and pointer coming to
 *                 it, a click in it, and popup_done
 *   --sub         a 60x40 magenta subsurface at (30, 30), desynchronized; the pointer over it is reported as on the subsurface
 *   --copy TEXT   the key y sets the selection to TEXT (text/plain;charset=utf-8), the key p pastes what is offered and reports it
 *   --cursor      a 16x16 green pointer image (wl_pointer.set_cursor with a surface)
 *   --csd         no frame (as --no-deco); a press in its top 24 pixels asks the bridge to move the window (xdg_toplevel.move)
 * Lives in /ScarletDevilMansion/lib/kernel-tests. Written from wayland.xml, xdg-shell.xml, xdg-decoration-unstable-v1.xml, cursor-shape-v1.xml and
 * the wire format. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <gensokyo.h>

enum { T_NONE, T_DISPLAY, T_REGISTRY, T_CALLBACK, T_COMPOSITOR, T_SHM, T_POOL, T_BUFFER, T_SURFACE, T_SEAT, T_POINTER, T_KEYBOARD, T_OUTPUT,
       T_WM, T_XSURF, T_TOPLEVEL, T_DECOMGR, T_DECO, T_FRAMECB, T_POSITIONER, T_PSURF, T_PXSURF, T_POPUP, T_SUBCOMP, T_SUBSURF, T_SUBOBJ,
       T_DDM, T_DEVICE, T_SOURCE, T_CURSURF, T_SHAPEMGR, T_SHAPEDEV };
#define MAXID 4096

static int g_fd = -1;
static unsigned char g_type[MAXID];
static uint32_t g_next = 2;
static char g_title[64] = "wl_raw";
static int g_want_w = 320, g_want_h = 200, g_shadow, g_scale = 1, g_deco = 1;
static const char *g_bad;
static uint32_t g_compositor, g_shm, g_seat, g_wm, g_decomgr, g_output, g_surface, g_xsurf, g_toplevel, g_deco_obj, g_registry, g_sync;
static uint32_t g_name_comp, g_name_shm, g_name_seat, g_name_wm, g_name_deco, g_name_out, g_name_subcomp, g_name_ddm, g_name_shape;
static uint32_t g_subcomp, g_ddm, g_device, g_shapemgr;
static bool g_opt_popup, g_opt_sub, g_opt_cursor, g_opt_csd;
static const char *g_copy_text;
static uint32_t g_ptr_surface, g_press_serial, g_key_serial, g_enter_serial;
static bool g_sync_done;

static void say(const char *fmt, ...) {
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("wl_raw: %s\n", line);
    fflush(stdout);
    gap_log(line);
}

static uint32_t new_id(int type) {
    uint32_t id = g_next++;
    if (id < MAXID) g_type[id] = (unsigned char)type;
    return id;
}

/* ---------------------------------------------------------------- requests */

static bool g_dead;
static void process_buffer(void);

/* A request could not be sent: the compositor has closed the connection. If it said why (wl_display.error), that came before the end: first the
 * messages already read and not handled yet (handle() reports an error and ends with status 3), then whatever the socket still holds, where only an
 * error matters now. */
static void died(int err) {
    if (g_dead) return;
    g_dead = true;
    process_buffer();
    static unsigned char tail[65536];
    size_t len = 0;
    for (;;) {
        struct pollfd pf = { g_fd, POLLIN, 0 };
        if (poll(&pf, 1, 200) <= 0) break;
        ssize_t n = recv(g_fd, tail + len, sizeof tail - len, 0);
        if (n <= 0) break;
        len += (size_t)n;
        size_t off = 0;
        while (len - off >= 8) {
            uint32_t h[4] = { 0 };
            memcpy(h, tail + off, 8);
            size_t size = h[1] >> 16;
            if (size < 8 || len - off < size) break;
            if (h[0] == 1 && (h[1] & 0xffff) == 0 && size >= 16) {
                memcpy(h + 2, tail + off + 8, 8);
                say("error object %u code %u: %s", h[2], h[3], size > 20 ? (const char *)tail + off + 20 : "");
                exit(3);
            }
            off += size;
        }
        memmove(tail, tail + off, len - off);
        len -= off;
    }
    say("disconnected: a request could not be sent (errno %d)", err);
    exit(3);
}

static void req(uint32_t obj, int op, const char *sig, ...) {
    if (g_dead) return;
    unsigned char buf[4096];
    size_t n = 8;
    int fd = -1;
    va_list ap;
    va_start(ap, sig);
    for (const char *p = sig; *p; p++) {
        if (*p == 'i' || *p == 'u' || *p == 'n' || *p == 'o') { uint32_t v = va_arg(ap, unsigned); memcpy(buf + n, &v, 4); n += 4; }
        else if (*p == 's') {
            const char *s = va_arg(ap, const char *);
            uint32_t len = (uint32_t)strlen(s) + 1, pad = (len + 3) & ~3u;
            memcpy(buf + n, &len, 4);
            memset(buf + n + 4, 0, pad);
            memcpy(buf + n + 4, s, len);
            n += 4 + pad;
        } else if (*p == 'h') fd = va_arg(ap, int);
    }
    va_end(ap);
    uint32_t h[2] = { obj, (uint32_t)(n << 16) | (uint32_t)op };
    memcpy(buf, h, 8);
    struct iovec iov = { buf, n };
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    char ctl[CMSG_SPACE(sizeof(int))];
    if (fd >= 0) {
        memset(ctl, 0, sizeof ctl);
        mh.msg_control = ctl;
        mh.msg_controllen = sizeof ctl;
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fd, sizeof fd);
    }
    if (sendmsg(g_fd, &mh, MSG_NOSIGNAL) < 0) died(errno);
}

static void raw_send(const void *p, size_t n) {
    if (!g_dead && send(g_fd, p, n, MSG_NOSIGNAL) < 0) died(errno);
}

/* ---------------------------------------------------------------- buffers */

typedef struct { uint32_t id; uint32_t *px; bool busy; } Buf;
static Buf g_buf[2];
static uint32_t g_pool;
static void *g_map;
static size_t g_map_len;
static int g_bw, g_bh;                        /* buffer size in pixels */
static int g_w, g_h;                          /* window size (logical): what the pattern fills */
static int g_scheme;
static int g_clicks[32][2], g_nclicks;
static int g_releases, g_frames_done, g_commits;
static bool g_configured, g_first_frame, g_anim, g_redraw;
static int g_anim_left;
static long g_anim_t0;
static int g_ptr_x, g_ptr_y;

static int shm_file(size_t len) {
    char path[64];
    static int k;
    snprintf(path, sizeof path, "/tmp/wl_raw-%d-%d", (int)getpid(), k++);
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    unlink(path);
    if (ftruncate(fd, (off_t)len) < 0) { close(fd); return -1; }
    return fd;
}

static void buffers_make(int w, int h) {
    for (int i = 0; i < 2; i++) if (g_buf[i].id) { req(g_buf[i].id, 0, ""); g_buf[i].id = 0; }
    if (g_pool) { req(g_pool, 1, ""); g_pool = 0; }
    if (g_map) munmap(g_map, g_map_len);
    g_bw = (w + 2 * g_shadow) * g_scale;
    g_bh = (h + 2 * g_shadow) * g_scale;
    size_t one = (size_t)g_bw * (size_t)g_bh * 4;
    g_map_len = one * 2;
    int fd = shm_file(g_map_len);
    if (fd < 0) { say("cannot make a buffer file (errno %d)", errno); exit(1); }
    g_map = mmap(NULL, g_map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (g_map == MAP_FAILED) { say("cannot map the buffer file (errno %d)", errno); exit(1); }
    g_pool = new_id(T_POOL);
    req(g_shm, 0, "nhi", g_pool, fd, (int)g_map_len);
    close(fd);
    for (int i = 0; i < 2; i++) {
        g_buf[i].id = new_id(T_BUFFER);
        g_buf[i].px = (uint32_t *)((char *)g_map + one * (size_t)i);
        g_buf[i].busy = false;
        req(g_pool, 0, "niiiiu", g_buf[i].id, (int)(one * (size_t)i), g_bw, g_bh, g_bw * 4, 0u);   /* ARGB8888 */
    }
    g_w = w;
    g_h = h;
}

static uint32_t quadrant(int x, int y) {
    static const uint32_t col[2][4] = { { 0xFFE04040, 0xFF40C040, 0xFF4060E0, 0xFFE0E040 }, { 0xFFC040C0, 0xFF40C0C0, 0xFFC08040, 0xFF808080 } };
    int q = (x >= g_w / 2) + 2 * (y >= g_h / 2);
    return col[g_scheme][q];
}

static void draw_and_commit(void) {
    Buf *b = !g_buf[0].busy ? &g_buf[0] : !g_buf[1].busy ? &g_buf[1] : NULL;
    if (!b) { g_redraw = true; return; }                       /* both held: draw when one comes back */
    g_redraw = false;
    int S = g_scale;
    for (int y = 0; y < g_bh; y++) {
        uint32_t *row = b->px + (size_t)y * (size_t)g_bw;
        int ly = y / S - g_shadow;
        for (int x = 0; x < g_bw; x++) {
            int lx = x / S - g_shadow;
            uint32_t p;
            if (lx < 0 || ly < 0 || lx >= g_w || ly >= g_h) p = 0x00000000;               /* the transparent shadow margin */
            else if (lx < 2 || ly < 2 || lx >= g_w - 2 || ly >= g_h - 2) p = 0xFF101010;  /* the border */
            else p = quadrant(lx, ly);
            if (g_anim && ly >= 0 && ly < g_h && lx >= 0 && lx < g_w && lx / 8 == (60 - g_anim_left) % (g_w / 8 + 1)) p = 0xFFFFFFFF;
            row[x] = p;
        }
    }
    for (int i = 0; i < g_nclicks; i++)
        for (int dy = -3; dy < 3; dy++)
            for (int dx = -3; dx < 3; dx++) {
                int lx = g_clicks[i][0] + dx, ly = g_clicks[i][1] + dy;
                if (lx < 0 || ly < 0 || lx >= g_w || ly >= g_h) continue;
                for (int sy = 0; sy < S; sy++)
                    for (int sx = 0; sx < S; sx++) b->px[(size_t)((ly + g_shadow) * S + sy) * (size_t)g_bw + (size_t)((lx + g_shadow) * S + sx)] = 0xFF000000;
            }
    b->busy = true;
    if (g_shadow) req(g_xsurf, 3, "iiii", g_shadow, g_shadow, g_w, g_h);   /* set_window_geometry */
    req(g_surface, 1, "oii", b->id, 0, 0);                    /* attach */
    req(g_surface, 9, "iiii", 0, 0, g_bw, g_bh);              /* damage_buffer */
    uint32_t cb = new_id(T_FRAMECB);
    req(g_surface, 3, "n", cb);                               /* frame */
    req(g_surface, 6, "");                                    /* commit */
    g_commits++;
}

/* ---------------------------------------------------------------- the bad requests */

static void misbehave(void) {
    say("misbehaving: %s", g_bad);
    if (!strcmp(g_bad, "object")) req(999, 0, "");
    else if (!strcmp(g_bad, "opcode")) req(g_compositor, 50, "");
    else if (!strcmp(g_bad, "pool")) {
        int fd = shm_file(4096);
        uint32_t pool = new_id(T_POOL), buf = new_id(T_BUFFER);
        req(g_shm, 0, "nhi", pool, fd, 4096);
        close(fd);
        req(pool, 0, "niiiiu", buf, 0, 100, 100, 400, 1u);       /* 40000 bytes from a pool of 4096 */
    } else if (!strcmp(g_bad, "huge")) {
        int fd = shm_file((size_t)1 << 30);                      /* sparse: nothing is written */
        if (fd < 0) { say("cannot make a 1 GiB sparse file (errno %d)", errno); exit(1); }
        uint32_t pool = new_id(T_POOL);
        req(g_shm, 0, "nhi", pool, fd, 1 << 30);
        close(fd);
    } else if (!strcmp(g_bad, "garbage")) {
        uint32_t m[4] = { 1, (6u << 16) | 0, 0xdeadbeef, 0x12345678 };   /* a size of 6 bytes */
        raw_send(m, sizeof m);
    } else if (!strcmp(g_bad, "string")) {
        uint32_t m[5] = { g_toplevel, (20u << 16) | 2, 8, 0x41414141, 0x41414141 };   /* set_title, 8 bytes, no zero */
        raw_send(m, sizeof m);
    } else if (!strcmp(g_bad, "positioner")) {              /* a positioner with neither a size nor an anchor rectangle */
        uint32_t pos = new_id(T_POSITIONER), surf = new_id(T_PSURF), xs = new_id(T_PXSURF), pop = new_id(T_POPUP);
        req(g_wm, 1, "n", pos);
        req(g_compositor, 0, "n", surf);
        req(g_wm, 2, "no", xs, surf);
        req(xs, 2, "noo", pop, g_xsurf, pos);
    } else if (!strcmp(g_bad, "subself")) {                 /* a surface as its own subsurface */
        uint32_t sub = new_id(T_SUBOBJ);
        req(g_subcomp, 1, "noo", sub, g_surface, g_surface);
    } else if (!strcmp(g_bad, "shape")) {                   /* a cursor shape that does not exist */
        uint32_t ptr = 0, dev = new_id(T_SHAPEDEV);
        for (uint32_t i = 1; i < MAXID && i < g_next; i++) if (g_type[i] == T_POINTER) ptr = i;
        req(g_shapemgr, 1, "no", dev, ptr);
        req(dev, 1, "uu", g_enter_serial, 99u);
    } else if (!strcmp(g_bad, "edge")) {                    /* resize by edge 3 (top and bottom at once) */
        req(g_toplevel, 6, "ouu", g_seat, g_press_serial, 3u);
    } else if (!strcmp(g_bad, "noread")) {
        static uint32_t m[3 * 1000];
        uint32_t id = g_next;
        for (int round = 0; round < 100; round++) {
            for (int i = 0; i < 1000; i++) { m[3 * i] = 1; m[3 * i + 1] = (12u << 16) | 0; m[3 * i + 2] = id++; }
            raw_send(m, sizeof m);                               /* blocks once the bridge stops reading us; fails once it cuts us off */
        }
        say("100000 syncs sent and the connection is still open");
    }
}

/* ---------------------------------------------------------------- events */

/* ---------------------------------------------------------------- W2: a popup, a subsurface, the clipboard, a pointer image */

/* A buffer of one colour with a 2-pixel border, in a pool of its own (enough for these small surfaces). */
static uint32_t solid_buffer(int w, int h, uint32_t fill, uint32_t border) {
    size_t len = (size_t)w * (size_t)h * 4;
    int fd = shm_file(len);
    if (fd < 0) return 0;
    uint32_t *px = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) { close(fd); return 0; }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) px[(size_t)y * w + x] = (x < 2 || y < 2 || x >= w - 2 || y >= h - 2) ? border : fill;
    munmap(px, len);
    uint32_t pool = new_id(T_POOL), buf = new_id(T_BUFFER);
    req(g_shm, 0, "nhi", pool, fd, (int)len);
    close(fd);
    req(pool, 0, "niiiiu", buf, 0, w, h, w * 4, 0u);
    req(pool, 1, "");                                            /* the buffer keeps the pool's memory */
    return buf;
}

/* Three popups: [0] the menu a right click opens, [1] its submenu (the key s while the menu has the keyboard), [2] a tooltip (the key t: no grab). */
typedef struct { uint32_t pos, surf, xsurf, popup; int w, h; const char *name; } RawPopup;
static RawPopup g_pp[3] = { { 0, 0, 0, 0, 120, 80, "popup" }, { 0, 0, 0, 0, 100, 60, "submenu" }, { 0, 0, 0, 0, 90, 24, "tooltip" } };
#define g_pp_surf (g_pp[0].surf)

static void popup_open_k(int k, uint32_t parent_xsurf, int ax, int ay, int aw, int ah, uint32_t anchor, uint32_t gravity, uint32_t serial, bool grab) {
    RawPopup *pp = &g_pp[k];
    if (pp->popup) return;
    pp->pos = new_id(T_POSITIONER);
    req(g_wm, 1, "n", pp->pos);
    req(pp->pos, 1, "ii", pp->w, pp->h);                         /* set_size */
    req(pp->pos, 2, "iiii", ax, ay, aw, ah);                     /* set_anchor_rect */
    req(pp->pos, 3, "u", anchor);
    req(pp->pos, 4, "u", gravity);
    req(pp->pos, 5, "u", 15u);                                   /* slide and flip on both axes */
    pp->surf = new_id(T_PSURF);
    req(g_compositor, 0, "n", pp->surf);
    pp->xsurf = new_id(T_PXSURF);
    req(g_wm, 2, "no", pp->xsurf, pp->surf);
    pp->popup = new_id(T_POPUP);
    req(pp->xsurf, 2, "noo", pp->popup, parent_xsurf, pp->pos);
    if (grab) req(pp->popup, 1, "ou", g_seat, serial);
    req(pp->surf, 6, "");
}

static void popup_open(int x, int y, uint32_t serial) {
    popup_open_k(0, g_xsurf, x, y, 1, 1, 8u, 8u, serial, true);   /* at the click, below and right of it */
    say("popup asked at %d,%d", x, y);
}

static void popup_gone_k(int k) {
    RawPopup *pp = &g_pp[k];
    req(pp->popup, 0, "");
    req(pp->xsurf, 0, "");
    req(pp->surf, 0, "");
    req(pp->pos, 0, "");
    pp->popup = pp->xsurf = pp->surf = pp->pos = 0;
}

static int popup_of(uint32_t id) {
    for (int k = 0; k < 3; k++) if (id && (g_pp[k].surf == id || g_pp[k].xsurf == id || g_pp[k].popup == id)) return k;
    return -1;
}

static uint32_t g_sub_surf, g_sub_obj;

static void sub_open(void) {
    g_sub_surf = new_id(T_SUBSURF);
    req(g_compositor, 0, "n", g_sub_surf);
    g_sub_obj = new_id(T_SUBOBJ);
    req(g_subcomp, 1, "noo", g_sub_obj, g_sub_surf, g_surface);
    req(g_sub_obj, 1, "ii", 30 + g_shadow, 30 + g_shadow);       /* set_position: applied by the parent's commit */
    req(g_sub_obj, 5, "");                                       /* set_desync */
    uint32_t b = solid_buffer(60, 40, 0xFFFF00FF, 0xFF101010);
    req(g_sub_surf, 1, "oii", b, 0, 0);
    req(g_sub_surf, 9, "iiii", 0, 0, 60, 40);
    req(g_sub_surf, 6, "");
    req(g_surface, 6, "");
    say("subsurface at 30,30, 60x40");
}

/* the clipboard */
static uint32_t g_new_offer, g_sel_offer;
static bool g_new_offer_text, g_sel_text;
static uint32_t g_source;

static void copy_now(void) {
    if (!g_device || !g_copy_text) return;
    g_source = new_id(T_SOURCE);
    req(g_ddm, 0, "n", g_source);
    req(g_source, 0, "s", "text/plain;charset=utf-8");
    req(g_device, 1, "ou", g_source, g_key_serial);
    say("selection set to '%s'", g_copy_text);
}

static void paste_now(void) {
    if (!g_sel_offer || !g_sel_text) { say("nothing to paste"); return; }
    int pfd[2];
    if (pipe(pfd) < 0) return;
    req(g_sel_offer, 1, "sh", "text/plain;charset=utf-8", pfd[1]);
    close(pfd[1]);
    char buf[2048];
    size_t n = 0;
    long end = gap_time_ms() + 3000;
    while (n < sizeof buf - 1 && gap_time_ms() < end) {
        struct pollfd pf = { pfd[0], POLLIN, 0 };
        if (poll(&pf, 1, 100) <= 0) continue;
        ssize_t r = read(pfd[0], buf + n, sizeof buf - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(pfd[0]);
    buf[n] = 0;
    say("pasted '%s'", buf);
}

static uint32_t g_cur_surf;

static void cursor_set(uint32_t serial) {
    if (!g_cur_surf) {
        g_cur_surf = new_id(T_CURSURF);
        req(g_compositor, 0, "n", g_cur_surf);
    }
    uint32_t ptr = 0;
    for (uint32_t i = 1; i < MAXID && i < g_next; i++) if (g_type[i] == T_POINTER) ptr = i;
    req(ptr, 0, "u?oii", serial, g_cur_surf, 0, 0);
    uint32_t b = solid_buffer(16, 16, 0xFF00FF00, 0xFF00FF00);
    req(g_cur_surf, 1, "oii", b, 0, 0);
    req(g_cur_surf, 9, "iiii", 0, 0, 16, 16);
    req(g_cur_surf, 6, "");
    say("cursor set");
}

static void handle(uint32_t obj, int op, const unsigned char *p, size_t len, int *fds, int *nfds) {
    int t = obj < MAXID ? g_type[obj] : T_NONE;
    uint32_t u[8] = { 0 };
    for (size_t i = 0; i < 8 && i * 4 + 4 <= len; i++) memcpy(&u[i], p + i * 4, 4);
    if (obj >= 0xff000000u) {                                    /* a wl_data_offer the compositor made */
        if (op == 0 && obj == g_new_offer && len > 4 && !strcmp((const char *)p + 4, "text/plain;charset=utf-8")) g_new_offer_text = true;
        return;
    }
    switch (t) {
    case T_DEVICE:
        if (op == 0) { g_new_offer = u[0]; g_new_offer_text = false; }   /* data_offer */
        else if (op == 5) {                                      /* selection */
            if (g_sel_offer && g_sel_offer != u[0]) req(g_sel_offer, 2, "");     /* the old offer is done with */
            g_sel_offer = u[0];
            g_sel_text = u[0] && u[0] == g_new_offer && g_new_offer_text;
            say(u[0] ? "selection offered%s" : "selection cleared%s", g_sel_text ? " (text)" : "");
        }
        break;
    case T_SOURCE:
        if (op == 1) {                                           /* send(mime, fd) */
            int fd = *nfds > 0 ? fds[0] : -1;
            if (*nfds > 0) { memmove(fds, fds + 1, (size_t)(*nfds - 1) * sizeof(int)); (*nfds)--; }
            if (fd >= 0) {
                ssize_t w = write(fd, g_copy_text, strlen(g_copy_text));
                close(fd);
                say("sent %zd bytes as %s", w, (const char *)p + 4);
            }
        } else if (op == 2) say("selection cancelled");
        break;
    case T_PXSURF: {
        int k = popup_of(obj);
        if (op == 0 && k >= 0) {
            RawPopup *pp = &g_pp[k];
            req(pp->xsurf, 4, "u", u[0]);                        /* ack_configure */
            static const uint32_t colour[3] = { 0xFF30C030, 0xFF3080E0, 0xFFF0E060 };
            uint32_t b = solid_buffer(pp->w, pp->h, colour[k], 0xFF101010);
            req(pp->surf, 1, "oii", b, 0, 0);
            req(pp->surf, 9, "iiii", 0, 0, pp->w, pp->h);
            req(pp->surf, 6, "");
            say("%s shown", pp->name);
        }
        break;
    }
    case T_POPUP: {
        int k = popup_of(obj);
        if (k < 0) break;
        if (op == 0) { g_pp[k].w = (int)u[2]; g_pp[k].h = (int)u[3]; say("%s configure %d,%d %dx%d", g_pp[k].name, (int)u[0], (int)u[1], g_pp[k].w, g_pp[k].h); }
        else if (op == 1) { say("%s done", g_pp[k].name); popup_gone_k(k); }
        break;
    }
    case T_DISPLAY:
        if (op == 0) {
            const char *msg = len > 12 ? (const char *)p + 12 : "";
            say("error object %u code %u: %s", u[0], u[1], msg);
            exit(3);
        }
        if (op == 1 && u[0] < MAXID) g_type[u[0]] = T_NONE;
        break;
    case T_REGISTRY:
        if (op == 0) {
            const char *name = (const char *)p + 8;
            if (!strcmp(name, "wl_compositor")) g_name_comp = u[0];
            else if (!strcmp(name, "wl_shm")) g_name_shm = u[0];
            else if (!strcmp(name, "wl_seat")) g_name_seat = u[0];
            else if (!strcmp(name, "xdg_wm_base")) g_name_wm = u[0];
            else if (!strcmp(name, "zxdg_decoration_manager_v1")) g_name_deco = u[0];
            else if (!strcmp(name, "wl_output")) g_name_out = u[0];
            else if (!strcmp(name, "wl_subcompositor")) g_name_subcomp = u[0];
            else if (!strcmp(name, "wl_data_device_manager")) g_name_ddm = u[0];
            else if (!strcmp(name, "wp_cursor_shape_manager_v1")) g_name_shape = u[0];
        }
        break;
    case T_CALLBACK:
        if (obj == g_sync) g_sync_done = true;
        break;
    case T_FRAMECB:
        g_frames_done++;
        if (g_anim) {
            if (--g_anim_left > 0) draw_and_commit();
            else { g_anim = false; say("60 frames in %ld ms", gap_time_ms() - g_anim_t0); draw_and_commit(); }
        }
        break;
    case T_BUFFER:
        g_releases++;
        for (int i = 0; i < 2; i++) if (g_buf[i].id == obj) g_buf[i].busy = false;
        if (g_redraw) draw_and_commit();
        break;
    case T_WM:
        if (op == 0) req(g_wm, 3, "u", u[0]);                    /* ping -> pong */
        break;
    case T_TOPLEVEL:
        if (op == 0) {
            int w = (int)u[0], h = (int)u[1];
            uint32_t n = u[2] / 4, act = 0, max = 0;
            for (uint32_t i = 0; i < n && 12 + i * 4 + 4 <= len; i++) {
                uint32_t s;
                memcpy(&s, p + 12 + i * 4, 4);
                act |= s == 4;
                max |= s == 1;
            }
            say("configure %dx%d%s%s", w, h, act ? " activated" : "", max ? " maximized" : "");
            if (w > 0 && h > 0) { g_want_w = w; g_want_h = h; }
        } else if (op == 1) {
            say("closed by the compositor after %d commits, %d frame callbacks, %d releases", g_commits, g_frames_done, g_releases);
            exit(0);
        }
        break;
    case T_XSURF:
        if (op == 0) {
            req(g_xsurf, 4, "u", u[0]);                          /* ack_configure */
            if (!g_configured || g_want_w != g_w || g_want_h != g_h) buffers_make(g_want_w, g_want_h);
            g_configured = true;
            draw_and_commit();
            if (!g_first_frame) {
                g_first_frame = true;
                say("window %dx%d shown, buffers %dx%d", g_w, g_h, g_bw, g_bh);
                if (g_opt_sub && g_subcomp) sub_open();
                if (g_bad) misbehave();
            }
        }
        break;
    case T_DECO:
        if (op == 0) say("decoration mode %u", u[0]);
        break;
    case T_KEYBOARD:
        if (op == 0) {                                           /* keymap(format, fd, size) */
            int fd = *nfds > 0 ? fds[0] : -1;
            if (*nfds > 0) { memmove(fds, fds + 1, (size_t)(*nfds - 1) * sizeof(int)); (*nfds)--; }
            const char *km = fd >= 0 ? mmap(NULL, u[1], PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
            bool ok = km != MAP_FAILED && u[1] > 20 && !strncmp(km, "xkb_keymap {", 12) && km[u[1] - 1] == 0;
            say("keymap format %u, %u bytes%s", u[0], u[1], ok ? ", an XKB keymap" : ", unreadable");
            if (km != MAP_FAILED) munmap((void *)km, u[1]);
            if (fd >= 0) close(fd);
        } else if (op == 1) {
            int k = popup_of(u[1]);
            say(k < 0 ? "keyboard enter" : k == 0 ? "keyboard enter popup" : k == 1 ? "keyboard enter submenu" : "keyboard enter tooltip");
            g_key_serial = u[0];
        } else if (op == 2) {
            int k = popup_of(u[1]);
            say(k < 0 ? "keyboard leave" : k == 0 ? "keyboard leave popup" : k == 1 ? "keyboard leave submenu" : "keyboard leave tooltip");
        }
        else if (op == 3) {
            say("key %u %s", u[2], u[3] ? "down" : "up");
            g_key_serial = u[0];
            if (u[3] == 1 && u[2] == 31 && g_pp[0].popup) {                         /* s: a submenu at the right of the menu's first row */
                popup_open_k(1, g_pp[0].xsurf, g_pp[0].w - 10, 4, 10, 20, 7u, 8u, u[0], true);
                say("submenu asked");
            } else if (u[3] == 1 && u[2] == 20 && g_opt_popup) {                    /* t: a tooltip under the top-left corner, no grab */
                popup_open_k(2, g_xsurf, 10, 10, 20, 20, 2u, 2u, 0, false);
                say("tooltip asked");
            } else if (u[3] == 1 && u[2] == 21) copy_now();                         /* y */
            else if (u[3] == 1 && u[2] == 25) paste_now();                          /* p */
            else if (u[3] == 1) {
                if (u[2] == 46) { g_scheme ^= 1; draw_and_commit(); }               /* c */
                else if (u[2] == 34) {                                              /* g: grow on its own */
                    g_want_w = g_w + 40; g_want_h = g_h + 30;
                    buffers_make(g_want_w, g_want_h);
                    draw_and_commit();
                    say("grew to %dx%d", g_w, g_h);
                } else if (u[2] == 30 && !g_anim) { g_anim = true; g_anim_left = 60; g_anim_t0 = gap_time_ms(); draw_and_commit(); }   /* a */
                else if (u[2] == 16) { say("quit by key after %d commits, %d frame callbacks, %d releases", g_commits, g_frames_done, g_releases); exit(0); }
            }
        } else if (op == 4) say("modifiers depressed %u latched %u locked %u group %u", u[1], u[2], u[3], u[4]);
        else if (op == 5) say("repeat rate %d delay %d", (int)u[0], (int)u[1]);
        break;
    case T_POINTER:
        if (op == 0) {
            g_ptr_x = (int32_t)u[2] / 256; g_ptr_y = (int32_t)u[3] / 256;
            g_ptr_surface = u[1];
            g_enter_serial = u[0];
            const char *where = u[1] == g_pp_surf && g_pp_surf ? " popup" : u[1] == g_sub_surf && g_sub_surf ? " subsurface" : "";
            say("pointer enter%s at %d,%d", where, g_ptr_x, g_ptr_y);
            if (g_opt_cursor && u[1] == g_surface) cursor_set(u[0]);
        }
        else if (op == 1) say("pointer leave");
        else if (op == 2) { g_ptr_x = (int32_t)u[1] / 256; g_ptr_y = (int32_t)u[2] / 256; }
        else if (op == 3) {
            g_press_serial = u[0];
            if (g_ptr_surface == g_pp_surf && g_pp_surf) { say("popup clicked at %d,%d (button 0x%x %s)", g_ptr_x, g_ptr_y, u[2], u[3] ? "down" : "up"); break; }
            say("button 0x%x %s at %d,%d", u[2], u[3] ? "down" : "up", g_ptr_x, g_ptr_y);
            if (u[3] == 1 && u[2] == 0x111 && g_opt_popup) { popup_open(g_ptr_x, g_ptr_y, u[0]); break; }
            if (u[3] == 1 && u[2] == 0x110 && g_opt_csd && g_ptr_y < 24) { req(g_toplevel, 5, "ou", g_seat, u[0]); say("move asked"); break; }
            if (u[3] == 1 && g_nclicks < 32) { g_clicks[g_nclicks][0] = g_ptr_x - g_shadow; g_clicks[g_nclicks][1] = g_ptr_y - g_shadow; g_nclicks++; draw_and_commit(); }
        } else if (op == 4) say("axis %u value %d", u[1], (int32_t)u[2] / 256);
        else if (op == 8) say("axis_discrete %u %d", u[0], (int32_t)u[1]);
        break;
    case T_OUTPUT:
        if (op == 1) say("output mode %dx%d", (int)u[1], (int)u[2]);
        else if (op == 3) say("output scale %d", (int)u[0]);
        break;
    case T_SURFACE:
        if (op == 0) say("surface enters the output");
        break;
    default:
        break;
    }
}

static unsigned char g_in[65536];
static size_t g_in_len, g_off;                /* g_off: the next message to handle (moved past a message before it is handled) */
static int g_fds[16], g_nfds;

static void process_buffer(void) {
    while (g_in_len - g_off >= 8) {
        uint32_t h[2];
        memcpy(h, g_in + g_off, 8);
        size_t size = h[1] >> 16;
        if (size < 8) { say("a malformed event (size %zu)", size); exit(1); }
        if (g_in_len - g_off < size) break;
        size_t at = g_off;
        g_off += size;
        handle(h[0], (int)(h[1] & 0xffff), g_in + at + 8, size - 8, g_fds, &g_nfds);
    }
}

static bool pump(int timeout_ms) {
    struct pollfd pf = { g_fd, POLLIN, 0 };
    if (poll(&pf, 1, timeout_ms) <= 0) return false;
    struct iovec iov = { g_in + g_in_len, sizeof g_in - g_in_len };
    char ctl[CMSG_SPACE(sizeof(int) * 8)];
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctl;
    mh.msg_controllen = sizeof ctl;
    ssize_t n = recvmsg(g_fd, &mh, MSG_CMSG_CLOEXEC);
    if (n <= 0) { say("disconnected by the compositor (%s)", n == 0 ? "end of the connection" : strerror(errno)); exit(3); }
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
        size_t k = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < k && g_nfds < 16; i++) memcpy(&g_fds[g_nfds++], CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
    }
    g_in_len += (size_t)n;
    process_buffer();
    memmove(g_in, g_in + g_off, g_in_len - g_off);
    g_in_len -= g_off;
    g_off = 0;
    return true;
}

static uint32_t bind_global(uint32_t name, const char *iface, uint32_t version, int type) {
    uint32_t id = new_id(type);
    req(g_registry, 0, "usun", name, iface, version, id);
    return id;
}

int main(int argc, char **argv) {
    gap_setname("wl_raw");
    signal(SIGPIPE, SIG_IGN);
    int seconds = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--title") && i + 1 < argc) snprintf(g_title, sizeof g_title, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &g_want_w, &g_want_h);
        else if (!strcmp(argv[i], "--no-deco")) g_deco = 0;
        else if (!strcmp(argv[i], "--shadow") && i + 1 < argc) g_shadow = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) g_scale = atoi(argv[++i]) > 0 ? atoi(argv[i]) : 1;
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bad") && i + 1 < argc) g_bad = argv[++i];
        else if (!strcmp(argv[i], "--popup")) g_opt_popup = true;
        else if (!strcmp(argv[i], "--sub")) g_opt_sub = true;
        else if (!strcmp(argv[i], "--cursor")) g_opt_cursor = true;
        else if (!strcmp(argv[i], "--csd")) { g_opt_csd = true; g_deco = 0; }
        else if (!strcmp(argv[i], "--copy") && i + 1 < argc) g_copy_text = argv[++i];
        else { fprintf(stderr, "usage: wl_raw [--title T] [--size WxH] [--no-deco] [--shadow N] [--scale N] [--seconds S] [--bad KIND] [--popup] [--sub] [--copy TEXT] [--cursor] [--csd]\n"); return 2; }
    }
    const char *rt = getenv("XDG_RUNTIME_DIR"), *dpy = getenv("WAYLAND_DISPLAY");
    if (!dpy || !*dpy) dpy = "wayland-0";
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (dpy[0] == '/') snprintf(sa.sun_path, sizeof sa.sun_path, "%s", dpy);
    else snprintf(sa.sun_path, sizeof sa.sun_path, "%s/%s", rt ? rt : "/tmp", dpy);
    g_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (g_fd < 0 || connect(g_fd, (struct sockaddr *)&sa, sizeof sa) < 0) { say("cannot connect to %s (errno %d)", sa.sun_path, errno); return 1; }
    g_type[1] = T_DISPLAY;
    g_registry = new_id(T_REGISTRY);
    req(1, 1, "n", g_registry);                                  /* get_registry */
    g_sync = new_id(T_CALLBACK);
    req(1, 0, "n", g_sync);                                      /* sync: the globals arrive before its done */
    while (!g_sync_done) pump(5000);
    if (!g_name_comp || !g_name_shm || !g_name_wm) { say("the compositor lacks a core global"); return 1; }
    g_compositor = bind_global(g_name_comp, "wl_compositor", 4, T_COMPOSITOR);
    g_shm = bind_global(g_name_shm, "wl_shm", 1, T_SHM);
    g_wm = bind_global(g_name_wm, "xdg_wm_base", 1, T_WM);
    if (g_name_out) g_output = bind_global(g_name_out, "wl_output", 2, T_OUTPUT);
    if (g_name_seat) {
        g_seat = bind_global(g_name_seat, "wl_seat", 5, T_SEAT);
        req(g_seat, 0, "n", new_id(T_POINTER));
        req(g_seat, 1, "n", new_id(T_KEYBOARD));
    }
    if (g_deco && g_name_deco) g_decomgr = bind_global(g_name_deco, "zxdg_decoration_manager_v1", 1, T_DECOMGR);
    if (g_name_subcomp) g_subcomp = bind_global(g_name_subcomp, "wl_subcompositor", 1, T_SUBCOMP);
    if (g_name_shape) g_shapemgr = bind_global(g_name_shape, "wp_cursor_shape_manager_v1", 1, T_SHAPEMGR);
    if (g_name_ddm && g_seat) {
        g_ddm = bind_global(g_name_ddm, "wl_data_device_manager", 3, T_DDM);
        g_device = new_id(T_DEVICE);
        req(g_ddm, 1, "no", g_device, g_seat);
    }
    g_surface = new_id(T_SURFACE);
    req(g_compositor, 0, "n", g_surface);
    if (g_scale > 1) req(g_surface, 8, "i", g_scale);
    g_xsurf = new_id(T_XSURF);
    req(g_wm, 2, "no", g_xsurf, g_surface);
    g_toplevel = new_id(T_TOPLEVEL);
    req(g_xsurf, 1, "n", g_toplevel);
    req(g_toplevel, 2, "s", g_title);
    req(g_toplevel, 3, "s", "touhouos.wl_raw");
    if (g_decomgr) {
        g_deco_obj = new_id(T_DECO);
        req(g_decomgr, 1, "no", g_deco_obj, g_toplevel);
        req(g_deco_obj, 1, "u", 2u);                             /* server side, please */
    }
    if (g_bad && !strcmp(g_bad, "unconfigured")) {               /* a buffer before the first configure */
        buffers_make(g_want_w, g_want_h);
        req(g_surface, 1, "oii", g_buf[0].id, 0, 0);
    }
    req(g_surface, 6, "");                                       /* the initial commit, no buffer */
    say("connected to %s as \"%s\"", sa.sun_path, g_title);
    long end = seconds > 0 ? gap_time_ms() + seconds * 1000L : 0;
    for (;;) {
        pump(250);
        if (end && gap_time_ms() > end) {
            say("time is up after %d commits, %d frame callbacks, %d releases", g_commits, g_frames_done, g_releases);
            return 0;
        }
    }
}
