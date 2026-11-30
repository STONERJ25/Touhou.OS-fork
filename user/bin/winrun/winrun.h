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
    const Win32Export *exports, *more, *more2;      /* W4: more lists (seh.c's, modules.c's), or NULL */
} Win32Dll;

extern const Win32Dll win32_dlls[];
extern const Win32Export seh_kernel32[], seh_ntdll[], modules_kernel32[];
void *win32_builtin(const Win32Dll *dll, const char *name);     /* a built-in function by name, or NULL */
void winrun_seh_init(void);             /* seh.c: the signal handlers that turn faults into Windows exceptions */
void **win32_seh_top(void);             /* win32.c: the calling thread's innermost exception dispatch (seh.c) */
extern int winrun_verbose;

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
