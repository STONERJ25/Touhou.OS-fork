/* The structures of Windows' structured exception handling that seh.c and the C++ runtime (cxx.c, rtti.c) share (docs/WINDOWS.md, W4 and "C++
 * exceptions and RTTI"): our own declarations from the reference pages of EXCEPTION_RECORD, EXCEPTION_POINTERS and DISPATCHER_CONTEXT on Microsoft Learn
 * and its "x64 exception handling". */
#ifndef WINRUN_SEH_H
#define WINRUN_SEH_H
#include <stdint.h>
#include "unwind.h"

#define WINAPI_ __attribute__((ms_abi))

typedef struct ExcRecord {                      /* EXCEPTION_RECORD (152 bytes on x64) */
    uint32_t code, flags;
    struct ExcRecord *chain;
    uint64_t address;
    uint32_t nparams, pad;
    uint64_t info[15];
} ExcRecord;
_Static_assert(sizeof(ExcRecord) == 152, "EXCEPTION_RECORD is 152 bytes");
typedef struct { ExcRecord *rec; WinContext *ctx; } ExcPointers;
typedef struct DispatcherContext {              /* DISPATCHER_CONTEXT (x64) */
    uint64_t control_pc, image_base;
    const RtFunc *function_entry;
    uint64_t establisher_frame, target_ip;
    WinContext *context;
    void *language_handler;
    const void *handler_data;
    void *history_table;
    uint32_t scope_index, fill;
} DispatcherContext;
_Static_assert(sizeof(DispatcherContext) == 80, "DISPATCHER_CONTEXT is 80 bytes");

enum { ExceptionContinueExecution, ExceptionContinueSearch };
#define EXCEPTION_NONCONTINUABLE     0x01
#define EXCEPTION_UNWINDING          0x02
#define EXCEPTION_EXIT_UNWIND        0x04
#define EXCEPTION_NESTED_CALL        0x10
#define EXCEPTION_TARGET_UNWIND      0x20
#define EXCEPTION_COLLIDED_UNWIND    0x40
#define EXCEPTION_SOFTWARE_ORIGINATE 0x80      /* what Windows 11 sets on a RaiseException (the seh test program prints flags 128) */
#define STATUS_UNWIND_CONSOLIDATE    0x80000029u
#define STATUS_STACK_BUFFER_OVERRUN  0xC0000409u     /* what a fast fail (__fastfail, int 0x29) ends the process with */

/* seh.c, for the C++ runtime */
/* raises an exception from the context ctx (that of a Windows caller), as RaiseException does; returns only into ctx when a handler continues it */
__attribute__((noreturn)) void seh_raise(uint64_t code, uint64_t flags, uint64_t n, const uint64_t *args, WinContext *ctx);
/* RtlUnwindEx from the exception context of the dispatch in progress (what a language-specific handler calls): unwinds to target_frame, then goes on at
 * target_ip with RAX = retval, or as the record says (STATUS_UNWIND_CONSOLIDATE: the callback in info[0] gives the address) */
__attribute__((noreturn)) void seh_unwind(uint64_t target_frame, uint64_t target_ip, ExcRecord *rec, uint64_t retval);
/* calls fn(arg) with a guard: an exception raised inside fn that is not handled below this call is shown to hook(hook_arg, record) on its way out (the
 * C++ runtime ends the process there: an exception that leaves a destructor during unwinding calls std::terminate), then the walk goes on as before */
void seh_guarded(void (*fn)(void *), void *arg, void (*hook)(void *, ExcRecord *), void *hook_arg);
/* inside a consolidation callback: hook(hook_arg, record) is called once if an unwind passes the callback (a C++ catch block left by an exception) */
void seh_consolidation_hook(void (*hook)(void *, ExcRecord *), void *hook_arg);
/* the C++ runtime's bookkeeping of the catch blocks that run, per thread (cxx.c): the stack below rsp is gone (an unwind or a longjmp went above it) */
void cxx_cut(uint64_t rsp);
/* the assembly entry of a Windows call that needs its caller's context (seh.c): r10 = the C function, called as r10(rcx, rdx, r8, r9, &context) */
void seh_capture_call(void);

#endif
