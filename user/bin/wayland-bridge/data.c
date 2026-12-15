/* The clipboard (wl_data_device_manager, wl_data_device, wl_data_source, wl_data_offer), and both ways with the Fairies clipboard.
 *
 * There is one selection. A client sets it with wl_data_device.set_selection (with the serial of one of its recent input events, as Wayland
 * wants); the client that has the keyboard is offered it (wl_data_device.data_offer, then selection) whenever the keyboard comes to it and whenever
 * the selection changes while it has it. A paste is wl_data_offer.receive(type, fd): the bridge only forwards the receiver's pipe to the source
 * (wl_data_source.send), so the data goes from client to client, any type, any size.
 *
 * To the native side: when a client sets a selection with a text type, the bridge reads it at once through a pipe of its own and gives it to
 * fairy_clipboard_set; reading at once also keeps the text alive after the source exits, as a clipboard manager would. From the native side: fairyd
 * tells the bridge (FE_CLIPBOARD_CHANGED) when another client set its clipboard; the text, fetched whole, becomes the selection, offered as the
 * five text types, and the bridge writes it into the receiver's pipe itself. The old Wayland source is told it lost the selection (cancelled).
 * Drag and drop and the primary selection are not here (W8). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "bridge.h"

#define MIME_MAX   16
#define TEXT_TYPES 5
static const char *const TEXT_MIMES[TEXT_TYPES] = { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING" };

enum { DS_TARGET = 0, DS_SEND, DS_CANCELLED };
enum { DD_DATA_OFFER = 0, DD_ENTER, DD_LEAVE, DD_MOTION, DD_DROP, DD_SELECTION };
enum { DO_OFFER = 0 };

typedef struct {
    Client *c;
    Obj *obj;
    char *mimes[MIME_MAX];
    int nmimes;
} DataSource;

/* the selection */
static struct {
    int kind;                               /* 0 none, 1 a client's wl_data_source, 2 text the bridge holds (from Fairies, or read from a source) */
    Client *c;                              /* kind 1: the source */
    Obj *src;
    uint64_t src_serial;
    char *text;                             /* kind 2, and kind 1 once read */
    size_t len;
    uint32_t gen;                           /* counts the changes: an offer of an older selection pastes nothing */
} SEL;

typedef struct { uint32_t gen; } Offer;

/* pipes being read (a client's selection for Fairies) or written (Fairies' text into a client's paste) */
typedef struct Job {
    int fd;
    bool reading;
    char *buf;
    size_t len, cap, off;
    uint32_t gen;
    struct Job *next;
} Job;
static Job *g_jobs;

static void data_offer_handle(Client *c, Obj *o, int op, Arg *a);
static void data_offer_destroy(Client *c, Obj *o);

static bool is_text(const char *m) {
    for (int i = 0; i < TEXT_TYPES; i++) if (!strcmp(m, TEXT_MIMES[i])) return true;
    return false;
}

static DataSource *source_of(void) {
    if (SEL.kind != 1 || !SEL.c || SEL.c->dead) return NULL;
    Obj *o = obj_get(SEL.c, SEL.src->id);
    return o == SEL.src && o->serial == SEL.src_serial ? o->data : NULL;
}

static void job_free(Job *j) {
    if (j->fd >= 0) close(j->fd);
    free(j->buf);
    free(j);
}

/* ---------------------------------------------------------------- offering */

void data_offer_to(Client *c) {
    if (!c || c->dead) return;
    DataSource *ds = source_of();
    for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
        Obj *dev = c->objs[id];
        if (!dev || dev->iface != &if_wl_data_device) continue;
        if (SEL.kind == 0) { wl_send(c, dev->id, DD_SELECTION, "o", 0u); continue; }
        Offer *of = calloc(1, sizeof *of);
        if (!of) return;
        of->gen = SEL.gen;
        Obj *offer = obj_new_server(c, &if_wl_data_offer, dev->version, data_offer_handle, of, data_offer_destroy);
        if (!offer) { free(of); return; }
        wl_send(c, dev->id, DD_DATA_OFFER, "n", offer->id);
        if (SEL.kind == 1 && ds) for (int i = 0; i < ds->nmimes; i++) wl_send(c, offer->id, DO_OFFER, "s", ds->mimes[i]);
        else for (int i = 0; i < TEXT_TYPES; i++) wl_send(c, offer->id, DO_OFFER, "s", TEXT_MIMES[i]);
        wl_send(c, dev->id, DD_SELECTION, "o", offer->id);
    }
}

static void offer_to_focus(void) {
    if (B.kbd_xs) data_offer_to(B.kbd_xs->c);
}

static void cancel_source(void) {
    DataSource *ds = source_of();
    if (ds) wl_send(SEL.c, ds->obj->id, DS_CANCELLED, "");
}

static void selection_clear_text(void) {
    free(SEL.text);
    SEL.text = NULL;
    SEL.len = 0;
}

/* ---------------------------------------------------------------- pipes */

static void start_read(DataSource *ds) {
    const char *mime = NULL;
    for (int k = 0; k < TEXT_TYPES && !mime; k++)                /* the best text type it has: UTF-8 first */
        for (int i = 0; i < ds->nmimes; i++) if (!strcmp(ds->mimes[i], TEXT_MIMES[k])) { mime = ds->mimes[i]; break; }
    if (!mime) return;
    int p[2];
    if (pipe(p) < 0) return;
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    fcntl(p[0], F_SETFD, FD_CLOEXEC);
    Job *j = calloc(1, sizeof *j);
    if (!j) { close(p[0]); close(p[1]); return; }
    j->fd = p[0];
    j->reading = true;
    j->gen = SEL.gen;
    j->next = g_jobs;
    g_jobs = j;
    wl_send(ds->c, ds->obj->id, DS_SEND, "sh", mime, p[1]);      /* the write end goes to the source, which writes and closes it */
}

static void start_write(int fd, const char *text, size_t len) {
    Job *j = calloc(1, sizeof *j);
    if (!j) { close(fd); return; }
    j->buf = malloc(len ? len : 1);
    if (!j->buf) { free(j); close(fd); return; }
    memcpy(j->buf, text, len);
    j->len = len;
    j->fd = fd;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    j->next = g_jobs;
    g_jobs = j;
}

int data_poll_fill(struct pollfd *pf, int max) {
    int n = 0;
    for (Job *j = g_jobs; j && n < max; j = j->next) pf[n++] = (struct pollfd){ j->fd, (short)(j->reading ? POLLIN : POLLOUT), 0 };
    return n;
}

static void read_done(Job *j) {
    if (j->gen != SEL.gen || SEL.kind != 1) return;              /* the selection changed meanwhile */
    selection_clear_text();
    SEL.text = j->buf ? j->buf : calloc(1, 1);
    SEL.len = j->len;
    j->buf = NULL;
    if (!SEL.text) return;
    fairy_clipboard_set(B.fd, SEL.text, SEL.len);
    plog("client %d's selection: %zu bytes of text to the Fairies clipboard", SEL.c ? SEL.c->num : 0, SEL.len);
}

void data_poll_done(struct pollfd *pf, int n) {
    for (int i = 0; i < n; i++) {
        if (!pf[i].revents) continue;
        Job **pp = &g_jobs;
        while (*pp && (*pp)->fd != pf[i].fd) pp = &(*pp)->next;
        Job *j = *pp;
        if (!j) continue;
        bool finished = false;
        if (j->reading) {
            for (;;) {
                if (j->len == j->cap) {
                    if (j->cap >= FAIRY_CLIP_MAX) { finished = true; break; }   /* enough: the rest is cut */
                    size_t nc = j->cap ? j->cap * 2 : 4096;
                    char *b = realloc(j->buf, nc + 1);
                    if (!b) { finished = true; break; }
                    j->buf = b;
                    j->cap = nc;
                }
                ssize_t r = read(j->fd, j->buf + j->len, j->cap - j->len);
                if (r > 0) { j->len += (size_t)r; continue; }
                if (r == 0 || (errno != EAGAIN && errno != EINTR)) finished = true;
                break;
            }
            if (finished) { if (j->buf) j->buf[j->len] = 0; read_done(j); }
        } else {
            while (j->off < j->len) {
                ssize_t w = write(j->fd, j->buf + j->off, j->len - j->off);
                if (w > 0) { j->off += (size_t)w; continue; }
                if (w < 0 && (errno == EAGAIN || errno == EINTR)) break;
                j->off = j->len;                                 /* the reader went away */
            }
            finished = j->off >= j->len;
        }
        if (finished) { *pp = j->next; job_free(j); }
    }
}

/* ---------------------------------------------------------------- the native side */

void data_native_changed(void) {
    size_t len = 0;
    char *text = fairy_clipboard_fetch(B.fd, &len);
    if (!text) return;
    if (SEL.text && SEL.len == len && !memcmp(SEL.text, text, len)) { free(text); return; }   /* the same text: nothing new */
    cancel_source();
    selection_clear_text();
    SEL.kind = 2;
    SEL.c = NULL;
    SEL.src = NULL;
    SEL.text = text;
    SEL.len = len;
    SEL.gen++;
    plog("the Fairies clipboard changed: %zu bytes offered to Wayland clients", len);
    offer_to_focus();
}

void data_client_gone(Client *c) {
    if (SEL.kind == 1 && SEL.c == c) {                           /* its text, if it was read, outlives it */
        SEL.c = NULL;
        SEL.src = NULL;
        SEL.kind = SEL.text ? 2 : 0;
        SEL.gen++;
        offer_to_focus();
    }
}

/* ---------------------------------------------------------------- the objects */

static void data_offer_destroy(Client *c, Obj *o) { (void)c; free(o->data); }

static void data_offer_handle(Client *c, Obj *o, int op, Arg *a) {
    Offer *of = o->data;
    switch (op) {
    case 1: {                                                    /* receive(mime_type, fd) */
        if (of->gen != SEL.gen) return;                          /* an old offer: the fd is closed, an empty paste */
        DataSource *ds = source_of();
        if (SEL.kind == 1 && ds) {
            wl_send(ds->c, ds->obj->id, DS_SEND, "sh", a[0].s, a[1].h);   /* forwarded: the source writes into the receiver's pipe */
            a[1].h = -1;
        } else if (SEL.kind == 2 && SEL.text && is_text(a[0].s)) {
            start_write(a[1].h, SEL.text, SEL.len);
            a[1].h = -1;
        }
        break;
    }
    case 2: obj_destroy(c, o); break;
    default: break;                                              /* accept, finish, set_actions: drag and drop (W8) */
    }
}

static void source_destroy(Client *c, Obj *o) {
    (void)c;
    DataSource *ds = o->data;
    if (SEL.kind == 1 && SEL.src == o) {                         /* the selection's source goes: its text, if read, stays */
        SEL.c = NULL;
        SEL.src = NULL;
        SEL.kind = SEL.text ? 2 : 0;
        SEL.gen++;
        offer_to_focus();
    }
    for (int i = 0; i < ds->nmimes; i++) free(ds->mimes[i]);
    free(ds);
}

static void source_handle(Client *c, Obj *o, int op, Arg *a) {
    DataSource *ds = o->data;
    if (op == 0) {                                               /* offer(mime_type) */
        if (ds->nmimes < MIME_MAX && strlen(a[0].s) < 256) {
            for (int i = 0; i < ds->nmimes; i++) if (!strcmp(ds->mimes[i], a[0].s)) return;
            ds->mimes[ds->nmimes] = strdup(a[0].s);
            if (ds->mimes[ds->nmimes]) ds->nmimes++;
        }
    } else if (op == 1) obj_destroy(c, o);
}

static void device_handle(Client *c, Obj *o, int op, Arg *a) {
    switch (op) {
    case 0:                                                      /* start_drag: not yet (W8) */
        if (a[0].u) arg_obj(c, a[0].u, &if_wl_data_source, true);
        break;
    case 1: {                                                    /* set_selection(source, serial) */
        Obj *so = a[0].u ? arg_obj(c, a[0].u, &if_wl_data_source, true) : NULL;
        if (a[0].u && !so) return;
        if (!input_serial_recent(c, a[1].u)) { plog("client %d: set_selection with serial %u, not one of its recent input events: ignored", c->num, a[1].u); return; }
        DataSource *old = source_of();
        if (old && (!so || old->obj != so)) cancel_source();
        selection_clear_text();
        SEL.gen++;
        if (!so) {
            SEL.kind = 0;
            SEL.c = NULL;
            SEL.src = NULL;
        } else {
            SEL.kind = 1;
            SEL.c = c;
            SEL.src = so;
            SEL.src_serial = so->serial;
            DataSource *ds = so->data;
            plog("client %d sets the selection (%d types)", c->num, ds->nmimes);
            start_read(ds);
        }
        offer_to_focus();
        break;
    }
    case 2: obj_destroy(c, o); break;                            /* release */
    }
}

static void ddm_handle(Client *c, Obj *o, int op, Arg *a) {
    if (op == 0) {                                               /* create_data_source */
        DataSource *ds = calloc(1, sizeof *ds);
        if (!ds) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return; }
        ds->c = c;
        ds->obj = obj_new(c, a[0].u, &if_wl_data_source, o->version, source_handle, ds, source_destroy);
        if (!ds->obj) free(ds);
    } else if (arg_obj(c, a[1].u, &if_wl_seat, false)) {         /* get_data_device(id, seat) */
        Obj *dev = obj_new(c, a[0].u, &if_wl_data_device, o->version, device_handle, NULL, NULL);
        if (dev && B.kbd_xs && B.kbd_xs->c == c) data_offer_to(c);   /* it has the keyboard already: the selection now */
    }
}

void data_device_manager_bind(Client *c, Obj *o) { (void)c; o->handle = ddm_handle; }
