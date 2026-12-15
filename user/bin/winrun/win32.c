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
#include <utime.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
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
typedef struct TebExtra {
    struct Obj *self; uint8_t *next; int detached; void *seh_top;      /* W4: detached (modules.c), seh_top (seh.c) */
    uint64_t alt[2];                            /* windows-console: the alternate signal stack (seh.c) */
    int crt_errno; uint32_t crt_doserrno;       /* windows-proc: msvcrt's errno and _doserrno of this thread (msvcrt.c) */
    uint64_t cxx[8];                            /* windows-cxx: the C++ runtime's per-thread state (cxx.c: the catch blocks that run, the terminate handler) */
} TebExtra;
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
enum { OBJ_FILE = 1, OBJ_THREAD, OBJ_EVENT, OBJ_MUTEX, OBJ_SEMAPHORE, OBJ_DUMMY, OBJ_MAPPING, OBJ_PROCESS };   /* windows-console: a token, a file mapping; windows-proc: a child */
typedef struct Obj {
    int kind, refs;
    int fd;                                     /* OBJ_FILE; OBJ_MAPPING: its own descriptor of the file (-1: memory only) */
    char *path;                                 /* OBJ_FILE: the native path it was opened by (GetFinalPathNameByHandle), or NULL */
    int delete_on_close;                        /* OBJ_FILE: FILE_FLAG_DELETE_ON_CLOSE or a delete disposition: the name goes with the last handle */
    uint64_t map_size; DWORD map_prot;          /* OBJ_MAPPING */
    int pid, exit_fd, resume_fd, terminated;    /* OBJ_PROCESS (windows-proc): the child, its exit-code pipe, the pipe that starts a suspended one */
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
uint64_t *win32_alt_stack(void) { return EXTRA(cur_teb())->alt; }
uint32_t *win32_last_error(void) { return (uint32_t *)(cur_teb() + TEB_LAST_ERROR); }
int *win32_crt_errno(void) { return &EXTRA(cur_teb())->crt_errno; }
uint32_t *win32_crt_doserrno(void) { return &EXTRA(cur_teb())->crt_doserrno; }
void *win32_cxx_thread(void) { return EXTRA(cur_teb())->cxx; }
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
/* windows-proc: HANDLE_FLAG_INHERIT, per handle (two handles of one object may differ) */
static unsigned char g_inherit[NHANDLES];
/* a new handle for o (g_lock held); INVALID_HANDLE_VALUE when the table is full */
static HANDLE new_handle_locked(Obj *o) {
    for (int i = 3; i < NHANDLES; i++) if (!g_obj[i]) { g_obj[i] = o; g_inherit[i] = 0; return handle_of(i); }
    return NULL;
}
/* SECURITY_ATTRIBUTES' bInheritHandle (x64: nLength, the descriptor pointer, then the BOOL at +16) */
static int sa_inherit(const void *sa) { return sa && *(const uint32_t *)((const char *)sa + 16) != 0; }
static void put_obj_locked(Obj *o) {
    if (--o->refs > 0 || (o >= g_std && o < g_std + 3)) return;
    if ((o->kind == OBJ_FILE || o->kind == OBJ_MAPPING) && o->fd >= 0) close(o->fd);
    if (o->kind == OBJ_FILE && o->delete_on_close && o->path) unlink(o->path);
    if (o->kind == OBJ_PROCESS) { if (o->exit_fd >= 0) close(o->exit_fd); if (o->resume_fd >= 0) close(o->resume_fd); }
    free(o->path);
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
    case ENOTUNIQ: return ERROR_FILE_NOT_FOUND;     /* phase 2: two names that differ only in case and no exact one (the kernel never guesses) */
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: case EISDIR: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_FILE_EXISTS;
    case EMFILE: case ENFILE: return ERROR_TOO_MANY_OPEN_FILES;
    case ENOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case EBADF: return ERROR_INVALID_HANDLE;
    case EPIPE: return 232;                     /* ERROR_NO_DATA: the pipe is being closed (windows-proc) */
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
    PUT64(g_teb, TEB_DEALLOCATION_STACK, stack_lo - WINRUN_STACK_GUARD - 4096);     /* winrun_stack_alloc's guard and last page */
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

/* windows-console: a Windows thread's stack. Below the size bytes the thread may use lie WINRUN_STACK_GUARD bytes of guard and one more page, both without
 * access: the first touch of the guard is STATUS_STACK_OVERFLOW (seh.c makes the guard usable, as Windows consumes its guard page, so that the exception
 * can be dispatched on what is left), a touch of the last page ends the process. The pages arrive on first touch. Returns the usable bottom. */
uint8_t *winrun_stack_alloc(size_t size) {
    size_t below = WINRUN_STACK_GUARD + 4096;
    uint8_t *m = mmap(NULL, size + below, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return NULL;
    mprotect(m, below, PROT_NONE);
    return m + below;
}
void *win32_new_dummy(void) {
    Obj *o = calloc(1, sizeof *o);
    if (!o) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    o->kind = OBJ_DUMMY; o->refs = 1; o->fd = -1;
    lock();
    HANDLE h = new_handle_locked(o);
    unlock();
    if (!h) { free(o); g_last_error = ERROR_TOO_MANY_OPEN_FILES; }
    return h;
}

/* ---------------------------------------------------------------- W0: process, standard handles, errors */

/* windows-proc: the end of the process with a Windows exit code. A native parent sees its low 8 bits; a Windows parent (CreateProcess, proc.c) gave this
 * process a pipe (winrun --exit-fd) and reads all 32 of them from it, as GetExitCodeProcess returns them. */
static int g_exit_fd = -1;
void winrun_set_exit_fd(int fd) { g_exit_fd = fd; }
void winrun_exit(uint32_t code) {
    fflush(NULL);
    if (g_exit_fd >= 0) { long r = write(g_exit_fd, &code, 4); (void)r; }
    _exit((int)code);
}

static WINAPI void ExitProcess(DWORD code) {
    winrun_process_detach();                    /* W4: TLS callbacks and DllMain with DLL_PROCESS_DETACH, in the calling thread */
    winrun_exit(code);
}

/* windows-console: SetStdHandle may replace the three (a C runtime's freopen of stdout does) */
static HANDLE g_stdh[3] = { (HANDLE)4, (HANDLE)8, (HANDLE)12 };
static WINAPI HANDLE GetStdHandle(DWORD which) {
    if (which >= STD_ERROR_HANDLE && which <= STD_INPUT_HANDLE) return g_stdh[STD_INPUT_HANDLE - which];
    g_last_error = ERROR_INVALID_HANDLE;
    return INVALID_HANDLE_VALUE;
}
static WINAPI BOOL SetStdHandle(DWORD which, HANDLE h) {
    if (which < STD_ERROR_HANDLE || which > STD_INPUT_HANDLE) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    g_stdh[STD_INPUT_HANDLE - which] = h;
    return TRUE;
}

static BOOL io_at(int fd, void *buf, DWORD n, DWORD *done, uint8_t *ov, int writing);
static WINAPI BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped) {
    int fd = fd_of(h);
    if (written) *written = 0;
    if (fd < 0) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (overlapped) return io_at(fd, (void *)buf, n, written, overlapped, 1);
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

/* windows-console: an OVERLAPPED structure on a handle opened without FILE_FLAG_OVERLAPPED (all of winrun's) is a synchronous read or write at the offset it
 * holds (Offset at +16, OffsetHigh at +20); afterwards the file position is past the bytes moved, and Internal/InternalHigh hold the status and the count.
 * The LLVM tools read their input files this way. Reading past the end is ERROR_HANDLE_EOF (38) then, as Microsoft documents. */
static BOOL io_at(int fd, void *buf, DWORD n, DWORD *done, uint8_t *ov, int writing) {
    uint64_t off = (uint64_t)*(DWORD *)(ov + 16) | (uint64_t)*(DWORD *)(ov + 20) << 32;
    if (lseek(fd, (long)off, SEEK_SET) < 0) { g_last_error = from_errno(errno); return FALSE; }
    long r;
    do r = writing ? write(fd, buf, n) : read(fd, buf, n); while (r < 0 && errno == EINTR);
    if (r < 0) { g_last_error = from_errno(errno); return FALSE; }
    if (done) *done = (DWORD)r;
    PUT64(ov, 0, 0);
    PUT64(ov, 8, r);
    if (!writing && r == 0 && n) { PUT64(ov, 0, 0xC0000011u); g_last_error = 38; return FALSE; }      /* STATUS_END_OF_FILE, ERROR_HANDLE_EOF */
    return TRUE;
}

static WINAPI BOOL ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *overlapped) {
    int fd = fd_of(h);
    if (got) *got = 0;
    if (fd < 0) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (overlapped) return io_at(fd, buf, n, got, overlapped, 0);
    long r;
    do r = read(fd, buf, n); while (r < 0 && errno == EINTR);
    if (r < 0) { g_last_error = from_errno(errno); return FALSE; }
    if (got) *got = (DWORD)r;                  /* 0 at the end of the file, and TRUE: that is how a synchronous ReadFile reports end of file */
    if (r == 0 && n) {                          /* windows-proc: but a pipe whose writer is gone is FALSE and ERROR_BROKEN_PIPE */
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)) { g_last_error = 109; return FALSE; }
    }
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
#define NREGIONS 4096
static struct { uint64_t base, size; } g_region[NREGIONS];

/* windows-console: a new region starts at a multiple of the allocation granularity, 64 KiB, as GetSystemInfo says and Windows does. Programs rely on it:
 * the allocator built into the LLVM tools (rpmalloc) finds the 64 KiB span of a block by clearing the low 16 bits of its address. The native mmap
 * aligns to pages only: map 60 KiB more and give back what lies before and after the aligned part. */
static void *map_aligned(size_t size, int prot) {
    size_t slack = 0x10000 - 0x1000;
    uint8_t *m = mmap(NULL, size + slack, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return MAP_FAILED;
    uint8_t *a = (uint8_t *)(((uint64_t)m + 0xFFFF) & ~0xFFFFull);
    if (a > m) munmap(m, (size_t)(a - m));
    if (m + size + slack > a + size) munmap(a + size, (size_t)(m + size + slack - (a + size)));
    return a;
}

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
    void *p = map_aligned(size, prot);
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

/* phase 2: Windows compares variable names without case (TEMP, temp, Temp): the exact name first, then the first one that differs only in case */
static const char *env_lookup(const char *name) {
    const char *v = getenv(name);
    if (v || strchr(name, '=')) return v;
    size_t n = strlen(name);
    for (char **e = environ; *e; e++)
        if (!strncasecmp(*e, name, n) && (*e)[n] == '=') return *e + n + 1;
    return NULL;
}

static WINAPI DWORD GetEnvironmentVariableA(const char *name, char *buf, DWORD size) {
    const char *v = name && *name ? env_lookup(name) : NULL;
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
/* windows-proc: SleepEx without alertable waits (no APCs are queued here): Sleep, and 0 */
static WINAPI DWORD SleepEx(DWORD ms, BOOL alertable) { Sleep(ms); return 0; }

static WINAPI DWORD GetFileType(HANDLE h) {
    int fd = fd_of(h);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) { g_last_error = ERROR_INVALID_HANDLE; return FILE_TYPE_UNKNOWN; }
    g_last_error = ERROR_SUCCESS;                           /* FILE_TYPE_UNKNOWN with NO_ERROR means "known handle, unknown type" */
    if (isatty(fd) || S_ISCHR(st.st_mode)) return FILE_TYPE_CHAR;      /* a terminal, NUL (/dev/null) and the other character devices */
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

/* phase 2: a Windows path (C:\..., \..., relative, with / or \) to the native one; 0, or the Windows error with g_last_error set. A device name gives *dev. */
static int to_native(const char *win, char *out, size_t n, int *dev) {
    int d = WDEV_NONE;
    uint32_t e = win ? win_to_native(win, out, n, &d) : ERROR_INVALID_PARAMETER;
    if (e) { g_last_error = e; return -1; }
    if (dev) *dev = d;
    else if (d) { g_last_error = ERROR_FILE_NOT_FOUND; return -1; }       /* a call that takes no device */
    return 0;
}
/* the Windows error of a failed native call on path: ENOENT says whether the directory or only the last name is missing */
static DWORD path_error(int e, const char *native) { return e == ENOENT ? win_enoent(native) : from_errno(e); }

/* windows-proc: the open(2) flags of a CreateFile access mask, from the generic rights and the specific ones of "File Security and Access Rights"
 * (FILE_READ_DATA 1, FILE_WRITE_DATA 2, FILE_APPEND_DATA 4; GENERIC_ALL and FILE_ALL_ACCESS are both). A handle that may append but not write
 * (FILE_APPEND_DATA without FILE_WRITE_DATA: Git for Windows opens its reflogs so) writes only at the end. */
static int open_flags_of(DWORD access) {
    int all = (access & 0x10000000u) || (access & 0x1F01FFu) == 0x1F01FFu;
    int rd = all || (access & (GENERIC_READ | 1u));
    int wr = all || (access & (GENERIC_WRITE | 2u));
    int ap = !wr && (access & 4u);
    int fl = rd && (wr || ap) ? O_RDWR : (wr || ap) ? O_WRONLY : O_RDONLY;
    return ap ? fl | O_APPEND : fl;
}
/* the reserved device names (phase 2): NUL is /dev/null, CON, CONIN$ and CONOUT$ the terminal (CON is CONIN$ when it is opened only for reading), as on Windows
 * whatever standard input and output are; PRN, AUX, COMn and LPTn are not there (ERROR_FILE_NOT_FOUND, as on a Windows 11 PC without such ports) */
static int open_device(int dev, DWORD access) {
    int fl = open_flags_of(access);
    if (dev == WDEV_CON) dev = (access & GENERIC_WRITE) ? WDEV_CONOUT : WDEV_CONIN;
    int fd = -1;
    if (dev == WDEV_NUL) fd = open("/dev/null", fl);
    else if (dev == WDEV_CONIN || dev == WDEV_CONOUT) {
        fd = open("/dev/tty", fl);
        if (fd < 0) fd = dup(dev == WDEV_CONIN ? 0 : 1);                /* no terminal of its own: the standard handles */
    } else errno = ENOENT;
    return fd;
}

static WINAPI HANDLE CreateFileA(const char *wname, DWORD access, DWORD share, void *sa, DWORD disp, DWORD attrs, HANDLE tmpl) {
    if (!wname || disp < CREATE_NEW || disp > TRUNCATE_EXISTING) { g_last_error = ERROR_INVALID_PARAMETER; return INVALID_HANDLE_VALUE; }
    char name[1024];
    int dev;
    if (to_native(wname, name, sizeof name, &dev)) return INVALID_HANDLE_VALUE;
    if (dev) {
        int fd = open_device(dev, access);
        if (fd < 0) { g_last_error = ERROR_FILE_NOT_FOUND; return INVALID_HANDLE_VALUE; }
        Obj *o = calloc(1, sizeof *o);
        if (!o) { close(fd); g_last_error = ERROR_NOT_ENOUGH_MEMORY; return INVALID_HANDLE_VALUE; }
        o->kind = OBJ_FILE; o->refs = 1; o->fd = fd;
        lock();
        HANDLE h = new_handle_locked(o);
        unlock();
        if (!h) { close(fd); free(o); g_last_error = ERROR_TOO_MANY_OPEN_FILES; return INVALID_HANDLE_VALUE; }
        g_last_error = ERROR_SUCCESS;
        return h;
    }
    int fl = open_flags_of(access);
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
    if (fd < 0) { int e = errno; free(o); g_last_error = path_error(e, name); return INVALID_HANDLE_VALUE; }
    o->kind = OBJ_FILE; o->refs = 1; o->fd = fd;
    o->path = strdup(name);
    o->delete_on_close = (attrs & 0x04000000u) != 0;      /* FILE_FLAG_DELETE_ON_CLOSE */
    lock();
    HANDLE h = new_handle_locked(o);
    if (h) g_inherit[slot_of(h)] = (unsigned char)sa_inherit(sa);
    unlock();
    if (!h) { close(fd); free(o->path); free(o); g_last_error = ERROR_TOO_MANY_OPEN_FILES; return INVALID_HANDLE_VALUE; }
    /* CREATE_ALWAYS and OPEN_ALWAYS succeed on an existing file and say so through the last error */
    g_last_error = (existed && (disp == CREATE_ALWAYS || disp == OPEN_ALWAYS)) ? ERROR_ALREADY_EXISTS : ERROR_SUCCESS;
    return h;
}

/* CloseHandle works on every kind of object: the handle's slot is freed and the object goes when its last reference does (a running thread holds one
 * on its own object). The standard handles' descriptors stay open: the native process still owns them. */
static WINAPI BOOL CloseHandle(HANDLE h) {
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind > OBJ_PROCESS) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }       /* a search handle needs FindClose */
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

/* the attributes of a native file: FILE_ATTRIBUTE_DIRECTORY, or FILE_ATTRIBUTE_ARCHIVE (what Windows reports for an ordinary new file), READONLY without a
 * write bit, and (phase 2) HIDDEN for a name that begins with a dot */
static DWORD attributes_of(const struct stat *st, const char *native) {
    const char *base = strrchr(native, '/');
    base = base ? base + 1 : native;
    int hidden = base[0] == '.' && strcmp(base, ".") && strcmp(base, "..");
    return (S_ISDIR(st->st_mode) ? 0x10 : 0x20) | (st->st_mode & 0200 ? 0 : 0x01) | (hidden ? 0x02 : 0);
}
static WINAPI DWORD GetFileAttributesA(const char *wname) {
    char name[1024];
    int dev;
    struct stat st;
    if (to_native(wname, name, sizeof name, &dev)) return INVALID_FILE_ATTRIBUTES;
    if (dev) {                                              /* NUL and the console are there (FILE_ATTRIBUTE_ARCHIVE, as Windows 11 says), the ports are not */
        if (dev == WDEV_OTHER) { g_last_error = ERROR_FILE_NOT_FOUND; return INVALID_FILE_ATTRIBUTES; }
        return 0x20;
    }
    if (stat(name, &st) < 0) { g_last_error = path_error(errno, name); return INVALID_FILE_ATTRIBUTES; }
    return attributes_of(&st, name);
}
static WINAPI BOOL DeleteFileA(const char *wname) {
    char name[1024];
    if (to_native(wname, name, sizeof name, NULL)) return FALSE;
    if (unlink(name) < 0) { g_last_error = path_error(errno, name); return FALSE; }
    return TRUE;
}
static WINAPI BOOL CreateDirectoryA(const char *wname, void *sa) {
    char name[1024];
    if (to_native(wname, name, sizeof name, NULL)) return FALSE;
    if (mkdir(name, 0755) < 0) { g_last_error = errno == EEXIST ? ERROR_ALREADY_EXISTS : path_error(errno, name); return FALSE; }
    return TRUE;
}
static WINAPI BOOL RemoveDirectoryA(const char *wname) {
    char name[1024];
    if (to_native(wname, name, sizeof name, NULL)) return FALSE;
    if (rmdir(name) < 0) { g_last_error = path_error(errno, name); return FALSE; }
    return TRUE;
}
/* phase 2: the current directory as a Windows path (C:\Users\reimu for /HumanVillage/reimu) */
static WINAPI DWORD GetCurrentDirectoryA(DWORD size, char *buf) {
    char tmp[4096], w[4096];
    if (!getcwd(tmp, sizeof tmp)) { g_last_error = from_errno(errno); return 0; }
    native_to_win(tmp, w, sizeof w);
    size_t n = strlen(w);
    if (!buf || n + 1 > size) return (DWORD)(n + 1);       /* too small: the size needed with the NUL */
    memcpy(buf, w, n + 1);
    return (DWORD)n;
}
static WINAPI BOOL SetCurrentDirectoryA(const char *wname) {
    char name[1024];
    if (to_native(wname, name, sizeof name, NULL)) return FALSE;
    if (chdir(name) < 0) { g_last_error = errno == ENOTDIR ? 267 /* ERROR_DIRECTORY */ : path_error(errno, name); return FALSE; }
    return TRUE;
}
/* MoveFile and MoveFileEx (phase 2): rename(2) with Windows' rules: an existing target is ERROR_ALREADY_EXISTS unless MOVEFILE_REPLACE_EXISTING (1), and never a
 * directory; another volume is ERROR_NOT_SAME_DEVICE (MOVEFILE_COPY_ALLOWED is not done). A move whose target is the same file in another case (b.txt to B.TXT)
 * changes the case: the kernel's lookup for this process would find the existing name for the target, so the file goes through a temporary name in its
 * directory first. The other flags (MOVEFILE_WRITE_THROUGH ...) change nothing here; a NULL target (MOVEFILE_DELAY_UNTIL_REBOOT) is not done. */
#define MOVEFILE_REPLACE_EXISTING 1
static WINAPI BOOL MoveFileExA(const char *wfrom, const char *wto, DWORD flags) {
    char from[1024], to[1024];
    if (!wfrom || !wto) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    if (to_native(wfrom, from, sizeof from, NULL) || to_native(wto, to, sizeof to, NULL)) return FALSE;
    struct stat sf, st;
    if (lstat(from, &sf) < 0) { g_last_error = path_error(errno, from); return FALSE; }
    if (lstat(to, &st) == 0) {
        if (sf.st_ino == st.st_ino && sf.st_dev == st.st_dev) {       /* the same file: perhaps only the case of its name changes */
            const char *bf = strrchr(from, '/'), *bt = strrchr(to, '/');
            bf = bf ? bf + 1 : from;
            bt = bt ? bt + 1 : to;
            if (!strcmp(bf, bt)) return TRUE;
            char tmp[1100];
            snprintf(tmp, sizeof tmp, "%.*s.winrun-move-%d", (int)(bf - from), from, (int)getpid());
            if (rename(from, tmp) < 0) { g_last_error = from_errno(errno); return FALSE; }
            if (rename(tmp, to) < 0) { int e = errno; rename(tmp, from); g_last_error = from_errno(e); return FALSE; }
            return TRUE;
        }
        if (!(flags & MOVEFILE_REPLACE_EXISTING)) { g_last_error = ERROR_ALREADY_EXISTS; return FALSE; }
        if (S_ISDIR(st.st_mode)) { g_last_error = ERROR_ACCESS_DENIED; return FALSE; }
    }
    if (rename(from, to) < 0) { g_last_error = errno == EXDEV ? 17 /* ERROR_NOT_SAME_DEVICE */ : path_error(errno, to); return FALSE; }
    return TRUE;
}
static WINAPI BOOL MoveFileA(const char *from, const char *to) { return MoveFileExA(from, to, 0); }
static char *utf8_of(const WCHAR *w);
static WINAPI BOOL MoveFileExW(const WCHAR *from, const WCHAR *to, DWORD flags) {
    char *a = utf8_of(from), *b = utf8_of(to);
    BOOL r = a && b ? MoveFileExA(a, b, flags) : (g_last_error = ERROR_INVALID_PARAMETER, FALSE);
    free(a);
    free(b);
    return r;
}
static WINAPI BOOL MoveFileW(const WCHAR *from, const WCHAR *to) { return MoveFileExW(from, to, 0); }
/* windows-proc: CreateSymbolicLink answers as Windows 11 does for a user who lacks the privilege (no Developer Mode, as on the development PC):
 * ERROR_PRIVILEGE_NOT_HELD. Git's init tries one and then writes core.symlinks = false, as it does there. */
static WINAPI uint8_t CreateSymbolicLinkW(const WCHAR *link, const WCHAR *target, DWORD flags) { g_last_error = 1314; return 0; }
static WINAPI uint8_t CreateSymbolicLinkA(const char *link, const char *target, DWORD flags) { g_last_error = 1314; return 0; }
/* CreateHardLink is link(2), as NTFS has hard links: an existing new name is ERROR_ALREADY_EXISTS, another volume ERROR_NOT_SAME_DEVICE */
static WINAPI BOOL CreateHardLinkA(const char *wnew, const char *wold, void *sa) {
    char n[1024], o[1024];
    if (!wnew || !wold) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    if (to_native(wnew, n, sizeof n, NULL) || to_native(wold, o, sizeof o, NULL)) return FALSE;
    if (link(o, n) < 0) { g_last_error = errno == EEXIST ? ERROR_ALREADY_EXISTS : errno == EXDEV ? 17 : path_error(errno, o); return FALSE; }
    return TRUE;
}
static WINAPI BOOL CreateHardLinkW(const WCHAR *wnew, const WCHAR *wold, void *sa) {
    char *a = utf8_of(wnew), *b = utf8_of(wold);
    BOOL r = a && b ? CreateHardLinkA(a, b, sa) : (g_last_error = ERROR_INVALID_PARAMETER, FALSE);
    free(a);
    free(b);
    return r;
}

/* GetWindowsDirectory and GetSystemDirectory (phase 2): C:\Windows and C:\Windows\system32, spelt as Windows 11 spells them */
static DWORD copy_out(const char *s, char *buf, DWORD size) {
    size_t n = strlen(s);
    if (!buf || n + 1 > size) return (DWORD)(n + 1);
    memcpy(buf, s, n + 1);
    return (DWORD)n;
}
static WINAPI DWORD GetWindowsDirectoryA(char *buf, DWORD size) { return copy_out("C:\\Windows", buf, size); }
static WINAPI DWORD GetSystemDirectoryA(char *buf, DWORD size) { return copy_out("C:\\Windows\\system32", buf, size); }

/* MultiByteToWideChar and WideCharToMultiByte for CP_UTF8 (65001) and, as UTF-8 too, CP_ACP (0): a length of -1 means "up to and with the NUL"; an output size
 * of 0 asks for the size needed; too small an output is 0 and ERROR_INSUFFICIENT_BUFFER. Invalid UTF-8 becomes U+FFFD. */
static WINAPI int MultiByteToWideChar(DWORD cp, DWORD flags, const char *src, int srclen, WCHAR *dst, int dstlen) {
    if (!src || (cp != 65001 && cp > 3) || dstlen < 0) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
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
    if (!src || (cp != 65001 && cp > 3) || dstlen < 0) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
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
    winrun_fls_thread_exit();                  /* windows-console: the FLS callbacks of its values (crt.c; already done when the start routine returned) */
    winrun_thread_detach();                    /* W4: DLL_THREAD_DETACH (once: a thread that returned did it on its Windows stack already) */
    winrun_seh_thread_exit();                  /* windows-console: its alternate signal stack goes */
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
    winrun_fls_thread_exit();
    winrun_thread_detach();
    return code;
}

static void *thread_main(void *arg) {
    ThreadStart *ts = arg;
    uint8_t *teb = ts->teb;
    PUT64(teb, TEB_THREAD_ID, gettid());
    if (g_gs_ok) gap_set_gsbase(teb);         /* the new thread inherited its creator's base: point it at its own TEB before any Windows code runs */
    winrun_seh_thread_init();                  /* windows-console: its alternate signal stack (a stack overflow is still an exception) */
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
    uint8_t *stack = winrun_stack_alloc(size);     /* windows-console: with its guard (STATUS_STACK_OVERFLOW) */
    uint8_t *teb = aligned_alloc(4096, TEB_SIZE + 4096);
    Obj *o = calloc(1, sizeof *o);
    ThreadStart *ts = malloc(sizeof *ts);
    if (!stack || !teb || !o || !ts) {
        if (stack) munmap(stack - WINRUN_STACK_GUARD - 4096, size + WINRUN_STACK_GUARD + 4096);
        free(teb); free(o); free(ts);
        g_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return NULL;
    }
    memset(teb, 0, TEB_SIZE + 4096);
    uint8_t *mine = cur_teb();
    PUT64(teb, TEB_STACK_BASE, stack + size);
    PUT64(teb, TEB_STACK_LIMIT, stack);
    PUT64(teb, TEB_DEALLOCATION_STACK, stack - WINRUN_STACK_GUARD - 4096);
    PUT64(teb, TEB_SELF, teb);
    PUT64(teb, TEB_PROCESS_ID, getpid());
    PUT64(teb, TEB_PEB, g_peb);
    o->kind = OBJ_THREAD;
    o->refs = 2;                               /* the handle, and the running thread */
    o->suspended = (flags & CREATE_SUSPENDED) != 0;
    *ts = (ThreadStart){ o, teb, fn, param, stack, size };
    lock();
    HANDLE h = new_handle_locked(o);
    if (!h) { unlock(); munmap(stack - WINRUN_STACK_GUARD - 4096, size + WINRUN_STACK_GUARD + 4096); free(teb); free(o); free(ts); g_last_error = ERROR_TOO_MANY_OPEN_FILES; return NULL; }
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
        munmap(stack - WINRUN_STACK_GUARD - 4096, size + WINRUN_STACK_GUARD + 4096); free(teb); free(o); free(ts);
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
    if (o && o->kind == OBJ_PROCESS) {           /* windows-proc: the thread handle of a child made with CREATE_SUSPENDED: it may exec now */
        DWORD prev = o->resume_fd >= 0;
        if (o->resume_fd >= 0) { long r = write(o->resume_fd, "g", 1); (void)r; close(o->resume_fd); o->resume_fd = -1; }
        unlock();
        return prev;
    }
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
    g_inherit[slot_of(h)] = inherit != 0;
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
    case OBJ_THREAD: case OBJ_EVENT: case OBJ_PROCESS: return o->signaled;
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
        if (!o[i] || o[i]->kind == OBJ_FILE || (o[i]->kind > OBJ_SEMAPHORE && o[i]->kind != OBJ_PROCESS)) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return WAIT_FAILED; }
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

/* GetFullPathName (phase 2): Windows' rules, in paths.c win_full_path: the Windows full path, "." and ".." folded, trailing periods and spaces, a bare reserved
 * name as the device \\.\NAME (file part NULL, as Windows 11 has it) */
static WINAPI DWORD GetFullPathNameA(const char *name, DWORD size, char *buf, char **filepart) {
    char full[4096], *part = NULL;
    int dev;
    uint32_t e = name ? win_full_path(name, full, sizeof full, &part, &dev) : ERROR_INVALID_PARAMETER;
    if (e) { g_last_error = e; return 0; }
    size_t n = strlen(full);
    if (!buf || n + 1 > size) return (DWORD)(n + 1);
    memcpy(buf, full, n + 1);
    if (filepart) *filepart = part ? buf + (part - full) : NULL;
    return (DWORD)n;
}
/* a UTF-8 result into a UTF-16 buffer of size units with the Windows size rules: the length without the NUL, or the size needed with it */
static DWORD wide_out(const char *s, WCHAR *buf, DWORD size) {
    int need = MultiByteToWideChar(65001, 0, s, -1, NULL, 0);
    if (!buf || (DWORD)need > size) return (DWORD)need;
    return (DWORD)wide_into(s, buf, (int)size);
}
static WINAPI DWORD GetFullPathNameW(const WCHAR *name, DWORD size, WCHAR *buf, WCHAR **filepart) {
    char *s = utf8_of(name), out[4096], *part = NULL;
    int dev;
    if (!s) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    uint32_t e = win_full_path(s, out, sizeof out, &part, &dev);
    free(s);
    if (e) { g_last_error = e; return 0; }
    DWORD n = wide_out(out, buf, size);
    if (buf && n < size && filepart) {
        WCHAR *last = NULL;
        for (WCHAR *p = buf; *p; p++) if (*p == '\\') last = p;
        *filepart = part && last ? last + 1 : NULL;
    }
    return n;
}
/* GetTempPath: %TMP%, %TEMP% (both <profile>\AppData\Local\Temp since phase 2), %USERPROFILE%, C:\Windows; always with a backslash at the end */
static WINAPI DWORD GetTempPathA(DWORD size, char *buf) {
    const char *t = env_lookup("TMP");
    if (!t || !*t) t = env_lookup("TEMP");
    if (!t || !*t) t = env_lookup("USERPROFILE");
    if (!t || !*t) t = "C:\\Windows";
    char w[4096], tmp[4096];
    if (t[0] == '/') { native_to_win(t, w, sizeof w); t = w; }                     /* a native path someone put there */
    size_t l = strlen(t);
    snprintf(tmp, sizeof tmp, "%s%s", t, l && (t[l - 1] == '\\' || t[l - 1] == '/') ? "" : "\\");
    return copy_out(tmp, buf, size);
}
static WINAPI DWORD GetTempPathW(DWORD size, WCHAR *buf) {
    char tmp[4096];
    if (!GetTempPathA(sizeof tmp, tmp)) return 0;
    return wide_out(tmp, buf, size);
}
static WINAPI DWORD GetCurrentDirectoryW(DWORD size, WCHAR *buf) {
    char tmp[4096];
    if (!GetCurrentDirectoryA(sizeof tmp, tmp)) return 0;
    return wide_out(tmp, buf, size);
}
static WINAPI BOOL SetCurrentDirectoryW(const WCHAR *name) {
    char *s = utf8_of(name);
    if (!s) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    BOOL r = SetCurrentDirectoryA(s);
    free(s);
    return r;
}
static WINAPI DWORD GetWindowsDirectoryW(WCHAR *buf, DWORD size) { return wide_out("C:\\Windows", buf, size); }
static WINAPI DWORD GetSystemDirectoryW(WCHAR *buf, DWORD size) { return wide_out("C:\\Windows\\system32", buf, size); }
static WINAPI DWORD GetEnvironmentVariableW(const WCHAR *name, WCHAR *buf, DWORD size) {
    char *s = utf8_of(name);
    if (!s) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    const char *v = *s ? env_lookup(s) : NULL;
    free(s);
    if (!v) { g_last_error = ERROR_ENVVAR_NOT_FOUND; return 0; }
    return wide_out(v, buf, size);
}

/* FindFirstFile / FindNextFile / FindClose: the pattern's directory part is opened with opendir, and the last component is matched against each name
 * with * and ? (ASCII letters without case, as on NTFS). "." and ".." come as readdir gives them. The handle is an object of its own kind in the one
 * handle table (FindClose, not CloseHandle, ends it; CloseHandle refuses it as on Windows). WIN32_FIND_DATA (Microsoft Learn): attributes, three
 * FILETIMEs, the size high and low, two reserved DWORDs, cFileName[260] at 44, cAlternateFileName[14]. Only the write time is filled. */
typedef struct { DIR *dir; char *dirpath; char *pat; int root, virt; } FindState;      /* root: C:\ (phase 2), virt: the next redirection to list there */
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int wild_match(const char *p, const char *s) {
    if (!*p) return !*s;
    if (*p == '*') { for (;; s++) { if (wild_match(p + 1, s)) return 1; if (!*s) return 0; } }
    if (!*s) return 0;
    if (*p != '?' && lower((unsigned char)*p) != lower((unsigned char)*s)) return 0;
    return wild_match(p + 1, s + 1);
}
/* the next matching entry into the A-shaped fields: 1, or 0 when there is none. Phase 2: every name as Windows shows it (the private-use mapping of the names
 * Windows cannot write, matched against the pattern in that form), hidden when it begins with a dot; C:\ has no "." and "..", and after its own entries it
 * lists the redirections (Users, Windows, ProgramData, Program Files, Program Files (x86)) whose places exist. */
static int find_next(FindState *f, DWORD *attrs, uint64_t *mtime, uint64_t *fsize, char *name) {
    struct dirent *e;
    char wname[1024];
    while ((e = readdir(f->dir))) {
        if (f->root && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))) continue;
        win_name_of(e->d_name, wname, sizeof wname);
        /* "*.*" matches every name, with or without a dot, as on Windows */
        if (!wild_match(f->pat, wname) && strcmp(f->pat, "*.*")) continue;
        char full[4096];
        snprintf(full, sizeof full, "%s/%s", f->dirpath, e->d_name);
        struct stat st;
        if (stat(full, &st) < 0) memset(&st, 0, sizeof st);
        *attrs = attributes_of(&st, full);
        *mtime = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000ull;
        *fsize = (uint64_t)st.st_size;
        snprintf(name, 256, "%s", wname);
        return 1;
    }
    while (f->root && f->virt < win_redirects()) {
        const char *native, *w = win_redirect(f->virt++, &native);
        struct stat st;
        if (stat(native, &st) < 0 || !S_ISDIR(st.st_mode) || (!wild_match(f->pat, w) && strcmp(f->pat, "*.*"))) continue;
        *attrs = 0x10;
        *mtime = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000ull;
        *fsize = 0;
        snprintf(name, 256, "%s", w);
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
    /* phase 2: the directory part is a Windows path (C:\x\*.txt, \x\*, x\*, C:*, with / or \), the name part a pattern of Windows names */
    char *slash = NULL;
    for (char *p = copy; *p; p++) if (*p == '\\' || *p == '/') slash = p;
    char dirw[1024], native[1024];
    if (slash) {
        snprintf(dirw, sizeof dirw, "%.*s", (int)(slash - copy) + (slash == copy || (slash == copy + 2 && copy[1] == ':') ? 1 : 0), copy);
        f->pat = strdup(slash + 1);
    } else if (copy[0] && copy[1] == ':') { snprintf(dirw, sizeof dirw, "%.2s", copy); f->pat = strdup(copy + 2); }
    else { snprintf(dirw, sizeof dirw, "."); f->pat = strdup(copy); }
    free(copy);
    int dev = 0;
    uint32_t werr = win_to_native(dirw, native, sizeof native, &dev);
    if (werr || dev) {
        g_last_error = werr ? werr : ERROR_PATH_NOT_FOUND;
        free(f->pat); free(f);
        return INVALID_HANDLE_VALUE;
    }
    f->dirpath = strdup(native);
    f->root = !strcmp(native, "/");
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

/* ---------------------------------------------------------------- windows-console: what C runtimes and the LLVM tools ask of files and memory */

static WINAPI HANDLE FindFirstFileExA(const char *pattern, int level, void *fd, int op, void *filter, DWORD flags) { return find_first(pattern, fd, 0); }
static WINAPI HANDLE FindFirstFileExW(const WCHAR *pattern, int level, void *fd, int op, void *filter, DWORD flags) { return FindFirstFileW(pattern, fd); }

static Obj *file_obj(HANDLE h) {                /* a file's object with a reference, or NULL (ERROR_INVALID_HANDLE) */
    lock();
    Obj *o = obj_locked(h);
    if (o && o->kind == OBJ_FILE) o->refs++; else o = NULL;
    unlock();
    if (!o) g_last_error = ERROR_INVALID_HANDLE;
    return o;
}
static void file_put(Obj *o) { lock(); put_obj_locked(o); unlock(); }
static uint64_t ft_of(time_t t) { return ((uint64_t)t + 11644473600ull) * 10000000ull; }

static WINAPI BOOL GetFileSizeEx(HANDLE h, int64_t *size) {
    int fd = fd_of(h);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (size) *size = st.st_size;
    return TRUE;
}
static WINAPI BOOL SetEndOfFile(HANDLE h) {
    int fd = fd_of(h);
    if (fd < 0) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    long pos = lseek(fd, 0, SEEK_CUR);
    if (pos < 0 || ftruncate(fd, pos) < 0) { g_last_error = from_errno(errno); return FALSE; }
    return TRUE;
}
/* BY_HANDLE_FILE_INFORMATION (52 bytes): attributes, the three times, the volume serial number, the size, the links, the file index (the inode) */
static WINAPI BOOL GetFileInformationByHandle(HANDLE h, uint8_t *info) {
    Obj *o = file_obj(h);
    struct stat st;
    if (!o) return FALSE;
    if (fstat(o->fd, &st) < 0) { file_put(o); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    memset(info, 0, 52);
    *(DWORD *)info = attributes_of(&st, o->path ? o->path : "");
    PUT64(info, 4, ft_of(st.st_mtime)); PUT64(info, 12, ft_of(st.st_atime)); PUT64(info, 20, ft_of(st.st_mtime));
    *(DWORD *)(info + 28) = 0x70756F53;         /* the volume serial number: one volume, one constant */
    *(DWORD *)(info + 32) = (DWORD)((uint64_t)st.st_size >> 32);
    *(DWORD *)(info + 36) = (DWORD)st.st_size;
    *(DWORD *)(info + 40) = (DWORD)st.st_nlink;
    *(DWORD *)(info + 44) = (DWORD)((uint64_t)st.st_ino >> 32);
    *(DWORD *)(info + 48) = (DWORD)st.st_ino;
    file_put(o);
    return TRUE;
}
/* windows-proc: NtQueryObject (ntdll). ObjectBasicInformation (0: OBJECT_BASIC_INFORMATION, 56 bytes, one handle), ObjectNameInformation (1: a
 * UNICODE_STRING and the name after it: a pipe is \Device\NamedPipe\ with nothing after it, as an anonymous pipe has no name of its own; a file
 * \Device\HarddiskVolume1 and its path without the drive; anything else no name) and ObjectTypeInformation (2: the type's name as the first
 * field, File, Event, Mutant, Semaphore, Thread, Process, Section or Token; 104 bytes). Git for Windows asks the name of each pipe on its standard
 * handles, when none of them is a console, to recognise an MSYS2 terminal. */
static WINAPI uint32_t NtQueryObject(HANDLE h, int cls, uint8_t *info, uint32_t len, uint32_t *ret) {
    lock();
    Obj *o = obj_locked(h);
    int kind = o ? o->kind : 0, fd = o && o->kind == OBJ_FILE ? o->fd : -1;
    char path[1024] = "";
    if (o && o->path) snprintf(path, sizeof path, "%s", o->path);
    unlock();
    if (!kind) return 0xC0000008u;              /* STATUS_INVALID_HANDLE */
    char name[1200] = "";
    uint32_t fixed;
    if (cls == 0) fixed = 56;
    else if (cls == 1) {
        fixed = 16;
        struct stat st;
        if (fd >= 0 && fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)) snprintf(name, sizeof name, "\\Device\\NamedPipe\\");
        else if (path[0] == '/') {
            char w[1100];
            native_to_win(path, w, sizeof w);
            snprintf(name, sizeof name, "\\Device\\HarddiskVolume1%s", w[1] == ':' ? w + 2 : w);
        }
    } else if (cls == 2) {
        fixed = 104;
        static const char *types[] = { [OBJ_FILE] = "File", [OBJ_THREAD] = "Thread", [OBJ_EVENT] = "Event", [OBJ_MUTEX] = "Mutant",
                                       [OBJ_SEMAPHORE] = "Semaphore", [OBJ_DUMMY] = "Token", [OBJ_MAPPING] = "Section", [OBJ_PROCESS] = "Process" };
        snprintf(name, sizeof name, "%s", kind <= OBJ_PROCESS && types[kind] ? types[kind] : "File");
    } else return 0xC0000003u;                  /* STATUS_INVALID_INFO_CLASS */
    size_t units = strlen(name);                /* (ASCII here) */
    uint32_t need = fixed + (cls ? (uint32_t)(units + 1) * 2 : 0);
    if (ret) *ret = need;
    if (!info || len < need) return 0xC0000004u;    /* STATUS_INFO_LENGTH_MISMATCH */
    memset(info, 0, fixed);
    if (cls == 0) { *(uint32_t *)(info + 8) = 1; *(uint32_t *)(info + 12) = 1; }    /* HandleCount, PointerCount */
    else {
        uint16_t *s = (uint16_t *)(info + fixed);
        for (size_t i = 0; i <= units; i++) s[i] = (uint8_t)name[i];
        *(uint16_t *)info = (uint16_t)(units * 2);                                  /* UNICODE_STRING: Length, MaximumLength, Buffer */
        *(uint16_t *)(info + 2) = (uint16_t)(units * 2 + 2);
        *(uint16_t **)(info + 8) = s;
    }
    return 0;
}
const Win32Export win32_ntdll[] = { { "NtQueryObject", (void *)NtQueryObject }, { NULL, NULL } };
/* windows-proc: DeviceIoControl. No device here takes control codes and the file systems have no reparse points: FSCTL_GET_REPARSE_POINT (0x900A8) is
 * ERROR_NOT_A_REPARSE_POINT (Git for Windows' readlink asks it of every file it is about to lock, to follow a symbolic link), any other code
 * ERROR_INVALID_FUNCTION, as Windows answers for a code that the device or file system does not support. */
static WINAPI BOOL DeviceIoControl(HANDLE h, DWORD code, void *in, DWORD inlen, void *out, DWORD outlen, DWORD *ret, void *ov) {
    if (ret) *ret = 0;
    lock();
    Obj *o = obj_locked(h);
    unlock();
    if (!o) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    g_last_error = code == 0x900A8 ? 4390 : 1;
    return FALSE;
}
/* windows-proc: GetFileInformationByHandleEx for the classes that fstat answers: FileBasicInfo (0: the four times and the attributes, 40 bytes),
 * FileStandardInfo (1: the allocation and the size, the links, not being deleted, a directory or not; 24 bytes), FileAttributeTagInfo (9: the attributes
 * and no reparse tag) and FileIdInfo (18: the volume serial of GetFileInformationByHandle and the inode as a 128-bit id). Other classes are
 * ERROR_INVALID_PARAMETER; a buffer too small is ERROR_BAD_LENGTH. */
static WINAPI BOOL GetFileInformationByHandleEx(HANDLE h, int cls, uint8_t *info, DWORD size) {
    static const DWORD need[] = { [0] = 40, [1] = 24, [9] = 8, [18] = 24 };
    if (cls < 0 || cls > 18 || !need[cls]) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    if (!info || size < need[cls]) { g_last_error = 24; return FALSE; }      /* ERROR_BAD_LENGTH */
    Obj *o = file_obj(h);
    struct stat st;
    if (!o) return FALSE;
    if (fstat(o->fd, &st) < 0) { file_put(o); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    DWORD attrs = attributes_of(&st, o->path ? o->path : "");
    file_put(o);
    memset(info, 0, need[cls]);
    switch (cls) {
    case 0:
        PUT64(info, 0, ft_of(st.st_mtime)); PUT64(info, 8, ft_of(st.st_atime)); PUT64(info, 16, ft_of(st.st_mtime)); PUT64(info, 24, ft_of(st.st_ctime));
        *(DWORD *)(info + 32) = attrs;
        break;
    case 1:
        PUT64(info, 0, ((uint64_t)st.st_size + 4095) & ~4095ull);
        PUT64(info, 8, (uint64_t)st.st_size);
        *(DWORD *)(info + 16) = (DWORD)st.st_nlink;
        info[21] = S_ISDIR(st.st_mode) ? 1 : 0;
        break;
    case 9:
        *(DWORD *)info = attrs;
        break;
    case 18:
        PUT64(info, 0, 0x70756F53);
        PUT64(info, 8, (uint64_t)st.st_ino);
        break;
    }
    return TRUE;
}
/* SetFileInformationByHandle (the classes of FILE_INFO_BY_HANDLE_CLASS a program uses to finish writing a file): FileBasicInfo (0: the times, read-only),
 * FileRenameInfo (3) and FileRenameInfoEx (22: replace if it exists, POSIX semantics) rename the open file, FileDispositionInfo (4) and
 * FileDispositionInfoEx (21) delete it when the last handle closes (at once with FILE_DISPOSITION_FLAG_POSIX_SEMANTICS), FileAllocationInfo (5) is
 * accepted, FileEndOfFileInfo (6) sets the size. The new name of a rename may come with \??\ or \\?\ in front. */
static int native_of_w(const WCHAR *w, size_t units, char *out, size_t n) {
    char *s = malloc(units * 3 + 1);
    if (!s) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return -1; }
    int k = WideCharToMultiByte(65001, 0, w, (int)units, s, (int)(units * 3), NULL, NULL);
    s[k > 0 ? k : 0] = 0;
    const char *p = s;
    if (!strncmp(p, "\\??\\", 4) || !strncmp(p, "\\\\?\\", 4)) p += 4;
    int dev = 0, r = to_native(p, out, n, &dev);
    free(s);
    if (r) return -1;
    if (dev) { g_last_error = ERROR_ACCESS_DENIED; return -1; }
    return 0;
}
static WINAPI BOOL SetFileInformationByHandle(HANDLE h, int cls, const uint8_t *info, DWORD size) {
    Obj *o = file_obj(h);
    if (!o) return FALSE;
    BOOL ok = TRUE;
    switch (cls) {
    case 0: {                                   /* FILE_BASIC_INFO: four times, then the attributes */
        struct stat st;
        if (size < 36 || !o->path || fstat(o->fd, &st) < 0) { g_last_error = ERROR_INVALID_PARAMETER; ok = FALSE; break; }
        uint64_t acc = *(const uint64_t *)(info + 8), wr = *(const uint64_t *)(info + 16);
        struct utimbuf ub = { st.st_atime, st.st_mtime };
        if (acc && acc != ~0ull) ub.actime = (time_t)(acc / 10000000ull - 11644473600ull);
        if (wr && wr != ~0ull) ub.modtime = (time_t)(wr / 10000000ull - 11644473600ull);
        utime(o->path, &ub);
        DWORD a = *(const DWORD *)(info + 32);
        if (a) chmod(o->path, (a & 1) ? (st.st_mode & 0555) : (st.st_mode | 0200));
        break;
    }
    case 3: case 22: {                          /* FILE_RENAME_INFO: ReplaceIfExists (or Flags), RootDirectory, FileNameLength in bytes, FileName */
        char to[1024];
        uint32_t flags = cls == 22 ? *(const uint32_t *)info : info[0] ? 1 : 0;
        uint32_t len = *(const uint32_t *)(info + 16);
        if (size < 20 || len > size - 20 || !o->path || native_of_w((const WCHAR *)(info + 20), len / 2, to, sizeof to)) {
            if (size < 20 || len > size - 20 || !o->path) g_last_error = ERROR_INVALID_PARAMETER;
            ok = FALSE;
            break;
        }
        struct stat st;
        if (!(flags & 1) && stat(to, &st) == 0) { g_last_error = ERROR_ALREADY_EXISTS; ok = FALSE; break; }
        if (rename(o->path, to) < 0) { g_last_error = path_error(errno, to); ok = FALSE; break; }
        lock();
        free(o->path);
        o->path = strdup(to);
        unlock();
        break;
    }
    case 4: case 21: {                          /* FILE_DISPOSITION_INFO: DeleteFile (a BOOLEAN); _EX: Flags (DELETE 1, POSIX_SEMANTICS 2) */
        uint32_t flags = cls == 21 ? *(const uint32_t *)info : info[0] ? 1 : 0;
        lock();
        o->delete_on_close = (flags & 1) && !(flags & 2);
        unlock();
        if ((flags & 3) == 3 && o->path) unlink(o->path);
        break;
    }
    case 5: break;                              /* FILE_ALLOCATION_INFO: the space comes when it is written */
    case 6:                                     /* FILE_END_OF_FILE_INFO */
        if (size < 8 || ftruncate(o->fd, *(const int64_t *)info) < 0) { g_last_error = size < 8 ? ERROR_INVALID_PARAMETER : from_errno(errno); ok = FALSE; }
        break;
    default:
        g_last_error = ERROR_INVALID_PARAMETER;
        ok = FALSE;
    }
    file_put(o);
    return ok;
}
/* SetFileAttributes: FILE_ATTRIBUTE_READONLY takes the write permission away, anything else gives it back; the other attributes have no place here */
static WINAPI BOOL SetFileAttributesA(const char *wname, DWORD attrs) {
    char name[1024];
    int dev;
    struct stat st;
    if (to_native(wname, name, sizeof name, &dev)) return FALSE;
    if (dev || stat(name, &st) < 0) { g_last_error = dev ? ERROR_ACCESS_DENIED : path_error(errno, name); return FALSE; }
    if (chmod(name, (attrs & 1) ? (st.st_mode & 07555) : (st.st_mode | 0200)) < 0) { g_last_error = from_errno(errno); return FALSE; }
    return TRUE;
}
static WINAPI BOOL SetFileAttributesW(const WCHAR *wname, DWORD attrs) {
    char *s = utf8_of(wname);
    BOOL r = s ? SetFileAttributesA(s, attrs) : FALSE;
    if (!s) g_last_error = ERROR_INVALID_PARAMETER;
    free(s);
    return r;
}
static WINAPI BOOL FlushInstructionCache(HANDLE p, const void *addr, size_t n) { return TRUE; }      /* x86 keeps its caches coherent */

/* WIN32_FILE_ATTRIBUTE_DATA (36 bytes) of a path */
static WINAPI BOOL GetFileAttributesExA(const char *wname, int level, uint8_t *info) {
    char name[1024];
    int dev;
    struct stat st;
    if (level != 0 || !info) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    if (to_native(wname, name, sizeof name, &dev)) return FALSE;
    if (dev || stat(name, &st) < 0) { g_last_error = dev ? ERROR_INVALID_PARAMETER : path_error(errno, name); return FALSE; }
    memset(info, 0, 36);
    *(DWORD *)info = attributes_of(&st, name);
    PUT64(info, 4, ft_of(st.st_mtime)); PUT64(info, 12, ft_of(st.st_atime)); PUT64(info, 20, ft_of(st.st_mtime));
    if (!S_ISDIR(st.st_mode)) { *(DWORD *)(info + 28) = (DWORD)((uint64_t)st.st_size >> 32); *(DWORD *)(info + 32) = (DWORD)st.st_size; }
    return TRUE;
}
static WINAPI BOOL GetFileAttributesExW(const WCHAR *wname, int level, uint8_t *info) {
    char *s = utf8_of(wname);
    BOOL r = s ? GetFileAttributesExA(s, level, info) : FALSE;
    free(s);
    return r;
}
/* GetFinalPathNameByHandle: the Windows path the file was opened by, with the \\?\ prefix of VOLUME_NAME_DOS (the default) */
static DWORD final_path(HANDLE h, char *out, size_t n, DWORD flags) {
    Obj *o = file_obj(h);
    if (!o) return 0;
    if (!o->path) { file_put(o); g_last_error = ERROR_INVALID_HANDLE; return 0; }
    char win[1024];
    native_to_win(o->path, win, sizeof win);
    file_put(o);
    snprintf(out, n, "%s%s", (flags & 0xF0) ? "" : "\\\\?\\", (flags & 0xF0) == 0x4 ? win + 2 : win);     /* VOLUME_NAME_NONE: without C: */
    return 1;
}
static WINAPI DWORD GetFinalPathNameByHandleA(HANDLE h, char *buf, DWORD n, DWORD flags) {
    char p[1100];
    if (!final_path(h, p, sizeof p, flags)) return 0;
    DWORD len = (DWORD)strlen(p);
    if (!buf || n <= len) return len + 1;
    memcpy(buf, p, len + 1);
    return len;
}
static WINAPI DWORD GetFinalPathNameByHandleW(HANDLE h, WCHAR *buf, DWORD n, DWORD flags) {
    char p[1100];
    WCHAR w[1100];
    if (!final_path(h, p, sizeof p, flags)) return 0;
    DWORD len = (DWORD)MultiByteToWideChar(65001, 0, p, -1, w, 1100) - 1;
    if (!buf || n <= len) return len + 1;
    memcpy(buf, w, (len + 1) * 2);
    return len;
}
/* SetFileTime: the access and modification times (Windows' creation time has no place here) */
static WINAPI BOOL SetFileTime(HANDLE h, const uint64_t *created, const uint64_t *accessed, const uint64_t *written) {
    Obj *o = file_obj(h);
    struct stat st;
    if (!o) return FALSE;
    BOOL ok = TRUE;
    if (o->path && (accessed || written) && fstat(o->fd, &st) == 0) {
        struct utimbuf ub = { st.st_atime, st.st_mtime };
        if (accessed && *accessed) ub.actime = (time_t)(*accessed / 10000000ull - 11644473600ull);
        if (written && *written) ub.modtime = (time_t)(*written / 10000000ull - 11644473600ull);
        ok = utime(o->path, &ub) == 0;
        if (!ok) g_last_error = from_errno(errno);
    }
    file_put(o);
    return ok;
}
/* GetTempFileName: path\PRE<hex>.tmp (up to three letters of the prefix, the number in upper-case hexadecimal); with 0 a number that makes a new file,
 * which is created */
static WINAPI DWORD GetTempFileNameA(const char *path, const char *prefix, DWORD unique, char *out) {
    if (!path || !out) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    size_t pl = strlen(path);
    const char *sep = pl && (path[pl - 1] == '\\' || path[pl - 1] == '/') ? "" : "\\";
    DWORD u = unique ? unique & 0xFFFF : (DWORD)(mono_ns() / 1000 & 0xFFFF);
    for (int tries = 0; tries < 65536; tries++, u = (u + 1) & 0xFFFF) {
        if (!u) continue;
        snprintf(out, 260, "%s%s%.3s%X.tmp", path, sep, prefix ? prefix : "", (unsigned)u);
        if (unique) return unique;
        char name[1024];
        int dev;
        if (to_native(out, name, sizeof name, &dev) || dev) return 0;
        int fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd >= 0) { close(fd); return u; }
        if (errno != EEXIST) { g_last_error = path_error(errno, name); return 0; }
    }
    g_last_error = ERROR_FILE_EXISTS;
    return 0;
}
static WINAPI DWORD GetTempFileNameW(const WCHAR *path, const WCHAR *prefix, DWORD unique, WCHAR *out) {
    char *p = utf8_of(path), *pre = prefix ? utf8_of(prefix) : NULL, o[300];
    DWORD r = p ? GetTempFileNameA(p, pre, unique, o) : 0;
    free(p); free(pre);
    if (r) MultiByteToWideChar(65001, 0, o, -1, out, 260);
    return r;
}
/* ReadConsole: what the terminal gives, as UTF-16 (a line at a time, as the console's line input does) */
static WINAPI BOOL ReadConsoleA(HANDLE h, char *buf, DWORD n, DWORD *got, void *ctl) {
    int fd = fd_of(h);
    if (got) *got = 0;
    if (fd < 0 || !isatty(fd)) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    long r;
    do r = read(fd, buf, n); while (r < 0 && errno == EINTR);
    if (r < 0) { g_last_error = from_errno(errno); return FALSE; }
    if (got) *got = (DWORD)r;
    return TRUE;
}
static WINAPI BOOL ReadConsoleW(HANDLE h, WCHAR *buf, DWORD n, DWORD *got, void *ctl) {
    char tmp[1024];
    DWORD k = 0;
    if (!ReadConsoleA(h, tmp, n < sizeof tmp ? n : sizeof tmp, &k, ctl)) return FALSE;
    int units = k ? MultiByteToWideChar(65001, 0, tmp, (int)k, buf, (int)n) : 0;
    if (got) *got = (DWORD)units;
    return TRUE;
}
/* CONSOLE_SCREEN_BUFFER_INFO (22 bytes) for a terminal: 80 x 25, grey on black, the window the whole buffer */
static WINAPI BOOL GetConsoleScreenBufferInfo(HANDLE h, uint16_t *info) {
    int fd = fd_of(h);
    if (fd < 0 || !isatty(fd)) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    memset(info, 0, 22);
    info[0] = 80; info[1] = 25; info[4] = 7; info[7] = 79; info[8] = 24; info[9] = 80; info[10] = 25;
    return TRUE;
}
static WINAPI BOOL SetConsoleTextAttribute(HANDLE h, uint16_t attr) {
    int fd = fd_of(h);
    if (fd < 0 || !isatty(fd)) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    return TRUE;                                /* accepted; the terminal keeps its colours */
}

/* VirtualProtect over mprotect. The old protection is not tracked: it is reported as read-write (PAGE_READWRITE), which a program that puts it back later
 * hands back harmlessly. */
static WINAPI BOOL VirtualProtect(void *addr, size_t size, DWORD prot, DWORD *old) {
    int p = prot_of(prot);
    if (!old || p < 0 || !size) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    uint64_t lo = (uint64_t)addr & ~0xFFFull, hi = ((uint64_t)addr + size + 0xFFF) & ~0xFFFull;
    WinModule *m = winrun_module_at(lo);
    *old = m ? 0x02 : 0x04;
    if (mprotect((void *)lo, hi - lo, p) < 0) { g_last_error = ERROR_INVALID_ADDRESS; return FALSE; }
    return TRUE;
}
/* MEMORY_BASIC_INFORMATION (48 bytes): the page of addr in the region winrun knows it from (an image, the thread's stack, a VirtualAlloc region), or the
 * page alone as committed private memory */
static WINAPI size_t VirtualQuery(const void *addr, uint8_t *mbi, size_t len) {
    if (!mbi || len < 48) { g_last_error = 24; return 0; }        /* ERROR_BAD_LENGTH */
    uint64_t a = (uint64_t)addr & ~0xFFFull, base = a, end = a + 4096;
    DWORD prot = 0x04, type = 0x20000, state = 0x1000;            /* PAGE_READWRITE, MEM_PRIVATE, MEM_COMMIT */
    uint8_t *teb = cur_teb();
    uint64_t top = *(uint64_t *)(teb + TEB_STACK_BASE), limit = *(uint64_t *)(teb + TEB_STACK_LIMIT), bottom = *(uint64_t *)(teb + TEB_DEALLOCATION_STACK);
    WinModule *m = winrun_module_at(a);
    if (m) { base = m->base; end = m->base + m->size; prot = 0x20; type = 0x1000000; }        /* PAGE_EXECUTE_READ, MEM_IMAGE */
    else if (bottom && a >= bottom && a < top) {
        base = bottom;
        if (a >= limit) end = top; else { end = limit; prot = 0x01; }                       /* the guard: PAGE_NOACCESS */
    } else
        for (int i = 0; i < NREGIONS; i++)
            if (g_region[i].size && a >= g_region[i].base && a < g_region[i].base + g_region[i].size) { base = g_region[i].base; end = base + g_region[i].size; break; }
    memset(mbi, 0, 48);
    PUT64(mbi, 0, a); PUT64(mbi, 8, base);
    *(DWORD *)(mbi + 16) = prot;
    PUT64(mbi, 24, end - a);
    *(DWORD *)(mbi + 32) = state; *(DWORD *)(mbi + 36) = prot; *(DWORD *)(mbi + 40) = type;
    return 48;
}

/* File mappings. A view of a file is a private copy read in when it is mapped; a writable view (FILE_MAP_WRITE) is written back to the file when it is
 * flushed or unmapped. That is all one process needs (the LLVM tools read their inputs and write their outputs this way); two views of one file do not
 * see each other's changes. A mapping without a file (INVALID_HANDLE_VALUE) is zeroed memory. */
#define NVIEWS 64
static struct { uint64_t addr, size, off; int fd, writable; } g_view[NVIEWS];
/* read or write n bytes at off without moving the descriptor's position (a dup shares it with the program's handle); the bytes moved */
static uint64_t at_offset(int fd, void *buf, uint64_t n, uint64_t off, int writing) {
    long cur = lseek(fd, 0, SEEK_CUR);
    uint64_t done = 0;
    if (lseek(fd, (long)off, SEEK_SET) >= 0)
        while (done < n) {
            long r = writing ? write(fd, (char *)buf + done, n - done) : read(fd, (char *)buf + done, n - done);
            if (r <= 0) break;
            done += (uint64_t)r;
        }
    if (cur >= 0) lseek(fd, cur, SEEK_SET);
    return done;
}
static HANDLE create_mapping(HANDLE file, DWORD prot, uint64_t max) {
    int fd = -1;
    if (file != INVALID_HANDLE_VALUE) {
        int f = fd_of(file);
        struct stat st;
        if (f < 0 || fstat(f, &st) < 0) { g_last_error = ERROR_INVALID_HANDLE; return NULL; }
        if (!max) max = (uint64_t)st.st_size;
        if (!max) { g_last_error = 1006; return NULL; }           /* ERROR_FILE_INVALID: an empty file cannot be mapped */
        if (max > (uint64_t)st.st_size && (prot & 0xFF) != 0x02 && ftruncate(f, (long)max) < 0) { g_last_error = from_errno(errno); return NULL; }
        fd = dup(f);
        if (fd < 0) { g_last_error = from_errno(errno); return NULL; }
    } else if (!max) { g_last_error = ERROR_INVALID_PARAMETER; return NULL; }
    Obj *o = calloc(1, sizeof *o);
    if (!o) { if (fd >= 0) close(fd); g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    o->kind = OBJ_MAPPING; o->refs = 1; o->fd = fd; o->map_size = max; o->map_prot = prot;
    lock();
    HANDLE h = new_handle_locked(o);
    unlock();
    if (!h) { if (fd >= 0) close(fd); free(o); g_last_error = ERROR_TOO_MANY_OPEN_FILES; return NULL; }
    g_last_error = ERROR_SUCCESS;
    return h;
}
static WINAPI HANDLE CreateFileMappingA(HANDLE file, void *sa, DWORD prot, DWORD hi, DWORD lo, const char *name) {
    return create_mapping(file, prot, (uint64_t)hi << 32 | lo);
}
static WINAPI HANDLE CreateFileMappingW(HANDLE file, void *sa, DWORD prot, DWORD hi, DWORD lo, const WCHAR *name) {
    return create_mapping(file, prot, (uint64_t)hi << 32 | lo);
}
#define FILE_MAP_WRITE 0x2
#define FILE_MAP_COPY 0x1
static WINAPI void *MapViewOfFileEx(HANDLE hm, DWORD access, DWORD offhi, DWORD offlo, size_t size, void *want) {
    lock();
    Obj *o = obj_locked(hm);
    if (!o || o->kind != OBJ_MAPPING) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return NULL; }
    uint64_t off = (uint64_t)offhi << 32 | offlo, total = o->map_size;
    int fd = o->fd >= 0 ? dup(o->fd) : -1;
    unlock();
    if (off > total || (size && off + size > total)) { if (fd >= 0) close(fd); g_last_error = ERROR_INVALID_PARAMETER; return NULL; }
    if (!size) size = total - off;
    int slot = -1;
    for (int i = 0; i < NVIEWS && slot < 0; i++) if (!g_view[i].size) slot = i;
    void *p = slot < 0 ? MAP_FAILED : map_aligned(size, PROT_READ | PROT_WRITE);
    if (p == MAP_FAILED) { if (fd >= 0) close(fd); g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    if (fd >= 0) at_offset(fd, p, size, off, 0);
    int writable = (access & FILE_MAP_WRITE) && !(access & FILE_MAP_COPY);
    g_view[slot].addr = (uint64_t)p; g_view[slot].size = size; g_view[slot].off = off; g_view[slot].fd = fd; g_view[slot].writable = writable && fd >= 0;
    if (!(access & (FILE_MAP_WRITE | FILE_MAP_COPY))) mprotect(p, size, PROT_READ);
    return p;
}
static WINAPI void *MapViewOfFile(HANDLE hm, DWORD access, DWORD offhi, DWORD offlo, size_t size) { return MapViewOfFileEx(hm, access, offhi, offlo, size, NULL); }
static int view_of(const void *p) {
    for (int i = 0; i < NVIEWS; i++) if (g_view[i].size && (uint64_t)p >= g_view[i].addr && (uint64_t)p < g_view[i].addr + g_view[i].size) return i;
    return -1;
}
static void view_write_back(int i) {
    if (g_view[i].writable) at_offset(g_view[i].fd, (void *)g_view[i].addr, g_view[i].size, g_view[i].off, 1);
}
static WINAPI BOOL FlushViewOfFile(const void *p, size_t n) {
    int i = view_of(p);
    if (i < 0) { g_last_error = ERROR_INVALID_ADDRESS; return FALSE; }
    view_write_back(i);
    return TRUE;
}
static WINAPI BOOL UnmapViewOfFile(const void *p) {
    int i = view_of(p);
    if (i < 0 || (uint64_t)p != g_view[i].addr) { g_last_error = ERROR_INVALID_ADDRESS; return FALSE; }
    view_write_back(i);
    munmap((void *)g_view[i].addr, g_view[i].size);
    if (g_view[i].fd >= 0) close(g_view[i].fd);
    g_view[i].size = 0;
    return TRUE;
}

/* SearchPath: a file in the directories of path (';' between them) or, without one, the program's directory, the current one, the system directories and
 * PATH; ext is added to a name that has no extension. The result is a full Windows path. */
static WINAPI DWORD SearchPathA(const char *path, const char *file, const char *ext, DWORD n, char *buf, char **part) {
    if (!file || !*file) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    char name[300];
    const char *base = file;
    for (const char *p = file; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
    snprintf(name, sizeof name, "%s%s", file, ext && !strchr(base, '.') ? ext : "");
    char dirs[4096];
    if (path) snprintf(dirs, sizeof dirs, "%s", path);
    else {
        char prog[1024];
        native_to_win(g_image_path, prog, sizeof prog);
        char *s = strrchr(prog, '\\');
        if (s) *s = 0;
        const char *pe = env_lookup("PATH");
        snprintf(dirs, sizeof dirs, "%s;.;C:\\Windows\\system32;C:\\Windows;%s", prog, pe ? pe : "");
    }
    int direct = base != file || (file[0] && file[1] == ':');
    for (char *d = dirs, *next; d; d = next) {
        next = strchr(d, ';');
        if (next) *next++ = 0;
        if (!direct && !*d) continue;
        char cand[1400], full[1400], nat[1024];
        snprintf(cand, sizeof cand, direct ? "%s" : "%s\\%s", direct ? name : d, name);
        int dev;
        struct stat st;
        if (win_to_native(cand, nat, sizeof nat, &dev) || dev || stat(nat, &st) < 0 || S_ISDIR(st.st_mode)) { if (direct) break; continue; }
        char *fp;
        if (win_full_path(cand, full, sizeof full, &fp, &dev)) { if (direct) break; continue; }
        DWORD len = (DWORD)strlen(full);
        if (!buf || n <= len) return len + 1;
        memcpy(buf, full, len + 1);
        if (part) { char *s = strrchr(buf, '\\'); *part = s ? s + 1 : buf; }
        return len;
        if (direct) break;
    }
    g_last_error = ERROR_FILE_NOT_FOUND;
    return 0;
}
static WINAPI DWORD SearchPathW(const WCHAR *path, const WCHAR *file, const WCHAR *ext, DWORD n, WCHAR *buf, WCHAR **part) {
    char *p = path ? utf8_of(path) : NULL, *f = file ? utf8_of(file) : NULL, *e = ext ? utf8_of(ext) : NULL, out[1400];
    DWORD r = f ? SearchPathA(p, f, e, sizeof out, out, NULL) : 0;
    free(p); free(f); free(e);
    if (!r) { if (!file) g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    WCHAR w[1400];
    DWORD len = (DWORD)MultiByteToWideChar(65001, 0, out, -1, w, 1400) - 1;
    if (!buf || n <= len) return len + 1;
    memcpy(buf, w, (len + 1) * 2);
    if (part) { WCHAR *s = buf; for (WCHAR *q = buf; *q; q++) if (*q == '\\') s = q + 1; *part = s; }
    return len;
}

/* ---------------------------------------------------------------- windows-proc: the objects behind CreateProcess (proc.c makes the child) */

/* the descriptor behind a file handle (or -1), and a new file handle owning a descriptor (NULL when the table is full; the descriptor is then closed) */
int win32_fd(void *h) { return fd_of(h); }

/* windows-proc: inherited handles. SetHandleInformation and GetHandleInformation keep HANDLE_FLAG_INHERIT per handle; CreateProcess with bInheritHandles
 * passes every inheritable file handle (proc.c: the descriptor stays open in the child, and the child's winrun is told "handle:descriptor" pairs in
 * WINRUN_HANDLES), and the child's winrun puts each at the same handle number (win32_adopt_handles) before the program runs. Waitable objects stay in their
 * process: winrun keeps them in memory. */
static WINAPI BOOL SetHandleInformation(HANDLE h, DWORD mask, DWORD flags) {
    lock();
    int s = slot_of(h);
    if (s < 0 || !g_obj[s]) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (mask & 1) g_inherit[s] = (flags & 1) != 0;
    unlock();
    return TRUE;
}
static WINAPI BOOL GetHandleInformation(HANDLE h, DWORD *flags) {
    lock();
    int s = slot_of(h);
    if (s < 0 || !g_obj[s]) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (flags) *flags = g_inherit[s];
    unlock();
    return TRUE;
}
void win32_set_inherit(void *h, int on) { lock(); int s = slot_of(h); if (s >= 0) g_inherit[s] = on != 0; unlock(); }
int win32_inherit_list(uint32_t *hv, int *fds, int max) {
    int n = 0;
    lock();
    for (int s = 3; s < NHANDLES && n < max; s++)
        if (g_obj[s] && g_inherit[s] && g_obj[s]->kind == OBJ_FILE && g_obj[s]->fd >= 0) { hv[n] = (uint32_t)(uintptr_t)handle_of(s); fds[n] = g_obj[s]->fd; n++; }
    unlock();
    return n;
}
void win32_adopt_handles(const char *spec) {
    for (const char *p = spec; *p; ) {
        char *e;
        unsigned long hv = strtoul(p, &e, 16);
        if (*e != ':') break;
        long fd = strtol(e + 1, &e, 10);
        int s = slot_of((HANDLE)(uintptr_t)hv);
        if (s >= 3 && fd >= 0) {
            Obj *o = calloc(1, sizeof *o);
            if (o) {
                o->kind = OBJ_FILE; o->refs = 1; o->fd = (int)fd;
                lock();
                if (!g_obj[s]) { g_obj[s] = o; g_inherit[s] = 1; o = NULL; }
                unlock();
                free(o);
            }
        }
        if (*e != ',') break;
        p = e + 1;
    }
}
static WINAPI BOOL CloseHandle(HANDLE h);
int win32_close(void *h) { return CloseHandle(h); }
void win32_program_dir(char *out, size_t n) {
    native_to_win(g_image_path ? g_image_path : "/", out, n);
    char *s = strrchr(out, '\\');
    if (s && s > out + 2) *s = 0;
    else if (s) s[1] = 0;
}
void *win32_file_handle(int fd) {
    Obj *o = calloc(1, sizeof *o);
    if (!o) { close(fd); g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    o->kind = OBJ_FILE; o->refs = 1; o->fd = fd;
    lock();
    HANDLE h = new_handle_locked(o);
    unlock();
    if (!h) { close(fd); free(o); g_last_error = ERROR_TOO_MANY_OPEN_FILES; }
    return h;
}
/* the descriptor of a standard handle as SetStdHandle left it (0 input, 1 output, 2 error), or -1 */
int win32_std_fd(int which) { return fd_of(g_stdh[which]); }

/* The child's object: signaled when it ends. A native thread of winrun's own waits for the child (waitpid) and then takes the exit code from the pipe
 * the child's winrun wrote it to (all 32 bits), or from the native status (8 bits; a native child, or one that died before it could write). */
static void *reaper(void *arg) {
    Obj *o = arg;
    int st = 0;
    while (waitpid(o->pid, &st, 0) < 0 && errno == EINTR) {}
    uint32_t code = 0;
    long r = o->exit_fd >= 0 ? read(o->exit_fd, &code, 4) : 0;
    lock();
    if (o->terminated) code = o->exit_code;                         /* TerminateProcess said what the code is */
    else if (r != 4) {
        if ((st & 0x7F) == 0) code = (uint32_t)(st >> 8 & 0xFF);       /* exited */
        else code = 0xC000013Au;                                    /* a native signal: STATUS_CONTROL_C_EXIT, the nearest Windows has */
    }
    o->exit_code = code;
    o->signaled = 1;
    wake_all();
    put_obj_locked(o);
    unlock();
    return NULL;
}
/* a process handle for a child that fork made; the thread handle is a second handle to the same object (waiting on it waits for the process; ResumeThread
 * on it starts a suspended child). 0 when the table or memory is full (the child is then killed). */
int win32_process_new(int pid, int exit_fd, int resume_fd, void **hproc, void **hthread) {
    Obj *o = calloc(1, sizeof *o);
    if (!o) goto fail;
    o->kind = OBJ_PROCESS; o->refs = 3; o->fd = -1; o->pid = pid; o->exit_fd = exit_fd; o->resume_fd = resume_fd; o->tid = (DWORD)pid;
    lock();
    HANDLE hp = new_handle_locked(o), ht = hp ? new_handle_locked(o) : NULL;
    if (!ht) { if (hp) g_obj[slot_of(hp)] = NULL; unlock(); free(o); goto fail; }
    unlock();
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 32 * 1024);
    pthread_t t;
    if (pthread_create(&t, &a, reaper, o)) {                       /* no reaper, nobody would ever signal it: the child goes, and so does the object */
        lock();
        g_obj[slot_of(hp)] = NULL;
        g_obj[slot_of(ht)] = NULL;
        unlock();
        free(o);
        goto fail;
    }
    *hproc = hp; *hthread = ht;
    return 1;
fail:
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    if (exit_fd >= 0) close(exit_fd);
    if (resume_fd >= 0) close(resume_fd);
    g_last_error = ERROR_NOT_ENOUGH_MEMORY;
    return 0;
}
#define STILL_ACTIVE_CODE 259
static WINAPI BOOL GetExitCodeProcess(HANDLE h, DWORD *code) {
    if (h == (HANDLE)(intptr_t)-1) { if (code) *code = STILL_ACTIVE_CODE; return TRUE; }
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind != OBJ_PROCESS) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (code) *code = o->signaled ? o->exit_code : STILL_ACTIVE_CODE;
    unlock();
    return TRUE;
}
static WINAPI DWORD GetProcessId(HANDLE h) {
    if (h == (HANDLE)(intptr_t)-1) return (DWORD)getpid();
    lock();
    Obj *o = obj_locked(h);
    DWORD pid = o && o->kind == OBJ_PROCESS ? (DWORD)o->pid : 0;
    unlock();
    if (!pid) g_last_error = ERROR_INVALID_HANDLE;
    return pid;
}
/* TerminateProcess: the calling process ends at once (no DLL_PROCESS_DETACH, as Microsoft documents); a child is killed and its exit code is the one given */
/* windows-proc: OpenProcess. A process this one started (CreateProcess) gets one more handle to its process object, so that waiting on it and its exit code
 * work as on the first handle (Git for Windows' waitpid opens its child by the id). Another process that exists gets a process object of its own that stays
 * running (STILL_ACTIVE: only children can be waited for here); an id that names no process is ERROR_INVALID_PARAMETER, as on Windows. */
static WINAPI HANDLE OpenProcess(DWORD access, BOOL inherit, DWORD pid) {
    lock();
    for (int s = 3; s < NHANDLES; s++) {
        Obj *o = g_obj[s];
        if (!o || o->kind != OBJ_PROCESS || o->pid != (int)pid) continue;
        HANDLE h = new_handle_locked(o);
        if (h) { o->refs++; g_inherit[slot_of(h)] = inherit != 0; }
        unlock();
        if (!h) g_last_error = ERROR_TOO_MANY_OPEN_FILES;
        return h;
    }
    unlock();
    if (!pid || (kill((int)pid, 0) < 0 && errno == ESRCH)) { g_last_error = ERROR_INVALID_PARAMETER; return NULL; }
    Obj *o = calloc(1, sizeof *o);
    if (!o) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    o->kind = OBJ_PROCESS; o->refs = 1; o->fd = -1; o->pid = (int)pid; o->exit_fd = -1; o->resume_fd = -1; o->tid = pid;
    lock();
    HANDLE h = new_handle_locked(o);
    if (h) g_inherit[slot_of(h)] = inherit != 0;
    unlock();
    if (!h) { free(o); g_last_error = ERROR_TOO_MANY_OPEN_FILES; }
    return h;
}
static WINAPI BOOL TerminateProcess(HANDLE h, DWORD code) {
    if (h == (HANDLE)(intptr_t)-1) winrun_exit(code);
    lock();
    Obj *o = obj_locked(h);
    if (!o || o->kind != OBJ_PROCESS) { unlock(); g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (!o->signaled && !o->terminated) {
        o->terminated = 1;
        o->exit_code = code;
        if (o->resume_fd >= 0) { close(o->resume_fd); o->resume_fd = -1; }
        kill(o->pid, SIGKILL);
    }
    unlock();
    return TRUE;
}
/* the process id behind a handle, for TerminateJobObject (proc.c); 0 for anything else or an ended child */
/* windows-proc: msvcrt's _spawn and _cwait: the end of a process and its exit code; 0, or -1 for a handle that is not a process */
int win32_wait_process(void *h, uint32_t *code) {
    lock();
    Obj *o = obj_locked(h);
    int ok = o && o->kind == OBJ_PROCESS;
    unlock();
    if (!ok) { g_last_error = ERROR_INVALID_HANDLE; return -1; }
    WaitForSingleObject(h, 0xFFFFFFFFu);
    DWORD c = 0;
    GetExitCodeProcess(h, &c);
    *code = c;
    return 0;
}
int win32_process_pid(void *h) {
    lock();
    Obj *o = obj_locked(h);
    int pid = o && o->kind == OBJ_PROCESS && !o->signaled ? o->pid : 0;
    unlock();
    return pid;
}
int win32_terminate(void *h, uint32_t code) { return TerminateProcess(h, code); }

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
/* windows-proc: GetLogicalProcessorInformationEx, the one processor GetSystemInfo reports, in the layouts of Microsoft Learn's
 * SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX: a core and a package (PROCESSOR_RELATIONSHIP: GroupCount 1, the GROUP_AFFINITY at +24 with mask 1; 48 bytes),
 * a NUMA node (node 0, the same affinity; 48 bytes) and a group (GROUP_RELATIONSHIP: one group of one processor, mask 1; 80 bytes). RelationAll gives
 * all four, RelationCache none. A buffer too small is ERROR_INSUFFICIENT_BUFFER with the length needed. (Git's online_cpus asks it.) */
static void lpi_entry(uint8_t *e, DWORD rel) {
    DWORD size = rel == 4 ? 80 : 48;
    memset(e, 0, size);
    *(DWORD *)e = rel;
    *(DWORD *)(e + 4) = size;
    uint8_t *u = e + 8;
    if (rel == 4) {                             /* GROUP_RELATIONSHIP: MaximumGroupCount, ActiveGroupCount, PROCESSOR_GROUP_INFO at +24 */
        *(uint16_t *)u = 1;
        *(uint16_t *)(u + 2) = 1;
        u[24] = 1;                              /* MaximumProcessorCount */
        u[25] = 1;                              /* ActiveProcessorCount */
        PUT64(u, 24 + 40, 1);                   /* ActiveProcessorMask */
    } else {                                    /* PROCESSOR_RELATIONSHIP (core 0, package 3) or NUMA_NODE_RELATIONSHIP (1): GroupCount at +22, GroupMask at +24 */
        *(uint16_t *)(u + 22) = 1;
        PUT64(u, 24, 1);                        /* GROUP_AFFINITY.Mask; Group 0 */
    }
}
static WINAPI BOOL GetLogicalProcessorInformationEx(DWORD rel, uint8_t *buf, DWORD *len) {
    DWORD rels[4], n = 0;
    if (!len) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    if (rel == 0xFFFF) { rels[n++] = 0; rels[n++] = 1; rels[n++] = 3; rels[n++] = 4; }
    else if (rel == 0 || rel == 1 || rel == 3 || rel == 4) rels[n++] = rel;
    else if (rel > 7) { g_last_error = ERROR_INVALID_PARAMETER; return FALSE; }
    DWORD need = 0;
    for (DWORD i = 0; i < n; i++) need += rels[i] == 4 ? 80 : 48;
    if (!buf || *len < need) { *len = need; g_last_error = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    DWORD o = 0;
    for (DWORD i = 0; i < n; i++) { lpi_entry(buf + o, rels[i]); o += rels[i] == 4 ? 80 : 48; }
    *len = need;
    return TRUE;
}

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
    E(GetCurrentProcessId), E(Sleep), E(SleepEx), E(GetLogicalProcessorInformationEx), E(GetFileType), E(GetConsoleMode), E(SetConsoleMode),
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
    /* phase 2 of the unified root: the Windows view */
    E(SetCurrentDirectoryA), E(SetCurrentDirectoryW), E(GetWindowsDirectoryA), E(GetWindowsDirectoryW), E(GetSystemDirectoryA), E(GetSystemDirectoryW),
    E(GetEnvironmentVariableW), E(MoveFileA), E(MoveFileW), E(MoveFileExA), E(MoveFileExW), E(CreateSymbolicLinkW), E(CreateSymbolicLinkA), E(CreateHardLinkW), E(CreateHardLinkA),
    /* windows-console: programs built by someone else */
    E(SetStdHandle), E(FindFirstFileExA), E(FindFirstFileExW), E(GetFileSizeEx), E(SetEndOfFile), E(GetFileInformationByHandle), E(GetFileInformationByHandleEx), E(DeviceIoControl),
    E(GetFileAttributesExA), E(GetFileAttributesExW), E(GetFinalPathNameByHandleA), E(GetFinalPathNameByHandleW), E(SetFileTime),
    E(GetTempFileNameA), E(GetTempFileNameW), E(ReadConsoleA), E(ReadConsoleW), E(GetConsoleScreenBufferInfo), E(SetConsoleTextAttribute),
    E(VirtualProtect), E(VirtualQuery), E(CreateFileMappingA), E(CreateFileMappingW), E(MapViewOfFile), E(MapViewOfFileEx), E(FlushViewOfFile),
    E(UnmapViewOfFile), E(SearchPathA), E(SearchPathW), E(SetFileInformationByHandle), E(SetFileAttributesA), E(SetFileAttributesW), E(FlushInstructionCache),
    { "GetSystemTimePreciseAsFileTime", (void *)GetSystemTimeAsFileTime }, { "GetTempPath2A", (void *)GetTempPathA },
    { "GetTempPath2W", (void *)GetTempPathW },
    /* windows-proc: the children CreateProcess makes (proc.c) */
    E(GetExitCodeProcess), E(GetProcessId), E(TerminateProcess), E(SetHandleInformation), E(GetHandleInformation), E(OpenProcess),
    { NULL, NULL },
};

const Win32Dll win32_dlls[] = {
    { "kernel32.dll", kernel32, seh_kernel32, modules_kernel32, crt_kernel32, proc_kernel32 },   /* W4: exceptions (seh.c), modules (modules.c); the
                                                                         * C runtime's calls (crt.c); windows-proc: other processes (proc.c) */
    { "ntdll.dll", seh_ntdll, ntdll_more, win32_ntdll, NULL, NULL },         /* W4: the exception-handling calls, __C_specific_handler */
    { "shell32.dll", shell32_exports, NULL, NULL, NULL, NULL },       /* phase 2: the known folders (paths.c) */
    { "ole32.dll", ole32_exports, NULL, NULL, NULL, NULL },           /* phase 2: the memory SHGetKnownFolderPath hands out */
    { "advapi32.dll", advapi32_exports, security_advapi32, NULL, NULL, NULL },     /* windows-console: what the LLVM tools ask of it (crt.c);
                                                                         * windows-proc: SIDs and a file's owner (security.c) */
    { "msvcrt.dll", msvcrt_exports, NULL, NULL, NULL, NULL },         /* windows-proc: the C runtime of MinGW programs (msvcrt.c) */
    { "user32.dll", user32_exports, NULL, NULL, NULL, NULL },         /* windows-proc: what console programs import of it (console.c) */
    { "ws2_32.dll", ws2_32_exports, NULL, NULL, NULL, NULL },         /* windows-proc: the start of Windows Sockets (console.c) */
    { "crypt32.dll", crypt32_exports, NULL, NULL, NULL, NULL },       /* windows-proc: no certificate store (console.c) */
    /* windows-cxx: the C++ runtime (cxx.c, rtti.c); a program that brings Microsoft's copies next to it uses those */
    { "vcruntime140.dll", cxx_vcruntime_exports, rtti_vcruntime_exports, NULL, NULL, NULL, 1 },
    { "vcruntime140_1.dll", cxx_vcruntime1_exports, NULL, NULL, NULL, NULL, 1 },
    { "ucrtbase.dll", cxx_ucrtbase_exports, NULL, NULL, NULL, NULL, 1 },
    { NULL, NULL, NULL, NULL, NULL, NULL, 0 },
};

/* windows-console: the API sets. A name like api-ms-win-core-synch-l1-2-0.dll is a contract that Windows resolves to the DLL implementing it, kernel32's
 * functions here (api-ms-win-security-*: advapi32's). The C runtime's own sets (api-ms-win-crt-*) are not built in. */
const Win32Dll *win32_dll_named(const char *name) {
    for (const Win32Dll *d = win32_dlls; d->dll; d++)
        if (!strcasecmp(d->dll, name)) return d->local_first && winrun_dll_is_local(d->dll) ? NULL : d;
    if (!strncasecmp(name, "api-ms-win-core-", 16)) return &win32_dlls[0];
    if (!strncasecmp(name, "api-ms-win-security-", 20)) {
        for (const Win32Dll *d = win32_dlls; d->dll; d++) if (!strcasecmp(d->dll, "advapi32.dll")) return d;
    }
    return NULL;
}

void *win32_builtin(const Win32Dll *dll, const char *name) {
    if (dll->exports == msvcrt_exports || dll->exports == cxx_vcruntime_exports) {     /* windows-proc: seh.c's handler (vcruntime140 has it too) */
        void *p = winrun_msvcrt_special(name);
        if (p) return p;
    }
    const Win32Export *lists[5] = { dll->exports, dll->more, dll->more2, dll->more3, dll->more4 };
    for (int i = 0; i < 5; i++)
        for (const Win32Export *e = lists[i]; e && e->name; e++) if (!strcmp(e->name, name)) return e->fn;
    return NULL;
}
