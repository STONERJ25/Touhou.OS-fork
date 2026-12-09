/* The few TouhouOS calls the Wayland bridge and wl_raw use, for building them on Linux (tests/host/test_wayland_bridge.py): the log goes to stderr with the
 * process's tag, the clock is CLOCK_MONOTONIC, getpeercred is SO_PEERCRED. Force-included (gcc -include) so the bridge's sources stay as they are. */
#ifndef HOST_GENSOKYO_SHIM_H
#define HOST_GENSOKYO_SHIM_H
#include <stdint.h>
#include <sys/types.h>
void gap_log(const char *msg);
void gap_setname(const char *name);
long gap_time_ms(void);
struct gpeercred { int32_t pid; uint32_t uid, gid; };
int getpeercred(int fd, struct gpeercred *cred);
#endif
