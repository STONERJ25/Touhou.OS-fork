/* gensokyo.h's calls on Linux (see there). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include "gensokyo.h"

static char g_name[32] = "?";

void gap_setname(const char *name) { snprintf(g_name, sizeof g_name, "%s", name); }

void gap_log(const char *msg) {
    fprintf(stderr, "[%s] %s\n", g_name, msg);
    fflush(stderr);
}

long gap_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int getpeercred(int fd, struct gpeercred *cred) {
    struct ucred u;
    socklen_t n = sizeof u;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &n) < 0) return -1;
    cred->pid = u.pid;
    cred->uid = u.uid;
    cred->gid = u.gid;
    return 0;
}
