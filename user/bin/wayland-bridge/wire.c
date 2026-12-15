/* The wire: one connection per client, its object map, messages in and out with their file descriptors, protocol errors.
 *
 * A message is a header of two 32-bit words (the object id; the size in bytes in the high 16 bits and the opcode in the low 16) and its arguments,
 * each a multiple of 4 bytes; descriptors travel beside the bytes in SCM_RIGHTS, in the order of the messages that use them. A client that breaks the
 * protocol gets wl_display.error and loses its connection, and nothing it sends can do more than that: every length, id and descriptor is checked
 * before a handler sees it, and teardown happens between requests, never inside one. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include "bridge.h"

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

Obj *obj_get(Client *c, uint32_t id) {
    if (id >= SERVER_ID0) return id - SERVER_ID0 < c->scap ? c->sobjs[id - SERVER_ID0] : NULL;
    return id && id < c->cap ? c->objs[id] : NULL;
}

/* An object the bridge makes (wl_data_device.data_offer): ids from SERVER_ID0, a free one used again once the client destroyed the last holder.
 * No delete_id is sent for these: the client's destructor request is the end of them. */
Obj *obj_new_server(Client *c, const Iface *iface, uint32_t version, Handler h, void *data, void (*destroy)(Client *, Obj *)) {
    uint32_t i = 0;
    while (i < c->scap && c->sobjs[i]) i++;
    if (i == c->scap) {
        if (c->scap >= 4096) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "too many objects of the compositor's"); return NULL; }
        uint32_t ncap = c->scap ? c->scap * 2 : 16;
        Obj **n = realloc(c->sobjs, ncap * sizeof *n);
        if (!n) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return NULL; }
        memset(n + c->scap, 0, (ncap - c->scap) * sizeof *n);
        c->sobjs = n;
        c->scap = ncap;
    }
    Obj *o = calloc(1, sizeof *o);
    if (!o) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return NULL; }
    o->id = SERVER_ID0 + i;
    o->version = version;
    o->iface = iface;
    o->handle = h;
    o->data = data;
    o->destroy = destroy;
    o->serial = ++B.obj_serial;
    c->sobjs[i] = o;
    c->nobjs++;
    return o;
}

static bool new_id_ok(Client *c, uint32_t id) {
    if (id == 0 || id >= SERVER_ID0 || id >= OBJ_ID_MAX) return false;
    if (id < c->cap && c->objs[id]) return false;            /* in use */
    return id <= c->max_id + 1;                              /* dense: a free id already used once, or the next one */
}

Obj *obj_new(Client *c, uint32_t id, const Iface *iface, uint32_t version, Handler h, void *data, void (*destroy)(Client *, Obj *)) {
    if (id >= c->cap) {
        uint32_t ncap = c->cap ? c->cap : 64;
        while (ncap <= id) ncap *= 2;
        Obj **n = realloc(c->objs, ncap * sizeof *n);
        if (!n) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return NULL; }
        memset(n + c->cap, 0, (ncap - c->cap) * sizeof *n);
        c->objs = n;
        c->cap = ncap;
    }
    Obj *o = calloc(1, sizeof *o);
    if (!o) { post_error(c, 1, WL_DISPLAY_NO_MEMORY, "out of memory"); return NULL; }
    o->id = id;
    o->version = version;
    o->iface = iface;
    o->handle = h;
    o->data = data;
    o->destroy = destroy;
    o->serial = ++B.obj_serial;
    c->objs[id] = o;
    if (id > c->max_id) c->max_id = id;
    c->nobjs++;
    return o;
}

void obj_destroy(Client *c, Obj *o) {
    uint32_t id = o->id;
    if (o->destroy) o->destroy(c, o);
    if (id >= SERVER_ID0) { if (id - SERVER_ID0 < c->scap && c->sobjs[id - SERVER_ID0] == o) c->sobjs[id - SERVER_ID0] = NULL; }
    else if (id < c->cap && c->objs[id] == o) c->objs[id] = NULL;
    free(o);
    c->nobjs--;
    if (!c->dead && id < SERVER_ID0) wl_send(c, 1, 1, "u", id);   /* wl_display.delete_id: the client may use the id again */
}

Obj *arg_obj(Client *c, uint32_t id, const Iface *want, bool nullable) {
    if (!id) {
        if (!nullable) post_error(c, 1, WL_DISPLAY_INVALID_OBJECT, "a null object where %s is needed", want->name);
        return NULL;
    }
    Obj *o = obj_get(c, id);
    if (!o || o->iface != want) {
        post_error(c, id, WL_DISPLAY_INVALID_OBJECT, "object %u is %s, not %s", id, o ? o->iface->name : "unknown", want->name);
        return NULL;
    }
    return o;
}

/* ---------------------------------------------------------------- out */

static void out_append(Client *c, const void *p, size_t n) {
    if (c->dead) return;
    if (c->out_len + n > OUT_CAP) {
        snprintf(c->why, sizeof c->why, "it does not read its messages (%zu bytes waiting)", c->out_len);
        c->dead = true;
        return;
    }
    if (c->out_len + n > c->out_cap) {
        size_t ncap = c->out_cap ? c->out_cap : 4096;
        while (ncap < c->out_len + n) ncap *= 2;
        uint8_t *b = realloc(c->out, ncap);
        if (!b) { snprintf(c->why, sizeof c->why, "out of memory for its messages"); c->dead = true; return; }
        c->out = b;
        c->out_cap = ncap;
    }
    memcpy(c->out + c->out_len, p, n);
    c->out_len += n;
}

void wl_send(Client *c, uint32_t id, int op, const char *sig, ...) {
    uint8_t buf[MSG_MAX];
    size_t n = 8;
    bool ok = true;
    va_list ap;
    va_start(ap, sig);
    for (const char *p = sig; *p && ok; p++) {
        switch (*p) {
        case 'i': case 'f': { int32_t v = va_arg(ap, int); if (n + 4 > sizeof buf) { ok = false; break; } memcpy(buf + n, &v, 4); n += 4; break; }
        case 'u': case 'o': case 'n': { uint32_t v = va_arg(ap, unsigned); if (n + 4 > sizeof buf) { ok = false; break; } memcpy(buf + n, &v, 4); n += 4; break; }
        case 's': {
            const char *s = va_arg(ap, const char *);
            uint32_t len = s ? (uint32_t)strlen(s) + 1 : 0, padded = (len + 3) & ~3u;
            if (n + 4 + padded > sizeof buf) { ok = false; break; }
            memcpy(buf + n, &len, 4);
            memset(buf + n + 4, 0, padded);
            if (s) memcpy(buf + n + 4, s, len);
            n += 4 + padded;
            break;
        }
        case 'a': {
            uint32_t len = va_arg(ap, unsigned);
            const void *d = va_arg(ap, const void *);
            uint32_t padded = (len + 3) & ~3u;
            if (n + 4 + padded > sizeof buf) { ok = false; break; }
            memcpy(buf + n, &len, 4);
            memset(buf + n + 4, 0, padded);
            if (len) memcpy(buf + n + 4, d, len);
            n += 4 + padded;
            break;
        }
        case 'h': {
            int fd = va_arg(ap, int);
            if (c->dead || c->nofds >= FDS_OUT_MAX) { close(fd); if (!c->dead) { snprintf(c->why, sizeof c->why, "too many descriptors queued"); c->dead = true; } }
            else c->ofds[c->nofds++] = fd;
            break;
        }
        default: break;
        }
    }
    va_end(ap);
    if (!ok) { plog("an event %d for object %u did not fit in a message; not sent", op, id); return; }
    uint32_t h[2] = { id, (uint32_t)(n << 16) | (uint32_t)op };
    memcpy(buf, h, 8);
    out_append(c, buf, n);
}

void client_flush(Client *c) {
    while (c->out_len > 0 && c->fd >= 0) {
        struct iovec iov = { c->out, c->out_len };
        struct msghdr mh;
        memset(&mh, 0, sizeof mh);
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        char ctl[CMSG_SPACE(sizeof(int) * FDS_OUT_MAX)];
        if (c->nofds) {
            memset(ctl, 0, sizeof ctl);
            mh.msg_control = ctl;
            mh.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)c->nofds);
            struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)c->nofds);
            memcpy(CMSG_DATA(cm), c->ofds, sizeof(int) * (size_t)c->nofds);
        }
        ssize_t n = sendmsg(c->fd, &mh, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            if (!c->dead) { snprintf(c->why, sizeof c->why, "its connection broke (errno %d)", errno); c->dead = true; }
            c->out_len = 0;
            break;
        }
        for (int i = 0; i < c->nofds; i++) close(c->ofds[i]);   /* they went with these bytes */
        c->nofds = 0;
        memmove(c->out, c->out + n, c->out_len - (size_t)n);
        c->out_len -= (size_t)n;
    }
    if (c->out_len == 0 && c->nofds) {                          /* nothing to carry them: they were for a client that is gone */
        for (int i = 0; i < c->nofds; i++) close(c->ofds[i]);
        c->nofds = 0;
    }
}

void post_error(Client *c, uint32_t obj, uint32_t code, const char *fmt, ...) {
    if (c->dead) return;
    char msg[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    Obj *o = obj_get(c, obj);
    plog("client %d (pid %d): protocol error %u on %s@%u: %s; disconnected", c->num, c->pid, code, o ? o->iface->name : "?", obj, msg);
    wl_send(c, 1, 0, "ous", obj, code, msg);
    client_flush(c);
    snprintf(c->why, sizeof c->why, "protocol error %u", code);
    c->dead = true;
}

/* ---------------------------------------------------------------- in */

void client_new(int fd) {
    Client *c = calloc(1, sizeof *c);
    if (!c) { close(fd); return; }
    c->fd = fd;
    c->num = ++B.next_num;
    struct gpeercred pc;
    memset(&pc, 0, sizeof pc);
    if (getpeercred(fd, &pc) == 0) { c->pid = pc.pid; c->uid = pc.uid; }
    else c->pid = -1;
    if (c->uid != B.uid && c->uid != 0) {
        plog("refused a client of user %u (pid %d): the bridge is user %u's", c->uid, c->pid, B.uid);
        close(fd);
        free(c);
        return;
    }
    if (!obj_new(c, 1, &if_wl_display, 1, display_handle, NULL, NULL)) { close(fd); free(c->objs); free(c); return; }
    c->next = B.clients;
    B.clients = c;
    B.nclients++;
    plog("client %d connected (pid %d, user %u)", c->num, c->pid, c->uid);
}

void client_read(Client *c) {
    if (c->dead) return;
    if (c->in_len == IN_CAP) { post_error(c, 1, WL_DISPLAY_IMPLEMENTATION, "the input buffer is full and holds no complete message"); return; }
    struct iovec iov = { c->in + c->in_len, IN_CAP - c->in_len };
    char ctl[CMSG_SPACE(sizeof(int) * FDS_IN_MAX)];
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctl;
    mh.msg_controllen = sizeof ctl;
    ssize_t n = recvmsg(c->fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
        snprintf(c->why, sizeof c->why, "its connection broke (errno %d)", errno);
        c->dead = true;
        return;
    }
    bool overflow = (mh.msg_flags & MSG_CTRUNC) != 0;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
        size_t k = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < k; i++) {
            int fd;
            memcpy(&fd, CMSG_DATA(cm) + i * sizeof(int), sizeof fd);
            if (c->nfds < FDS_IN_MAX) c->fds[c->nfds++] = fd;
            else { close(fd); overflow = true; }
        }
    }
    if (n == 0) { snprintf(c->why, sizeof c->why, "it hung up"); c->dead = true; return; }
    c->in_len += (size_t)n;
    if (overflow) post_error(c, 1, WL_DISPLAY_IMPLEMENTATION, "more than %d descriptors sent ahead of their messages", FDS_IN_MAX);
}

static int pop_fd(Client *c) {
    int fd = c->fds[0];
    memmove(c->fds, c->fds + 1, (size_t)(c->nfds - 1) * sizeof(int));
    c->nfds--;
    return fd;
}

/* Reads the arguments of one request; false (and an error posted) if they do not add up. */
static bool parse(Client *c, Obj *o, const WlMsg *m, const uint8_t *p, uint32_t len, Arg *a, int *nargs) {
    const uint8_t *end = p + len;
    int n = 0;
    bool nullable = false;
    for (const char *s = m->sig; *s; s++) {
        if (*s == '?') { nullable = true; continue; }
        if (n + 3 > MAX_ARGS) break;
        switch (*s) {
        case 'h':
            a[n++].h = pop_fd(c);
            break;
        case 'i': case 'u': case 'f': case 'o': case 'n':
            if (end - p < 4) goto short_msg;
            a[n].u = rd32(p);
            p += 4;
            if (*s == 'o' && a[n].u == 0 && !nullable) {
                post_error(c, o->id, WL_DISPLAY_INVALID_METHOD, "%s.%s: a null object in a place that needs one", o->iface->name, m->name);
                return false;
            }
            if (*s == 'o' && a[n].u && !obj_get(c, a[n].u)) {
                post_error(c, o->id, WL_DISPLAY_INVALID_OBJECT, "%s.%s: unknown object %u", o->iface->name, m->name, a[n].u);
                return false;
            }
            if (*s == 'n' && !new_id_ok(c, a[n].u)) {
                post_error(c, o->id, WL_DISPLAY_INVALID_OBJECT, "%s.%s: invalid new id %u", o->iface->name, m->name, a[n].u);
                return false;
            }
            n++;
            break;
        case 's': case 'a': case 'N': {
            if (end - p < 4) goto short_msg;
            uint32_t l = rd32(p);
            p += 4;
            if (l > (uint32_t)(end - p) || ((l + 3) & ~3u) > (uint32_t)(end - p)) goto short_msg;
            if (*s == 'a') {
                a[n].a.len = l;
                a[n].a.data = p;
            } else if (l == 0) {
                if (!nullable || *s == 'N') {
                    post_error(c, o->id, WL_DISPLAY_INVALID_METHOD, "%s.%s: a null string in a place that needs one", o->iface->name, m->name);
                    return false;
                }
                a[n].s = NULL;
            } else {
                if (p[l - 1] != 0 || memchr(p, 0, l) != p + l - 1) {
                    post_error(c, o->id, WL_DISPLAY_INVALID_METHOD, "%s.%s: a string that is not terminated", o->iface->name, m->name);
                    return false;
                }
                a[n].s = (const char *)p;
            }
            p += (l + 3) & ~3u;
            n++;
            if (*s == 'N') {                                     /* then the version and the id */
                if (end - p < 8) goto short_msg;
                a[n++].u = rd32(p);
                a[n].u = rd32(p + 4);
                p += 8;
                if (!new_id_ok(c, a[n].u)) {
                    post_error(c, o->id, WL_DISPLAY_INVALID_OBJECT, "%s.%s: invalid new id %u", o->iface->name, m->name, a[n].u);
                    return false;
                }
                n++;
            }
            break;
        }
        default:
            break;
        }
        nullable = false;
    }
    *nargs = n;
    return true;
short_msg:
    post_error(c, o->id, WL_DISPLAY_INVALID_METHOD, "%s.%s: the message is too short for its arguments", o->iface->name, m->name);
    return false;
}

void client_dispatch(Client *c) {
    size_t off = 0;
    while (!c->dead && c->in_len - off >= 8) {
        const uint8_t *m = c->in + off;
        uint32_t id = rd32(m), w = rd32(m + 4);
        uint32_t size = w >> 16;
        int op = (int)(w & 0xffff);
        if (size < 8 || (size & 3) || size > MSG_MAX) {
            post_error(c, 1, WL_DISPLAY_INVALID_METHOD, "a message of %u bytes (object %u, opcode %d)", size, id, op);
            break;
        }
        if (c->in_len - off < size) break;                       /* the rest is still on its way */
        Obj *o = obj_get(c, id);
        if (!o) { post_error(c, 1, WL_DISPLAY_INVALID_OBJECT, "invalid object %u", id); break; }
        if (op >= o->iface->nreq) {
            post_error(c, id, WL_DISPLAY_INVALID_METHOD, "invalid method %d of %s@%u (it has %d)", op, o->iface->name, id, o->iface->nreq);
            break;
        }
        const WlMsg *msg = &o->iface->req[op];
        int need = 0;
        for (const char *s = msg->sig; *s; s++) need += *s == 'h';
        if (need > c->nfds) break;                               /* its descriptors have not arrived yet */
        Arg a[MAX_ARGS];
        int na = 0;
        memset(a, 0xff, sizeof a);                               /* every descriptor slot -1 until parse fills it */
        bool ok = parse(c, o, msg, m + 8, size - 8, a, &na);
        if (ok) {
            c->nreq++;
            o->handle(c, o, op, a);                              /* may destroy o */
        }
        int k = 0;
        for (const char *s = msg->sig; *s && k < MAX_ARGS; s++) {
            if (*s == '?') continue;
            if (*s == 'h' && a[k].h >= 0) close(a[k].h);         /* not kept by the handler, or the message was refused */
            k += *s == 'N' ? 3 : 1;
        }
        if (!ok) break;
        off += size;
    }
    if (off) {
        memmove(c->in, c->in + off, c->in_len - off);
        c->in_len -= off;
    }
}

void client_free(Client *c) {
    for (Client **pp = &B.clients; *pp; pp = &(*pp)->next)
        if (*pp == c) { *pp = c->next; break; }
    B.nclients--;
    plog("client %d (pid %d) left: %s; %u requests", c->num, c->pid, c->why[0] ? c->why : "it hung up", c->nreq);
    c->dead = true;
    /* Roles before surfaces before buffers before pools: the order of the ids is mostly that already, and every destroy function copes with
     * the others being gone. Higher ids were made later, so going down undoes children before parents. */
    for (uint32_t i = c->scap; i-- > 0;) if (c->sobjs[i]) obj_destroy(c, c->sobjs[i]);
    for (uint32_t id = c->cap; id-- > 1;) {
        Obj *o = c->objs[id];
        if (o) obj_destroy(c, o);
    }
    for (int i = 0; i < c->nfds; i++) close(c->fds[i]);
    for (int i = 0; i < c->nofds; i++) close(c->ofds[i]);
    if (c->fd >= 0) close(c->fd);
    free(c->objs);
    free(c->sobjs);
    free(c->out);
    free(c);
}
