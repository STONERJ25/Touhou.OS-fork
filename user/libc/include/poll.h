#ifndef _POLL_H
#define _POLL_H
#include <syscall.h>
#include <signal.h>
#include <time.h>
typedef unsigned long nfds_t;
#define pollfd gpollfd
int poll(struct gpollfd *fds, nfds_t n, int timeout_ms);
/* poll with a struct timespec as the time limit (NULL: none) and, when mask is not NULL, the signal mask *mask while it waits (ppoll(2); shared/syscall.h) */
int ppoll(struct gpollfd *fds, nfds_t n, const struct timespec *timeout, const sigset_t *mask);
#endif
