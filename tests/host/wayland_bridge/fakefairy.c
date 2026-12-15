/* A stand-in for libfairy on Linux, so the Wayland bridge can be run against real clients in WSL (tests/host/test_wayland_bridge.py): windows are buffers in
 * memory, every request is logged on stderr as "[fairy] ...", and the input comes from a script (FAKEFAIRY_SCRIPT, one step a line, its time in
 * milliseconds after the first window was made):
 *
 *   focus | enter X Y | move X Y | press B | release B | wheel N | key CODE DOWN | type TEXT | configure W H | maximize | close | dump NAME | quit
 *   ctrl LETTER (Ctrl+letter) | clip TEXT (another client sets the clipboard) | pmove X Y | ppress B | prelease B (to the newest popup) |
 *   closepopups (a click elsewhere: fairyd closes every popup)
 *
 * Events go to the newest window. `dump NAME` writes every window's pixels to $FAKEFAIRY_DUMP/NAME-ID.ppm. Like fairyd, a new window gets the focus, and
 * fairy_window_move with another content size answers with a configure. Only the calls the bridge makes are here. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fairy.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/timerfd.h>

struct FairyWindow {
    uint32_t id;
    int w, h, bs, ox, oy, cw, ch;
    unsigned flags, state;
    uint32_t *px;
    void *user;
    int commits;
    char title[64];
    struct FairyWindow *next;
};

struct FairyDisplay {
    int tfd, scale;
    FairyWindow *wins, *focus;
    uint32_t next_id;
    FairyEvent q[512];
    int qh, qt;
    long t0;
    uint8_t mods;
    bool quit;
    char *clip;
    size_t cliplen;
};

typedef struct { long at; char cmd[16]; char arg[64]; int a, b; } Step;
static Step g_steps[256];
static int g_nsteps, g_next_step;
static FairyDisplay g_d;

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void flog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void flog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[fairy] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    fflush(stderr);
    va_end(ap);
}

static void push(FairyEvent ev) {
    int n = (g_d.qh + 1) % 512;
    if (n == g_d.qt) return;
    g_d.q[g_d.qh] = ev;
    g_d.qh = n;
}

static FairyWindow *newest(void) {                             /* the newest window that is not a popup */
    for (FairyWindow *w = g_d.wins; w; w = w->next) if (!(w->flags & FW_POPUP)) return w;
    return NULL;
}

static FairyWindow *newest_popup(void) {
    for (FairyWindow *w = g_d.wins; w; w = w->next) if (w->flags & FW_POPUP) return w;
    return NULL;
}

static void focus_to(FairyWindow *w) {
    if (g_d.focus == w) return;
    if (g_d.focus) { FairyEvent e = { .type = FEV_FOCUS, .window = g_d.focus }; e.u.focus.gained = 0; push(e); }
    g_d.focus = w;
    if (w) { FairyEvent e = { .type = FEV_FOCUS, .window = w }; e.u.focus.gained = 1; push(e); }
}

static void key(uint8_t code, uint8_t down) {
    if (code == KEY_LSHIFT || code == KEY_RSHIFT) g_d.mods = down ? (g_d.mods | MOD_SHIFT) : (g_d.mods & ~MOD_SHIFT);
    if (code == KEY_LCTRL) g_d.mods = down ? (g_d.mods | MOD_CTRL) : (g_d.mods & ~MOD_CTRL);
    if (code == KEY_LALT) g_d.mods = down ? (g_d.mods | MOD_ALT) : (g_d.mods & ~MOD_ALT);
    if (!g_d.focus) return;
    FairyEvent e = { .type = FEV_KEY, .window = g_d.focus };
    e.u.key.code = code;
    e.u.key.mods = g_d.mods;
    e.u.key.down = down;
    push(e);
}

static uint8_t char_code(char c, bool *shift) {
    static const char *rows[] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
    static const uint8_t base[] = { 0x10, 0x1E, 0x2C };
    *shift = c >= 'A' && c <= 'Z';
    if (*shift) c = (char)(c - 'A' + 'a');
    for (int r = 0; r < 3; r++) { const char *p = strchr(rows[r], c); if (p && c) return (uint8_t)(base[r] + (p - rows[r])); }
    if (c >= '1' && c <= '9') return (uint8_t)(0x02 + c - '1');
    if (c == '0') return 0x0B;
    if (c == ' ') return 0x39;
    return 0;
}

static void dump(const char *name) {
    const char *dir = getenv("FAKEFAIRY_DUMP");
    if (!dir) return;
    for (FairyWindow *w = g_d.wins; w; w = w->next) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s-%u.ppm", dir, name, w->id);
        FILE *f = fopen(path, "wb");
        if (!f) continue;
        int W = w->w * w->bs, H = w->h * w->bs;
        fprintf(f, "P6\n%d %d\n255\n", W, H);
        for (int i = 0; i < W * H; i++) { uint32_t p = w->px[i]; fputc((p >> 16) & 255, f); fputc((p >> 8) & 255, f); fputc(p & 255, f); }
        fclose(f);
        flog("dump %s: window %u, %dx%d", path, w->id, W, H);
    }
}

static void pointer_to(FairyWindow *w, int kind, int x, int y, int button, int wheel);
static void pointer(int kind, int x, int y, int button, int wheel) { pointer_to(newest(), kind, x, y, button, wheel); }

static void pointer_to(FairyWindow *w, int kind, int x, int y, int button, int wheel) {
    if (!w) return;
    static FairyWindow *last_w;                                 /* presses, releases and the wheel happen where the pointer is, as fairyd has it */
    static int last_x, last_y;
    static uint8_t buttons;
    if (kind == FP_ENTER || kind == FP_MOVE) { last_w = w; last_x = x; last_y = y; }
    else if (last_w == w) { x = last_x; y = last_y; }
    if (kind == FP_PRESS) buttons |= (uint8_t)button;
    if (kind == FP_RELEASE) buttons &= (uint8_t)~button;
    FairyEvent e = { .type = FEV_POINTER, .window = w };
    e.u.pointer.buttons = buttons;
    e.u.pointer.x = x; e.u.pointer.y = y; e.u.pointer.kind = (uint8_t)kind; e.u.pointer.button = (uint8_t)button; e.u.pointer.wheel = wheel;
    e.u.pointer.mods = g_d.mods;
    push(e);
}

static void run_step(const Step *s) {
    FairyWindow *w = newest();
    flog("script: %s %s", s->cmd, s->arg);
    if (!strcmp(s->cmd, "focus")) focus_to(w);
    else if (!strcmp(s->cmd, "enter")) pointer(FP_ENTER, s->a, s->b, 0, 0);
    else if (!strcmp(s->cmd, "move")) pointer(FP_MOVE, s->a, s->b, 0, 0);
    else if (!strcmp(s->cmd, "press")) pointer(FP_PRESS, 0, 0, s->a, 0);
    else if (!strcmp(s->cmd, "release")) pointer(FP_RELEASE, 0, 0, s->a, 0);
    else if (!strcmp(s->cmd, "wheel")) pointer(FP_WHEEL, 0, 0, 0, s->a);
    else if (!strcmp(s->cmd, "key")) key((uint8_t)s->a, (uint8_t)s->b);
    else if (!strcmp(s->cmd, "type")) {
        for (const char *p = s->arg; *p; p++) {
            bool shift;
            uint8_t c = char_code(*p, &shift);
            if (!c) continue;
            if (shift) key(KEY_LSHIFT, 1);
            key(c, 1);
            key(c, 0);
            if (shift) key(KEY_LSHIFT, 0);
        }
    } else if ((!strcmp(s->cmd, "configure") || !strcmp(s->cmd, "maximize")) && w) {
        bool max = !strcmp(s->cmd, "maximize");
        w->cw = max ? 1024 : s->a;
        w->ch = max ? 736 - 22 : s->b;
        w->state = max ? FS_MAXIMIZED : FS_NORMAL;
        FairyEvent e = { .type = FEV_CONFIGURE, .window = w };
        e.u.configure.w = w->cw; e.u.configure.h = w->ch; e.u.configure.state = w->state; e.u.configure.focused = g_d.focus == w;
        push(e);
    } else if (!strcmp(s->cmd, "close") && w) {
        FairyEvent e = { .type = FEV_CLOSE, .window = w };
        push(e);
    } else if (!strcmp(s->cmd, "dump")) dump(s->arg);
    else if (!strcmp(s->cmd, "quit")) g_d.quit = true;
    else if (!strcmp(s->cmd, "ctrl")) {
        bool shift;
        uint8_t c = char_code(s->arg[0], &shift);
        key(KEY_LCTRL, 1);
        key(c, 1);
        key(c, 0);
        key(KEY_LCTRL, 0);
    } else if (!strcmp(s->cmd, "clip")) {
        free(g_d.clip);
        g_d.clip = strdup(s->arg);
        g_d.cliplen = strlen(s->arg);
        FairyEvent e = { .type = FEV_CLIPBOARD_CHANGED };
        e.u.clipchange.len = (uint32_t)g_d.cliplen;
        e.u.clipchange.mine = 0;
        push(e);
    } else if (!strcmp(s->cmd, "pmove")) pointer_to(newest_popup(), FP_MOVE, s->a, s->b, 0, 0);
    else if (!strcmp(s->cmd, "ppress")) pointer_to(newest_popup(), FP_PRESS, 0, 0, s->a, 0);
    else if (!strcmp(s->cmd, "prelease")) pointer_to(newest_popup(), FP_RELEASE, 0, 0, s->a, 0);
    else if (!strcmp(s->cmd, "closepopups")) {
        for (FairyWindow *p = g_d.wins; p; p = p->next)
            if (p->flags & FW_POPUP) { FairyEvent e = { .type = FEV_CLOSE, .window = p }; push(e); }
    }
}

static void load_script(void) {
    const char *path = getenv("FAKEFAIRY_SCRIPT");
    if (!path) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f) && g_nsteps < 256) {
        Step *s = &g_steps[g_nsteps];
        memset(s, 0, sizeof *s);
        if (line[0] == '#' || sscanf(line, "%ld %15s", &s->at, s->cmd) != 2) continue;
        char *rest = strstr(line, s->cmd) + strlen(s->cmd);
        while (*rest == ' ') rest++;
        rest[strcspn(rest, "\n")] = 0;
        snprintf(s->arg, sizeof s->arg, "%s", rest);
        sscanf(rest, "%i %i", &s->a, &s->b);
        g_nsteps++;
    }
    fclose(f);
}

FairyDisplay *fairy_connect(const char *app_name) {
    (void)app_name;
    g_d.tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    struct itimerspec it = { { 0, 10 * 1000000 }, { 0, 10 * 1000000 } };
    timerfd_settime(g_d.tfd, 0, &it, NULL);
    const char *sc = getenv("FAKEFAIRY_SCALE");
    g_d.scale = sc ? atoi(sc) : 1;
    g_d.next_id = 1;
    load_script();
    flog("connected (scale %d, %d script steps)", g_d.scale, g_nsteps);
    return &g_d;
}

int fairy_scale(FairyDisplay *d) { return d->scale; }
void fairy_disconnect(FairyDisplay *d) { dump("exit"); close(d->tfd); }
int fairy_fd(FairyDisplay *d) { return d->tfd; }
void fairy_screen_size(FairyDisplay *d, int *w, int *h) { (void)d; *w = 1024; *h = 768; }
void fairy_work_area(FairyDisplay *d, int *x, int *y, int *w, int *h) { (void)d; *x = 0; *y = 0; *w = 1024; *h = 736; }
void fairy_subscribe_windows(FairyDisplay *d) { (void)d; }

FairyWindow *fairy_window_create_at(FairyDisplay *d, int x, int y, int w, int h, const char *title, unsigned flags, FairyWindow *parent);
FairyWindow *fairy_window_create(FairyDisplay *d, int w, int h, const char *title, unsigned flags) {
    return fairy_window_create_at(d, -1, -1, w, h, title, flags, NULL);
}

FairyWindow *fairy_window_create_at(FairyDisplay *d, int x, int y, int w, int h, const char *title, unsigned flags, FairyWindow *parent) {
    (void)parent;
    FairyWindow *win = calloc(1, sizeof *win);
    win->id = d->next_id++;
    win->bs = (flags & FW_HIDPI) ? d->scale : 1;
    win->w = win->cw = w;
    win->h = win->ch = h;
    win->ox = x >= 0 ? x : 40;
    win->oy = y >= 0 ? y : 30;
    win->flags = flags;
    win->px = calloc((size_t)w * h * win->bs * win->bs, 4);
    snprintf(win->title, sizeof win->title, "%s", title);
    win->next = d->wins;
    d->wins = win;
    if (!d->t0) d->t0 = now_ms();
    if (flags & FW_POPUP) flog("popup %u created at %d,%d %dx%d flags 0x%x", win->id, win->ox, win->oy, w, h, flags);
    else flog("window %u created %dx%d \"%s\" flags 0x%x", win->id, w, h, title, flags);
    if (!(flags & FW_POPUP)) focus_to(win);                    /* popups never take the focus */
    return win;
}

void fairy_window_destroy(FairyWindow *win) {
    FairyDisplay *d = &g_d;
    flog("window %u destroyed after %d commits", win->id, win->commits);
    for (FairyWindow **pp = &d->wins; *pp; pp = &(*pp)->next) if (*pp == win) { *pp = win->next; break; }
    for (int i = d->qt; i != d->qh; i = (i + 1) % 512) if (d->q[i].window == win) d->q[i].type = FEV_NONE;
    if (d->focus == win) { d->focus = NULL; if (d->wins) focus_to(d->wins); }
    free(win->px);
    free(win);
}

uint32_t *fairy_window_pixels(FairyWindow *win, int *w, int *h, int *stride) {
    if (w) *w = win->w * win->bs;
    if (h) *h = win->h * win->bs;
    if (stride) *stride = win->w * win->bs;
    return win->px;
}

int fairy_window_scale(FairyWindow *win) { return win->bs; }

void fairy_window_commit(FairyWindow *win, int x, int y, int w, int h) {
    if (++win->commits <= 3 || win->commits % 50 == 0) {
        uint32_t c = win->px[(size_t)(win->h * win->bs / 2) * (size_t)(win->w * win->bs) + (size_t)(win->w * win->bs / 2)];
        flog("window %u commit %d: %d,%d %dx%d, centre pixel %06x", win->id, win->commits, x, y, w, h, c);
    }
}

int fairy_window_resize(FairyWindow *win, int w, int h) {
    if (w < 1 || h < 1) return -1;
    free(win->px);
    win->px = calloc((size_t)w * h * win->bs * win->bs, 4);
    win->w = w;
    win->h = h;
    flog("window %u buffer %dx%d", win->id, w, h);
    return 0;
}

void fairy_window_set_title(FairyWindow *win, const char *title) { snprintf(win->title, sizeof win->title, "%s", title); flog("window %u title \"%s\"", win->id, title); }
void fairy_window_set_state(FairyWindow *win, unsigned state) { flog("window %u state %u", win->id, state); }
void fairy_window_set_cursor(FairyWindow *win, unsigned shape) { flog("window %u cursor %u", win->id, shape); }
void fairy_window_set_minsize(FairyWindow *win, int w, int h) { flog("window %u min size %dx%d", win->id, w, h); }
uint32_t fairy_window_id(FairyWindow *win) { return win->id; }
void fairy_window_set_user(FairyWindow *win, void *user) { win->user = user; }
void *fairy_window_user(FairyWindow *win) { return win->user; }

void fairy_window_geometry(FairyWindow *win, int *x, int *y, int *w, int *h) {
    if (x) *x = win->ox;
    if (y) *y = win->oy;
    if (w) *w = win->cw + 8;
    if (h) *h = win->ch + 30;
}

void fairy_window_move(FairyWindow *win, int x, int y, int w, int h) {
    flog("window %u moved to %d,%d with content %dx%d", win->id, x, y, w, h);
    win->ox = x;
    win->oy = y;
    if (w > 0 && h > 0 && (w != win->cw || h != win->ch)) {
        win->cw = w;
        win->ch = h;
        FairyEvent e = { .type = FEV_CONFIGURE, .window = win };
        e.u.configure.w = w; e.u.configure.h = h; e.u.configure.state = win->state; e.u.configure.focused = g_d.focus == win;
        push(e);
    }
}

int fairy_next_event(FairyDisplay *d, FairyEvent *ev, int timeout_ms) {
    (void)timeout_ms;
    uint64_t ticks;
    while (read(d->tfd, &ticks, sizeof ticks) > 0) { }
    if (d->t0) {
        long t = now_ms() - d->t0;
        while (g_next_step < g_nsteps && g_steps[g_next_step].at <= t) run_step(&g_steps[g_next_step++]);
    }
    if (d->quit) { ev->type = FEV_DISCONNECTED; ev->window = NULL; return -1; }
    while (d->qt != d->qh) {
        FairyEvent *e = &d->q[d->qt];
        d->qt = (d->qt + 1) % 512;
        if (e->type != FEV_NONE) { *ev = *e; return 1; }
    }
    return 0;
}

/* ---- W2: the clipboard, cursor images, move and resize, activation ---- */

void fairy_clipboard_set(FairyDisplay *d, const char *text, size_t len) {
    free(d->clip);
    d->clip = malloc(len + 1);
    memcpy(d->clip, text, len);
    d->clip[len] = 0;
    d->cliplen = len;
    flog("clipboard set, %zu bytes: '%.60s'", len, d->clip);
}

void fairy_clipboard_subscribe(FairyDisplay *d) { (void)d; flog("clipboard subscribed"); }

char *fairy_clipboard_fetch(FairyDisplay *d, size_t *len) {
    char *t = malloc(d->cliplen + 1);
    if (!t) return NULL;
    memcpy(t, d->clip ? d->clip : "", d->cliplen);
    t[d->cliplen] = 0;
    if (len) *len = d->cliplen;
    flog("clipboard fetched, %zu bytes", d->cliplen);
    return t;
}

int fairy_window_set_cursor_image(FairyWindow *win, const uint32_t *argb, int w, int h, int hotx, int hoty, int scale) {
    int opaque = 0;
    for (int i = 0; i < w * h; i++) opaque += (argb[i] >> 24) != 0;
    flog("window %u cursor image %dx%d, hot spot %d,%d, scale %d, %d pixels not transparent", win->id, w, h, hotx, hoty, scale, opaque);
    return 0;
}

void fairy_window_begin_move(FairyWindow *win) { flog("window %u begin move", win->id); }
void fairy_window_begin_resize(FairyWindow *win, unsigned edges) { flog("window %u begin resize, edges %u", win->id, edges); }
void fairy_window_decor(FairyWindow *win, int *l, int *t, int *r, int *b) {
    bool frame = !(win->flags & (FW_NO_DECOR | FW_POPUP));
    if (l) *l = frame ? 4 : 0;
    if (t) *t = frame ? 26 : 0;
    if (r) *r = frame ? 4 : 0;
    if (b) *b = frame ? 4 : 0;
}
void fairy_window_activate(FairyDisplay *d, uint32_t id) { (void)d; flog("window %u activated", id); }
