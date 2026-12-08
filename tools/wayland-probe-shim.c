/* wayland-probe-shim: an LD_PRELOAD library for tools/wayland-probe.py (docs/WAYLAND.md, "What the Linux personality needs"), Linux (WSL) only.
 *
 * The census (tools/linuxcensus.c) says which system calls a Wayland client makes; for the calls whose flags decide whether TouhouOS's Linux personality
 * can answer them this shim prints the arguments: memfd_create (which MFD_ flags), fcntl's seal commands (which F_SEAL_ bits), mremap (which mappings
 * grow or move, and how), fallocate/posix_fallocate and ftruncate on the client's buffers. Each line goes to stderr as "SHIM call(args) = result".
 *
 *   gcc -O2 -shared -fPIC -o build/wayland/shim.so tools/wayland-probe-shim.c -ldl
 *   LD_PRELOAD=$PWD/build/wayland/shim.so python3 tools/wayland-probe.py --client gtk3
 *
 * Written from the manual pages (memfd_create(2), fcntl(2), mremap(2), posix_fallocate(3), ftruncate(2), dlsym(3)); it only logs and passes each call on.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#define REAL(name) static __typeof__(&name) real_##name; if (!real_##name) real_##name = (__typeof__(&name))dlsym(RTLD_NEXT, #name)

int memfd_create(const char *name, unsigned int flags) {
    REAL(memfd_create);
    int r = real_memfd_create(name, flags);
    fprintf(stderr, "SHIM memfd_create(\"%s\", %#x) = %d\n", name, flags, r);
    return r;
}

static int seal_cmd(int cmd) { return cmd == F_ADD_SEALS || cmd == F_GET_SEALS; }

int fcntl(int fd, int cmd, ...) {
    REAL(fcntl);
    va_list ap;
    va_start(ap, cmd);
    long arg = va_arg(ap, long);                        /* every fcntl argument fits a long on x86-64 */
    va_end(ap);
    int r = real_fcntl(fd, cmd, arg);
    if (seal_cmd(cmd)) fprintf(stderr, "SHIM fcntl(%d, %s, %#lx) = %d\n", fd, cmd == F_ADD_SEALS ? "F_ADD_SEALS" : "F_GET_SEALS", arg, r);
    return r;
}

int fcntl64(int fd, int cmd, ...) {
    REAL(fcntl64);
    va_list ap;
    va_start(ap, cmd);
    long arg = va_arg(ap, long);
    va_end(ap);
    int r = real_fcntl64(fd, cmd, arg);
    if (seal_cmd(cmd)) fprintf(stderr, "SHIM fcntl64(%d, %s, %#lx) = %d\n", fd, cmd == F_ADD_SEALS ? "F_ADD_SEALS" : "F_GET_SEALS", arg, r);
    return r;
}

void *mremap(void *old, size_t old_size, size_t new_size, int flags, ...) {
    REAL(mremap);
    void *want = NULL;
    if (flags & MREMAP_FIXED) {
        va_list ap;
        va_start(ap, flags);
        want = va_arg(ap, void *);
        va_end(ap);
    }
    void *r = real_mremap(old, old_size, new_size, flags, want);
    fprintf(stderr, "SHIM mremap(%p, %zu, %zu, %#x) = %p\n", old, old_size, new_size, flags, r);
    return r;
}

int posix_fallocate(int fd, off_t off, off_t len) {
    REAL(posix_fallocate);
    int r = real_posix_fallocate(fd, off, len);
    fprintf(stderr, "SHIM posix_fallocate(%d, %lld, %lld) = %d\n", fd, (long long)off, (long long)len, r);
    return r;
}

int posix_fallocate64(int fd, off_t off, off_t len) {
    REAL(posix_fallocate64);
    int r = real_posix_fallocate64(fd, off, len);
    fprintf(stderr, "SHIM posix_fallocate64(%d, %lld, %lld) = %d\n", fd, (long long)off, (long long)len, r);
    return r;
}

int ftruncate(int fd, off_t len) {
    REAL(ftruncate);
    int r = real_ftruncate(fd, len);
    fprintf(stderr, "SHIM ftruncate(%d, %lld) = %d\n", fd, (long long)len, r);
    return r;
}

int ftruncate64(int fd, off_t len) {
    REAL(ftruncate64);
    int r = real_ftruncate64(fd, len);
    fprintf(stderr, "SHIM ftruncate64(%d, %lld) = %d\n", fd, (long long)len, r);
    return r;
}
