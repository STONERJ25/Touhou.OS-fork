/* wayland-bridge: the socket, the poll loop, Fairies' events and the clock of the frame callbacks.
 *
 *   wayland-bridge            serves $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY (wayland-0 when the variable is not set) until fairyd goes away or a
 *                             SIGTERM comes; started by hakurei-session when the installed Linux root has libwayland-client (docs/WAYLAND.md)
 *
 * Everything happens in one thread: poll() waits on fairyd's connection, the listening socket and every client, and at most 16 ms when a surface has
 * frame callbacks waiting (they are answered at the next tick of a 60 Hz clock, held while the window is minimized). The log lines go to the kernel
 * log under the tag Parsee. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <gensokyo.h>
#include "bridge.h"

#define MAX_CLIENTS 64
#define TICK_MS     16

Bridge B;
static volatile int g_stop;

static void on_signal(int sig) { (void)sig; g_stop = 1; }

uint32_t next_serial(void) {
    if (++B.serial == 0) B.serial = 1;
    return B.serial;
}

uint32_t now_ms(void) { return (uint32_t)gap_time_ms(); }

void plog(const char *fmt, ...) {
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    gap_log(line);
}

static void fire_frames(void) {
    uint32_t t = now_ms();
    B.frames_waiting = false;
    for (Client *c = B.clients; c; c = c->next) {
        if (c->dead) continue;
        for (uint32_t id = 1; id <= c->max_id && id < c->cap; id++) {
            Obj *o = c->objs[id];
            if (!o || o->iface != &if_wl_surface) continue;
            Surface *s = o->data;
            if (!s->ncbs) continue;
            if (s->xs && s->xs->tl && toplevel_hidden(s->xs->tl)) continue;    /* minimized: the client stops drawing until it is back */
            surface_fire_frames(s, t);
        }
    }
}

static void fairy_event(const FairyEvent *ev) {
    if (ev->type == FEV_WINDOWS) { toplevel_window_list(&ev->u.windows); return; }
    if (ev->type == FEV_CLIPBOARD_CHANGED) { if (!ev->u.clipchange.mine) data_native_changed(); return; }
    XdgSurface *xs = ev->window ? fairy_window_user(ev->window) : NULL;
    if (!xs) return;
    Toplevel *tl = xs->role == 1 ? xs->tl : NULL;
    Popup *pp = xs->role == 2 ? xs->pp : NULL;
    switch (ev->type) {
    case FEV_CONFIGURE: if (tl) toplevel_fairy_configure(tl, &ev->u.configure); break;
    case FEV_CLOSE:
        if (tl) toplevel_fairy_close(tl);
        else if (pp) popup_fairy_close(pp);
        break;
    case FEV_FOCUS:
        if (!tl) break;
        toplevel_fairy_focus(tl, ev->u.focus.gained != 0);
        seat_focus(tl, ev->u.focus.gained != 0);
        break;
    case FEV_KEY: if (tl) seat_key(tl, &ev->u.key); break;
    case FEV_POINTER: seat_pointer(xs, &ev->u.pointer); break;
    default: break;
    }
}

static void drain_fairy(void) {
    FairyEvent ev;
    for (int i = 0; i < 1000; i++) {
        int r = fairy_next_event(B.fd, &ev, 0);
        if (r < 0) { plog("the window server went away; the bridge ends"); g_stop = 1; return; }
        if (r == 0) return;
        fairy_event(&ev);
    }
}

static int listen_on(const char *path) {
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof sa.sun_path) { fprintf(stderr, "wayland-bridge: the socket path %s is too long\n", path); return -1; }
    strcpy(sa.sun_path, path);
    int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);    /* someone already serving there? then leave it alone */
    if (probe >= 0) {
        int r = connect(probe, (struct sockaddr *)&sa, sizeof sa);
        close(probe);
        if (r == 0) { fprintf(stderr, "wayland-bridge: a compositor already answers on %s\n", path); plog("a compositor already answers on %s; not starting", path); return -1; }
    }
    unlink(path);                                                /* a stale socket of a bridge that died */
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) { perror("wayland-bridge: socket"); return -1; }
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(fd, 16) < 0) {
        fprintf(stderr, "wayland-bridge: cannot listen on %s: %s\n", path, strerror(errno));
        plog("not starting: cannot listen on %s (errno %d)", path, errno);
        close(fd);
        return -1;
    }
    return fd;
}

static void accept_clients(void) {
    for (;;) {
        int fd = accept(B.listen_fd, NULL, NULL);
        if (fd < 0) return;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        if (B.nclients >= MAX_CLIENTS) { plog("refused a client: %d are connected already", B.nclients); close(fd); continue; }
        client_new(fd);
    }
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    gap_setname("Parsee");
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    const char *rt = getenv("XDG_RUNTIME_DIR");
    const char *name = getenv("WAYLAND_DISPLAY");
    if (!name || !*name) name = "wayland-0";
    if (name[0] == '/') snprintf(B.sock_path, sizeof B.sock_path, "%s", name);
    else if (rt && *rt) snprintf(B.sock_path, sizeof B.sock_path, "%s/%s", rt, name);
    else { fprintf(stderr, "wayland-bridge: XDG_RUNTIME_DIR is not set\n"); plog("not starting: XDG_RUNTIME_DIR is not set"); return 1; }
    snprintf(B.keymap_path, sizeof B.keymap_path, "%s.keymap", B.sock_path);
    B.uid = (uint32_t)getuid();
    B.fd = fairy_connect("wayland-bridge");
    if (!B.fd) { fprintf(stderr, "wayland-bridge: no window server answers\n"); plog("not starting: no window server answers"); return 1; }
    B.scale = fairy_scale(B.fd);
    fairy_screen_size(B.fd, &B.screen_w, &B.screen_h);
    fairy_work_area(B.fd, &B.work_x, &B.work_y, &B.work_w, &B.work_h);
    fairy_subscribe_windows(B.fd);                               /* where the windows are, and which are minimized */
    fairy_clipboard_subscribe(B.fd);                             /* when another client sets the Fairies clipboard (data.c) */
    B.listen_fd = listen_on(B.sock_path);
    if (B.listen_fd < 0) { fairy_disconnect(B.fd); return 1; }
    if (!keymap_init(B.keymap_path)) {
        fprintf(stderr, "wayland-bridge: cannot write the keymap %s: %s\n", B.keymap_path, strerror(errno));
        plog("not starting: cannot write the keymap %s (errno %d)", B.keymap_path, errno);
        close(B.listen_fd);
        unlink(B.sock_path);
        fairy_disconnect(B.fd);
        return 1;
    }
    B.numlock = true;                                            /* as fairyd starts */
    B.start_ms = gap_time_ms();
    plog("listening on %s (screen %dx%d, scale %d)", B.sock_path, B.screen_w, B.screen_h, B.scale);

    struct pollfd *pf = NULL;
    Client **pc = NULL;
    size_t cap = 0;
    long last_tick = 0;
    while (!g_stop) {
        size_t n = 2 + (size_t)B.nclients + 64;                 /* + the clipboard's pipes */
        if (n > cap) {
            size_t nc = n + 16;
            struct pollfd *npf = realloc(pf, nc * sizeof *npf);
            if (npf) pf = npf;
            Client **npc = realloc(pc, nc * sizeof *npc);
            if (npc) pc = npc;
            if (!npf || !npc) { plog("out of memory"); break; }
            cap = nc;
        }
        pf[0] = (struct pollfd){ fairy_fd(B.fd), POLLIN, 0 };
        pf[1] = (struct pollfd){ B.listen_fd, POLLIN, 0 };
        size_t k = 2;
        for (Client *c = B.clients; c && k < n - 64; c = c->next) {
            pc[k] = c;
            pf[k++] = (struct pollfd){ c->fd, (short)(POLLIN | (c->out_len ? POLLOUT : 0)), 0 };
        }
        size_t nclient_fds = k;
        k += (size_t)data_poll_fill(pf + k, 64);
        int timeout = -1;
        if (B.frames_waiting) {
            long due = last_tick + TICK_MS - gap_time_ms();
            timeout = due < 0 ? 0 : (int)due;
        }
        int r = poll(pf, (nfds_t)k, timeout);
        if (r < 0 && errno != EINTR) { plog("poll failed (errno %d)", errno); break; }
        drain_fairy();                                           /* also what window creation queued while it waited */
        if (r > 0 && (pf[1].revents & POLLIN)) accept_clients();
        if (r > 0) data_poll_done(pf + nclient_fds, (int)(k - nclient_fds));
        for (size_t i = 2; r > 0 && i < nclient_fds; i++) {
            Client *c = pc[i];
            if (pf[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                client_read(c);
                client_dispatch(c);
            }
            if (pf[i].revents & POLLOUT) client_flush(c);
        }
        drain_fairy();
        long now = gap_time_ms();
        if (B.frames_waiting && now - last_tick >= TICK_MS) {
            fire_frames();
            last_tick = now;
        }
        for (Client *c = B.clients, *next; c; c = next) {
            next = c->next;
            if (c->out_len && !c->dead) client_flush(c);
            if (c->dead) { data_client_gone(c); client_free(c); }
        }
    }
    plog("stopping: %d clients connected", B.nclients);
    while (B.clients) {
        Client *c = B.clients;
        if (!c->why[0]) snprintf(c->why, sizeof c->why, "the bridge stops");
        client_free(c);
    }
    close(B.listen_fd);
    unlink(B.sock_path);
    keymap_fini();
    fairy_disconnect(B.fd);
    free(pf);
    free(pc);
    return 0;
}
