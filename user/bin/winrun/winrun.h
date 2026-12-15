/* winrun's own pieces (docs/WINDOWS.md): the loader (load.c), the import resolver (imports.c) and the Win32 layer (win32.c). The Windows types are our own
 * minimal declarations from the Win32 documentation on Microsoft Learn (sizes from the x64 calling convention: BOOL and DWORD are 32 bits, HANDLE is a pointer). */
#ifndef WINRUN_H
#define WINRUN_H
#include <stdint.h>
#include "pe.h"

#define WINAPI __attribute__((ms_abi))

typedef struct {
    const char *name;
    void *fn;
} Win32Export;

typedef struct {
    const char *dll;                    /* as the import table names it, compared without case */
    const Win32Export *exports, *more, *more2, *more3, *more4;      /* W4: more lists (seh.c's, modules.c's; windows-console: crt.c's; windows-proc: proc.c's) */
    int local_first;                    /* windows-cxx: a copy of the DLL next to the program (or in the current directory) is used instead, as on Windows */
} Win32Dll;

extern const Win32Dll win32_dlls[];
extern const Win32Export seh_kernel32[], seh_ntdll[], modules_kernel32[], shell32_exports[], ole32_exports[];

/* paths.c, phase 2 of docs/UNIFIED_ROOT.md: the Windows view of the one tree (drive C: is /, with redirections). Paths are UTF-8 (the A calls' code page). */
enum { WDEV_NONE, WDEV_NUL, WDEV_CON, WDEV_CONIN, WDEV_CONOUT, WDEV_OTHER };    /* the reserved device names */
uint32_t win_full_path(const char *win, char *out, size_t n, char **part, int *dev);   /* GetFullPathName's work: 0 or a Windows error */
uint32_t win_to_native(const char *win, char *out, size_t n, int *dev);             /* 0 or a Windows error; *dev for a device name */
void native_to_win(const char *native, char *out, size_t n);                       /* a native path as a Windows full path */
int win_name_of(const char *native_name, char *out, size_t n);                     /* one name as Windows shows it; 1 when hidden */
uint32_t win_enoent(const char *native);                                           /* ERROR_PATH_NOT_FOUND or ERROR_FILE_NOT_FOUND */
int win_redirects(void);
const char *win_redirect(int i, const char **native);                              /* the Windows name and native place of redirection i */
void winrun_paths_init(void);                                                      /* the profile, its variables and AppData folders */
const char *win_profile(void);
void *win32_builtin(const Win32Dll *dll, const char *name);     /* a built-in function by name, or NULL */
const Win32Dll *win32_dll_named(const char *name);              /* the built-in DLL of that name (api-ms-win-core-*: kernel32), or NULL */
void winrun_seh_init(void);             /* seh.c: the signal handlers that turn faults into Windows exceptions */
void **win32_seh_top(void);             /* win32.c: the calling thread's innermost exception dispatch (seh.c) */
extern int winrun_verbose;

/* Windows-console (2026-12-01): every Windows thread stack has a guard below it, and every thread an alternate signal stack, so that running out of stack
 * is STATUS_STACK_OVERFLOW (seh.c). Below the usable part: WINRUN_STACK_GUARD bytes that the first overflow consumes, and one page that is never usable. */
#define WINRUN_STACK_GUARD (64 * 1024)
#define TEB_DEALLOCATION_STACK 0x1478   /* the TEB's DeallocationStack: the bottom of the whole reservation, guard included */
uint8_t *winrun_stack_alloc(size_t size);       /* win32.c: a stack with its guard; the usable bottom (the top is that plus size), NULL without memory */
void winrun_seh_thread_init(void);      /* seh.c: the calling thread's alternate signal stack */
void winrun_seh_thread_exit(void);
uint64_t *win32_alt_stack(void);        /* win32.c: the calling thread's alternate stack, [0] low and [1] high (0 when it has none) */
/* crt.c: what a Microsoft C runtime asks of kernel32 at start-up and exit (FLS, code pages, locale, processor features...), and advapi32 */
extern const Win32Export crt_kernel32[], advapi32_exports[], ntdll_more[];
void winrun_fls_thread_exit(void);      /* the FLS callbacks of the calling thread's values (at its end) */
uint32_t *win32_last_error(void);       /* win32.c: the calling thread's last error (in its TEB) */
void *win32_new_dummy(void);            /* win32.c: a handle that only CloseHandle accepts (a process token) */

/* windows-proc: other processes (proc.c), the environment in Windows form (paths.c), the built-in msvcrt.dll (msvcrt.c) */
extern const Win32Export proc_kernel32[], msvcrt_exports[], user32_exports[], ws2_32_exports[], crypt32_exports[], security_advapi32[], win32_ntdll[];
void winrun_exit(uint32_t code) __attribute__((noreturn));     /* win32.c: ends the process; a Windows parent learns all 32 bits of code */
void winrun_set_exit_fd(int fd);
extern int winrun_child;                /* paths.c: started by CreateProcess (winrun --cmdline): the inherited variables stay */
int win_split_cmdline(const char *cmd, char ***argv);          /* proc.c: the Windows rules; argc, or -1 without memory (one malloc'd block) */
char *win_env_value(const char *name, size_t nlen, const char *value);     /* paths.c: a variable's value in Windows form, or NULL to keep it */
char *native_env_value(const char *name, size_t nlen, const char *value);  /* paths.c: and back, for a native child */
int win32_fd(void *h);                  /* win32.c: the descriptor behind a file handle, or -1 */
int winrun_dll_is_local(const char *name);
/* windows-cxx: the built-in vcruntime140.dll (cxx.c, rtti.c), vcruntime140_1.dll and ucrtbase.dll (cxx.c) */
extern const Win32Export cxx_vcruntime_exports[], rtti_vcruntime_exports[], cxx_vcruntime1_exports[], cxx_ucrtbase_exports[];      /* modules.c: the program has its own copy of this DLL (loaded, or a file it would load) */
void *win32_file_handle(int fd);        /* win32.c: a new handle owning fd, or NULL (fd closed) */
int win32_close(void *h);               /* win32.c: CloseHandle */
int win32_std_fd(int which);            /* win32.c: the descriptor of standard handle 0, 1 or 2 as SetStdHandle left it */
int win32_process_new(int pid, int exit_fd, int resume_fd, void **hproc, void **hthread);    /* win32.c: the objects of a forked child */
int win32_process_pid(void *h);         /* win32.c: the pid of a running child's handle, or 0 */
int win32_terminate(void *h, uint32_t code);
void win32_set_inherit(void *h, int on);    /* win32.c: HANDLE_FLAG_INHERIT of a handle */
int win32_inherit_list(uint32_t *hv, int *fds, int max);   /* win32.c: the inheritable file handles and their descriptors */
void win32_adopt_handles(const char *spec);
int win32_wait_process(void *h, uint32_t *code);   /* win32.c: waits for a process handle's end; 0, or -1 for another handle */
intptr_t winrun_spawn(int mode, const char *file, const char *const *argv, const char *const *envp, int search, int *err);   /* proc.c: msvcrt's _spawn */  /* win32.c: "handle:descriptor,..." from a parent, at the same handle numbers */
void win32_program_dir(char *out, size_t n);    /* win32.c: the Windows directory of the running program (no trailing \) */
int *win32_crt_errno(void);             /* win32.c: msvcrt's errno of the calling thread */
uint32_t *win32_crt_doserrno(void);
void *win32_cxx_thread(void);           /* win32.c: 64 zeroed bytes per thread for the C++ runtime (cxx.c) */
void *winrun_c_specific_handler(void);  /* seh.c: __C_specific_handler, which msvcrt.dll exports as well */
void winrun_msvcrt_init(void);          /* msvcrt.c: the character table and the three standard streams, before the program runs */
void *winrun_msvcrt_special(const char *name);  /* msvcrt.c: an export that lives elsewhere (__C_specific_handler), or NULL */

/* W4: every image in the process (the program first, then its DLLs), modules.c. */
typedef struct WinModule {
    struct WinModule *next;
    char name[64];                      /* the file's base name: what GetModuleHandle and LoadLibrary compare, without case */
    char *path;
    uint64_t base, size;
    uint32_t entry_rva;
    int is_dll, refs, attached;         /* attached: DllMain(DLL_PROCESS_ATTACH) ran and said yes */
    int no_thread_calls;                /* DisableThreadLibraryCalls */
    int dead;                           /* unloaded: kept in the list (other threads may be walking it without the loader lock), never matched */
    uint32_t pdata_rva, pdata_size;     /* the exception directory: RUNTIME_FUNCTION entries, sorted (SEH, seh.c) */
    uint32_t export_rva, export_size;   /* the export directory (GetProcAddress, a DLL's own imports) */
    int tls_index;                      /* -1: no TLS directory */
    PeTls tls;
} WinModule;
extern WinModule *winrun_modules;
/* registers a mapped image (its headers are read from the mapping); NULL with a reason in err when its TLS directory is damaged */
WinModule *winrun_add_module(const PeImage *pe, uint64_t base, const char *path, int is_dll, char *err, size_t errlen);
WinModule *winrun_module_at(uint64_t addr);             /* the image that holds addr, or NULL */
/* a DLL of the program, loaded if it is not yet (dynamic: LoadLibrary counts it; otherwise it stays); NULL with a reason, *missing when there is no file */
WinModule *winrun_load_dll(const char *name, int dynamic, int *missing, char *err, size_t errlen);
void *winrun_export(WinModule *m, const char *name, uint32_t ordinal);  /* an export by name (or by ordinal when name is NULL), or NULL */
/* static TLS: a thread's block for every module with a TLS directory (its TEB's ThreadLocalStoragePointer), and the callbacks */
void **winrun_tls_array_new(void);                      /* a new thread's array with a fresh block for every module */
void winrun_tls_array_free(void **array);
void winrun_thread_attach(void);                        /* in a new thread, on its Windows stack: TLS callbacks and DllMain with DLL_THREAD_ATTACH */
void winrun_thread_detach(void);                        /* the same with DLL_THREAD_DETACH, once per thread */
void winrun_process_detach(void);                       /* ExitProcess: DLL_PROCESS_DETACH, once */
/* main.c calls the program through this (ms_abi, on the program's stack): the DLLs' and the program's process-attach work, then the entry point */
__attribute__((ms_abi)) uint32_t winrun_process_start(void);
/* win32.c: the lock that guards the handle table and the list of TEBs; the TEB after teb in that list (NULL: the first one) */
void win32_lock(void);
void win32_unlock(void);
uint8_t *win32_next_teb(uint8_t *teb);
uint8_t *win32_cur_teb(void);
int *win32_detached(uint8_t *teb);                      /* the thread already ran its DLL_THREAD_DETACH work */

/* load.c: maps the image (at ImageBase when it can, otherwise elsewhere and relocated). Returns the base or 0 with a reason in err. */
uint64_t winrun_load(const PeImage *pe, char *err, size_t errlen);
/* imports.c: resolves every import of the mapped image; 0, or -1 with a reason (a DLL that is not built in). */
int winrun_resolve(const PeImage *pe, uint8_t *img, char *err, size_t errlen);
/* imports.c: sets the protections the sections ask for, after the imports are written. */
void winrun_protect(const PeImage *pe, uint64_t base);
/* win32.c */
void win32_init(uint64_t image_base, const char *image_path, const char *cmdline, uint64_t stack_lo, uint64_t stack_hi);
void *win32_teb(void);
void win32_gs_ready(int ok);            /* main.c says whether gs: points at the TEBs (then every thread's TEB is found through gs:[0x30]) */
/* main.c: calls fn (an ms_abi function without arguments) on the stack whose top is top; returns what it returns */
uint32_t winrun_call_on_stack(void *fn, void *top);
/* main.c: the same with one argument (rcx): a thread's start routine */
uint32_t winrun_call_on_stack_arg(void *fn, void *arg, void *top);

#endif
