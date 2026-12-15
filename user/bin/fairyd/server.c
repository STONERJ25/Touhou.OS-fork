/* Clients, the wire protocol, window creation and destruction, task-list updates. */
#include "fairyd.h"
#include "framepub.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <gensokyo.h>

Server S;

/* A line for both stderr and the kernel log: what fairyd refused, and why (the log is where the owner and the tests look). */
static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "fairyd: %s\n", line);
    gap_log(line);
}

/* ---------------------------------------------------------------- output */

void send_msg(Client *c, uint16_t type, uint32_t win, uint32_t serial, const void *payload, size_t plen) {
    if (!c || c->dead) return;
    uint8_t buf[FAIRY_MSG_MAX];
    if (sizeof(FairyHdr) + plen > sizeof buf) return;
    FairyHdr h = { (uint32_t)(sizeof h + plen), type, 0, win, serial };
    memcpy(buf, &h, sizeof h);
    if (plen) memcpy(buf + sizeof h, payload, plen);
    size_t off = 0;
    int stalls = 0;
    while (off < h.size) {
        ssize_t n = write(c->fd, buf + off, h.size - off);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) {
            if (off == 0) return;                           /* the client is not reading: drop this message, keep the stream intact */
            struct pollfd pf = { c->fd, POLLOUT, 0 };       /* half a message went out: we must finish it or lose the client */
            poll(&pf, 1, 20);
            if (++stalls > 5) { c->dead = true; return; }
            continue;
        }
        c->dead = true;
        return;
    }
}

void server_send_hotkey(uint32_t which) {
    FeHotkey k = { which };
    for (Client *c = S.clients; c; c = c->next) if (c->is_shell) send_msg(c, FE_HOTKEY, 0, 0, &k, sizeof k);
}

bool server_have_shell(void) {
    for (Client *c = S.clients; c; c = c->next) if (c->is_shell && !c->dead) return true;
    return false;
}

void server_mark_list_dirty(void) { S.list_dirty = true; }

static bool listed(const Win *w) { return !(w->flags & (FW_SKIP_TASKS | FW_PANEL | FW_DESKTOP | FW_POPUP)); }

void server_send_window_list(void) {
    FeWindows list;
    memset(&list, 0, sizeof list);
    /* by window id, so task lists keep a stable order */
    Win *sorted[MAX_WINS];
    int n = 0;
    for (int i = 0; i < S.nwins; i++) if (listed(S.wins[i])) sorted[n++] = S.wins[i];
    for (int a = 1; a < n; a++) for (int b = a; b > 0 && sorted[b]->id < sorted[b - 1]->id; b--) { Win *t = sorted[b]; sorted[b] = sorted[b - 1]; sorted[b - 1] = t; }
    for (int i = 0; i < n && list.count < FAIRY_MAX_LIST; i++) {
        Win *w = sorted[i];
        FeWinInfo *e = &list.win[list.count++];
        e->id = w->id;
        e->flags = w->flags;
        e->state = w->visible ? w->state : FS_MINIMIZED;
        e->focused = S.focus == w;
        e->pid = w->client->pid;
        Rect o = win_outer(w);
        e->x = o.x; e->y = o.y; e->w = o.w; e->h = o.h;
        strncpy(e->title, w->title, sizeof e->title - 1);
    }
    size_t len = sizeof list.count + (size_t)list.count * sizeof(FeWinInfo);
    for (Client *c = S.clients; c; c = c->next) if (c->subscribed) send_msg(c, FE_WINDOWS, 0, 0, &list, len);
}

void server_flush_list(void) {
    if (!S.list_dirty) return;
    S.list_dirty = false;
    server_send_window_list();
}

/* ---------------------------------------------------------------- windows */

/* bw, bh: the content size in logical pixels; the buffer holds w->bscale times as many in each direction. */
/* ---------------------------------------------------------------- files clients name in FAIRY_SHM_DIR
 *
 * fairyd's working directory is FAIRY_SHM_DIR itself (server_init checks it and goes there), and a client may name only an entry of it: one name,
 * no '/' (a directory component could be swapped for a link after the checks), opened with O_NOFOLLOW (a link at the name is refused), a regular
 * file of the client's own user. A file is deleted by name only while the name still leads to the file that was checked (lstat: no link, same
 * device and inode). At the login screen fairyd runs as root, /tmp/fairy is root's and sticky, and only root's clients are served (server_accept),
 * so nobody else can put or swap a name there that root would follow. */

/* The entry a client's path names: what follows FAIRY_SHM_DIR "/", or NULL when that is not one plain name. */
static const char *shm_name(const char *path) {
    size_t k = strlen(FAIRY_SHM_DIR);
    if (strncmp(path, FAIRY_SHM_DIR "/", k + 1)) return NULL;
    const char *name = path + k + 1;
    if (!name[0] || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..") || strlen(name) > 60) return NULL;
    return name;
}

/* Opens the entry for a client: a regular file of the client's own user, through no link; -1 otherwise. */
static int open_client_file(Client *c, const char *name, int flags, struct stat *st) {
    struct gpeercred cr;
    if (getpeercred(c->fd, &cr) < 0) return -1;
    int fd = open(name, flags | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (fstat(fd, st) < 0 || !S_ISREG(st->st_mode) || st->st_uid != cr.uid) { close(fd); return -1; }
    return fd;
}

/* Deletes the entry if it is still the file that was opened. */
static void unlink_if_same(const char *name, unsigned long dev, unsigned long ino) {
    struct stat st;
    if (!name[0] || lstat(name, &st) < 0 || !S_ISREG(st.st_mode) || (unsigned long)st.st_dev != dev || (unsigned long)st.st_ino != ino) return;
    unlink(name);
}

static int map_buffer(Client *c, Win *w, const char *path, int bw, int bh) {
    if (bw > 8192 || bh > 8192) return -1;
    bw *= w->bscale;
    bh *= w->bscale;
    const char *name = shm_name(path);
    if (!name) return -1;
    struct stat st;
    int fd = open_client_file(c, name, O_RDWR, &st);
    if (fd < 0) return -1;
    if ((size_t)st.st_size < (size_t)bw * (size_t)bh * 4 || bw < 1 || bh < 1 || bw > 8192 || bh > 8192) { close(fd); return -1; }
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return -1;
    if (w->buf) munmap(w->buf, w->map_len);
    w->buf = m;
    w->map_len = (size_t)st.st_size;
    w->bw = bw; w->bh = bh; w->bstride = bw;
    strncpy(w->shm_path, name, sizeof w->shm_path - 1);
    w->shm_path[sizeof w->shm_path - 1] = 0;
    w->shm_dev = (unsigned long)st.st_dev;
    w->shm_ino = (unsigned long)st.st_ino;
    return 0;
}

void win_destroy(Win *w) {
    int idx = -1;
    for (int i = 0; i < S.nwins; i++) if (S.wins[i] == w) idx = i;
    if (idx < 0) return;
    comp_damage_win(w);
    memmove(&S.wins[idx], &S.wins[idx + 1], (size_t)(S.nwins - idx - 1) * sizeof(Win *));
    S.nwins--;
    bool had_focus = S.focus == w;
    if (S.lock == w) S.lock = NULL;
    if (S.focus == w) S.focus = NULL;
    if (S.hover == w) S.hover = NULL;
    if (S.grab == w) S.grab = NULL;
    if (S.drag_win == w) { S.drag_win = NULL; S.drag_mode = 0; }
    if (S.last_title_win == w) S.last_title_win = NULL;
    if (w->buf) munmap(w->buf, w->map_len);
    if (w->shm_path[0]) unlink_if_same(w->shm_path, w->shm_dev, w->shm_ino);
    free(w->cimg);
    bool was_panel = (w->flags & FW_PANEL) != 0;
    free(w);
    if (was_panel) work_area_recompute();
    if (had_focus) wm_focus_fallback();
    server_mark_list_dirty();
}

static void destroy_client_windows(Client *c) {
    for (int i = S.nwins - 1; i >= 0; i--)
        if (S.wins[i]->client == c) win_destroy(S.wins[i]);
}

void server_drop_client(Client *c) {
    framepub_client_gone(c);
    destroy_client_windows(c);
    for (Client **pp = &S.clients; *pp; pp = &(*pp)->next)
        if (*pp == c) { *pp = c->next; break; }
    close(c->fd);
    free(c);
    server_mark_list_dirty();
}

static void handle_create(Client *c, const FairyHdr *h, const FmCreate *m) {
    if (S.nwins >= MAX_WINS) {
        FeError e = { 1, "too many windows" };
        send_msg(c, FE_ERROR, 0, h->serial, &e, sizeof e);
        return;
    }
    if ((m->flags & FW_LOCK) && S.lock) {                                  /* one lock at a time */
        FeError e = { 3, "the screen is already locked" };
        send_msg(c, FE_ERROR, 0, h->serial, &e, sizeof e);
        return;
    }
    Win *w = calloc(1, sizeof *w);
    if (!w) return;
    w->id = S.next_win++;
    w->client = c;
    w->flags = m->flags;
    w->bscale = (w->flags & FW_HIDPI) && S.scale > 1 ? S.scale : 1;
    if (w->flags & FW_LOCK) w->flags |= FW_FULLSCREEN | FW_NO_DECOR | FW_SKIP_TASKS;
    strncpy(w->title, m->title, sizeof w->title - 1);
    w->cw = m->w; w->ch = m->h;
    w->parent = m->parent;
    w->visible = true;
    w->cursor = FC_ARROW;
    int maxw = S.screen_w, maxh = S.screen_h;
    if (win_has_decor(w)) { maxw -= 2 * BORDER; maxh -= DECOR_T + BORDER; }
    if (w->flags & (FW_FULLSCREEN | FW_DESKTOP)) { w->cw = S.screen_w; w->ch = S.screen_h; }
    if (w->cw > maxw) w->cw = maxw;
    if (w->ch > maxh) w->ch = maxh;
    if (w->cw < 1) w->cw = 1;
    if (w->ch < 1) w->ch = 1;
    char path[64];
    strncpy(path, m->shm, sizeof path - 1);
    path[sizeof path - 1] = 0;
    if (map_buffer(c, w, path, m->w, m->h) < 0) {
        FeError e = { 2, "cannot map the window buffer" };
        send_msg(c, FE_ERROR, 0, h->serial, &e, sizeof e);
        free(w);
        return;
    }
    wm_place_new(w, m->x, m->y);
    win_insert(w);
    if (w->flags & FW_LOCK) S.lock = w;
    if (w->flags & FW_PANEL) work_area_recompute();
    Rect o = win_outer(w);
    FeCreated cr = { w->cw, w->ch, o.x, o.y, o.w, o.h, 0, 0, 0, 0 };
    if (win_has_decor(w)) { cr.decor_l = cr.decor_r = cr.decor_b = BORDER; cr.decor_t = DECOR_T; }
    send_msg(c, FE_CREATED, w->id, h->serial, &cr, sizeof cr);
    comp_damage_win(w);
    if (!(w->flags & (FW_NO_FOCUS | FW_POPUP | FW_PANEL))) { win_raise(w); win_focus(w); }
    server_mark_list_dirty();
}

/* ---------------------------------------------------------------- the clipboard and the files clients hand over */

/* A new clipboard text; the subscribers hear who set it, so a client tells its own change from another's (the Wayland bridge). */
static void clip_store(Client *setter, const char *data, size_t n) {
    if (n > FAIRY_CLIP_MAX) n = FAIRY_CLIP_MAX;
    char *nc = malloc(n + 1);
    if (!nc) return;
    memcpy(nc, data, n);
    nc[n] = 0;
    free(S.clip);
    S.clip = nc;
    S.cliplen = n;
    S.clip_serial++;
    FeClipChanged ch = { (uint32_t)n, setter ? setter->id : 0 };
    for (Client *k = S.clients; k; k = k->next) if (k->clip_subscribed) send_msg(k, FE_CLIPBOARD_CHANGED, 0, 0, &ch, sizeof ch);
}

/* Reads up to max bytes of a file client c left in FAIRY_SHM_DIR (the larger clipboard, cursor images) and deletes it. Only a regular file of the
 * client's own user (or anybody's for root) is taken: a client cannot have the server read and delete another user's file. -1 when refused. */
static ssize_t take_shared_file(Client *c, const char *field, size_t fieldlen, void *buf, size_t max) {
    char path[64];
    size_t n = fieldlen < sizeof path ? fieldlen : sizeof path;
    memcpy(path, field, n);
    path[n - 1] = 0;
    const char *name = shm_name(path);
    if (!name) return -1;
    struct stat st;
    int fd = open_client_file(c, name, O_RDONLY, &st);
    if (fd < 0) return -1;
    size_t got = 0;
    while (got < max) {
        ssize_t r = read(fd, (char *)buf + got, max - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    unlink_if_same(name, (unsigned long)st.st_dev, (unsigned long)st.st_ino);
    return (ssize_t)got;
}

/* FM_CLIPBOARD_GET_FILE: the whole clipboard in a new file of FAIRY_SHM_DIR (created, never followed or reused: O_EXCL, O_NOFOLLOW) that the client
 * reads and deletes. It is fairyd's own, mode 0600: the client is the same user, or root (a root fairyd serves nobody else), so no owner changes. */
static void clip_send_file(Client *c, uint32_t serial) {
    FeClipFile f;
    memset(&f, 0, sizeof f);
    char name[48];
    int fd = -1;
    for (int tries = 0; tries < 8 && fd < 0; tries++) {         /* a name somebody put there first is skipped, not opened */
        snprintf(name, sizeof name, "clip-%u-%u-%lu.txt", c->id, ++c->clip_files, (unsigned long)S.now_ms);
        fd = open(name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    }
    if (fd < 0) return;
    size_t off = 0;
    while (off < S.cliplen) {
        ssize_t w = write(fd, S.clip + off, S.cliplen - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(fd);
    snprintf(f.path, sizeof f.path, "%s/%s", FAIRY_SHM_DIR, name);
    f.len = (uint32_t)off;
    send_msg(c, FE_CLIPBOARD_FILE, 0, serial, &f, sizeof f);
}

/* FM_SET_CURSOR_IMAGE: the image in physical pixels (enlarged or reduced, nearest neighbour, from its own scale to the screen's), kept by the window. */
static void set_cursor_image(Client *c, Win *w, const FmCursorImage *m) {
    if (m->w < 1 || m->h < 1 || m->w > FAIRY_CURSOR_MAX || m->h > FAIRY_CURSOR_MAX || m->scale < 1 || m->scale > 8) return;
    size_t bytes = (size_t)m->w * (size_t)m->h * 4;
    uint32_t *img = malloc(bytes);
    if (!img) return;
    ssize_t got = take_shared_file(c, m->path, sizeof m->path, img, bytes);
    if (got != (ssize_t)bytes) { free(img); return; }
    int pw = m->w * S.scale / m->scale, ph = m->h * S.scale / m->scale;
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (pw > 256) pw = 256;
    if (ph > 256) ph = 256;
    uint32_t *phys = malloc((size_t)pw * (size_t)ph * 4);
    if (!phys) { free(img); return; }
    for (int y = 0; y < ph; y++)
        for (int x = 0; x < pw; x++) {
            int sx = x * m->scale / S.scale, sy = y * m->scale / S.scale;
            phys[(size_t)y * pw + x] = img[(size_t)(sy < m->h ? sy : m->h - 1) * m->w + (sx < m->w ? sx : m->w - 1)];
        }
    free(img);
    free(w->cimg);
    w->cimg = phys;
    w->cimg_w = pw;
    w->cimg_h = ph;
    w->cimg_hx = m->hotx * S.scale / m->scale;
    w->cimg_hy = m->hoty * S.scale / m->scale;
    w->cimg_id = ++S.next_cimg_id;
    w->cursor = FC_IMAGE;
    if (S.hover == w || S.grab == w) cursor_set_for(FC_IMAGE, w);
}

/* ---------------------------------------------------------------- protocol */

static void handle_msg(Client *c, const FairyHdr *h, const uint8_t *p) {
    size_t plen = h->size - sizeof *h;
    Win *w = h->win ? win_by_id(h->win) : NULL;
    if (w && w->client != c && h->type != FM_ACTIVATE && h->type != FM_REQUEST_CLOSE && !(c->is_shell && h->type == FM_SET_STATE)) w = NULL;   /* only the owner (or the shell) may touch a window */
    switch (h->type) {
    case FM_HELLO: {
        if (plen < sizeof(FmHello)) break;
        const FmHello *m = (const FmHello *)p;
        c->pid = m->pid;
        strncpy(c->name, m->name, sizeof c->name - 1);
        FeWelcome wl = { FAIRY_VERSION, c->id, S.screen_w, S.screen_h, S.work_x, S.work_y, S.work_w, S.work_h, S.scale };
        send_msg(c, FE_WELCOME, 0, h->serial, &wl, sizeof wl);
        break;
    }
    case FM_CREATE:
        if (plen >= sizeof(FmCreate)) handle_create(c, h, (const FmCreate *)p);
        break;
    case FM_DESTROY:
        if (w) win_destroy(w);
        break;
    case FM_ATTACH: {
        if (!w || plen < sizeof(FmAttach)) break;
        const FmAttach *m = (const FmAttach *)p;
        char path[64];
        strncpy(path, m->shm, sizeof path - 1);
        path[sizeof path - 1] = 0;
        char old[64];
        strncpy(old, w->shm_path, sizeof old);
        old[sizeof old - 1] = 0;
        unsigned long odev = w->shm_dev, oino = w->shm_ino;
        if (map_buffer(c, w, path, m->w, m->h) == 0) {
            if (strcmp(old, w->shm_path)) unlink_if_same(old, odev, oino);
            w->commits++;
            comp_damage(win_content(w));
        }
        break;
    }
    case FM_COMMIT: {
        if (!w || !w->visible || plen < sizeof(FmCommit)) break;
        const FmCommit *m = (const FmCommit *)p;
        w->commits++;                                       /* new pixels: no move hint for this window until the next frame */
        Rect c0 = win_content(w);
        Rect d = { c0.x + m->x, c0.y + m->y, m->w, m->h };
        comp_damage(rect_intersect(d, c0));
        break;
    }
    case FM_SET_TITLE:
        if (w && plen >= sizeof(FmTitle)) {
            strncpy(w->title, ((const FmTitle *)p)->title, sizeof w->title - 1);
            Rect o = win_outer(w);
            comp_damage((Rect){ o.x, o.y, o.w, DECOR_T });
            server_mark_list_dirty();
        }
        break;
    case FM_SET_STATE:
        if (w && plen >= sizeof(FmState)) win_set_state(w, ((const FmState *)p)->state);
        break;
    case FM_SET_CURSOR:
        if (w && plen >= sizeof(FmCursor)) {
            unsigned shape = ((const FmCursor *)p)->shape;
            w->cursor = shape > FC_IMAGE || (shape == FC_IMAGE && !w->cimg) ? FC_ARROW : shape;
            if (S.hover == w || S.grab == w) cursor_set_for(w->cursor, w);
        }
        break;
    case FM_SET_CURSOR_IMAGE:
        if (w && plen >= sizeof(FmCursorImage)) set_cursor_image(c, w, (const FmCursorImage *)p);
        break;
    case FM_BEGIN_MOVE:
        if (w) wm_begin_drag(w, false, 0);
        break;
    case FM_BEGIN_RESIZE:
        if (w && plen >= sizeof(FmResize)) wm_begin_drag(w, true, ((const FmResize *)p)->edges);
        break;
    case FM_MOVE:
        if (w && plen >= sizeof(FmMove)) {
            const FmMove *m = (const FmMove *)p;
            win_set_geometry(w, m->x, m->y, m->w > 0 ? m->w : w->cw, m->h > 0 ? m->h : w->ch);
            if (w->flags & FW_PANEL) work_area_recompute();
        }
        break;
    case FM_RAISE:
        if (w) win_raise(w);
        break;
    case FM_ACTIVATE: {
        Win *t = win_by_id(h->win);
        if (t) {
            if (!t->visible) win_set_state(t, FS_NORMAL);
            else { win_raise(t); win_focus(t); }
        }
        break;
    }
    case FM_REQUEST_CLOSE: {
        Win *t = win_by_id(h->win);
        if (t) wm_request_close(t);
        break;
    }
    case FM_SUBSCRIBE:
        c->subscribed = true;
        S.list_dirty = true;
        break;
    case FM_REGISTER_SHELL:
        c->is_shell = true;
        break;
    case FM_SET_STRUT:
        if (w && plen >= sizeof(FmStrut)) {
            const FmStrut *m = (const FmStrut *)p;
            w->strut_edge = (int)m->edge;
            w->strut_size = m->size;
            work_area_recompute();
        }
        break;
    case FM_SET_MINSIZE:
        if (w && plen >= sizeof(FmMinSize)) { w->minw = ((const FmMinSize *)p)->w; w->minh = ((const FmMinSize *)p)->h; }
        break;
    case FM_CLIPBOARD_SET:
        if (plen >= sizeof(uint32_t)) {
            uint32_t n = ((const FmClipboard *)p)->len;
            if (n > sizeof(((FmClipboard *)0)->data)) n = sizeof(((FmClipboard *)0)->data);
            if (n > plen - sizeof(uint32_t)) n = (uint32_t)(plen - sizeof(uint32_t));
            clip_store(c, ((const FmClipboard *)p)->data, n);
        }
        break;
    case FM_CLIPBOARD_SET_FILE:
        if (plen >= sizeof(FmClipFile)) {
            const FmClipFile *f = (const FmClipFile *)p;
            size_t want = f->len < FAIRY_CLIP_MAX ? f->len : FAIRY_CLIP_MAX;
            char *buf = malloc(want + 1);
            ssize_t got = buf ? take_shared_file(c, f->path, sizeof f->path, buf, want) : -1;
            if (got >= 0) clip_store(c, buf, (size_t)got);
            free(buf);
        }
        break;
    case FM_CLIPBOARD_GET: {                                /* the first 1024 bytes, cut at a character: the whole text is FM_CLIPBOARD_GET_FILE's */
        FeClipboard cb;
        size_t n = S.cliplen < sizeof cb.data ? S.cliplen : sizeof cb.data;
        if (n < S.cliplen) while (n > 0 && ((unsigned char)S.clip[n] & 0xC0) == 0x80) n--;
        cb.len = (uint32_t)n;
        if (n) memcpy(cb.data, S.clip, n);
        send_msg(c, FE_CLIPBOARD, 0, h->serial, &cb, sizeof cb.len + n);
        break;
    }
    case FM_CLIPBOARD_GET_FILE:
        clip_send_file(c, h->serial);
        break;
    case FM_SUBSCRIBE_CLIPBOARD:
        c->clip_subscribed = true;
        break;
    case FM_SCREENSHOT:
        if (plen >= sizeof(FmPath)) {
            char path[sizeof(((FmPath *)0)->path)];
            strncpy(path, ((const FmPath *)p)->path, sizeof path - 1);
            path[sizeof path - 1] = 0;
            comp_screenshot(path);
        }
        break;
    case FM_WARP_POINTER:
        if (plen >= sizeof(FmWarp)) cursor_move_to(((const FmWarp *)p)->x, ((const FmWarp *)p)->y);
        break;
    case FM_QUIT_SERVER:
        S.quit = true;
        break;
    case FM_SET_MODE:                                       /* a new screen size (logical): only root may ask (the VNC server; being a "shell"
                                                               client is self-declared, so it is no permission) */
        if (plen >= sizeof(FmMode) && peer_is_root(c)) {
            const FmMode *m = (const FmMode *)p;
            comp_set_mode(m->w, m->h);
            framepub_resized();                             /* the subscriber hears the outcome, changed or not */
        }
        break;
    case FM_FRAME_SUBSCRIBE:                                /* the frame service for the VNC server (framepub.h) */
        framepub_subscribe(c, h->serial, p, plen);
        break;
    case FM_FRAME_REQUEST:
        framepub_request(c, p, plen);
        break;
    default:
        break;
    }
}

void server_read_client(Client *c) {
    ssize_t n = read(c->fd, c->in + c->in_len, sizeof c->in - c->in_len);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) { c->dead = true; return; }
    if (n < 0) return;
    c->in_len += (size_t)n;
    size_t off = 0;
    while (c->in_len - off >= sizeof(FairyHdr)) {
        FairyHdr h;
        memcpy(&h, c->in + off, sizeof h);
        if (h.size < sizeof h || h.size > FAIRY_MSG_MAX) { c->dead = true; return; }
        if (c->in_len - off < h.size) break;
        handle_msg(c, &h, c->in + off + sizeof h);
        off += h.size;
        if (c->dead) return;
    }
    if (off) {
        memmove(c->in, c->in + off, c->in_len - off);
        c->in_len -= off;
    }
}

void server_accept(void) {
    int fd = accept(S.listen_fd, NULL, NULL);
    if (fd < 0) return;
    /* A fairyd serves its own user and root, nobody else (as the sockets of X and Wayland servers are their user's): the login screen's, which
     * runs as root, serves root only (the greeter; the VNC server), and a resident's desktop is not shown, read (its clipboard) or drawn on by
     * another resident. The kernel tells who connected; a stranger is closed before a word is read. */
    struct gpeercred cr;
    memset(&cr, 0, sizeof cr);
    bool known = getpeercred(fd, &cr) == 0;
    if (!known || (cr.uid != 0 && cr.uid != (uint32_t)geteuid())) {
        if (geteuid() == 0) say("refused a client of user %d (pid %d): this server runs as root and serves root only", known ? (int)cr.uid : -1,
                                known ? (int)cr.pid : -1);
        else say("refused a client of user %d (pid %d): this server serves user %d and root only", known ? (int)cr.uid : -1,
                 known ? (int)cr.pid : -1, (int)geteuid());
        close(fd);
        return;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    Client *c = calloc(1, sizeof *c);
    if (!c) { close(fd); return; }
    c->fd = fd;
    c->id = ++S.next_client;
    c->next = S.clients;
    S.clients = c;
}

/* FAIRY_SHM_DIR: a real directory, sticky (everybody makes entries, only an entry's owner removes or renames it), and fairyd's working
 * directory from here on, so that the names clients give are looked up in it and not through the path again. A root fairyd (the login screen)
 * wants it root's own: anything else there (a link, a file, a directory of another user, made before the login screen started) is moved aside.
 * A resident's fairyd takes root's directory or its own, never a link or another resident's. */
static bool shm_dir_ok(const struct stat *st, bool root) {
    return S_ISDIR(st->st_mode) && (st->st_uid == 0 || (!root && st->st_uid == geteuid()));
}

static void shm_dir_prepare(void) {
    bool root = geteuid() == 0;
    struct stat st;
    for (int attempt = 0;; attempt++) {                     /* a resident racing to put something there again only costs another round */
        if (lstat(FAIRY_SHM_DIR, &st) == 0 && !shm_dir_ok(&st, root)) {
            if (!root) {
                say("%s is not a directory of root's or ours (a link, or user %d's): refusing it", FAIRY_SHM_DIR, (int)st.st_uid);
                exit(1);
            }
            char aside[64];                                 /* a new name: what is moved aside replaces nothing */
            struct stat other;
            int k = 0;
            do snprintf(aside, sizeof aside, "%s.moved-%d-%d", FAIRY_SHM_DIR, (int)getpid(), k++);
            while (lstat(aside, &other) == 0 && k < 100);
            if (rename(FAIRY_SHM_DIR, aside) < 0) { say("cannot move %s aside: %s", FAIRY_SHM_DIR, strerror(errno)); exit(1); }
            say("%s was a %s of user %d: moved aside to %s", FAIRY_SHM_DIR, S_ISLNK(st.st_mode) ? "link" : S_ISDIR(st.st_mode) ? "directory" : "file",
                (int)st.st_uid, aside);
        }
        if (mkdir(FAIRY_SHM_DIR, 01777) < 0 && errno != EEXIST) { say("cannot make %s: %s", FAIRY_SHM_DIR, strerror(errno)); exit(1); }
        if (lstat(FAIRY_SHM_DIR, &st) == 0 && shm_dir_ok(&st, root)) break;
        if (!root || attempt >= 4) { say("%s is not a safe directory", FAIRY_SHM_DIR); exit(1); }
    }
    if (chdir(FAIRY_SHM_DIR) < 0) { say("cannot enter %s: %s", FAIRY_SHM_DIR, strerror(errno)); exit(1); }
    struct stat here;                                       /* the directory checked is the one entered (nobody swapped it in between) */
    if (stat(".", &here) < 0 || here.st_dev != st.st_dev || here.st_ino != st.st_ino) { say("%s changed under us", FAIRY_SHM_DIR); exit(1); }
    if (here.st_uid == geteuid() && (here.st_mode & 07777) != 01777) chmod(".", 01777);   /* ours: sticky and open to all (mkdir may drop the bit) */
}

void server_init(void) {
    S.next_win = 1;
    umask(0);                                               /* the login screen runs as root, the desktop as a resident: both must reach the directory */
    shm_dir_prepare();
    DIR *d = opendir(".");                                  /* clean up after a crashed server (in a sticky directory: what is ours, or all as root) */
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            unlink(e->d_name);
        }
        closedir(d);
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, FAIRY_SOCKET);
    unlink("fairyd.sock");
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(fd, 16) < 0) {
        fprintf(stderr, "fairyd: cannot listen on %s: %s\n", FAIRY_SOCKET, strerror(errno));
        exit(1);
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    S.listen_fd = fd;
}
