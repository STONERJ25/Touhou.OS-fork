/* The Win32 layer of winrun: a few kernel32 functions written from their documented behaviour on Microsoft Learn (the "Win32 API" reference pages of each
 * function: parameters, return values on success and failure, the last-error codes they name) and from the x64 calling convention, over the native libc.
 * Every function is ms_abi: the program calls it through its import address table with the Windows convention (rcx, rdx, r8, r9, shadow space), and the
 * compiler converts to the System V convention of the libc calls inside. No other implementation was looked at.
 *
 * Handles are small numbers (4, 8, 12, ...) into one table of reference-counted objects of every kind (W3: files, threads, events, mutexes, semaphores):
 * the three standard handles occupy the first slots (GetStdHandle hands them out), everything else takes the rest. Every thread has its own TEB behind
 * gs:, and the last error lives in the calling thread's TEB (gs:[0x68]), never in a C variable. */
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <gensokyo.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "winrun.h"

typedef int BOOL;
typedef uint32_t DWORD;
typedef void *HANDLE;
typedef uint16_t WCHAR;

#define TRUE  1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define STD_INPUT_HANDLE  ((DWORD)-10)
#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define STD_ERROR_HANDLE  ((DWORD)-12)

/* System error codes (Microsoft Learn, "System Error Codes (0-499)") */
#define ERROR_SUCCESS            0
#define ERROR_FILE_NOT_FOUND     2
#define ERROR_PATH_NOT_FOUND     3
#define ERROR_TOO_MANY_OPEN_FILES 4
#define ERROR_ACCESS_DENIED      5
#define ERROR_INVALID_HANDLE     6
#define ERROR_NOT_ENOUGH_MEMORY  8
#define ERROR_INVALID_ADDRESS    487
#define ERROR_FILE_EXISTS        80
#define ERROR_INVALID_PARAMETER  87
#define ERROR_MOD_NOT_FOUND      126
#define ERROR_ALREADY_EXISTS     183
#define ERROR_ENVVAR_NOT_FOUND   203

#define HEAP_ZERO_MEMORY             0x00000008
#define HEAP_REALLOC_IN_PLACE_ONLY   0x00000010
#define MEM_COMMIT   0x00001000
#define MEM_RESERVE  0x00002000
#define MEM_DECOMMIT 0x00004000
#define MEM_RELEASE  0x00008000
#define GENERIC_READ  0x80000000u
#define GENERIC_WRITE 0x40000000u
#define CREATE_NEW 1
#define CREATE_ALWAYS 2
#define OPEN_EXISTING 3
#define OPEN_ALWAYS 4
#define TRUNCATE_EXISTING 5
#define FILE_TYPE_UNKNOWN 0
#define FILE_TYPE_DISK 1
#define FILE_TYPE_CHAR 2
#define FILE_TYPE_PIPE 3
#define INVALID_FILE_SIZE 0xFFFFFFFFu

/* The TEB and the PEB (W2). A program linked with a C runtime reads them through gs: the thread's TEB is gs:[0], and the fields below are the ones that
 * Microsoft documents (winternl.h's TEB and PEB on Microsoft Learn: the NT_TIB at the start of the TEB, ProcessEnvironmentBlock after twelve pointers,
 * TlsSlots; the PEB's BeingDebugged, ProcessParameters with RTL_USER_PROCESS_PARAMETERS' ImagePathName and CommandLine; the "Thread Local Storage" page for
 * TlsAlloc and the 64 slots) and the x64 offsets that follow from them, confirmed by our own teb test program. Everything else stays zero.
 * The main thread's TEB is in winrun's own data, CreateThread makes one for each new thread (W3). The last error lives in the TEB so that a GetLastError the
 * compiler inlines (a read of gs:[0x68]) and ours agree. */
enum {
    TEB_STACK_BASE = 0x08, TEB_STACK_LIMIT = 0x10, TEB_SELF = 0x30, TEB_PROCESS_ID = 0x40, TEB_THREAD_ID = 0x48, TEB_TLS_POINTER = 0x58, TEB_PEB = 0x60,
    TEB_LAST_ERROR = 0x68, TEB_TLS_SLOTS = 0x1480, TEB_SIZE = 0x2000,
    PEB_BEING_DEBUGGED = 0x02, PEB_IMAGE_BASE = 0x10, PEB_PARAMETERS = 0x20, PEB_SIZE = 0x1000,
    PARAMS_IMAGE_PATH = 0x60, PARAMS_COMMAND_LINE = 0x70, PARAMS_SIZE = 0x400,
};
/* W3: every thread has a TEB of its own. Behind the TEB_SIZE bytes Windows code sees, winrun keeps the thread's own bookkeeping (TebExtra): the thread's
 * object (for DuplicateHandle of GetCurrentThread) and the link in the list of all TEBs (TlsAlloc clears a new slot in every thread). The main thread's TEB
 * is static; CreateThread allocates the others. */
struct Obj;
typedef struct TebExtra { struct Obj *self; uint8_t *next; int detached; void *seh_top; } TebExtra;   /* W4: detached (modules.c), seh_top (seh.c) */
#define EXTRA(teb) ((TebExtra *)((teb) + TEB_SIZE))
static uint8_t g_teb[TEB_SIZE + 4096] __attribute__((aligned(4096)));
static uint8_t g_peb[PEB_SIZE] __attribute__((aligned(4096)));
static uint8_t g_params[PARAMS_SIZE] __attribute__((aligned(16)));
static uint64_t g_tls_used;                     /* TlsAlloc's bitmap of the 64 slots */
static uint8_t *g_tebs = g_teb;                 /* the list of every live thread's TEB, through TebExtra.next */
static int g_gs_ok;                             /* gs: points at the TEBs (the kernel has SYS_gsbase); without it there is only the main thread's */

/* The calling thread's TEB: its NT_TIB Self field, gs:[0x30] */
static uint8_t *cur_teb(void) {
    if (!g_gs_ok) return g_teb;
    uint8_t *t;
    __asm__ volatile("mov %%gs:0x30, %0" : "=r"(t));
    return t;
}
void win32_gs_ready(int ok) { g_gs_ok = ok; }

#define g_last_error (*(volatile DWORD *)(cur_teb() + TEB_LAST_ERROR))
#define PUT64(p, off, v) (*(uint64_t *)((p) + (off)) = (uint64_t)(v))

static uint64_t g_image_base;
static char *g_cmdline_a;
static WCHAR *g_cmdline_w;
static const char *g_image_path;

/* The objects behind the handles. One lock (g_lock) guards the table and the state of every waitable object, and one condition variable (g_cond) is
 * broadcast whenever any of them changes: a waiter rechecks what it waits for. That is simple and correct; it wakes more threads than needed when many
 * wait on different objects, which a program with a handful of threads does not notice. */
enum { OBJ_FILE = 1, OBJ_THREAD, OBJ_EVENT, OBJ_MUTEX, OBJ_SEMAPHORE };
typedef struct Obj {
    int kind, refs;
    int fd;                                     /* OBJ_FILE */
    int signaled, manual;                       /* OBJ_EVENT; OBJ_THREAD: signaled once it ended */
    DWORD exit_code, tid; int suspended;        /* OBJ_THREAD */
    DWORD owner; int count;                     /* OBJ_MUTEX: the owning thread id and the recursion count */
    int32_t sem, sem_max;                       /* OBJ_SEMAPHORE */
} Obj;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static int g_waiters;                           /* threads in g_cond: a change with nobody waiting needs no wake-up */
static void lock(void) { pthread_mutex_lock(&g_lock); }
static void unlock(void) { pthread_mutex_unlock(&g_lock); }
/* W4: for modules.c and seh.c */
void win32_lock(void) { lock(); }
void win32_unlock(void) { unlock(); }
uint8_t *win32_next_teb(uint8_t *teb) { return teb ? EXTRA(teb)->next : g_tebs; }
uint8_t *win32_cur_teb(void) { return cur_teb(); }
int *win32_detached(uint8_t *teb) { return &EXTRA(teb)->detached; }
void **win32_seh_top(void) { return &EXTRA(cur_teb())->seh_top; }
static void wake_all(void) { if (g_waiters) pthread_cond_broadcast(&g_cond); }
/* waits on g_cond (g_lock held) until woken or until the absolute CLOCK_REALTIME deadline (NULL: no deadline); 1 when the deadline passed */
static int wait_until(const struct timespec *deadline) {
    g_waiters++;
    int r = deadline ? pthread_cond_timedwait(&g_cond, &g_lock, deadline) : pthread_cond_wait(&g_cond, &g_lock);
    g_waiters--;
    return r == ETIMEDOUT;
}
static struct timespec deadline_after(DWORD ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    return ts;
}

#define NHANDLES 256
static Obj *g_obj[NHANDLES];                   /* NULL: a free slot */
static Obj g_std[3] = { { OBJ_FILE, 1, 0 }, { OBJ_FILE, 1, 1 }, { OBJ_FILE, 1, 2 } };

static HANDLE handle_of(int slot) { return (HANDLE)(uintptr_t)(4 * (slot + 1)); }
static int slot_of(HANDLE h) {
    uintptr_t v = (uintptr_t)h;
    if (v % 4 || v < 4 || v > 4 * NHANDLES) return -1;
    return (int)(v / 4 - 1);
}
/* the object of h, g_lock held; NULL for a free or an invalid handle */
static Obj *obj_locked(HANDLE h) { int s = slot_of(h); return s < 0 ? NULL : g_obj[s]; }
/* a new handle for o (g_lock held); INVALID_HANDLE_VALUE when the table is full */
static HANDLE new_handle_locked(Obj *o) {
    for (int i = 3; i < NHANDLES; i++) if (!g_obj[i]) { g_obj[i] = o; return handle_of(i); }
    return NULL;
}
static void put_obj_locked(Obj *o) {
    if (--o->refs > 0 || (o >= g_std && o < g_std + 3)) return;
    if (o->kind == OBJ_FILE) close(o->fd);
    free(o);
}
static int fd_of(HANDLE h) {
    lock();
    Obj *o = obj_locked(h);
    int fd = o && o->kind == OBJ_FILE ? o->fd : -1;
    unlock();
    return fd;
}
static DWORD from_errno(int e) {
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: case EISDIR: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_FILE_EXISTS;
    case EMFILE: case ENFILE: return ERROR_TOO_MANY_OPEN_FILES;
    case ENOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case EBADF: return ERROR_INVALID_HANDLE;
    default: return ERROR_INVALID_PARAMETER;
    }
}

void win32_init(uint64_t image_base, const char *image_path, const char *cmdline, uint64_t stack_lo, uint64_t stack_hi) {
    g_image_base = image_base;
    for (int i = 0; i < 3; i++) g_obj[i] = &g_std[i];
    g_cmdline_a = strdup(cmdline);
    /* GetCommandLineW: the same string as UTF-16 (UTF-8 decoded; a byte that is not valid UTF-8 becomes U+FFFD) */
    size_t n = strlen(cmdline);
    g_cmdline_w = calloc(2 * n + 1, sizeof(WCHAR));
    const unsigned char *s = (const unsigned char *)cmdline;
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        uint32_t c = s[i], need = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 9;
        if (need == 9 || i + need >= n + (need ? 0 : 1)) { g_cmdline_w[o++] = 0xFFFD; i++; continue; }
        c &= need ? 0x3F >> need : 0x7F;
        int bad = 0;
        for (uint32_t k = 1; k <= need; k++) { if ((s[i + k] & 0xC0) != 0x80) bad = 1; c = c << 6 | (s[i + k] & 0x3F); }
        if (bad) { g_cmdline_w[o++] = 0xFFFD; i++; continue; }
        i += need + 1;
        if (c >= 0x10000) { c -= 0x10000; g_cmdline_w[o++] = (WCHAR)(0xD800 | c >> 10); g_cmdline_w[o++] = (WCHAR)(0xDC00 | (c & 0x3FF)); }
        else g_cmdline_w[o++] = (WCHAR)c;
    }
    /* the TEB and the PEB */
    PUT64(g_teb, TEB_STACK_BASE, stack_hi);
    PUT64(g_teb, TEB_STACK_LIMIT, stack_lo);
    PUT64(g_teb, TEB_SELF, g_teb);
    PUT64(g_teb, TEB_PROCESS_ID, getpid());
    PUT64(g_teb, TEB_THREAD_ID, gettid());
    PUT64(g_teb, TEB_TLS_POINTER, 0);               /* W4: winrun_process_start gives the main thread its TLS array before any Windows code runs */
    PUT64(g_teb, TEB_PEB, g_peb);
    g_peb[PEB_BEING_DEBUGGED] = 0;
    PUT64(g_peb, PEB_IMAGE_BASE, image_base);
    PUT64(g_peb, PEB_PARAMETERS, g_params);
    /* UNICODE_STRING: Length and MaximumLength in bytes (16 bits each), the buffer pointer at +8 */
    size_t wlen = 0;
    while (g_cmdline_w[wlen]) wlen++;
    if (wlen > 32766) wlen = 32766;
    *(uint16_t *)(g_params + PARAMS_COMMAND_LINE) = (uint16_t)(2 * wlen);
    *(uint16_t *)(g_params + PARAMS_COMMAND_LINE + 2) = (uint16_t)(2 * wlen + 2);
    PUT64(g_params, PARAMS_COMMAND_LINE + 8, g_cmdline_w);
    size_t plen = 0;                                /* ImagePathName: the program's own path, the first argument as given */
    const char *path = image_path;
    WCHAR *wpath = calloc(strlen(path) + 1, sizeof(WCHAR));
    for (; path[plen] && plen < 32766; plen++) wpath[plen] = (unsigned char)path[plen];
    *(uint16_t *)(g_params + PARAMS_IMAGE_PATH) = (uint16_t)(2 * plen);
    *(uint16_t *)(g_params + PARAMS_IMAGE_PATH + 2) = (uint16_t)(2 * plen + 2);
    PUT64(g_params, PARAMS_IMAGE_PATH + 8, wpath);
    g_image_path = image_path;
}

void *win32_teb(void) { return g_teb; }

/* ---------------------------------------------------------------- W0: process, standard handles, errors */

static WINAPI void ExitProcess(DWORD code) {
    winrun_process_detach();                    /* W4: TLS callbacks and DllMain with DLL_PROCESS_DETACH, in the calling thread */
    fflush(NULL);
    _exit((int)code);
}

static WINAPI HANDLE GetStdHandle(DWORD which) {
    if (which == STD_INPUT_HANDLE) return handle_of(0);
    if (which == STD_OUTPUT_HANDLE) return handle_of(1);
    if (which == STD_ERROR_HANDLE) return handle_of(2);
    g_last_error = ERROR_INVALID_HANDLE;
    return INVALID_HANDLE_VALUE;
}

static WINAPI BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped) {
    int fd = fd_of(h);
    if (written) *written = 0;
    if (fd < 0) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (overlapped) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    DWORD done = 0;
    while (done < n) {
        long r = write(fd, (const char *)buf + done, n - done);
        if (r < 0) { if (errno == EINTR) continue; g_last_error = from_errno(errno); if (written) *written = done; return FALSE; }
        done += (DWORD)r;
    }
    if (written) *written = done;
    return TRUE;
}

static WINAPI BOOL WriteConsoleA(HANDLE h, const void *buf, DWORD n, DWORD *written, void *reserved) {
    int fd = fd_of(h);
    if (fd < 0 || !isatty(fd)) { if (written) *written = 0; g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    return WriteFile(h, buf, n, written, NULL);
}

static WINAPI BOOL ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *overlapped) {
    int fd = fd_of(h);
    if (got) *got = 0;
    if (fd < 0) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (overlapped) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    long r;
    do r = read(fd, buf, n); while (r < 0 && errno == EINTR);
    if (r < 0) { g_last_error = from_errno(errno); return FALSE; }
    if (got) *got = (DWORD)r;                  /* 0 at the end of the file, and TRUE: that is how a synchronous ReadFile reports end of file */
    return TRUE;
}

static WINAPI DWORD GetLastError(void) { return g_last_error; }
static WINAPI void SetLastError(DWORD e) { g_last_error = e; }

/* ---------------------------------------------------------------- W1: command line, module, heap, memory, environment, time */

static WINAPI char *GetCommandLineA(void) { return g_cmdline_a; }
static WINAPI WCHAR *GetCommandLineW(void) { return g_cmdline_w; }

/* GetModuleHandleA/W and GetModuleFileNameA/W: modules.c (W4: the program's DLLs and the built-in ones have handles too) */

/* The process heap: libc's malloc with a 16-byte header in front of every block that keeps its size (HeapSize answers it); blocks stay 16-byte aligned
 * as the x64 Windows heap's are. One heap: GetProcessHeap's handle is a constant. */
#define HEAP_HANDLE ((HANDLE)(uintptr_t)0x4EA90000)
#define HDR 16

static WINAPI HANDLE GetProcessHeap(void) { return HEAP_HANDLE; }

/* private heaps (HeapCreate, W3): defined further down */
typedef struct PrivHeap { uint32_t magic; struct HeapBlk *first; } PrivHeap;
typedef struct HeapBlk { size_t size; struct HeapBlk *prev, *next; size_t pad; } HeapBlk;
static PrivHeap *priv_heap(HANDLE h);
static void *priv_alloc(PrivHeap *p, DWORD flags, size_t n);
static void priv_unlink(PrivHeap *p, HeapBlk *b);
static size_t priv_size(const void *mem);
static void priv_relink(PrivHeap *p, HeapBlk *old, HeapBlk *b);

static WINAPI void *HeapAlloc(HANDLE heap, DWORD flags, size_t n) {
    PrivHeap *ph = priv_heap(heap);
    if (ph && n <= ((size_t)1 << 40)) return priv_alloc(ph, flags, n);
    if (heap != HEAP_HANDLE || n > ((size_t)1 << 40)) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    uint8_t *p = (flags & HEAP_ZERO_MEMORY) ? calloc(1, n + HDR) : malloc(n + HDR);
    if (!p) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    *(size_t *)p = n;
    return p + HDR;
}

static WINAPI BOOL HeapFree(HANDLE heap, DWORD flags, void *mem) {
    PrivHeap *ph = priv_heap(heap);
    if (ph) {
        if (mem) { lock(); priv_unlink(ph, (HeapBlk *)mem - 1); unlock(); free((HeapBlk *)mem - 1); }
        return TRUE;
    }
    if (heap != HEAP_HANDLE) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (mem) free((uint8_t *)mem - HDR);
    return TRUE;
}

static WINAPI size_t HeapSize(HANDLE heap, DWORD flags, const void *mem) {
    if (priv_heap(heap) && mem) return priv_size(mem);
    if (heap != HEAP_HANDLE || !mem) { g_last_error = ERROR_INVALID_PARAMETER; return (size_t)-1; }
    return *(const size_t *)((const uint8_t *)mem - HDR);
}

static WINAPI void *HeapReAlloc(HANDLE heap, DWORD flags, void *mem, size_t n) {
    PrivHeap *ph = priv_heap(heap);
    if (ph && mem && n <= ((size_t)1 << 40)) {
        /* a private heap's block: a new block, the bytes copied, the old one freed (HEAP_REALLOC_IN_PLACE_ONLY: only shrinking) */
        size_t was = priv_size(mem);
        if (flags & HEAP_REALLOC_IN_PLACE_ONLY) {
            if (n > was) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
            *(size_t *)((HeapBlk *)mem - 1) = n;
            return mem;
        }
        lock();
        priv_unlink(ph, (HeapBlk *)mem - 1);
        HeapBlk *b = realloc((HeapBlk *)mem - 1, n + 32);
        if (!b) { priv_relink(ph, NULL, (HeapBlk *)mem - 1); unlock(); g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
        priv_relink(ph, NULL, b);
        unlock();
        *(size_t *)b = n;
        if ((flags & HEAP_ZERO_MEMORY) && n > was) memset((uint8_t *)b + 32 + was, 0, n - was);
        return (uint8_t *)b + 32;
    }
    if (heap != HEAP_HANDLE || !mem || n > ((size_t)1 << 40)) { g_last_error = ERROR_INVALID_PARAMETER; return NULL; }
    uint8_t *old = (uint8_t *)mem - HDR;
    size_t was = *(size_t *)old;
    if (flags & HEAP_REALLOC_IN_PLACE_ONLY) {
        if (n > was) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }      /* the block cannot grow where it is: the documented failure */
        *(size_t *)old = n;
        return mem;
    }
    uint8_t *p = realloc(old, n + HDR);
    if (!p) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    if ((flags & HEAP_ZERO_MEMORY) && n > was) memset(p + HDR + was, 0, n - was);
    *(size_t *)p = n;
    return p + HDR;
}

/* VirtualAlloc over the native mmap: a reservation and its commit are the same mapping here (the pages are zero and arrive on first touch either way).
 * VirtualFree(MEM_RELEASE) needs the size of the whole region, so the regions are remembered. */
#define NREGIONS 256
static struct { uint64_t base, size; } g_region[NREGIONS];

static int prot_of(DWORD p) {
    switch (p & 0xFF) {
    case 0x01: return PROT_NONE;
    case 0x02: return PROT_READ;
    case 0x04: case 0x08: return PROT_READ | PROT_WRITE;
    case 0x10: return PROT_EXEC;
    case 0x20: return PROT_READ | PROT_EXEC;
    case 0x40: case 0x80: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default: return -1;
    }
}

static WINAPI void *VirtualAlloc(void *addr, size_t size, DWORD type, DWORD protect) {
    int prot = prot_of(protect);
    if (!size || prot < 0 || !(type & (MEM_COMMIT | MEM_RESERVE)) || (type & ~(MEM_COMMIT | MEM_RESERVE))) { g_last_error = ERROR_INVALID_PARAMETER; return NULL; }
    if (addr) {
        /* inside a region we handed out: committing what is already there succeeds (the pages exist); a new placement is not offered */
        for (int i = 0; i < NREGIONS; i++)
            if (g_region[i].size && (uint64_t)addr >= g_region[i].base && (uint64_t)addr + size <= g_region[i].base + g_region[i].size && (type & MEM_COMMIT)) {
                uint64_t lo = (uint64_t)addr & ~0xFFFull, hi = ((uint64_t)addr + size + 0xFFF) & ~0xFFFull;
                mprotect((void *)lo, hi - lo, prot);
                return (void *)lo;
            }
        g_last_error = ERROR_INVALID_ADDRESS;
        return NULL;
    }
    int slot = -1;
    for (int i = 0; i < NREGIONS && slot < 0; i++) if (!g_region[i].size) slot = i;
    if (slot < 0) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    size = (size + 0xFFF) & ~(size_t)0xFFF;
    void *p = mmap(NULL, size, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    g_region[slot].base = (uint64_t)p;
    g_region[slot].size = size;
    return p;
}

static WINAPI BOOL VirtualFree(void *addr, size_t size, DWORD type) {
    for (int i = 0; i < NREGIONS; i++) {
        if (!g_region[i].size || (uint64_t)addr < g_region[i].base || (uint64_t)addr >= g_region[i].base + g_region[i].size) continue;
        if (type == MEM_RELEASE) {
            if (size || (uint64_t)addr != g_region[i].base) break;          /* MEM_RELEASE takes the base the allocation returned and a size of 0 */
            munmap(addr, g_region[i].size);
            g_region[i].size = 0;
            return TRUE;
        }
        if (type == MEM_DECOMMIT) {
            uint64_t lo = (uint64_t)addr & ~0xFFFull, hi = size ? ((uint64_t)addr + size + 0xFFF) & ~0xFFFull : g_region[i].base + g_region[i].size;
            if (hi > g_region[i].base + g_region[i].size) break;
            memset((void *)lo, 0, hi - lo);         /* decommitted pages come back zero when they are committed again (no madvise here) */
            return TRUE;
        }
        break;
    }
    g_last_error = ERROR_INVALID_PARAMETER;
    return FALSE;
}

static WINAPI DWORD GetEnvironmentVariableA(const char *name, char *buf, DWORD size) {
    const char *v = name ? getenv(name) : NULL;
    if (!v) { g_last_error = ERROR_ENVVAR_NOT_FOUND; return 0; }
    size_t n = strlen(v);
    if (!buf || n + 1 > size) return (DWORD)(n + 1);       /* too small: the size needed, counting the terminating NUL */
    memcpy(buf, v, n + 1);
    return (DWORD)n;                                        /* fits: the length without the NUL */
}

static WINAPI int lstrlenA(const char *s) { return s ? (int)strlen(s) : 0; }

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static WINAPI uint64_t GetTickCount64(void) { return mono_ns() / 1000000; }
static WINAPI DWORD GetTickCount(void) { return (DWORD)(mono_ns() / 1000000); }
static WINAPI BOOL QueryPerformanceFrequency(int64_t *f) { *f = 10000000; return TRUE; }        /* 10 MHz, 100 ns ticks */
static WINAPI BOOL QueryPerformanceCounter(int64_t *c) { *c = (int64_t)(mono_ns() / 100); return TRUE; }
static WINAPI DWORD GetCurrentProcessId(void) { return (DWORD)getpid(); }
static WINAPI void Sleep(DWORD ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static WINAPI DWORD GetFileType(HANDLE h) {
    int fd = fd_of(h);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) { g_last_error = ERROR_INVALID_HANDLE; return FILE_TYPE_UNKNOWN; }
    g_last_error = ERROR_SUCCESS;                           /* FILE_TYPE_UNKNOWN with NO_ERROR means "known handle, unknown type" */
    if (isatty(fd)) return FILE_TYPE_CHAR;
    if (S_ISREG(st.st_mode)) return FILE_TYPE_DISK;
    if (S_ISFIFO(st.st_mode)) return FILE_TYPE_PIPE;
    return FILE_TYPE_UNKNOWN;
}

static WINAPI BOOL GetConsoleMode(HANDLE h, DWORD *mode) {
    int fd = fd_of(h);
    if (fd < 0 || !isatty(fd)) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (mode) *mode = fd == 0 ? 0x0007 : 0x0003;            /* input: processed, line, echo; output: processed, wrap at end of line */
    return TRUE;
}
static WINAPI BOOL SetConsoleMode(HANDLE h, DWORD mode) {
    int fd = fd_of(h);
    if (fd < 0 || !isatty(fd)) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    return TRUE;                                            /* accepted and not acted on: the terminal keeps its own mode */
}

/* ---------------------------------------------------------------- files over the native open/read/write */

static int access_ok(const char *name) {
    struct stat st;
    return stat(name, &st) == 0;
}

static WINAPI HANDLE CreateFileA(const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD attrs, HANDLE tmpl) {
    if (!name || disp < CREATE_NEW || disp > TRUNCATE_EXISTING) { g_last_error = ERROR_INVALID_PARAMETER; return INVALID_HANDLE_VALUE; }
    int fl = (access & GENERIC_READ) && (access & GENERIC_WRITE) ? O_RDWR : (access & GENERIC_WRITE) ? O_WRONLY : O_RDONLY;
    int existed = access_ok(name);
    switch (disp) {
    case CREATE_NEW: fl |= O_CREAT | O_EXCL; break;
    case CREATE_ALWAYS: fl |= O_CREAT | O_TRUNC; break;
    case OPEN_ALWAYS: fl |= O_CREAT; break;
    case TRUNCATE_EXISTING: fl |= O_TRUNC; break;
    }
    Obj *o = calloc(1, sizeof *o);
    if (!o) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return INVALID_HANDLE_VALUE; }
    int fd = open(name, fl, 0644);
    if (fd < 0) { free(o); g_last_error = from_errno(errno); return INVALID_HANDLE_VALUE; }
    o->kind = OBJ_FILE; o->refs = 1; o->fd = fd;
    lock();
    HANDLE h = new_handle_locked(o);
    unlock();
    if (!h) { close(fd); free(o); g_last_error = ERROR_TOO_MANY_OPEN_FILES; return INVALID_HANDLE_VALUE; }
    /* CREATE_ALWAYS and OPEN_ALWAYS succeed on an existing file and say so through the last error */
    g_last_error = (existed && (disp == CREATE_ALWAYS || disp == OPEN_ALWAYS)) ? ERROR_ALREADY_EXISTS : ERROR_SUCCESS;
    return h;
}

/* CloseHandle works on every kind of object: the handle's slot is freed and the object goes when its last reference does (a running thread holds one
 * on its own object). The standard handles' descriptors stay open: the native process still owns them. */
static WINAPI BOOL CloseHandle(HANDLE h) {
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind > OBJ_SEMAPHORE) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }     /* a search handle needs FindClose */
    g_obj[slot_of(h)] = NULL;
    put_obj_locked(o);
    unlock();
    return TRUE;
}

static WINAPI DWORD GetFileSize(HANDLE h, DWORD *high) {
    int fd = fd_of(h);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) { g_last_error = ERROR_INVALID_HANDLE; return INVALID_FILE_SIZE; }
    if (high) *high = (DWORD)((uint64_t)st.st_size >> 32);
    g_last_error = ERROR_SUCCESS;
    return (DWORD)st.st_size;
}

/* ---------------------------------------------------------------- W2: threads' identity, TLS slots, critical sections, small process queries */

#define TLS_OUT_OF_INDEXES 0xFFFFFFFFu
#define ERROR_NO_MORE_ITEMS 259

/* The slots are numbered for the whole process and hold a value per thread (in each TEB): a new slot reads 0 in every thread. */
static WINAPI DWORD TlsAlloc(void) {
    lock();
    for (DWORD i = 0; i < 64; i++)
        if (!(g_tls_used & (1ull << i))) {
            g_tls_used |= 1ull << i;
            for (uint8_t *t = g_tebs; t; t = EXTRA(t)->next) PUT64(t, TEB_TLS_SLOTS + 8 * i, 0);
            unlock();
            return i;
        }
    unlock();
    g_last_error = ERROR_NO_MORE_ITEMS;
    return TLS_OUT_OF_INDEXES;
}
static WINAPI BOOL TlsFree(DWORD i) {
    lock();
    int ok = i < 64 && (g_tls_used & (1ull << i));
    if (ok) g_tls_used &= ~(1ull << i);
    unlock();
    if (!ok) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    return TRUE;
}
static WINAPI void *TlsGetValue(DWORD i) {
    if (i >= 64) { g_last_error = ERROR_INVALID_PARAMETER; return NULL; }
    g_last_error = ERROR_SUCCESS;                         /* documented: TlsGetValue clears the last error on success, so a stored 0 can be told apart */
    return *(void **)(cur_teb() + TEB_TLS_SLOTS + 8 * i);
}
static WINAPI BOOL TlsSetValue(DWORD i, void *v) {
    if (i >= 64) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    PUT64(cur_teb(), TEB_TLS_SLOTS + 8 * i, v);
    return TRUE;
}

static WINAPI DWORD GetCurrentThreadId(void) { return (DWORD)*(uint64_t *)(cur_teb() + TEB_THREAD_ID); }
static WINAPI HANDLE GetCurrentProcess(void) { return (HANDLE)(intptr_t)-1; }         /* the documented pseudo-handles */
static WINAPI HANDLE GetCurrentThread(void) { return (HANDLE)(intptr_t)-2; }
static WINAPI BOOL IsDebuggerPresent(void) { return g_peb[PEB_BEING_DEBUGGED] != 0; }

/* CRITICAL_SECTION (40 bytes on x64; the program owns the memory). W3: a real, blocking, recursive lock. The lock itself is a native recursive
 * pthread_mutex_t (16 bytes, built on the futex) kept in the last 16 bytes, where Windows has LockSemaphore and SpinCount. The fields a program may look at
 * keep the meanings their names give them: LockCount (+8) is -1 when free (-2 while held: our own choice), RecursionCount (+12) and OwningThread (+16)
 * are written only by the owner, while it holds the lock. */
#define CS_MUTEX(c) ((pthread_mutex_t *)((uint8_t *)(c) + 24))
_Static_assert(sizeof(pthread_mutex_t) <= 16, "the native mutex fits in a CRITICAL_SECTION's last 16 bytes");
static WINAPI void InitializeCriticalSection(void *cs) {
    memset(cs, 0, 40);
    *(int32_t *)((uint8_t *)cs + 8) = -1;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(CS_MUTEX(cs), &a);
}
static WINAPI BOOL InitializeCriticalSectionAndSpinCount(void *cs, DWORD spin) { InitializeCriticalSection(cs); return TRUE; }
static WINAPI BOOL InitializeCriticalSectionEx(void *cs, DWORD spin, DWORD flags) { InitializeCriticalSection(cs); return TRUE; }
static void cs_entered(uint8_t *c) {
    *(int32_t *)(c + 8) = -2;
    (*(int32_t *)(c + 12))++;
    *(uint64_t *)(c + 16) = GetCurrentThreadId();
}
static WINAPI void EnterCriticalSection(void *cs) { pthread_mutex_lock(CS_MUTEX(cs)); cs_entered(cs); }
static WINAPI BOOL TryEnterCriticalSection(void *cs) {
    if (pthread_mutex_trylock(CS_MUTEX(cs))) return FALSE;
    cs_entered(cs);
    return TRUE;
}
static WINAPI void LeaveCriticalSection(void *cs) {
    uint8_t *c = cs;
    if (--*(int32_t *)(c + 12) <= 0) { *(int32_t *)(c + 12) = 0; *(uint64_t *)(c + 16) = 0; *(int32_t *)(c + 8) = -1; }
    pthread_mutex_unlock(CS_MUTEX(cs));
}
static WINAPI void DeleteCriticalSection(void *cs) { pthread_mutex_destroy(CS_MUTEX(cs)); memset(cs, 0, 40); }


/* FILETIME: 100 ns intervals since 1601-01-01 UTC; 11644473600 seconds lie between that and the Unix epoch. */
static WINAPI void GetSystemTimeAsFileTime(uint64_t *ft) {
    struct timespec ts;
    clock_gettime(0 /* CLOCK_REALTIME */, &ts);
    *ft = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)ts.tv_nsec / 100;
}

static WINAPI BOOL SetConsoleCtrlHandler(void *handler, BOOL add) { return TRUE; }       /* accepted; Ctrl+C still ends the process the native way */
static WINAPI DWORD GetConsoleOutputCP(void) { return 65001; }                              /* UTF-8: what the terminal shows */
static WINAPI DWORD GetConsoleCP(void) { return 65001; }
static WINAPI BOOL SetConsoleOutputCP(DWORD cp) { if (cp != 65001) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; } return TRUE; }
static WINAPI BOOL FlushFileBuffers(HANDLE h) { if (fd_of(h) < 0) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; } return TRUE; }

/* ---------------------------------------------------------------- files and directories by name, file positions, UTF-8 <-> UTF-16 */

#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define INVALID_SET_FILE_POINTER 0xFFFFFFFFu

static WINAPI DWORD SetFilePointer(HANDLE h, int32_t lo, int32_t *hi, DWORD method) {
    int fd = fd_of(h);
    if (fd < 0 || method > 2) { g_last_error = fd < 0 ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER; return INVALID_SET_FILE_POINTER; }
    int64_t dist = hi ? (int64_t)((uint64_t)(uint32_t)*hi << 32 | (uint32_t)lo) : lo;   /* without hi, lo is a signed 32-bit distance */
    long r = lseek(fd, dist, (int)method);                  /* FILE_BEGIN, FILE_CURRENT, FILE_END are SEEK_SET, SEEK_CUR, SEEK_END */
    if (r < 0) { g_last_error = errno == EINVAL ? 131 /* ERROR_NEGATIVE_SEEK */ : from_errno(errno); return INVALID_SET_FILE_POINTER; }
    if (hi) *hi = (int32_t)((uint64_t)r >> 32);
    g_last_error = ERROR_SUCCESS;
    return (DWORD)r;
}
static WINAPI BOOL SetFilePointerEx(HANDLE h, int64_t dist, int64_t *newpos, DWORD method) {
    int fd = fd_of(h);
    if (fd < 0 || method > 2) { g_last_error = fd < 0 ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER; return FALSE; }
    long r = lseek(fd, dist, (int)method);
    if (r < 0) { g_last_error = errno == EINVAL ? 131 : from_errno(errno); return FALSE; }
    if (newpos) *newpos = r;
    return TRUE;
}

static WINAPI DWORD GetFileAttributesA(const char *name) {
    struct stat st;
    if (!name || stat(name, &st) < 0) { g_last_error = name ? from_errno(errno) : ERROR_INVALID_PARAMETER; return INVALID_FILE_ATTRIBUTES; }
    /* FILE_ATTRIBUTE_DIRECTORY, or FILE_ATTRIBUTE_ARCHIVE (what Windows reports for an ordinary new file), plus READONLY without a write bit */
    return (S_ISDIR(st.st_mode) ? 0x10 : 0x20) | (st.st_mode & 0200 ? 0 : 0x01);
}
static WINAPI BOOL DeleteFileA(const char *name) {
    if (unlink(name) < 0) { g_last_error = from_errno(errno); return FALSE; }
    return TRUE;
}
static WINAPI BOOL CreateDirectoryA(const char *name, void *sa) {
    if (mkdir(name, 0755) < 0) { g_last_error = errno == EEXIST ? ERROR_ALREADY_EXISTS : from_errno(errno); return FALSE; }
    return TRUE;
}
static WINAPI BOOL RemoveDirectoryA(const char *name) {
    if (rmdir(name) < 0) { g_last_error = from_errno(errno); return FALSE; }
    return TRUE;
}
static WINAPI DWORD GetCurrentDirectoryA(DWORD size, char *buf) {
    char tmp[4096];
    if (!getcwd(tmp, sizeof tmp)) { g_last_error = from_errno(errno); return 0; }
    size_t n = strlen(tmp);
    if (!buf || n + 1 > size) return (DWORD)(n + 1);       /* too small: the size needed with the NUL */
    memcpy(buf, tmp, n + 1);
    return (DWORD)n;
}

/* MultiByteToWideChar and WideCharToMultiByte for CP_UTF8 (65001) and, as UTF-8 too, CP_ACP (0): a length of -1 means "up to and with the NUL"; an output size
 * of 0 asks for the size needed; too small an output is 0 and ERROR_INSUFFICIENT_BUFFER. Invalid UTF-8 becomes U+FFFD. */
static WINAPI int MultiByteToWideChar(DWORD cp, DWORD flags, const char *src, int srclen, WCHAR *dst, int dstlen) {
    if (!src || (cp != 65001 && cp != 0) || dstlen < 0) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    size_t n = srclen < 0 ? strlen(src) + 1 : (size_t)srclen;
    const unsigned char *s = (const unsigned char *)src;
    int o = 0;
    for (size_t i = 0; i < n;) {
        uint32_t c = s[i], need = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 9;
        int bad = need == 9 || i + need >= n + (need ? 0 : 1);
        if (!bad) {
            c &= need ? 0x3F >> need : 0x7F;
            for (uint32_t k = 1; k <= need; k++) { if ((s[i + k] & 0xC0) != 0x80) bad = 1; c = c << 6 | (s[i + k] & 0x3F); }
        }
        if (bad) { c = 0xFFFD; i++; } else i += need + 1;
        int units = c >= 0x10000 ? 2 : 1;
        if (dstlen) {
            if (o + units > dstlen) { g_last_error = 122; return 0; }
            if (units == 2) { dst[o] = (WCHAR)(0xD800 | (c - 0x10000) >> 10); dst[o + 1] = (WCHAR)(0xDC00 | ((c - 0x10000) & 0x3FF)); }
            else dst[o] = (WCHAR)c;
        }
        o += units;
    }
    return o;
}
static WINAPI int WideCharToMultiByte(DWORD cp, DWORD flags, const WCHAR *src, int srclen, char *dst, int dstlen, const char *defchar, BOOL *useddef) {
    if (!src || (cp != 65001 && cp != 0) || dstlen < 0) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    size_t n = 0;
    if (srclen < 0) { while (src[n]) n++; n++; } else n = (size_t)srclen;
    if (useddef) *useddef = FALSE;
    int o = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = src[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && src[i + 1] >= 0xDC00 && src[i + 1] < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (src[i + 1] - 0xDC00); i++; }
        else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;                       /* a lone surrogate */
        unsigned char b[4];
        int k = c < 0x80 ? (b[0] = (unsigned char)c, 1) : c < 0x800 ? (b[0] = (unsigned char)(0xC0 | c >> 6), b[1] = (unsigned char)(0x80 | (c & 0x3F)), 2)
              : c < 0x10000 ? (b[0] = (unsigned char)(0xE0 | c >> 12), b[1] = (unsigned char)(0x80 | (c >> 6 & 0x3F)), b[2] = (unsigned char)(0x80 | (c & 0x3F)), 3)
              : (b[0] = (unsigned char)(0xF0 | c >> 18), b[1] = (unsigned char)(0x80 | (c >> 12 & 0x3F)), b[2] = (unsigned char)(0x80 | (c >> 6 & 0x3F)), b[3] = (unsigned char)(0x80 | (c & 0x3F)), 4);
        if (dstlen) {
            if (o + k > dstlen) { g_last_error = 122; return 0; }
            memcpy(dst + o, b, (size_t)k);
        }
        o += k;
    }
    return o;
}

/* ---------------------------------------------------------------- W3: threads */

#define STILL_ACTIVE 259
#define CREATE_SUSPENDED 0x4
#define ERROR_NOT_SUPPORTED 50
#define ERROR_NOT_OWNER 288
#define ERROR_TOO_MANY_POSTS 298
#define ERROR_TIMEOUT 1460
#define WAIT_OBJECT_0 0
#define WAIT_TIMEOUT 258
#define WAIT_FAILED 0xFFFFFFFFu
#define INFINITE 0xFFFFFFFFu

typedef DWORD (WINAPI *ThreadProc)(void *);
typedef struct { Obj *obj; uint8_t *teb; ThreadProc fn; void *param; uint8_t *stack; size_t stack_size; } ThreadStart;

/* Ends the calling thread with code: its object becomes signaled (WaitForSingleObject on it returns), its TEB leaves the list. The TEB and the stack the
 * thread is still running on are not freed (a few pages per ended thread: a known leak, docs/WINDOWS.md). The main thread ending this way leaves the
 * process running while other threads do, as on Windows. */
static __attribute__((noreturn)) void thread_finish(DWORD code) {
    uint8_t *me = cur_teb();
    winrun_thread_detach();                    /* W4: DLL_THREAD_DETACH (once: a thread that returned did it on its Windows stack already) */
    void **tls = *(void ***)(me + TEB_TLS_POINTER);
    PUT64(me, TEB_TLS_POINTER, 0);
    winrun_tls_array_free(tls);
    lock();
    Obj *o = EXTRA(me)->self;
    if (o) { o->exit_code = code; o->signaled = 1; put_obj_locked(o); EXTRA(me)->self = NULL; }
    for (uint8_t **p = &g_tebs; *p; p = &EXTRA(*p)->next) if (*p == me) { *p = EXTRA(me)->next; break; }
    wake_all();
    unlock();
    pthread_exit(NULL);
}

/* W4: the first Windows-side frame of a new thread, on its Windows stack: the modules' DLL_THREAD_ATTACH work, the start routine, DLL_THREAD_DETACH */
typedef struct { ThreadProc fn; void *param; } ThreadBody;
static WINAPI DWORD thread_body(ThreadBody *b) {
    winrun_thread_attach();
    DWORD code = b->fn(b->param);
    winrun_thread_detach();
    return code;
}

static void *thread_main(void *arg) {
    ThreadStart *ts = arg;
    uint8_t *teb = ts->teb;
    PUT64(teb, TEB_THREAD_ID, gettid());
    if (g_gs_ok) gap_set_gsbase(teb);         /* the new thread inherited its creator's base: point it at its own TEB before any Windows code runs */
    lock();
    ts->obj->tid = (DWORD)gettid();
    wake_all();                                /* CreateThread waits for the id */
    while (ts->obj->suspended) wait_until(NULL);
    unlock();
    ThreadBody body = { ts->fn, ts->param };
    uint8_t *top = ts->stack + ts->stack_size;
    free(ts);
    thread_finish(winrun_call_on_stack_arg((void *)thread_body, &body, top));
}

static WINAPI HANDLE CreateThread(void *sa, size_t stack_size, ThreadProc fn, void *param, DWORD flags, DWORD *tid) {
    if (!fn) { g_last_error = ERROR_INVALID_PARAMETER; return NULL; }
    if (!g_gs_ok) { g_last_error = ERROR_NOT_SUPPORTED; return NULL; }     /* a second thread needs a TEB of its own behind gs: */
    /* the stack: what the caller asks for (rounded up to whole pages, at least 64 KiB), 1 MiB by default like the main thread's */
    size_t size = stack_size ? (stack_size + 0xFFFF) & ~(size_t)0xFFFF : (size_t)1 << 20;
    uint8_t *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *teb = aligned_alloc(4096, TEB_SIZE + 4096);
    Obj *o = calloc(1, sizeof *o);
    ThreadStart *ts = malloc(sizeof *ts);
    if (stack == MAP_FAILED || !teb || !o || !ts) {
        if (stack != MAP_FAILED) munmap(stack, size);
        free(teb); free(o); free(ts);
        g_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return NULL;
    }
    memset(teb, 0, TEB_SIZE + 4096);
    uint8_t *mine = cur_teb();
    PUT64(teb, TEB_STACK_BASE, stack + size);
    PUT64(teb, TEB_STACK_LIMIT, stack);
    PUT64(teb, TEB_SELF, teb);
    PUT64(teb, TEB_PROCESS_ID, getpid());
    PUT64(teb, TEB_PEB, g_peb);
    o->kind = OBJ_THREAD;
    o->refs = 2;                               /* the handle, and the running thread */
    o->suspended = (flags & CREATE_SUSPENDED) != 0;
    *ts = (ThreadStart){ o, teb, fn, param, stack, size };
    lock();
    HANDLE h = new_handle_locked(o);
    if (!h) { unlock(); munmap(stack, size); free(teb); free(o); free(ts); g_last_error = ERROR_TOO_MANY_OPEN_FILES; return NULL; }
    PUT64(teb, TEB_TLS_POINTER, winrun_tls_array_new());      /* W4: its own copy of every module's TLS, made under the lock a DLL's load takes too */
    EXTRA(teb)->self = o;
    EXTRA(teb)->next = g_tebs;
    g_tebs = teb;
    unlock();
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 64 * 1024);  /* the native side's own stack: only thread_main's few frames run on it */
    pthread_t pt;
    if (pthread_create(&pt, &a, thread_main, ts)) {
        lock();
        g_obj[slot_of(h)] = NULL;
        for (uint8_t **p = &g_tebs; *p; p = &EXTRA(*p)->next) if (*p == teb) { *p = EXTRA(teb)->next; break; }
        unlock();
        winrun_tls_array_free(*(void ***)(teb + TEB_TLS_POINTER));
        munmap(stack, size); free(teb); free(o); free(ts);
        g_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return NULL;
    }
    lock();
    while (!o->tid) wait_until(NULL);
    unlock();
    if (tid) *tid = o->tid;
    (void)mine;
    return h;
}

static WINAPI void ExitThread(DWORD code) { thread_finish(code); }

static WINAPI DWORD ResumeThread(HANDLE h) {
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind != OBJ_THREAD) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return (DWORD)-1; }
    DWORD prev = (DWORD)o->suspended;          /* the previous suspend count: 1 or 0 here */
    o->suspended = 0;
    wake_all();
    unlock();
    return prev;
}

static WINAPI BOOL GetExitCodeThread(HANDLE h, DWORD *code) {
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind != OBJ_THREAD) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (code) *code = o->signaled ? o->exit_code : STILL_ACTIVE;
    unlock();
    return TRUE;
}

static WINAPI DWORD GetThreadId(HANDLE h) {
    if (h == (HANDLE)(intptr_t)-2) return GetCurrentThreadId();
    lock();
    Obj *o = obj_locked(h);
    DWORD id = o && o->kind == OBJ_THREAD ? o->tid : 0;
    unlock();
    if (!id) g_last_error = ERROR_INVALID_HANDLE;
    return id;
}

/* TerminateThread is refused: ending a thread at an arbitrary point needs a kernel call that stops another thread, and Microsoft's own page calls the
 * function dangerous. */
static WINAPI BOOL TerminateThread(HANDLE h, DWORD code) { g_last_error = ERROR_NOT_SUPPORTED; return FALSE; }

static WINAPI BOOL SwitchToThread(void) { sched_yield(); return TRUE; }

/* DuplicateHandle within the process: both process handles must be the current process; the new handle names the same object. The pseudo-handle of
 * the current thread becomes a real handle of its object. DUPLICATE_CLOSE_SOURCE (1) closes the source. */
static WINAPI BOOL DuplicateHandle(HANDLE sp, HANDLE src, HANDLE dp, HANDLE *dst, DWORD access, BOOL inherit, DWORD options) {
    if (sp != (HANDLE)(intptr_t)-1 || dp != (HANDLE)(intptr_t)-1) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (!dst) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    uint8_t *me = cur_teb();
    lock();
    Obj *o = src == (HANDLE)(intptr_t)-2 ? EXTRA(me)->self : obj_locked(src);
    if (!o) { unlock(); g_last_error = src == (HANDLE)(intptr_t)-2 ? ERROR_NOT_SUPPORTED : ERROR_INVALID_HANDLE; return FALSE; }
    HANDLE h = new_handle_locked(o);
    if (!h) { unlock(); g_last_error = ERROR_TOO_MANY_OPEN_FILES; return FALSE; }
    o->refs++;
    if ((options & 1) && src != (HANDLE)(intptr_t)-2) { g_obj[slot_of(src)] = NULL; put_obj_locked(o); }
    unlock();
    *dst = h;
    return TRUE;
}

/* ---------------------------------------------------------------- W3: events, mutexes, semaphores and the wait functions */

static HANDLE new_sync(Obj *init) {
    Obj *o = malloc(sizeof *o);
    if (!o) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    *o = *init;
    o->refs = 1;
    lock();
    HANDLE h = new_handle_locked(o);
    unlock();
    if (!h) { free(o); g_last_error = ERROR_TOO_MANY_OPEN_FILES; return NULL; }
    g_last_error = ERROR_SUCCESS;             /* names are not supported (every object is new): never ERROR_ALREADY_EXISTS */
    return h;
}

static WINAPI HANDLE CreateEventA(void *sa, BOOL manual, BOOL initial, const char *name) {
    return new_sync(&(Obj){ .kind = OBJ_EVENT, .manual = manual != 0, .signaled = initial != 0 });
}
static WINAPI HANDLE CreateEventW(void *sa, BOOL manual, BOOL initial, const WCHAR *name) { return CreateEventA(sa, manual, initial, NULL); }
static WINAPI HANDLE CreateMutexA(void *sa, BOOL owned, const char *name) {
    return new_sync(&(Obj){ .kind = OBJ_MUTEX, .owner = owned ? GetCurrentThreadId() : 0, .count = owned ? 1 : 0 });
}
static WINAPI HANDLE CreateMutexW(void *sa, BOOL owned, const WCHAR *name) { return CreateMutexA(sa, owned, NULL); }
static WINAPI HANDLE CreateSemaphoreA(void *sa, int32_t initial, int32_t max, const char *name) {
    if (max <= 0 || initial < 0 || initial > max) { g_last_error = ERROR_INVALID_PARAMETER; return NULL; }
    return new_sync(&(Obj){ .kind = OBJ_SEMAPHORE, .sem = initial, .sem_max = max });
}
static WINAPI HANDLE CreateSemaphoreW(void *sa, int32_t initial, int32_t max, const WCHAR *name) { return CreateSemaphoreA(sa, initial, max, NULL); }

static BOOL set_event(HANDLE h, int v) {
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind != OBJ_EVENT) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    o->signaled = v;
    if (v) wake_all();
    unlock();
    return TRUE;
}
static WINAPI BOOL SetEvent(HANDLE h) { return set_event(h, 1); }
static WINAPI BOOL ResetEvent(HANDLE h) { return set_event(h, 0); }

static WINAPI BOOL ReleaseMutex(HANDLE h) {
    DWORD me = GetCurrentThreadId();
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind != OBJ_MUTEX) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (!o->count || o->owner != me) { unlock(); g_last_error = ERROR_NOT_OWNER; return FALSE; }
    if (!--o->count) { o->owner = 0; wake_all(); }
    unlock();
    return TRUE;
}

static WINAPI BOOL ReleaseSemaphore(HANDLE h, int32_t n, int32_t *prev) {
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind != OBJ_SEMAPHORE) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (n <= 0 || n > o->sem_max - o->sem) { unlock(); g_last_error = n <= 0 ? ERROR_INVALID_PARAMETER : ERROR_TOO_MANY_POSTS; return FALSE; }
    if (prev) *prev = o->sem;
    o->sem += n;
    wake_all();
    unlock();
    return TRUE;
}

/* g_lock held: can thread me take o now, and taking it (an auto-reset event resets, a mutex gains its owner, a semaphore counts down) */
static int ready(const Obj *o, DWORD me) {
    switch (o->kind) {
    case OBJ_THREAD: case OBJ_EVENT: return o->signaled;
    case OBJ_MUTEX: return !o->count || o->owner == me;
    case OBJ_SEMAPHORE: return o->sem > 0;
    }
    return 0;
}
static void take(Obj *o, DWORD me) {
    if (o->kind == OBJ_EVENT && !o->manual) o->signaled = 0;
    else if (o->kind == OBJ_MUTEX) { o->owner = me; o->count++; }
    else if (o->kind == OBJ_SEMAPHORE) o->sem--;
}

/* WaitForMultipleObjects (Microsoft Learn): 1 to 64 handles; with all, it returns WAIT_OBJECT_0 once every object can be taken at the same moment (and
 * takes them all together); without, WAIT_OBJECT_0 + the lowest index that can be taken. WAIT_TIMEOUT after ms milliseconds (INFINITE: never); WAIT_FAILED
 * with the last error for a bad handle or count. Abandoned mutexes (WAIT_ABANDONED_0) are not reported: a thread that ends keeps its mutexes. */
static WINAPI DWORD WaitForMultipleObjects(DWORD n, HANDLE *hs, BOOL all, DWORD ms) {
    if (!n || n > 64 || !hs) { g_last_error = ERROR_INVALID_PARAMETER; return WAIT_FAILED; }
    Obj *o[64];
    DWORD me = GetCurrentThreadId();
    uint8_t *teb = cur_teb();
    lock();
    for (DWORD i = 0; i < n; i++) {
        o[i] = hs[i] == (HANDLE)(intptr_t)-2 ? EXTRA(teb)->self : obj_locked(hs[i]);
        if (!o[i] || o[i]->kind == OBJ_FILE || o[i]->kind > OBJ_SEMAPHORE) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return WAIT_FAILED; }
        for (DWORD k = 0; k < i && all; k++)
            if (o[k] == o[i]) { unlock(); g_last_error = ERROR_INVALID_PARAMETER; return WAIT_FAILED; }    /* the same object twice in a wait-all */
    }
    for (DWORD i = 0; i < n; i++) o[i]->refs++;          /* kept alive while we wait, even if another thread closes the handle */
    struct timespec dl = deadline_after(ms == INFINITE ? 0 : ms);
    DWORD r = WAIT_TIMEOUT;
    int timed_out = 0;
    for (;;) {
        if (all) {
            DWORD k = 0;
            while (k < n && ready(o[k], me)) k++;
            if (k == n) { for (k = 0; k < n; k++) take(o[k], me); r = WAIT_OBJECT_0; break; }
        } else {
            DWORD k = 0;
            while (k < n && !ready(o[k], me)) k++;
            if (k < n) { take(o[k], me); r = WAIT_OBJECT_0 + k; break; }
        }
        if (ms == 0 || timed_out) break;             /* after the deadline the objects had one last look above */
        timed_out = wait_until(ms == INFINITE ? NULL : &dl);
    }
    for (DWORD i = 0; i < n; i++) put_obj_locked(o[i]);
    if (r != WAIT_TIMEOUT) wake_all();                       /* a taken mutex or semaphore may matter to a wait-all elsewhere: rare, cheap to tell */
    unlock();
    return r;
}
static WINAPI DWORD WaitForSingleObject(HANDLE h, DWORD ms) { return WaitForMultipleObjects(1, &h, FALSE, ms); }
static WINAPI DWORD WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL alertable) { return WaitForMultipleObjects(1, &h, FALSE, ms); }
static WINAPI DWORD WaitForMultipleObjectsEx(DWORD n, HANDLE *hs, BOOL all, DWORD ms, BOOL alertable) { return WaitForMultipleObjects(n, hs, all, ms); }

/* ---------------------------------------------------------------- W3: slim reader/writer locks, condition variables, one-time initialization */

/* SRWLOCK and CONDITION_VARIABLE are one pointer each, zero when initialized (SRWLOCK_INIT, CONDITION_VARIABLE_INIT); INIT_ONCE likewise. Their state is
 * kept in that word and changed under g_lock. SRW: 0 free, all ones held exclusively, n held by n readers. The condition variable's word counts the
 * wake-ups, so that a sleeper knows when one came. Not fair: a stream of readers can keep a writer waiting. */
#define SRW_EXCL UINTPTR_MAX
static void srw_acquire_locked(uintptr_t *l, int excl) {
    if (excl) { while (*l) wait_until(NULL); *l = SRW_EXCL; }
    else { while (*l == SRW_EXCL) wait_until(NULL); (*l)++; }
}
static void srw_release_locked(uintptr_t *l, int excl) {
    if (excl || *l == 1) *l = 0; else (*l)--;
    if (!*l) wake_all();
}
static WINAPI void InitializeSRWLock(uintptr_t *l) { *l = 0; }
static WINAPI void AcquireSRWLockExclusive(uintptr_t *l) { lock(); srw_acquire_locked(l, 1); unlock(); }
static WINAPI void AcquireSRWLockShared(uintptr_t *l) { lock(); srw_acquire_locked(l, 0); unlock(); }
static WINAPI void ReleaseSRWLockExclusive(uintptr_t *l) { lock(); srw_release_locked(l, 1); unlock(); }
static WINAPI void ReleaseSRWLockShared(uintptr_t *l) { lock(); srw_release_locked(l, 0); unlock(); }
static WINAPI uint8_t TryAcquireSRWLockExclusive(uintptr_t *l) { lock(); int ok = !*l; if (ok) *l = SRW_EXCL; unlock(); return (uint8_t)ok; }
static WINAPI uint8_t TryAcquireSRWLockShared(uintptr_t *l) { lock(); int ok = *l != SRW_EXCL; if (ok) (*l)++; unlock(); return (uint8_t)ok; }

static WINAPI void InitializeConditionVariable(uintptr_t *cv) { *cv = 0; }
static WINAPI void WakeConditionVariable(uintptr_t *cv) { lock(); (*cv)++; wake_all(); unlock(); }     /* every sleeper wakes: allowed (spurious wake-ups) */
static WINAPI void WakeAllConditionVariable(uintptr_t *cv) { lock(); (*cv)++; wake_all(); unlock(); }
/* 1 when woken, 0 on the timeout; g_lock held on entry and exit */
static int cv_sleep_locked(uintptr_t *cv, DWORD ms) {
    uintptr_t gen = *cv;
    struct timespec dl = deadline_after(ms == INFINITE ? 0 : ms);
    while (*cv == gen) {
        if (ms == 0) return 0;
        if (wait_until(ms == INFINITE ? NULL : &dl) && *cv == gen) return 0;
    }
    return 1;
}
static WINAPI BOOL SleepConditionVariableCS(uintptr_t *cv, void *cs, DWORD ms) {
    lock();
    LeaveCriticalSection(cs);                  /* under g_lock, so that no wake-up falls between the leave and the sleep */
    int woke = cv_sleep_locked(cv, ms);
    unlock();
    EnterCriticalSection(cs);
    if (!woke) { g_last_error = ERROR_TIMEOUT; return FALSE; }
    return TRUE;
}
static WINAPI BOOL SleepConditionVariableSRW(uintptr_t *cv, uintptr_t *l, DWORD ms, DWORD flags) {
    int excl = !(flags & 1);                   /* CONDITION_VARIABLE_LOCKMODE_SHARED */
    lock();
    srw_release_locked(l, excl);
    int woke = cv_sleep_locked(cv, ms);
    srw_acquire_locked(l, excl);
    unlock();
    if (!woke) { g_last_error = ERROR_TIMEOUT; return FALSE; }
    return TRUE;
}

/* InitOnceExecuteOnce: the first caller runs fn (ms_abi: BOOL fn(INIT_ONCE *, void *param, void **context)); the others wait for it. fn failing leaves
 * the INIT_ONCE uninitialized, and the next caller tries again. The word: 0 new, 1 running, 2 done. The context value is not stored (*ctx reads NULL). */
typedef BOOL (WINAPI *InitOnceFn)(uintptr_t *, void *, void **);
static WINAPI void InitOnceInitialize(uintptr_t *once) { *once = 0; }
static WINAPI BOOL InitOnceExecuteOnce(uintptr_t *once, InitOnceFn fn, void *param, void **ctx) {
    lock();
    while (*once == 1) wait_until(NULL);
    if (*once == 2) { unlock(); if (ctx) *ctx = NULL; return TRUE; }
    *once = 1;
    unlock();
    void *c = NULL;
    BOOL ok = fn(once, param, &c);
    lock();
    *once = ok ? 2 : 0;
    wake_all();
    unlock();
    if (ctx) *ctx = NULL;
    return ok ? TRUE : FALSE;
}

/* The Interlocked functions: compilers inline them, kernel32 has out-of-line copies too. */
static WINAPI int32_t InterlockedIncrement(volatile int32_t *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static WINAPI int32_t InterlockedDecrement(volatile int32_t *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static WINAPI int32_t InterlockedExchange(volatile int32_t *p, int32_t v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static WINAPI int32_t InterlockedExchangeAdd(volatile int32_t *p, int32_t v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
static WINAPI int32_t InterlockedCompareExchange(volatile int32_t *p, int32_t v, int32_t cmp) {
    __atomic_compare_exchange_n(p, &cmp, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return cmp;
}

/* ---------------------------------------------------------------- W3: private heaps */

/* HeapCreate: a heap of our own is a list of its blocks (so that HeapDestroy can free them all) over libc's malloc; its blocks have a 32-byte header
 * (size, the list links) where the process heap's have 16. A heap is told apart from the process heap by its handle, so the header size is known.
 * (PrivHeap and HeapBlk are declared above HeapAlloc.) */
#define HEAP_MAGIC 0x48454150u
static PrivHeap *priv_heap(HANDLE h) {
    PrivHeap *p = h;
    return p && h != HEAP_HANDLE && p->magic == HEAP_MAGIC ? p : NULL;
}
static WINAPI HANDLE HeapCreate(DWORD options, size_t initial, size_t max) {
    PrivHeap *p = calloc(1, sizeof *p);
    if (!p) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    p->magic = HEAP_MAGIC;
    return p;
}
static WINAPI BOOL HeapDestroy(HANDLE h) {
    PrivHeap *p = priv_heap(h);
    if (!p) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    lock();
    for (HeapBlk *b = p->first, *n; b; b = n) { n = b->next; free(b); }
    unlock();
    p->magic = 0;
    free(p);
    return TRUE;
}
static void *priv_alloc(PrivHeap *p, DWORD flags, size_t n) {
    HeapBlk *b = (flags & HEAP_ZERO_MEMORY) ? calloc(1, n + sizeof *b) : malloc(n + sizeof *b);
    if (!b) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    b->size = n;
    lock();
    b->prev = NULL; b->next = p->first;
    if (p->first) p->first->prev = b;
    p->first = b;
    unlock();
    return b + 1;
}
static void priv_unlink(PrivHeap *p, HeapBlk *b) {
    if (b->prev) b->prev->next = b->next; else p->first = b->next;
    if (b->next) b->next->prev = b->prev;
}
static void priv_relink(PrivHeap *p, HeapBlk *old, HeapBlk *b) {
    (void)old;
    b->prev = NULL; b->next = p->first;
    if (p->first) p->first->prev = b;
    p->first = b;
}
static size_t priv_size(const void *mem) { return ((const HeapBlk *)mem - 1)->size; }
_Static_assert(sizeof(HeapBlk) == 32, "a private heap's block header is 32 bytes");

/* ---------------------------------------------------------------- W3: wide-name file calls, directory search, paths */

#define ERROR_NO_MORE_FILES 18
#define ERROR_INSUFFICIENT_BUFFER 122
#define MAX_PATH 260

/* UTF-16 -> a new UTF-8 string (malloc), and UTF-8 -> UTF-16 into a buffer of size units (the count without the NUL, or 0 if it does not fit) */
static char *utf8_of(const WCHAR *w) {
    if (!w) return NULL;
    int n = WideCharToMultiByte(65001, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = n > 0 ? malloc((size_t)n) : NULL;
    if (s) WideCharToMultiByte(65001, 0, w, -1, s, n, NULL, NULL);
    return s;
}
static int wide_into(const char *s, WCHAR *w, int size) {
    int n = MultiByteToWideChar(65001, 0, s, -1, NULL, 0);
    if (n > size) return 0;
    MultiByteToWideChar(65001, 0, s, -1, w, size);
    return n - 1;
}

static WINAPI HANDLE CreateFileW(const WCHAR *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD attrs, HANDLE tmpl) {
    char *s = utf8_of(name);
    if (!s) { g_last_error = ERROR_INVALID_PARAMETER; return INVALID_HANDLE_VALUE; }
    HANDLE h = CreateFileA(s, access, share, sa, disp, attrs, tmpl);
    free(s);
    return h;
}
#define WIDE_BOOL(fn, afn) static WINAPI BOOL fn(const WCHAR *name) { char *s = utf8_of(name); if (!s) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; } \
                                                                          BOOL r = afn(s); free(s); return r; }
WIDE_BOOL(DeleteFileW, DeleteFileA)
WIDE_BOOL(RemoveDirectoryW, RemoveDirectoryA)
static WINAPI BOOL CreateDirectoryW(const WCHAR *name, void *sa) {
    char *s = utf8_of(name);
    if (!s) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    BOOL r = CreateDirectoryA(s, sa);
    free(s);
    return r;
}
static WINAPI DWORD GetFileAttributesW(const WCHAR *name) {
    char *s = utf8_of(name);
    if (!s) { g_last_error = ERROR_INVALID_PARAMETER; return INVALID_FILE_ATTRIBUTES; }
    DWORD r = GetFileAttributesA(s);
    free(s);
    return r;
}
static WINAPI BOOL WriteConsoleW(HANDLE h, const WCHAR *buf, DWORD n, DWORD *written, void *reserved) {
    int fd = fd_of(h);
    if (fd < 0 || !isatty(fd)) { if (written) *written = 0; g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    int len = n ? WideCharToMultiByte(65001, 0, buf, (int)n, NULL, 0, NULL, NULL) : 0;
    char *s = malloc((size_t)len + 1);
    if (!s) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return FALSE; }
    if (len) WideCharToMultiByte(65001, 0, buf, (int)n, s, len, NULL, NULL);
    BOOL r = WriteFile(h, s, (DWORD)len, NULL, NULL);
    free(s);
    if (written) *written = r ? n : 0;          /* counted in characters, as the caller gave them */
    return r;
}

/* GetFullPathNameA: an absolute path stays as it is, a relative one is put after the current directory. "." and ".." are not folded (a known gap). */
static WINAPI DWORD GetFullPathNameA(const char *name, DWORD size, char *buf, char **filepart) {
    if (!name || !*name) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    char tmp[4096];
    if (name[0] == '/' || name[0] == '\\') snprintf(tmp, sizeof tmp, "%s", name);
    else {
        if (!getcwd(tmp, sizeof tmp - 1)) { g_last_error = from_errno(errno); return 0; }
        size_t l = strlen(tmp);
        snprintf(tmp + l, sizeof tmp - l, "%s%s", l && tmp[l - 1] == '/' ? "" : "/", name);
    }
    size_t n = strlen(tmp);
    if (!buf || n + 1 > size) return (DWORD)(n + 1);
    memcpy(buf, tmp, n + 1);
    if (filepart) {
        char *s = strrchr(buf, '/');
        *filepart = s && s[1] ? s + 1 : NULL;
    }
    return (DWORD)n;
}
static WINAPI DWORD GetFullPathNameW(const WCHAR *name, DWORD size, WCHAR *buf, WCHAR **filepart) {
    char *s = utf8_of(name), out[4096];
    if (!s) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    DWORD n = GetFullPathNameA(s, sizeof out, out, NULL);
    free(s);
    if (!n) return 0;
    int need = MultiByteToWideChar(65001, 0, out, -1, NULL, 0);
    if (!buf || (DWORD)need > size) return (DWORD)need;
    wide_into(out, buf, (int)size);
    if (filepart) {
        WCHAR *last = NULL;
        for (WCHAR *p = buf; *p; p++) if (*p == '/') last = p;
        *filepart = last && last[1] ? last + 1 : NULL;
    }
    return (DWORD)need - 1;
}
/* GetTempPath: $TMP, $TEMP, or /tmp, always with the separator at the end */
static WINAPI DWORD GetTempPathA(DWORD size, char *buf) {
    const char *t = getenv("TMP");
    if (!t || !*t) t = getenv("TEMP");
    if (!t || !*t) t = "/tmp";
    char tmp[4096];
    size_t l = strlen(t);
    snprintf(tmp, sizeof tmp, "%s%s", t, l && t[l - 1] == '/' ? "" : "/");
    size_t n = strlen(tmp);
    if (!buf || n + 1 > size) return (DWORD)(n + 1);
    memcpy(buf, tmp, n + 1);
    return (DWORD)n;
}
static WINAPI DWORD GetTempPathW(DWORD size, WCHAR *buf) {
    char tmp[4096];
    if (!GetTempPathA(sizeof tmp, tmp)) return 0;
    int need = MultiByteToWideChar(65001, 0, tmp, -1, NULL, 0);
    if (!buf || (DWORD)need > size) return (DWORD)need;
    return (DWORD)wide_into(tmp, buf, (int)size);
}
static WINAPI DWORD GetCurrentDirectoryW(DWORD size, WCHAR *buf) {
    char tmp[4096];
    if (!getcwd(tmp, sizeof tmp)) { g_last_error = from_errno(errno); return 0; }
    int need = MultiByteToWideChar(65001, 0, tmp, -1, NULL, 0);
    if (!buf || (DWORD)need > size) return (DWORD)need;
    return (DWORD)wide_into(tmp, buf, (int)size);
}

/* FindFirstFile / FindNextFile / FindClose: the pattern's directory part is opened with opendir, and the last component is matched against each name
 * with * and ? (ASCII letters without case, as on NTFS). "." and ".." come as readdir gives them. The handle is an object of its own kind in the one
 * handle table (FindClose, not CloseHandle, ends it; CloseHandle refuses it as on Windows). WIN32_FIND_DATA (Microsoft Learn): attributes, three
 * FILETIMEs, the size high and low, two reserved DWORDs, cFileName[260] at 44, cAlternateFileName[14]. Only the write time is filled. */
typedef struct { DIR *dir; char *dirpath; char *pat; } FindState;
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int wild_match(const char *p, const char *s) {
    if (!*p) return !*s;
    if (*p == '*') { for (;; s++) { if (wild_match(p + 1, s)) return 1; if (!*s) return 0; } }
    if (!*s) return 0;
    if (*p != '?' && lower((unsigned char)*p) != lower((unsigned char)*s)) return 0;
    return wild_match(p + 1, s + 1);
}
/* the next matching entry into the A-shaped fields: 1, or 0 when there is none */
static int find_next(FindState *f, DWORD *attrs, uint64_t *mtime, uint64_t *fsize, char *name) {
    struct dirent *e;
    while ((e = readdir(f->dir))) {
        /* "*.*" matches every name, with or without a dot, as on Windows */
        if (!wild_match(f->pat, e->d_name) && strcmp(f->pat, "*.*")) continue;
        char full[4096];
        snprintf(full, sizeof full, "%s/%s", f->dirpath, e->d_name);
        struct stat st;
        if (stat(full, &st) < 0) memset(&st, 0, sizeof st);
        *attrs = (S_ISDIR(st.st_mode) ? 0x10 : 0x20) | (st.st_mode & 0200 ? 0 : 0x01);
        *mtime = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000ull;
        *fsize = (uint64_t)st.st_size;
        snprintf(name, 256, "%s", e->d_name);
        return 1;
    }
    return 0;
}
static void fill_find_a(uint8_t *fd, DWORD attrs, uint64_t mtime, uint64_t size, const char *name) {
    memset(fd, 0, 320);
    *(DWORD *)fd = attrs;
    memcpy(fd + 4, &mtime, 8); memcpy(fd + 12, &mtime, 8); memcpy(fd + 20, &mtime, 8);
    *(DWORD *)(fd + 28) = (DWORD)(size >> 32);
    *(DWORD *)(fd + 32) = (DWORD)size;
    snprintf((char *)fd + 44, MAX_PATH, "%s", name);
}
static void fill_find_w(uint8_t *fd, DWORD attrs, uint64_t mtime, uint64_t size, const char *name) {
    memset(fd, 0, 592);
    fill_find_a(fd, attrs, mtime, size, "");
    memset(fd + 44, 0, 548);
    wide_into(name, (WCHAR *)(fd + 44), MAX_PATH);
}
enum { OBJ_FIND = 16 };                         /* outside the waitable kinds; Obj.fd unused, the state hangs off a side table */
static FindState *g_find[NHANDLES];
static HANDLE find_first(const char *pattern, uint8_t *fd, int wide) {
    if (!pattern || !*pattern) { g_last_error = ERROR_PATH_NOT_FOUND; return INVALID_HANDLE_VALUE; }
    FindState *f = calloc(1, sizeof *f);
    char *copy = strdup(pattern);
    if (!f || !copy) { free(f); free(copy); g_last_error = ERROR_NOT_ENOUGH_MEMORY; return INVALID_HANDLE_VALUE; }
    for (char *p = copy; *p; p++) if (*p == '\\') *p = '/';
    char *slash = strrchr(copy, '/');
    if (slash) { *slash = 0; f->dirpath = strdup(slash == copy ? "/" : copy); f->pat = strdup(slash + 1); }
    else { f->dirpath = strdup("."); f->pat = strdup(copy); }
    free(copy);
    f->dir = opendir(f->dirpath);
    if (!f->dir) {
        g_last_error = errno == ENOENT || errno == ENOTDIR ? ERROR_PATH_NOT_FOUND : from_errno(errno);
        free(f->dirpath); free(f->pat); free(f);
        return INVALID_HANDLE_VALUE;
    }
    DWORD attrs; uint64_t mt, sz; char name[256];
    if (!find_next(f, &attrs, &mt, &sz, name)) {
        closedir(f->dir); free(f->dirpath); free(f->pat); free(f);
        g_last_error = ERROR_FILE_NOT_FOUND;
        return INVALID_HANDLE_VALUE;
    }
    Obj *o = calloc(1, sizeof *o);
    if (!o) { closedir(f->dir); free(f->dirpath); free(f->pat); free(f); g_last_error = ERROR_NOT_ENOUGH_MEMORY; return INVALID_HANDLE_VALUE; }
    o->kind = OBJ_FIND; o->refs = 1;
    lock();
    HANDLE h = new_handle_locked(o);
    if (h) g_find[slot_of(h)] = f;
    unlock();
    if (!h) { closedir(f->dir); free(f->dirpath); free(f->pat); free(f); free(o); g_last_error = ERROR_TOO_MANY_OPEN_FILES; return INVALID_HANDLE_VALUE; }
    if (wide) fill_find_w(fd, attrs, mt, sz, name); else fill_find_a(fd, attrs, mt, sz, name);
    g_last_error = ERROR_SUCCESS;
    return h;
}
static FindState *find_state(HANDLE h) {
    lock();
    Obj *o = obj_locked(h);
    FindState *f = o && o->kind == OBJ_FIND ? g_find[slot_of(h)] : NULL;
    unlock();
    return f;
}
static BOOL find_again(HANDLE h, uint8_t *fd, int wide) {
    FindState *f = find_state(h);
    if (!f) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    DWORD attrs; uint64_t mt, sz; char name[256];
    if (!find_next(f, &attrs, &mt, &sz, name)) { g_last_error = ERROR_NO_MORE_FILES; return FALSE; }
    if (wide) fill_find_w(fd, attrs, mt, sz, name); else fill_find_a(fd, attrs, mt, sz, name);
    return TRUE;
}
static WINAPI HANDLE FindFirstFileA(const char *pattern, void *fd) { return find_first(pattern, fd, 0); }
static WINAPI HANDLE FindFirstFileW(const WCHAR *pattern, void *fd) {
    char *s = utf8_of(pattern);
    HANDLE h = find_first(s, fd, 1);
    free(s);
    return h;
}
static WINAPI BOOL FindNextFileA(HANDLE h, void *fd) { return find_again(h, fd, 0); }
static WINAPI BOOL FindNextFileW(HANDLE h, void *fd) { return find_again(h, fd, 1); }
static WINAPI BOOL FindClose(HANDLE h) {
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind != OBJ_FIND) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    int s = slot_of(h);
    FindState *f = g_find[s];
    g_find[s] = NULL;
    g_obj[s] = NULL;
    free(o);
    unlock();
    closedir(f->dir); free(f->dirpath); free(f->pat); free(f);
    return TRUE;
}

/* ---------------------------------------------------------------- W3: process start-up information, environment block, system queries, time */

/* STARTUPINFOA/W (104 bytes on x64): cb, then everything zero: no STARTF_ flags, so the standard handles come from GetStdHandle. */
static WINAPI void GetStartupInfoA(void *si) { memset(si, 0, 104); *(DWORD *)si = 104; }
static WINAPI void GetStartupInfoW(void *si) { memset(si, 0, 104); *(DWORD *)si = 104; }

/* GetEnvironmentStringsW: "NAME=value" strings one after another, each with its NUL, and one more NUL at the end; FreeEnvironmentStringsW frees it. */
static WINAPI WCHAR *GetEnvironmentStringsW(void) {
    size_t units = 1;
    for (char **e = environ; *e; e++) units += (size_t)MultiByteToWideChar(65001, 0, *e, -1, NULL, 0);
    WCHAR *b = malloc(units * sizeof(WCHAR) + 2), *p = b;
    if (!b) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    for (char **e = environ; *e; e++) p += MultiByteToWideChar(65001, 0, *e, -1, p, (int)(units - (size_t)(p - b)));
    *p++ = 0;
    if (p == b + 1) *p = 0;                     /* an empty environment is still two NULs */
    return b;
}
static WINAPI BOOL FreeEnvironmentStringsW(WCHAR *b) { free(b); return TRUE; }

/* GetSystemInfo: SYSTEM_INFO (48 bytes): AMD64 (9), 4 KiB pages, the address range a program may use, the processors the kernel runs (one), the 64 KiB
 * allocation granularity, processor type 8664. */
static WINAPI void GetSystemInfo(uint8_t *si) {
    memset(si, 0, 48);
    *(uint16_t *)si = 9;
    *(DWORD *)(si + 4) = 4096;
    PUT64(si, 8, 0x10000);
    PUT64(si, 16, 0x7FFFFFFEFFFFull);
    PUT64(si, 24, 1);
    *(DWORD *)(si + 32) = 1;
    *(DWORD *)(si + 36) = 8664;
    *(DWORD *)(si + 40) = 65536;
    *(uint16_t *)(si + 44) = 6;
}
static WINAPI void GetNativeSystemInfo(uint8_t *si) { GetSystemInfo(si); }

/* GlobalMemoryStatusEx: MEMORYSTATUSEX (64 bytes, dwLength must say so) from the kernel's own counts (gap_sysinfo); no page file, so its numbers are
 * the physical ones; the virtual range is the 128 TiB lower half. */
static WINAPI BOOL GlobalMemoryStatusEx(uint8_t *ms) {
    if (!ms || *(DWORD *)ms != 64) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    struct gsysinfo si;
    memset(&si, 0, sizeof si);
    gap_sysinfo(&si);
    uint64_t total = si.total_ram, avail = si.free_ram <= total ? si.free_ram : total;
    *(DWORD *)(ms + 4) = total ? (DWORD)((total - avail) * 100 / total) : 0;
    PUT64(ms, 8, total); PUT64(ms, 16, avail); PUT64(ms, 24, total); PUT64(ms, 32, avail);
    PUT64(ms, 40, 0x7FFFFFFE0000ull); PUT64(ms, 48, 0x7FFFFFFE0000ull); PUT64(ms, 56, 0);
    return TRUE;
}

/* SYSTEMTIME: eight WORDs (year, month, day of the week with Sunday 0, day, hour, minute, second, milliseconds). */
static void system_time(uint16_t *st, int local) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    time_t t = ts.tv_sec;
    struct tm tm;
    if (local) localtime_r(&t, &tm); else gmtime_r(&t, &tm);
    st[0] = (uint16_t)(tm.tm_year + 1900); st[1] = (uint16_t)(tm.tm_mon + 1); st[2] = (uint16_t)tm.tm_wday; st[3] = (uint16_t)tm.tm_mday;
    st[4] = (uint16_t)tm.tm_hour; st[5] = (uint16_t)tm.tm_min; st[6] = (uint16_t)tm.tm_sec; st[7] = (uint16_t)(ts.tv_nsec / 1000000);
}
static WINAPI void GetSystemTime(uint16_t *st) { system_time(st, 0); }
static WINAPI void GetLocalTime(uint16_t *st) { system_time(st, 1); }

#define E(f) { #f, (void *)f }
static const Win32Export kernel32[] = {
    E(ExitProcess), E(GetStdHandle), E(WriteFile), E(WriteConsoleA), E(ReadFile), E(GetLastError), E(SetLastError),
    E(GetCommandLineA), E(GetCommandLineW),
    E(GetProcessHeap), E(HeapAlloc), E(HeapFree), E(HeapReAlloc), E(HeapSize), E(VirtualAlloc), E(VirtualFree),
    E(GetEnvironmentVariableA), E(lstrlenA), E(GetTickCount), E(GetTickCount64), E(QueryPerformanceCounter), E(QueryPerformanceFrequency),
    E(GetCurrentProcessId), E(Sleep), E(GetFileType), E(GetConsoleMode), E(SetConsoleMode),
    E(CreateFileA), E(CloseHandle), E(GetFileSize),
    E(TlsAlloc), E(TlsFree), E(TlsGetValue), E(TlsSetValue), E(GetCurrentThreadId), E(GetCurrentProcess), E(GetCurrentThread), E(IsDebuggerPresent),
    E(InitializeCriticalSection), E(InitializeCriticalSectionAndSpinCount), E(EnterCriticalSection), E(TryEnterCriticalSection), E(LeaveCriticalSection),
    E(DeleteCriticalSection), E(GetSystemTimeAsFileTime), E(SetConsoleCtrlHandler), E(GetConsoleOutputCP), E(GetConsoleCP),
    E(SetConsoleOutputCP), E(FlushFileBuffers),
    E(SetFilePointer), E(SetFilePointerEx), E(GetFileAttributesA), E(DeleteFileA), E(CreateDirectoryA), E(RemoveDirectoryA), E(GetCurrentDirectoryA),
    E(MultiByteToWideChar), E(WideCharToMultiByte),
    /* W3 */
    E(InitializeCriticalSectionEx), E(CreateThread), E(ExitThread), E(ResumeThread), E(GetExitCodeThread), E(GetThreadId), E(TerminateThread),
    E(SwitchToThread), E(DuplicateHandle), E(CreateEventA), E(CreateEventW), E(CreateMutexA), E(CreateMutexW), E(CreateSemaphoreA), E(CreateSemaphoreW),
    E(SetEvent), E(ResetEvent), E(ReleaseMutex), E(ReleaseSemaphore), E(WaitForSingleObject), E(WaitForSingleObjectEx), E(WaitForMultipleObjects),
    E(WaitForMultipleObjectsEx), E(InitializeSRWLock), E(AcquireSRWLockExclusive), E(AcquireSRWLockShared), E(ReleaseSRWLockExclusive),
    E(ReleaseSRWLockShared), E(TryAcquireSRWLockExclusive), E(TryAcquireSRWLockShared), E(InitializeConditionVariable), E(WakeConditionVariable),
    E(WakeAllConditionVariable), E(SleepConditionVariableCS), E(SleepConditionVariableSRW), E(InitOnceInitialize), E(InitOnceExecuteOnce),
    E(InterlockedIncrement), E(InterlockedDecrement), E(InterlockedExchange), E(InterlockedExchangeAdd), E(InterlockedCompareExchange),
    E(HeapCreate), E(HeapDestroy), E(CreateFileW), E(DeleteFileW), E(RemoveDirectoryW), E(CreateDirectoryW), E(GetFileAttributesW), E(WriteConsoleW),
    E(GetFullPathNameA), E(GetFullPathNameW), E(GetTempPathA), E(GetTempPathW), E(GetCurrentDirectoryW), E(FindFirstFileA), E(FindFirstFileW),
    E(FindNextFileA), E(FindNextFileW), E(FindClose), E(GetStartupInfoA), E(GetStartupInfoW), E(GetEnvironmentStringsW), E(FreeEnvironmentStringsW),
    E(GetSystemInfo), E(GetNativeSystemInfo), E(GlobalMemoryStatusEx), E(GetSystemTime), E(GetLocalTime),
    { NULL, NULL },
};

const Win32Dll win32_dlls[] = {
    { "kernel32.dll", kernel32, seh_kernel32, modules_kernel32 },     /* W4: exception handling (seh.c), modules and DLLs (modules.c) */
    { "ntdll.dll", seh_ntdll, NULL, NULL },     /* W4: the exception-handling calls, __C_specific_handler */
    { NULL, NULL, NULL, NULL },
};

void *win32_builtin(const Win32Dll *dll, const char *name) {
    const Win32Export *lists[3] = { dll->exports, dll->more, dll->more2 };
    for (int i = 0; i < 3; i++)
        for (const Win32Export *e = lists[i]; e && e->name; e++) if (!strcmp(e->name, name)) return e->fn;
    return NULL;
}
