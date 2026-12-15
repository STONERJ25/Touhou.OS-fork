/* The images of a Windows process under winrun (docs/WINDOWS.md, W4): the program and the DLLs that come with it, and their static thread-local
 * storage. Written from Microsoft's "PE Format" specification ("The .tls Section": the loader gives every module with a TLS directory an index, writes
 * it where AddressOfIndex points, gives every thread a block per module copied from the raw data template and followed by SizeOfZeroFill zero bytes,
 * and keeps the thread's array of blocks in the TEB's ThreadLocalStoragePointer; the TLS callbacks are called like DllMain: DLL_PROCESS_ATTACH before
 * the entry point, DLL_THREAD_ATTACH in a new thread before its start routine, DLL_THREAD_DETACH when it ends, DLL_PROCESS_DETACH at ExitProcess;
 * "The .edata Section" for the exports) and from the Win32 reference pages of DllMain, LoadLibrary(Ex), FreeLibrary, GetProcAddress, GetModuleHandle and
 * GetModuleFileName. The order of the calls is what the tls and dlltest programs print on Windows 11: the DLLs in the order their initialization
 * finished (a DLL after the DLLs it imports) and then the program's TLS callbacks for an attach; the DLLs in the reverse order and then the program for
 * a detach. No other implementation was looked at.
 *
 * A DLL is looked for by its name next to the program, then in the current directory (a name with a slash or a backslash is a path); an exact file name
 * first, then one that differs only in case, because Windows names are compared without case. A DLL loaded while the program starts (its imports, and
 * theirs) stays until the end; one that LoadLibrary loaded is counted and FreeLibrary unloads it at zero (the DLLs it pulled in stay). */
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "winrun.h"

#define WINAPI_ __attribute__((ms_abi))
#define TLS_MODULES 64                  /* entries of each thread's ThreadLocalStoragePointer array */
#define TEB_TLS_POINTER 0x58
#define TEB_LAST_ERROR 0x68
#define MAX_DLLS 64
#define PINNED 0x40000000               /* the reference count of a DLL loaded at start: never unloaded */
#define BUILTIN_BASE 0x7FF000000000ull  /* the handles of the built-in DLLs: BUILTIN_BASE + 64 KiB * index (no image is ever mapped there) */

enum { DLL_PROCESS_DETACH = 0, DLL_PROCESS_ATTACH = 1, DLL_THREAD_ATTACH = 2, DLL_THREAD_DETACH = 3 };
#define ERROR_MOD_NOT_FOUND 126
#define ERROR_PROC_NOT_FOUND 127
#define ERROR_INVALID_ORDINAL 182
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INVALID_HANDLE 6
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_DLL_INIT_FAILED 1114
typedef void (WINAPI_ *TlsCallback)(void *module, uint32_t reason, void *reserved);
typedef int (WINAPI_ *DllEntry)(void *module, uint32_t reason, void *reserved);

WinModule *winrun_modules;
static uint64_t g_tls_used;             /* the TLS indexes in use (bit i: index i) */
static int g_process_detached;
static WinModule *g_init[MAX_DLLS];     /* the DLLs in the order their loading finished (dependencies first) */
static int g_ninit;

/* The loader lock (recursive, as Windows' is): every change of the module list and of g_init, and every round of attach or detach calls, runs under it, so
 * DllMain and the TLS callbacks are never called for two threads at once. The list is read without it (an exception's frame walk, GetProcAddress): a module
 * is appended fully built, and an unloaded one stays in the list marked dead, so a reader never follows a freed link. */
static pthread_mutex_t g_loader;
static int g_loader_ready;
static void loader_lock(void) { if (g_loader_ready) pthread_mutex_lock(&g_loader); }
static void loader_unlock(void) { if (g_loader_ready) pthread_mutex_unlock(&g_loader); }

static void set_error(uint32_t e) { *(volatile uint32_t *)(win32_cur_teb() + TEB_LAST_ERROR) = e; }
static const char *base_name(const char *p) {
    const char *b = p;
    for (; *p; p++) if (*p == '/' || *p == '\\') b = p + 1;
    return b;
}
/* the name GetModuleHandle and LoadLibrary compare: the base name, ".dll" added when it has no extension, a trailing dot (no extension at all) dropped */
static void norm_name(const char *in, char *out, size_t n) {
    snprintf(out, n, "%s", base_name(in));
    size_t l = strlen(out);
    if (l && out[l - 1] == '.') out[l - 1] = 0;
    else if (!strchr(out, '.') && l + 4 < n) strcat(out, ".dll");
}

WinModule *winrun_add_module(const PeImage *pe, uint64_t base, const char *path, int is_dll, char *err, size_t errlen) {
    if (!g_loader_ready) {                      /* the program itself is registered first, before any second thread exists */
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&g_loader, &a);
        g_loader_ready = 1;
    }
    WinModule *m = calloc(1, sizeof *m);
    if (!m) { snprintf(err, errlen, "out of memory"); return NULL; }
    snprintf(m->name, sizeof m->name, "%s", base_name(path));
    if (path[0] == '/') m->path = strdup(path);
    else {                                                  /* phase 2: made absolute now, while the current directory is the one the name was meant in */
        char cwd[1024], abs[2048];
        if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "/");
        snprintf(abs, sizeof abs, "%s%s%s", cwd, strcmp(cwd, "/") ? "/" : "", path[0] == '.' && path[1] == '/' ? path + 2 : path);
        m->path = strdup(abs);
    }
    m->base = base;
    m->size = pe->size_of_image;
    m->entry_rva = pe->entry_rva;
    m->is_dll = is_dll;
    m->refs = 1;
    m->tls_index = -1;
    if (pe->ndirs > 3) { m->pdata_rva = pe->dir_rva[3]; m->pdata_size = pe->dir_size[3]; }
    if (pe->ndirs > 0) { m->export_rva = pe->dir_rva[0]; m->export_size = pe->dir_size[0]; }
    int r = pe_tls(pe, (const uint8_t *)base, base, &m->tls, err, errlen);
    if (r < 0) { free(m->path); free(m); return NULL; }
    if (r) {
        int idx = 0;
        while (idx < TLS_MODULES && (g_tls_used & (1ull << idx))) idx++;
        if (idx == TLS_MODULES) { snprintf(err, errlen, "more than %d modules with thread-local storage", TLS_MODULES); free(m->path); free(m); return NULL; }
        g_tls_used |= 1ull << idx;
        m->tls_index = idx;
        uint32_t v = (uint32_t)idx;
        memcpy((void *)m->tls.index_va, &v, 4);
        if (winrun_verbose)
            fprintf(stderr, "winrun: %s: TLS index %d, template %llu bytes + %u zero, %u callback(s)\n", m->name, m->tls_index,
                    (unsigned long long)(m->tls.end - m->tls.start), m->tls.zero_fill, m->tls.ncallbacks);
    }
    loader_lock();
    WinModule **p = &winrun_modules;
    while (*p) p = &(*p)->next;
    __atomic_store_n(p, m, __ATOMIC_RELEASE);  /* published complete: a reader that sees it sees its fields */
    loader_unlock();
    return m;
}

WinModule *winrun_module_at(uint64_t addr) {
    for (WinModule *m = __atomic_load_n(&winrun_modules, __ATOMIC_ACQUIRE); m; m = __atomic_load_n(&m->next, __ATOMIC_ACQUIRE))
        if (!m->dead && addr >= m->base && addr - m->base < m->size) return m;
    return NULL;
}
static WinModule *module_of_handle(uint64_t h) {
    for (WinModule *m = __atomic_load_n(&winrun_modules, __ATOMIC_ACQUIRE); m; m = __atomic_load_n(&m->next, __ATOMIC_ACQUIRE))
        if (!m->dead && m->base == h) return m;
    return NULL;
}
static WinModule *find_module(const char *name) {
    char want[80];
    norm_name(name, want, sizeof want);
    for (WinModule *m = __atomic_load_n(&winrun_modules, __ATOMIC_ACQUIRE); m; m = __atomic_load_n(&m->next, __ATOMIC_ACQUIRE))
        if (!m->dead && !strcasecmp(m->name, want)) return m;
    return NULL;
}
static int builtin_index(const char *name) {
    char want[80];
    norm_name(name, want, sizeof want);
    const Win32Dll *d = win32_dll_named(want);
    return d ? (int)(d - win32_dlls) : -1;
}

/* ------------------------------------------------------------------ static TLS */

/* a new block of m's: the template, then zeros; aligned as the directory's characteristics ask (IMAGE_SCN_ALIGN_*: bits 20-23), at least 16 */
static void *tls_block(const WinModule *m) {
    size_t raw = (size_t)(m->tls.end - m->tls.start), size = raw + m->tls.zero_fill;
    unsigned a = (m->tls.characteristics >> 20) & 0xF;
    size_t align = a ? (size_t)1 << (a - 1) : 16;
    if (align < 16) align = 16;
    uint8_t *p = aligned_alloc(align, (size + align - 1) / align * align + align);
    if (!p) { fprintf(stderr, "winrun: no memory for a TLS block\n"); _exit(126); }
    memcpy(p, (const void *)m->tls.start, raw);
    memset(p + raw, 0, size - raw + 1);
    return p;
}

void **winrun_tls_array_new(void) {
    void **a = calloc(TLS_MODULES, sizeof *a);
    if (!a) { fprintf(stderr, "winrun: no memory for a TLS array\n"); _exit(126); }
    for (WinModule *m = winrun_modules; m; m = m->next)
        if (m->tls_index >= 0) a[m->tls_index] = tls_block(m);
    return a;
}

void winrun_tls_array_free(void **a) {
    if (!a) return;
    for (int i = 0; i < TLS_MODULES; i++) free(a[i]);
    free(a);
}

/* a DLL with TLS that arrives (or goes) while threads run: every thread's array gets (or loses) its block */
static void tls_all_threads(WinModule *m, int add) {
    if (m->tls_index < 0) return;
    win32_lock();
    for (uint8_t *t = win32_next_teb(NULL); t; t = win32_next_teb(t)) {
        void **a = *(void ***)(t + TEB_TLS_POINTER);
        if (!a) continue;
        if (add && !a[m->tls_index]) a[m->tls_index] = tls_block(m);
        if (!add) { free(a[m->tls_index]); a[m->tls_index] = NULL; }
    }
    win32_unlock();
}

static void tls_callbacks(const WinModule *m, uint32_t reason) {
    if (m->tls_index < 0 || !m->tls.callbacks_va) return;
    for (unsigned k = 0; k < m->tls.ncallbacks; k++) {
        TlsCallback cb = ((TlsCallback *)m->tls.callbacks_va)[k];
        if (cb) cb((void *)m->base, reason, NULL);
    }
}

/* ------------------------------------------------------------------ the attach and detach work of every module */

static int dll_main(WinModule *m, uint32_t reason, void *reserved) {
    if (!m->is_dll || !m->entry_rva) return 1;
    return ((DllEntry)(m->base + m->entry_rva))((void *)m->base, reason, reserved);
}

void winrun_thread_attach(void) {
    loader_lock();
    for (int i = 0; i < g_ninit; i++) {
        WinModule *m = g_init[i];
        if (!m->attached) continue;
        tls_callbacks(m, DLL_THREAD_ATTACH);
        if (!m->no_thread_calls) dll_main(m, DLL_THREAD_ATTACH, NULL);
    }
    tls_callbacks(winrun_modules, DLL_THREAD_ATTACH);
    loader_unlock();
}

void winrun_thread_detach(void) {
    int *done = win32_detached(win32_cur_teb());
    if (*done) return;
    *done = 1;
    loader_lock();
    for (int i = g_ninit - 1; i >= 0; i--) {
        WinModule *m = g_init[i];
        if (!m->attached) continue;
        if (!m->no_thread_calls) dll_main(m, DLL_THREAD_DETACH, NULL);
        tls_callbacks(m, DLL_THREAD_DETACH);
    }
    tls_callbacks(winrun_modules, DLL_THREAD_DETACH);
    loader_unlock();
}

void winrun_process_detach(void) {
    loader_lock();
    if (g_process_detached) { loader_unlock(); return; }
    g_process_detached = 1;
    for (int i = g_ninit - 1; i >= 0; i--) {
        WinModule *m = g_init[i];
        if (!m->attached) continue;
        dll_main(m, DLL_PROCESS_DETACH, (void *)1);         /* lpReserved is not NULL when the process ends */
        tls_callbacks(m, DLL_PROCESS_DETACH);
    }
    tls_callbacks(winrun_modules, DLL_PROCESS_DETACH);
    loader_unlock();
}

/* DLL_PROCESS_ATTACH for the DLLs g_init[from..] (a load just added them): its TLS callbacks, then DllMain. The first one that refuses is returned. */
static WinModule *attach_from(int from, void *reserved) {
    for (int i = from; i < g_ninit; i++) {
        WinModule *m = g_init[i];
        if (m->attached) continue;
        tls_callbacks(m, DLL_PROCESS_ATTACH);
        if (!dll_main(m, DLL_PROCESS_ATTACH, reserved)) return m;
        m->attached = 1;
    }
    return NULL;
}

WINAPI_ uint32_t winrun_process_start(void) {
    uint8_t *teb = win32_cur_teb();
    *(void ***)(teb + TEB_TLS_POINTER) = winrun_tls_array_new();
    loader_lock();
    WinModule *bad = attach_from(0, (void *)1);                 /* lpReserved is not NULL for the DLLs a program is loaded with */
    loader_unlock();
    if (bad) {
        fflush(NULL);
        fprintf(stderr, "winrun: %s: DllMain refused DLL_PROCESS_ATTACH (0xc0000142, a DLL failed to initialize)\n", bad->name);
        winrun_exit(0xC0000142u);             /* STATUS_DLL_INIT_FAILED: a native parent sees 0x42 */
    }
    WinModule *exe = winrun_modules;
    tls_callbacks(exe, DLL_PROCESS_ATTACH);
    typedef uint32_t (WINAPI_ *Entry)(void);
    uint32_t rc = ((Entry)(exe->base + exe->entry_rva))();
    winrun_process_detach();                                /* a return from the entry ends the process like ExitProcess */
    return rc;
}

/* ------------------------------------------------------------------ loading and unloading DLLs */

/* the file of a DLL: a path as it is; a name next to the program, then in the current directory (exactly, then without case) */
static char *find_in(const char *dir, const char *name) {
    char path[4096];
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) return strdup(path);
    DIR *d = opendir(dir);
    if (!d) return NULL;
    char *found = NULL;
    for (struct dirent *e; !found && (e = readdir(d));)
        if (!strcasecmp(e->d_name, name)) {
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) found = strdup(path);
        }
    closedir(d);
    return found;
}
static char *find_dll_file(const char *name) {
    char n[4096];
    snprintf(n, sizeof n, "%s", name);
    int dev = 0;
    if ((strchr(name, '\\') || strchr(name, '/') || (name[0] && name[1] == ':')) && (win_to_native(name, n, sizeof n, &dev) || dev))
        return NULL;                                        /* phase 2: a path is a Windows path (C:\x\y.dll, ..\y.dll, /x/y.dll alike) */
    char *slash = strrchr(n, '/');
    char file[256];
    norm_name(n, file, sizeof file);
    if (slash) {                                            /* a path: its directory only */
        *slash = 0;
        return find_in(slash == n ? "/" : n, file);
    }
    char dir[4096];
    snprintf(dir, sizeof dir, "%s", winrun_modules ? winrun_modules->path : ".");
    char *s = strrchr(dir, '/');
    if (s) *s = 0; else snprintf(dir, sizeof dir, ".");
    char *p = find_in(dir[0] ? dir : "/", file);
    return p ? p : find_in(".", file);
}

/* windows-cxx: a built-in DLL that the program may bring itself (vcruntime140.dll and its kind): Windows looks in the program's directory first, and so
 * does winrun. Decided once per name, when the imports are resolved, so that LoadLibrary and GetModuleHandle agree with them later. */
int winrun_dll_is_local(const char *name) {
    static struct { char name[32]; int local; } seen[8];
    static int nseen;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    int r = -1;
    for (int i = 0; i < nseen; i++) if (!strcasecmp(seen[i].name, name)) { r = seen[i].local; break; }
    if (r < 0) {
        char *path = find_module(name) ? NULL : find_dll_file(name);
        r = find_module(name) || path;
        free(path);
        if (nseen < 8 && strlen(name) < sizeof seen[0].name) { snprintf(seen[nseen].name, sizeof seen[nseen].name, "%s", name); seen[nseen++].local = r; }
        if (winrun_verbose) fprintf(stderr, "winrun: %s: %s\n", name, r ? "the program's own copy" : "built in");
    }
    pthread_mutex_unlock(&lock);
    return r;
}

/* removes m from the process (its DllMain ran with DLL_PROCESS_DETACH already, or never ran); the loader lock is held. Its record stays in the list,
 * dead (a few hundred bytes per unloaded DLL), for the readers that walk the list without the lock. */
static void unload(WinModule *m) {
    tls_all_threads(m, 0);
    if (m->tls_index >= 0) g_tls_used &= ~(1ull << m->tls_index);
    m->tls_index = -1;
    for (int i = 0; i < g_ninit; i++)
        if (g_init[i] == m) { memmove(&g_init[i], &g_init[i + 1], (size_t)(g_ninit - i - 1) * sizeof g_init[0]); g_ninit--; break; }
    __atomic_store_n(&m->dead, 1, __ATOMIC_SEQ_CST);
    munmap((void *)m->base, m->size);
}

static WinModule *load_dll_locked(const char *name, int dynamic, int *missing, char *err, size_t errlen);
WinModule *winrun_load_dll(const char *name, int dynamic, int *missing, char *err, size_t errlen) {
    loader_lock();
    WinModule *m = load_dll_locked(name, dynamic, missing, err, errlen);
    loader_unlock();
    return m;
}

static WinModule *load_dll_locked(const char *name, int dynamic, int *missing, char *err, size_t errlen) {
    *missing = 0;
    WinModule *m = find_module(name);
    if (m) {
        if (dynamic && m->refs < PINNED) m->refs++;
        return m;
    }
    char *path = find_dll_file(name);
    if (!path) { *missing = 1; snprintf(err, errlen, "%s is not next to the program or in the current directory", name); return NULL; }
    if (g_ninit >= MAX_DLLS) { snprintf(err, errlen, "more than %d DLLs", MAX_DLLS); free(path); return NULL; }
    int fd = open(path, O_RDONLY);
    struct stat st;
    uint8_t *file = NULL;
    size_t len = 0, got = 0;
    if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size <= PE_MAX_IMAGE) {
        len = (size_t)st.st_size;
        file = malloc(len);
        while (file && got < len) {
            long r = read(fd, file + got, len - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
    }
    if (fd >= 0) close(fd);
    PeImage *pe = calloc(1, sizeof *pe);
    char why[256];
    m = NULL;
    if (!file || got != len || !pe) snprintf(why, sizeof why, "cannot be read");
    else if (!pe_parse_dll(pe, file, len, why, sizeof why)) {
        uint64_t base = winrun_load(pe, why, sizeof why);
        if (base && !(m = winrun_add_module(pe, base, path, 1, why, sizeof why))) munmap((void *)base, pe->size_of_image);
        if (m) {
            m->refs = dynamic ? 1 : PINNED;
            if (winrun_resolve(pe, (uint8_t *)base, why, sizeof why)) { unload(m); m = NULL; }
        }
        if (m) {
            winrun_protect(pe, m->base);
            tls_all_threads(m, 1);
            g_init[g_ninit++] = m;
            if (winrun_verbose) fprintf(stderr, "winrun: loaded %s at 0x%llx\n", path, (unsigned long long)m->base);
        }
    }
    if (!m) snprintf(err, errlen, "%s: %s", path, why);
    free(pe);
    free(file);
    free(path);
    return m;
}

/* the address of an export of m (following forwarders, to built-in DLLs too); NULL and the last error when it is not there */
static void *proc_of(WinModule *m, const char *name, uint32_t ordinal, int depth) {
    uint32_t rva;
    const char *fwd;
    char err[160];
    int r = pe_export((const uint8_t *)m->base, (uint32_t)m->size, m->export_rva, m->export_size, name, ordinal, &rva, &fwd, err, sizeof err);
    if (r) {
        if (r < 0 && winrun_verbose) fprintf(stderr, "winrun: %s: %s\n", m->name, err);
        set_error(name ? ERROR_PROC_NOT_FOUND : ERROR_INVALID_ORDINAL);
        return NULL;
    }
    if (!fwd) return (void *)(m->base + rva);
    const char *dot = strrchr(fwd, '.');
    if (!dot || depth > 8) { set_error(ERROR_PROC_NOT_FOUND); return NULL; }
    char dll[80];
    snprintf(dll, sizeof dll, "%.*s", (int)(dot - fwd), fwd);
    const char *fn = dot + 1;
    uint32_t ord = fn[0] == '#' ? (uint32_t)strtoul(fn + 1, NULL, 10) : 0;
    int b = builtin_index(dll);
    if (b >= 0) {
        void *p = ord ? NULL : win32_builtin(&win32_dlls[b], fn);
        if (!p) set_error(ERROR_PROC_NOT_FOUND);
        return p;
    }
    int missing;
    WinModule *t = winrun_load_dll(dll, 0, &missing, err, sizeof err);
    if (!t) { set_error(ERROR_MOD_NOT_FOUND); return NULL; }
    return proc_of(t, ord ? NULL : fn, ord, depth + 1);
}

void *winrun_export(WinModule *m, const char *name, uint32_t ordinal) { return proc_of(m, name, ordinal, 0); }

/* ------------------------------------------------------------------ the Win32 calls (kernel32) */

/* UTF-16 to a new UTF-8 string (a lone surrogate becomes U+FFFD) */
static char *narrow(const uint16_t *w) {
    if (!w) return NULL;
    size_t n = 0;
    while (w[n]) n++;
    char *s = malloc(3 * n + 1), *o = s;
    if (!s) return NULL;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = w[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && w[i + 1] >= 0xDC00 && w[i + 1] < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (w[++i] - 0xDC00); }
        else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        if (c < 0x80) *o++ = (char)c;
        else if (c < 0x800) { *o++ = (char)(0xC0 | c >> 6); *o++ = (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { *o++ = (char)(0xE0 | c >> 12); *o++ = (char)(0x80 | (c >> 6 & 0x3F)); *o++ = (char)(0x80 | (c & 0x3F)); }
        else { *o++ = (char)(0xF0 | c >> 18); *o++ = (char)(0x80 | (c >> 12 & 0x3F)); *o++ = (char)(0x80 | (c >> 6 & 0x3F)); *o++ = (char)(0x80 | (c & 0x3F)); }
    }
    *o = 0;
    return s;
}

#define LOAD_WITH_ALTERED_SEARCH_PATH 0x8
#define LOAD_LIBRARY_SEARCH_FLAGS 0x1F00       /* LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR ... LOAD_LIBRARY_SEARCH_DEFAULT_DIRS: the one search winrun has */

static void *load_library_locked(const char *name);
static WINAPI_ void *LoadLibraryExA(const char *name, void *file, uint32_t flags) {
    if (!name || file || (flags & ~(uint32_t)(LOAD_WITH_ALTERED_SEARCH_PATH | LOAD_LIBRARY_SEARCH_FLAGS))) { set_error(ERROR_INVALID_PARAMETER); return NULL; }
    int b = builtin_index(name);
    if (b >= 0 && !strchr(name, '/') && !strchr(name, '\\')) return (void *)(BUILTIN_BASE + ((uint64_t)b << 16));
    loader_lock();                              /* the load and the DllMain calls it makes, as one step */
    void *h = load_library_locked(name);
    loader_unlock();
    return h;
}
static void *load_library_locked(const char *name) {
    int n0 = g_ninit, missing;
    char err[400];
    WinModule *m = winrun_load_dll(name, 1, &missing, err, sizeof err);
    if (!m) {
        if (winrun_verbose) fprintf(stderr, "winrun: LoadLibrary: %s\n", err);
        set_error(ERROR_MOD_NOT_FOUND);
        return NULL;
    }
    WinModule *bad = attach_from(n0, NULL);
    if (bad) {
        /* a DllMain said no: it hears DLL_PROCESS_DETACH (as on Windows 11), and every DLL this call loaded goes, the newest first (the ones that import
         * from the refusing DLL were not attached yet; the ones attached before it hear DLL_PROCESS_DETACH too) */
        dll_main(bad, DLL_PROCESS_DETACH, NULL);
        bad->attached = 0;
        while (g_ninit > n0) {
            WinModule *x = g_init[g_ninit - 1];
            if (x->attached) { dll_main(x, DLL_PROCESS_DETACH, NULL); tls_callbacks(x, DLL_PROCESS_DETACH); }
            unload(x);
        }
        set_error(ERROR_DLL_INIT_FAILED);
        return NULL;
    }
    return (void *)m->base;
}
static WINAPI_ void *LoadLibraryA(const char *name) { return LoadLibraryExA(name, NULL, 0); }
static WINAPI_ void *LoadLibraryExW(const uint16_t *name, void *file, uint32_t flags) {
    char *s = narrow(name);
    if (!s) { set_error(ERROR_INVALID_PARAMETER); return NULL; }
    void *h = LoadLibraryExA(s, file, flags);
    free(s);
    return h;
}
static WINAPI_ void *LoadLibraryW(const uint16_t *name) { return LoadLibraryExW(name, NULL, 0); }

static WINAPI_ int FreeLibrary(void *h) {
    if ((uint64_t)h >= BUILTIN_BASE && (uint64_t)h < BUILTIN_BASE + (64ull << 16)) return 1;
    loader_lock();
    WinModule *m = module_of_handle((uint64_t)h);
    if (!m || !m->is_dll) { loader_unlock(); set_error(ERROR_MOD_NOT_FOUND); return 0; }
    if (m->refs < PINNED && --m->refs == 0) {
        if (m->attached) {
            dll_main(m, DLL_PROCESS_DETACH, NULL);
            tls_callbacks(m, DLL_PROCESS_DETACH);
        }
        unload(m);
    }
    loader_unlock();
    return 1;
}

static WINAPI_ int DisableThreadLibraryCalls(void *h) {
    WinModule *m = module_of_handle((uint64_t)h);
    if (!m || !m->is_dll) { set_error(ERROR_INVALID_HANDLE); return 0; }
    m->no_thread_calls = 1;
    return 1;
}

static WINAPI_ void *GetProcAddress(void *h, const char *name) {
    uint64_t v = (uint64_t)name;
    int by_ordinal = v < 0x10000;
    if (!h) h = (void *)winrun_modules->base;
    if ((uint64_t)h >= BUILTIN_BASE && (uint64_t)h < BUILTIN_BASE + (64ull << 16)) {
        int b = (int)(((uint64_t)h - BUILTIN_BASE) >> 16);
        for (int i = 0; i <= b; i++) if (!win32_dlls[i].dll) { set_error(ERROR_MOD_NOT_FOUND); return NULL; }
        if (by_ordinal) { set_error(ERROR_INVALID_ORDINAL); return NULL; }
        void *p = win32_builtin(&win32_dlls[b], name);
        if (!p) set_error(ERROR_PROC_NOT_FOUND);
        if (!p && winrun_verbose) fprintf(stderr, "winrun: GetProcAddress(%s, %s): not built in\n", win32_dlls[b].dll, name);
        return p;
    }
    WinModule *m = module_of_handle((uint64_t)h);
    if (!m) { set_error(ERROR_MOD_NOT_FOUND); return NULL; }
    return proc_of(m, by_ordinal ? NULL : name, (uint32_t)v, 0);
}

static WINAPI_ void *GetModuleHandleA(const char *name) {
    if (!name) return (void *)winrun_modules->base;
    WinModule *m = find_module(name);
    if (m) return (void *)m->base;
    int b = builtin_index(name);
    if (b >= 0) return (void *)(BUILTIN_BASE + ((uint64_t)b << 16));
    set_error(ERROR_MOD_NOT_FOUND);
    return NULL;
}
static WINAPI_ void *GetModuleHandleW(const uint16_t *name) {
    if (!name) return (void *)winrun_modules->base;
    char *s = narrow(name);
    if (!s) { set_error(ERROR_INVALID_PARAMETER); return NULL; }
    void *h = GetModuleHandleA(s);
    free(s);
    return h;
}
/* windows-console: GetModuleHandleEx. GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS (4): the module that holds the address; otherwise by name. The reference count
 * is not changed (FLAG_UNCHANGED_REFCOUNT, 2) or does not matter (FLAG_PIN, 1, and a module this process keeps anyway); a C runtime asks for "mscoree.dll"
 * at exit and goes on without it. */
static WINAPI_ int GetModuleHandleExA(uint32_t flags, const char *name, void **out) {
    if (!out || (flags & ~7u)) { set_error(ERROR_INVALID_PARAMETER); return 0; }
    *out = NULL;
    if (flags & 4) {
        WinModule *m = winrun_module_at((uint64_t)name);
        if (!m) { set_error(ERROR_MOD_NOT_FOUND); return 0; }
        *out = (void *)m->base;
        return 1;
    }
    *out = GetModuleHandleA(name);
    return *out != NULL;
}
static WINAPI_ int GetModuleHandleExW(uint32_t flags, const uint16_t *name, void **out) {
    if (flags & 4 || !name) return GetModuleHandleExA(flags, (const char *)name, out);
    char *s = narrow(name);
    if (!s) { set_error(ERROR_INVALID_PARAMETER); return 0; }
    int r = GetModuleHandleExA(flags, s, out);
    free(s);
    return r;
}

/* GetModuleFileName: the Windows full path of the file the module was loaded from (phase 2: C:\tmp\win\x.exe for /tmp/win/x.exe, C:\Users\reimu\y.dll for
 * /HumanVillage/reimu/y.dll); too small a buffer gets the truncated name, its size and ERROR_INSUFFICIENT_BUFFER */
static const char *module_path(void *h, char *w, size_t n) {
    WinModule *m = h ? module_of_handle((uint64_t)h) : winrun_modules;
    if (!m) { set_error(ERROR_MOD_NOT_FOUND); return NULL; }
    native_to_win(m->path, w, n);
    return w;
}
static WINAPI_ uint32_t GetModuleFileNameA(void *h, char *buf, uint32_t size) {
    char w[1024];
    const char *p = module_path(h, w, sizeof w);
    if (!p) return 0;
    size_t n = strlen(p);
    if (!size) { set_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
    if (n >= size) { memcpy(buf, p, size - 1); buf[size - 1] = 0; set_error(ERROR_INSUFFICIENT_BUFFER); return size; }
    memcpy(buf, p, n + 1);
    set_error(0);
    return (uint32_t)n;
}
static WINAPI_ uint32_t GetModuleFileNameW(void *h, uint16_t *buf, uint32_t size) {
    char w[1024];
    const char *p = module_path(h, w, sizeof w);
    if (!p) return 0;
    size_t n = strlen(p);                                   /* the paths winrun loads from are ASCII in practice: widened byte by byte */
    if (!size) { set_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
    size_t k = n >= size ? size - 1 : n;
    for (size_t i = 0; i < k; i++) buf[i] = (unsigned char)p[i];
    buf[k] = 0;
    if (n >= size) { set_error(ERROR_INSUFFICIENT_BUFFER); return size; }
    set_error(0);
    return (uint32_t)n;
}

#define X(f) { #f, (void *)f }
const Win32Export modules_kernel32[] = {
    X(LoadLibraryA), X(LoadLibraryW), X(LoadLibraryExA), X(LoadLibraryExW), X(FreeLibrary), X(GetProcAddress), X(GetModuleHandleA), X(GetModuleHandleW),
    X(GetModuleFileNameA), X(GetModuleFileNameW), X(DisableThreadLibraryCalls), X(GetModuleHandleExA), X(GetModuleHandleExW),
    { NULL, NULL },
};
