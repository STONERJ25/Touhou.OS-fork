/* Structured exception handling for the programs winrun runs (docs/WINDOWS.md, W4). Written from Microsoft Learn: "x64 exception handling" (the frame
 * walk with RtlLookupFunctionEntry and RtlVirtualUnwind, the language-specific handler and its DISPATCHER_CONTEXT, the unwind with RtlUnwindEx), the
 * reference pages of EXCEPTION_RECORD, CONTEXT, EXCEPTION_POINTERS, RaiseException, RtlUnwindEx, SetUnhandledExceptionFilter,
 * AddVectoredExceptionHandler and the C language's __try/__except/__finally (the filter's three answers, the termination handlers), and the observed
 * behaviour of Windows 11 (tests/win/crtsrc/seh.c). No other implementation was looked at.
 *
 * A hardware exception arrives as a native signal (SIGSEGV, SIGFPE, SIGILL, SIGTRAP, SIGBUS) installed with SA_NATIVE_FAULTS (kernel/sys/signal.c): the
 * handler gets the saved registers of the fault (the kernel's TrapFrame, which sigreturn restores) with the trap number, the error code and the fault
 * address. It builds an EXCEPTION_RECORD and a CONTEXT and dispatches: the vectored handlers first, then every frame from the fault outwards whose unwind
 * information names an exception handler (UNW_FLAG_EHANDLER) is offered the exception through that handler, the language-specific one; a handler that
 * answers "continue execution" has the (perhaps changed) context written back into the TrapFrame. RaiseException dispatches the same way from the
 * context of its caller. When __C_specific_handler finds an __except whose filter says "execute", it calls RtlUnwindEx: from the context of the exception,
 * every frame up to the target one is unwound and its termination handlers run (the __finally blocks, UNW_FLAG_UHANDLER), and then the target's context,
 * with RIP at the __except block and RAX the exception code, is loaded (winrun_restore_context). A dispatch that nobody handles ends at the unhandled
 * exception filter (SetUnhandledExceptionFilter), and then the process ends with the exception code as its status, as on Windows (only the low 8 bits
 * reach a native parent). The walk ends where RIP leaves the program's images (winrun's own frames have no unwind data) or RSP leaves the thread's stack. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/mman.h>
#include "winrun.h"
#include "unwind.h"
#include "seh.h"

typedef int (WINAPI_ *LangHandler)(ExcRecord *, uint64_t frame, WinContext *, DispatcherContext *);
typedef int32_t (WINAPI_ *Filter)(ExcPointers *, uint64_t frame);
typedef void (WINAPI_ *Termination)(uint8_t abnormal, uint64_t frame);
typedef int32_t (WINAPI_ *TopFilter)(ExcPointers *);

#define EXCEPTION_EXECUTE_HANDLER    1
#define EXCEPTION_CONTINUE_SEARCH    0
#define EXCEPTION_CONTINUE_EXECUTION (-1)

#define STATUS_ACCESS_VIOLATION        0xC0000005u
#define STATUS_ILLEGAL_INSTRUCTION     0xC000001Du
#define STATUS_NONCONTINUABLE          0xC0000025u
#define STATUS_UNWIND                  0xC0000027u
#define STATUS_FLOAT_INVALID           0xC0000090u
#define STATUS_INTEGER_DIVIDE_BY_ZERO  0xC0000094u
#define STATUS_PRIVILEGED_INSTRUCTION  0xC0000096u
#define STATUS_FLOAT_MULTIPLE_TRAPS    0xC00002B5u
#define STATUS_DATATYPE_MISALIGNMENT   0x80000002u
#define STATUS_BREAKPOINT              0x80000003u
#define STATUS_SINGLE_STEP             0x80000004u
#define STATUS_STACK_OVERFLOW          0xC00000FDu
#define STATUS_LONGJUMP                0x80000026u

/* SA_NATIVE_FAULTS and SA_NATIVE_ONSTACK: shared/syscall.h (through signal.h) */

/* The exception-handling operations in progress on this thread, innermost first (in the TEB's winrun part): a dispatch, an unwind, the call of a
 * consolidation callback. Each record lives in the frame of the native function doing the work, so it lies above every Windows frame that work called.
 * windows-console: a walk (of a dispatch or of an unwind) that comes up from Windows frames into winrun's own code has reached the operation whose handler,
 * filter or callback those frames belong to, and goes on where that operation stands (resume_walk): this is how an exception raised in a filter, in a
 * termination handler during an unwind (a collided unwind) or in a C++ catch block (run by a consolidation callback) finds the frames above.
 * C++ (docs/WINDOWS.md, "C++ exceptions and RTTI"): OP_GUARD is a call of the C++ runtime (cxx.c: a destructor during unwinding, a copy constructor
 * building a catch object) that an exception must not leave: a dispatch that comes up to it shows the exception to its hook first (std::terminate for a C++
 * exception) and otherwise walks on; an OP_CONSOLIDATE may carry a hook too, called once when an unwind passes it (the C++ catch block it runs is left
 * by an exception: its exception object is destroyed then, between the frames below the catch block and the frame of its function, as on Windows). */
enum { OP_DISPATCH, OP_UNWIND, OP_CONSOLIDATE, OP_GUARD };
typedef struct Op {
    struct Op *prev;
    int kind, depth;
    const WinContext *ctx;      /* OP_DISPATCH: the exception's context; OP_UNWIND: the context of RtlUnwindEx's caller, NULL when winrun started it */
    WinContext *at;             /* the context of the frame whose handler runs now (NULL: none); OP_CONSOLIDATE: the target frame's context */
    struct DispatcherContext *dc;       /* OP_UNWIND: that handler's dispatcher context (its scope index) */
    void (*hook)(void *, ExcRecord *);  /* OP_GUARD, OP_CONSOLIDATE: see above */
    void *hook_arg;
    int hooked;                 /* OP_CONSOLIDATE: the hook ran */
} Op;
#define TOP (*(Op **)win32_seh_top())

void winrun_restore_context(const WinContext *ctx) __attribute__((noreturn));

static void fatal(const char *what) {
    fflush(NULL);
    fprintf(stderr, "winrun: exception handling: %s\n", what);
    _exit(127);
}

static void stack_bounds(uint64_t *lo, uint64_t *hi) {
    uint8_t *teb = win32_cur_teb();
    *hi = *(uint64_t *)(teb + 0x08);            /* StackBase */
    *lo = *(uint64_t *)(teb + 0x10);            /* StackLimit */
}

/* One frame of the walk: ctx goes from the frame at its RIP to that frame's caller. 0 at the end: RIP outside the images, RSP outside the stack, unwind
 * data that does not hold. */
typedef struct { WinModule *m; const RtFunc *fe; uint64_t pc, frame; uint32_t hrva, drva; } Frame;
static int step(WinContext *ctx, unsigned type, Frame *f, uint64_t lo, uint64_t hi) {
    memset(f, 0, sizeof *f);
    f->pc = ctx->rip;
    f->m = winrun_module_at(f->pc);
    uint64_t sp = ctx->r[REG_RSP];
    if (!f->m || sp < lo || sp + 8 > hi || (sp & 7)) return 0;
    const uint8_t *img = (const uint8_t *)f->m->base;
    f->fe = uw_lookup(img, (uint32_t)f->m->size, f->m->pdata_rva, f->m->pdata_size, (uint32_t)(f->pc - f->m->base));
    if (!f->fe) {                               /* a leaf function: no frame of its own, the return address is at RSP */
        f->frame = sp;
        ctx->rip = *(uint64_t *)sp;
        ctx->r[REG_RSP] = sp + 8;
        return 1;
    }
    char err[160];
    if (uw_unwind(img, (uint32_t)f->m->size, f->m->base, f->pc, f->fe, ctx, type, &f->hrva, &f->drva, &f->frame, err, sizeof err)) {
        if (winrun_verbose) fprintf(stderr, "winrun: unwind in %s: %s\n", f->m->name, err);
        return 0;
    }
    return f->frame >= lo && f->frame < hi;
}

/* ------------------------------------------------------------------ vectored handlers, the unhandled exception filter, the error mode */

typedef struct VecNode { struct VecNode *next; TopFilter fn; } VecNode;
static VecNode *g_vec;
static pthread_mutex_t g_vec_lock = PTHREAD_MUTEX_INITIALIZER;
static TopFilter g_top_filter;
static uint32_t g_error_mode;

static WINAPI_ void *AddVectoredExceptionHandler(uint32_t first, TopFilter fn) {
    VecNode *v = malloc(sizeof *v);
    if (!v) return NULL;
    v->fn = fn;
    pthread_mutex_lock(&g_vec_lock);
    VecNode **p = &g_vec;
    if (!first) while (*p) p = &(*p)->next;
    v->next = *p;
    *p = v;
    pthread_mutex_unlock(&g_vec_lock);
    return v;
}
static WINAPI_ uint32_t RemoveVectoredExceptionHandler(void *h) {
    pthread_mutex_lock(&g_vec_lock);
    for (VecNode **p = &g_vec; *p; p = &(*p)->next)
        if (*p == h) { *p = (*p)->next; pthread_mutex_unlock(&g_vec_lock); free(h); return 1; }
    pthread_mutex_unlock(&g_vec_lock);
    return 0;
}
static WINAPI_ TopFilter SetUnhandledExceptionFilter(TopFilter f) { TopFilter old = g_top_filter; g_top_filter = f; return old; }
/* windows-console: UnhandledExceptionFilter, which a C runtime calls itself before it ends the process (abort, a failed security check): the program's
 * own top-level filter decides if there is one; otherwise EXCEPTION_EXECUTE_HANDLER (1): nobody debugs this process, the caller ends it. */
static WINAPI_ int32_t UnhandledExceptionFilter(ExcPointers *ep) {
    if (g_top_filter) {
        int32_t r = g_top_filter(ep);
        if (r == EXCEPTION_CONTINUE_EXECUTION || r == EXCEPTION_EXECUTE_HANDLER) return r;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}
static WINAPI_ uint32_t SetErrorMode(uint32_t mode) { uint32_t old = g_error_mode; g_error_mode = mode; return old; }
static WINAPI_ uint32_t GetErrorMode(void) { return g_error_mode; }

/* 1 when a vectored handler answered "continue execution" */
static int vectored(ExcRecord *rec, WinContext *ctx) {
    TopFilter fns[64];
    int n = 0;
    pthread_mutex_lock(&g_vec_lock);
    for (VecNode *v = g_vec; v && n < 64; v = v->next) fns[n++] = v->fn;
    pthread_mutex_unlock(&g_vec_lock);
    ExcPointers ep = { rec, ctx };
    for (int i = 0; i < n; i++) if (fns[i](&ep) == EXCEPTION_CONTINUE_EXECUTION) return 1;
    return 0;
}

static const char *code_name(uint32_t c) {
    switch (c) {
    case STATUS_ACCESS_VIOLATION: return "access violation";
    case STATUS_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case STATUS_INTEGER_DIVIDE_BY_ZERO: return "integer division by zero";
    case STATUS_PRIVILEGED_INSTRUCTION: return "privileged instruction";
    case STATUS_BREAKPOINT: return "breakpoint";
    case STATUS_NONCONTINUABLE: return "noncontinuable exception";
    case STATUS_STACK_OVERFLOW: return "stack overflow";
    case 0xE06D7363u: return "C++ exception";
    }
    return "exception";
}

static int walk_unwind(WinContext *ctx, uint64_t target_frame, uint64_t target_ip, ExcRecord *rec, Op *u);

/* Nobody handled it: the unhandled exception filter may still continue execution (returns); otherwise every frame is unwound (the termination handlers
 * and the C++ destructors run: Windows 11 does that before the process ends, tests/win/cxxsrc/eh.cpp "unhandled"), and the process ends with the code,
 * without DLL_PROCESS_DETACH, as a Windows process does. */
static void unhandled(ExcRecord *rec, WinContext *ctx) {
    if (g_top_filter) {
        ExcPointers ep = { rec, ctx };
        if (g_top_filter(&ep) == EXCEPTION_CONTINUE_EXECUTION) return;
    }
    if (!(rec->flags & EXCEPTION_UNWINDING)) {
        Op u = { TOP, OP_UNWIND, TOP ? TOP->depth + 1 : 0, NULL, NULL, NULL, NULL, NULL, 0 };
        if (u.depth <= 32) {
            WinContext c = *ctx;
            rec->flags |= EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND;
            TOP = &u;
            walk_unwind(&c, 0, 0, rec, &u);
            TOP = u.prev;
        }
    }
    fflush(NULL);
    fprintf(stderr, "winrun: unhandled exception 0x%08x (%s) at 0x%llx\n", rec->code, code_name(rec->code), (unsigned long long)rec->address);
    if (winrun_verbose) {                       /* where it came from: a call through a null pointer leaves its return address at RSP */
        uint64_t sp = ctx->r[REG_RSP], lo, hi;
        stack_bounds(&lo, &hi);
        fprintf(stderr, "winrun: rsp 0x%llx", (unsigned long long)sp);
        if (sp >= lo && sp + 8 <= hi) fprintf(stderr, ", [rsp] 0x%llx", (unsigned long long)*(uint64_t *)sp);
        for (int i = 0; i < 16; i++) fprintf(stderr, "%s%d=%llx", i % 8 ? " " : "\nwinrun: r", i, (unsigned long long)ctx->r[i]);
        fprintf(stderr, "\n");
    }
    winrun_exit(rec->code);
}

/* ------------------------------------------------------------------ the dispatch */

/* windows-console: a walk met winrun's own code at cur, coming up from Windows frames. The innermost operation whose record lies above cur's RSP is the one
 * those frames were called by; the walk goes on where it stands, as Windows' dispatcher does through the handlers of its own frames (Microsoft Learn's
 * "x64 exception handling": nested exceptions and collided unwinds; the cases below are what Windows 11 does in tests/win/crtsrc/console.c):
 *   a dispatch (search) meets a dispatch: the frame that operation was offering is offered this exception too, flagged EXCEPTION_NESTED_CALL; the frames
 *     below it already had their say;
 *   a dispatch meets an unwind: it goes on at the caller of RtlUnwindEx, or, for an unwind winrun's __C_specific_handler started, at the dispatch that
 *     called that handler;
 *   an unwind meets a dispatch: it goes on from that dispatch's exception context: the frames between that fault and the target are unwound as well;
 *   an unwind meets an unwind (a collided unwind): it goes on at the frame the other unwind was in, with its scope index (the termination handlers that
 *     already ran stay done), and the other unwind is abandoned;
 *   either meets a consolidation callback: it goes on at the target frame of that unwind, as if the callback had been called from there;
 *   a dispatch meets a guarded call of the C++ runtime: its hook sees the exception (and may end the process), then the walk looks further.
 * 0 when there is no such operation (the walk ends there, as before). */
static int resume_walk(WinContext *cur, const Op *self, int unwinding, ExcRecord *rec, uint32_t *scope) {
    for (Op *o = self->prev; o; o = o->prev) {
        if ((uint64_t)o <= cur->r[REG_RSP]) continue;
        switch (o->kind) {
        case OP_DISPATCH:
            if (unwinding) { *cur = *o->ctx; return 1; }
            if (!o->at) return 0;               /* a vectored handler or the unhandled filter: not a frame's */
            *cur = *o->at;
            rec->flags |= EXCEPTION_NESTED_CALL;
            return 1;
        case OP_UNWIND:
            if (unwinding) {
                if (!o->at) return 0;
                *cur = *o->at;
                if (scope) *scope = o->dc ? o->dc->scope_index : 0;
                rec->flags |= EXCEPTION_COLLIDED_UNWIND;
                return 1;
            }
            if (o->ctx) { *cur = *o->ctx; return 1; }
            continue;                           /* started by __C_specific_handler: the dispatch around it decides */
        case OP_CONSOLIDATE:
            if (unwinding && o->hook && !o->hooked) {
                o->hooked = 1;
                o->hook(o->hook_arg, rec);
            }
            *cur = *o->at;
            return 1;
        case OP_GUARD:
            if (!unwinding && o->hook) o->hook(o->hook_arg, rec);
            continue;
        }
    }
    return 0;
}

/* 1 when a handler answered "continue execution" (ctx holds the context to go on with), 0 when no frame handled it */
static int dispatch(ExcRecord *rec, WinContext *ctx) {
    Op d = { TOP, OP_DISPATCH, TOP ? TOP->depth + 1 : 0, ctx, NULL, NULL, NULL, NULL, 0 };
    if (d.depth > 32) fatal("exceptions nested more than 32 deep");
    TOP = &d;
    if (vectored(rec, ctx)) { TOP = d.prev; return 1; }
    uint64_t lo, hi;
    stack_bounds(&lo, &hi);
    WinContext cur = *ctx, at;
    int handled = 0, walked = 0;
    for (int n = 0; n < 1000000; n++) {
        Frame f;
        at = cur;                               /* the frame about to be offered */
        if (!step(&cur, UNW_FLAG_EHANDLER, &f, lo, hi)) {
            if (walked && !winrun_module_at(at.rip) && resume_walk(&cur, &d, 0, rec, NULL)) continue;
            break;
        }
        walked = 1;
        if (!f.hrva) continue;
        DispatcherContext dc = { f.pc, f.m->base, f.fe, f.frame, 0, &cur, (void *)(f.m->base + f.hrva), (const void *)(f.m->base + f.drva), NULL, 0, 0 };
        d.at = &at;
        int r = ((LangHandler)(f.m->base + f.hrva))(rec, f.frame, ctx, &dc);
        d.at = NULL;
        if (r == ExceptionContinueExecution) { handled = 1; break; }
    }
    TOP = d.prev;
    return handled;
}

/* dispatches and, when a handler continues execution, checks that the exception allows it (else STATUS_NONCONTINUABLE_EXCEPTION is raised) */
static void dispatch_or_end(ExcRecord *rec, WinContext *ctx) {
    if (!dispatch(rec, ctx)) { unhandled(rec, ctx); return; }
    if (rec->flags & EXCEPTION_NONCONTINUABLE) {
        ExcRecord r = { STATUS_NONCONTINUABLE, EXCEPTION_NONCONTINUABLE, rec, ctx->rip, 0, 0, { 0 } };
        if (!dispatch(&r, ctx)) unhandled(&r, ctx);
        fatal("a handler continued a noncontinuable exception");
    }
}

/* RtlRestoreContext's work, and the end of every unwind (windows-console): STATUS_LONGJUMP takes the nonvolatile registers, RSP, RIP, MXCSR, the x87
 * control word and xmm6-xmm15 from the _JUMP_BUFFER in ExceptionInformation[0] (setjmp.h's layout: Frame, Rbx, Rsp, Rbp, Rsi, Rdi, R12-R15, Rip, MxCsr,
 * FpCsr, Spare, Xmm6-Xmm15), which is how a C runtime's longjmp goes on after RtlUnwind ran the termination handlers; STATUS_UNWIND_CONSOLIDATE calls the
 * callback in ExceptionInformation[0] with the record (a C++ runtime's catch block runs inside it), on the stack below the target frame, and goes on at
 * the address it returns. Windows 11 behaves that way in tests/win/crtsrc/console.c. */
static __attribute__((noreturn)) void restore_with(WinContext *ctx, ExcRecord *rec) {
    cxx_cut(ctx->r[REG_RSP]);                   /* C++: the catch blocks whose frames lie below the new RSP are over (cxx.c) */
    if (rec && rec->code == STATUS_LONGJUMP && rec->nparams >= 1 && rec->info[0]) {
        const uint64_t *jb = (const uint64_t *)rec->info[0];
        ctx->r[REG_RBX] = jb[1]; ctx->r[REG_RSP] = jb[2]; ctx->r[REG_RBP] = jb[3]; ctx->r[REG_RSI] = jb[4]; ctx->r[REG_RDI] = jb[5];
        for (int i = 0; i < 4; i++) ctx->r[12 + i] = jb[6 + i];
        ctx->rip = jb[10];
        uint32_t mx = (uint32_t)jb[11];
        uint16_t fcw = (uint16_t)(jb[11] >> 32);
        ctx->mxcsr = mx;
        memcpy(ctx->fxsave + 24, &mx, 4);
        memcpy(ctx->fxsave, &fcw, 2);
        memcpy(ctx->fxsave + 160 + 6 * 16, jb + 12, 10 * 16);
    } else if (rec && rec->code == STATUS_UNWIND_CONSOLIDATE && rec->nparams >= 1 && rec->info[0]) {
        Op c = { TOP, OP_CONSOLIDATE, TOP ? TOP->depth + 1 : 0, NULL, ctx, NULL, NULL, NULL, 0 };
        TOP = &c;
        void *next = ((void *(WINAPI_ *)(ExcRecord *))rec->info[0])(rec);
        TOP = c.prev;
        ctx->rip = (uint64_t)next;
    }
    winrun_restore_context(ctx);
}

/* The frames of an unwind, from ctx outwards: every frame's UNW_FLAG_UHANDLER handler is called with EXCEPTION_UNWINDING (and EXCEPTION_TARGET_UNWIND in the
 * target frame). 1 when the target frame was reached (ctx is then its context); 0 when the walk ended first, which an exit unwind (target_frame 0) expects.
 * A walk that reaches winrun's own code goes on through the operations in progress (resume_walk). */
static int walk_unwind(WinContext *ctx, uint64_t target_frame, uint64_t target_ip, ExcRecord *rec, Op *u) {
    uint64_t lo, hi;
    stack_bounds(&lo, &hi);
    uint32_t scope = 0;
    int walked = 0;
    for (;;) {
        WinContext next = *ctx;
        Frame f;
        if (!step(&next, UNW_FLAG_UHANDLER, &f, lo, hi)) {
            if (walked && !winrun_module_at(ctx->rip) && resume_walk(ctx, u, 1, rec, &scope)) continue;
            return 0;
        }
        walked = 1;
        if (target_frame && f.frame > target_frame) return 0;
        if (f.frame == target_frame) rec->flags |= EXCEPTION_TARGET_UNWIND;
        if (f.hrva) {
            DispatcherContext dc = { f.pc, f.m->base, f.fe, f.frame, target_ip, ctx, (void *)(f.m->base + f.hrva), (const void *)(f.m->base + f.drva), NULL,
                                     scope, 0 };
            u->at = ctx;
            u->dc = &dc;
            ((LangHandler)(f.m->base + f.hrva))(rec, f.frame, ctx, &dc);
            u->at = NULL;
            u->dc = NULL;
        }
        scope = 0;
        if (f.frame == target_frame) return 1;
        *ctx = next;
    }
}

/* RtlUnwindEx's work: unwinds from the caller's context (or, for the unwind __C_specific_handler starts, from the exception context of the dispatch that
 * called it) up to the frame target_frame, running the termination handlers on the way, and continues there at target_ip with RAX = retval. */
static __attribute__((noreturn)) void do_unwind(uint64_t target_frame, uint64_t target_ip, ExcRecord *rec, uint64_t retval, const WinContext *caller) {
    WinContext ctx;
    const Op *d = TOP;
    while (d && d->kind != OP_DISPATCH) d = d->prev;
    if (caller) ctx = *caller;
    else if (d) ctx = *d->ctx;
    else fatal("RtlUnwindEx outside a dispatch");
    ExcRecord local;
    if (!rec) {
        memset(&local, 0, sizeof local);
        local.code = STATUS_UNWIND;
        local.address = ctx.rip;
        rec = &local;
    }
    rec->flags |= EXCEPTION_UNWINDING | (target_frame ? 0 : EXCEPTION_EXIT_UNWIND);
    Op u = { TOP, OP_UNWIND, TOP ? TOP->depth + 1 : 0, caller, NULL, NULL, NULL, NULL, 0 };
    if (u.depth > 32) fatal("exceptions nested more than 32 deep");
    TOP = &u;
    if (!walk_unwind(&ctx, target_frame, target_ip, rec, &u)) fatal("RtlUnwindEx: the target frame is not on the stack");
    ctx.r[REG_RAX] = retval;
    ctx.rip = target_ip;
    while (TOP && (uint64_t)TOP < ctx.r[REG_RSP]) TOP = TOP->prev;         /* the operations below the target frame are over (this one too) */
    restore_with(&ctx, rec);
}

/* C++ (cxx.c): the unwind a language-specific handler starts, from the exception context of the dispatch in progress */
__attribute__((noreturn)) void seh_unwind(uint64_t target_frame, uint64_t target_ip, ExcRecord *rec, uint64_t retval) {
    do_unwind(target_frame, target_ip, rec, retval, NULL);
}

/* C++ (cxx.c): fn(arg) as a guarded call (OP_GUARD, above) */
void seh_guarded(void (*fn)(void *), void *arg, void (*hook)(void *, ExcRecord *), void *hook_arg) {
    Op g = { TOP, OP_GUARD, TOP ? TOP->depth : 0, NULL, NULL, NULL, hook, hook_arg, 0 };
    TOP = &g;
    fn(arg);
    TOP = g.prev;
}

/* C++ (cxx.c): the hook of the consolidation callback that runs now (the innermost operation) */
void seh_consolidation_hook(void (*hook)(void *, ExcRecord *), void *hook_arg) {
    Op *c = TOP;
    if (!c || c->kind != OP_CONSOLIDATE) fatal("a consolidation hook outside a consolidation callback");
    c->hook = hook;
    c->hook_arg = hook_arg;
}

/* __C_specific_handler: the language-specific handler of C's __try. Its data is a scope table: a count, then (BeginAddress, EndAddress, HandlerAddress,
 * JumpTarget) RVAs, innermost scope first. A JumpTarget of 0 is a __finally (HandlerAddress its termination handler); otherwise an __except whose
 * filter is HandlerAddress (1: the constant EXCEPTION_EXECUTE_HANDLER). */
static WINAPI_ int C_specific_handler(ExcRecord *rec, uint64_t frame, WinContext *ctx, DispatcherContext *dc);
void *winrun_c_specific_handler(void) { return (void *)C_specific_handler; }      /* windows-proc: msvcrt.dll exports it too (msvcrt.c) */
static WINAPI_ int C_specific_handler(ExcRecord *rec, uint64_t frame, WinContext *ctx, DispatcherContext *dc) {
    uint64_t base = dc->image_base;
    WinModule *m = winrun_module_at(base);
    const uint8_t *t = dc->handler_data;
    if (!m || (uint64_t)t < m->base || (uint64_t)t + 4 > m->base + m->size) return ExceptionContinueSearch;
    uint32_t count = *(const uint32_t *)t;
    if ((uint64_t)t + 4 + 16ull * count > m->base + m->size) return ExceptionContinueSearch;
    const uint32_t *s = (const uint32_t *)(t + 4);
    uint32_t pc = (uint32_t)(dc->control_pc - base);
    if (!(rec->flags & (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND))) {
        for (uint32_t i = dc->scope_index; i < count; i++) {
            const uint32_t *e = s + 4 * i;
            if (pc < e[0] || pc >= e[1] || !e[3]) continue;
            int32_t f;
            if (e[2] == 1) f = EXCEPTION_EXECUTE_HANDLER;
            else { ExcPointers ep = { rec, ctx }; f = ((Filter)(base + e[2]))(&ep, frame); }
            if (f < 0) return ExceptionContinueExecution;
            if (f > 0) do_unwind(frame, base + e[3], rec, rec->code, NULL);
        }
        return ExceptionContinueSearch;
    }
    uint32_t target = (uint32_t)(dc->target_ip - base);
    for (uint32_t i = dc->scope_index; i < count; i++) {
        const uint32_t *e = s + 4 * i;
        if (pc < e[0] || pc >= e[1]) continue;
        if ((rec->flags & EXCEPTION_TARGET_UNWIND) && e[3] && e[3] == target) break;      /* the __except the unwind goes to: the scopes outside it stay */
        if (!e[3]) {
            dc->scope_index = i + 1;
            ((Termination)(base + e[2]))(1, frame);
        }
    }
    return ExceptionContinueSearch;
}

/* ------------------------------------------------------------------ hardware exceptions */

/* the kernel's TrapFrame (kernel/include/arch.h), as the native signal frame holds it */
enum { TF_R15, TF_R14, TF_R13, TF_R12, TF_R11, TF_R10, TF_R9, TF_R8, TF_RDI, TF_RSI, TF_RBP, TF_RBX, TF_RDX, TF_RCX, TF_RAX, TF_VECTOR, TF_ERROR,
       TF_RIP, TF_CS, TF_RFLAGS, TF_RSP, TF_SS };
static const int tf_of_reg[16] = { TF_RAX, TF_RCX, TF_RDX, TF_RBX, TF_RSP, TF_RBP, TF_RSI, TF_RDI, TF_R8, TF_R9, TF_R10, TF_R11, TF_R12, TF_R13, TF_R14, TF_R15 };
#define FLAGS_USER 0xCD5u                       /* CF PF AF ZF SF DF OF: what a context may change */

static int privileged(uint64_t rip) {
    if (!winrun_module_at(rip) || !winrun_module_at(rip + 1)) return 0;
    const uint8_t *p = (const uint8_t *)rip;
    if (*p == 0xF4 || *p == 0xFA || *p == 0xFB || (*p >= 0xE4 && *p <= 0xE7) || (*p >= 0xEC && *p <= 0xEF)) return 1;     /* hlt cli sti in out */
    return p[0] == 0x0F && (p[1] == 0x01 || p[1] == 0x06 || (p[1] >= 0x20 && p[1] <= 0x23) || p[1] == 0x30 || p[1] == 0x32 || p[1] == 0x09);
}

/* windows-console: 1 when addr is in the guard of the calling thread's stack (winrun_stack_alloc): only the fault that consumes the guard can be there */
static int in_guard(uint64_t addr) {
    uint64_t bottom = *(uint64_t *)(win32_cur_teb() + TEB_DEALLOCATION_STACK);
    return bottom && addr >= bottom + 4096 && addr < bottom + 4096 + WINRUN_STACK_GUARD;
}

static void record_of_trap(ExcRecord *r, WinContext *c, int sig, uint64_t vector, uint64_t error, uint64_t addr) {
    memset(r, 0, sizeof *r);
    r->address = c->rip;
    switch (vector) {
    case 14:                                    /* #PF: read (0), write (1) or execute (8), and the address */
        r->code = in_guard(addr) ? STATUS_STACK_OVERFLOW : STATUS_ACCESS_VIOLATION;
        r->nparams = 2;
        r->info[0] = (error & 16) ? 8 : (error & 2) ? 1 : 0;
        r->info[1] = addr;
        return;
    case 10: case 11: case 12: case 13:         /* #GP and friends: a privileged instruction, or an access through a non-canonical address */
        if (privileged(c->rip)) { r->code = STATUS_PRIVILEGED_INSTRUCTION; return; }
        r->code = STATUS_ACCESS_VIOLATION;
        r->nparams = 2;
        r->info[1] = ~0ull;
        return;
    case 0: r->code = STATUS_INTEGER_DIVIDE_BY_ZERO; return;
    case 6: r->code = STATUS_ILLEGAL_INSTRUCTION; return;
    case 3:                                     /* int3: Windows reports the int3 itself, in the record and in the context */
        c->rip--;
        r->address = c->rip;
        r->code = STATUS_BREAKPOINT;
        r->nparams = 1;
        return;
    case 1: r->code = STATUS_SINGLE_STEP; return;
    case 16: r->code = STATUS_FLOAT_INVALID; return;
    case 17: r->code = STATUS_DATATYPE_MISALIGNMENT; return;
    case 19: r->code = STATUS_FLOAT_MULTIPLE_TRAPS; return;
    }
    /* a signal that was sent, not a fault */
    r->code = sig == SIGILL ? STATUS_ILLEGAL_INSTRUCTION : sig == SIGFPE ? STATUS_INTEGER_DIVIDE_BY_ZERO : sig == SIGTRAP ? STATUS_BREAKPOINT : STATUS_ACCESS_VIOLATION;
}

/* called by winrun_seh_signal (below) with the signal's saved TrapFrame, the fault address and the FXSAVE image of the moment of the fault */
void seh_on_signal(int sig, uint64_t *tf, uint64_t addr, uint8_t *fx) {
    sigset_t s = (1u << SIGSEGV) | (1u << SIGBUS) | (1u << SIGILL) | (1u << SIGFPE) | (1u << SIGTRAP);
    sigprocmask(SIG_UNBLOCK, &s, NULL);         /* a filter or a handler may fault in its turn, and an unwind leaves this handler without sigreturn */
    WinContext ctx;
    memset(&ctx, 0, sizeof ctx);
    for (int i = 0; i < 16; i++) ctx.r[i] = tf[tf_of_reg[i]];
    ctx.rip = tf[TF_RIP];
    ctx.eflags = (uint32_t)tf[TF_RFLAGS];
    ctx.flags = 0x10000F;                       /* CONTEXT_AMD64 | CONTROL | INTEGER | SEGMENTS | FLOATING_POINT */
    ctx.cs = 0x33;
    ctx.ds = ctx.es = ctx.ss = ctx.gs = 0x2B;
    ctx.fs = 0x53;
    memcpy(ctx.fxsave, fx, 512);
    memcpy(&ctx.mxcsr, fx + 24, 4);
    /* windows-console: a fast fail (__fastfail: int 0x29, ecx the reason) is no exception: the process ends at once with STATUS_STACK_BUFFER_OVERRUN, as
     * Microsoft documents for __fastfail; no handler is asked. The int 0x29 of ring 3 arrives as #GP. */
    if (tf[TF_VECTOR] == 13 && winrun_module_at(ctx.rip) && winrun_module_at(ctx.rip + 1) && ((uint8_t *)ctx.rip)[0] == 0xCD && ((uint8_t *)ctx.rip)[1] == 0x29) {
        fflush(NULL);
        fprintf(stderr, "winrun: fast fail (code %llu) at 0x%llx\n", (unsigned long long)ctx.r[REG_RCX], (unsigned long long)ctx.rip);
        winrun_exit(STATUS_STACK_BUFFER_OVERRUN);
    }
    ExcRecord rec;
    record_of_trap(&rec, &ctx, sig, tf[TF_VECTOR], tf[TF_ERROR], addr);
    if (winrun_verbose) fprintf(stderr, "winrun: exception 0x%08x at 0x%llx\n", rec.code, (unsigned long long)rec.address);
    dispatch_or_end(&rec, &ctx);
    for (int i = 0; i < 16; i++) tf[tf_of_reg[i]] = ctx.r[i];
    tf[TF_RIP] = ctx.rip;
    tf[TF_RFLAGS] = (tf[TF_RFLAGS] & ~(uint64_t)FLAGS_USER) | (ctx.eflags & FLAGS_USER);
    memcpy(fx, ctx.fxsave, 512);
}

/* windows-console: the stack an exception is dispatched on. The kernel puts the signal frame on the thread's alternate stack (SA_NATIVE_ONSTACK), so that a
 * fault of a thread that has run out of stack still arrives; winrun_seh_signal (below) asks this function, still on the alternate stack, where to go on:
 *   - a fault in the guard of the thread's stack is STATUS_STACK_OVERFLOW: the guard becomes usable (Windows consumes its guard page the same way: the next
 *     overflow has no guard left) and the dispatch runs there, below the faulting RSP; a fault in the last page below it ends the process, as on Windows
 *     a thread that overflows its stack again without restoring the guard ends it;
 *   - any other fault of a thread on its own stack is dispatched on that stack below the faulting RSP (and its red zone), as before: the handlers, the
 *     dispatch records and the frames they unwind to stay on one stack, and the alternate stack is free again for a fault in a filter;
 *   - a fault on another stack (the alternate stack itself) stays where the kernel put it (0).
 * Without an alternate stack (a kernel without SYS_sigaltstack) the handler already runs below the faulting RSP: 0, stay. */
uint64_t seh_signal_stack(const uint64_t *tf, uint64_t addr, int sig) {
    uint64_t here = (uint64_t)__builtin_frame_address(0), *alt = win32_alt_stack();
    if (!alt[1] || here < alt[0] || here >= alt[1]) return 0;
    uint8_t *teb = win32_cur_teb();
    uint64_t top = *(uint64_t *)(teb + 0x08), limit = *(uint64_t *)(teb + 0x10), bottom = *(uint64_t *)(teb + TEB_DEALLOCATION_STACK);
    uint64_t rsp = tf[TF_RSP];
    if (sig == SIGSEGV && tf[TF_VECTOR] == 14 && bottom && addr >= bottom && addr < top) {
        if (addr < bottom + 4096 || limit <= bottom + 4096) {
            fflush(NULL);
            fprintf(stderr, "winrun: the stack is exhausted (a second stack overflow without a guard left) at 0x%llx\n", (unsigned long long)tf[TF_RIP]);
            winrun_exit(STATUS_ACCESS_VIOLATION);        /* what Windows 11 ends such a process with (tests/win/crtsrc/console.c "twice") */
        }
        if (addr < limit) {                     /* the guard: consumed */
            mprotect((void *)(bottom + 4096), limit - (bottom + 4096), PROT_READ | PROT_WRITE);
            *(uint64_t *)(teb + 0x10) = bottom + 4096;
            limit = bottom + 4096;
        }
    }
    if (rsp <= limit || rsp > top) return 0;
    return (rsp - 128) & ~15ull;
}

/* the calling thread's alternate signal stack (main.c for the first thread, CreateThread's threads in win32.c); none when the kernel lacks the call */
#define ALT_STACK_SIZE (64 * 1024)
void winrun_seh_thread_init(void) {
    uint64_t *alt = win32_alt_stack();
    void *m = mmap(NULL, ALT_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"((long)SYS_sigaltstack), "D"((long)m), "S"((long)ALT_STACK_SIZE) : "rcx", "r11", "memory");
    if (r < 0) { munmap(m, ALT_STACK_SIZE); if (winrun_verbose) fprintf(stderr, "winrun: no SYS_sigaltstack: a stack overflow ends the program\n"); return; }
    alt[0] = (uint64_t)m;
    alt[1] = (uint64_t)m + ALT_STACK_SIZE;
}
void winrun_seh_thread_exit(void) {
    uint64_t *alt = win32_alt_stack();
    if (!alt[1]) return;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"((long)SYS_sigaltstack), "D"(0L), "S"(0L) : "rcx", "r11", "memory");
    munmap((void *)alt[0], ALT_STACK_SIZE);
    alt[0] = alt[1] = 0;
}

/* ------------------------------------------------------------------ RaiseException, RtlUnwindEx: entered through seh_capture_call (below) */

__attribute__((noreturn)) void seh_raise(uint64_t code, uint64_t flags, uint64_t n, const uint64_t *args, WinContext *ctx) {
    ExcRecord rec;
    memset(&rec, 0, sizeof rec);
    rec.code = (uint32_t)code;
    rec.flags = ((uint32_t)flags & EXCEPTION_NONCONTINUABLE) | EXCEPTION_SOFTWARE_ORIGINATE;
    rec.address = ctx->rip;
    if (args) {
        rec.nparams = (uint32_t)(n > 15 ? 15 : n);
        for (uint32_t i = 0; i < rec.nparams; i++) rec.info[i] = args[i];
    }
    dispatch_or_end(&rec, ctx);
    winrun_restore_context(ctx);                /* continued: back in the caller, with what the handler changed */
}

__attribute__((noreturn)) void seh_rtl_raise(ExcRecord *rec, uint64_t b, uint64_t c, uint64_t d, WinContext *ctx) {
    (void)b; (void)c; (void)d;
    if (!rec->address) rec->address = ctx->rip;
    dispatch_or_end(rec, ctx);
    winrun_restore_context(ctx);
}

__attribute__((noreturn)) void seh_unwind_api(uint64_t frame, uint64_t ip, ExcRecord *rec, uint64_t retval, WinContext *ctx) {
    do_unwind(frame, ip, rec, retval, ctx);
}

/* ------------------------------------------------------------------ the unwinder for the program */

static WINAPI_ const RtFunc *RtlLookupFunctionEntry(uint64_t pc, uint64_t *base, void *history) {
    WinModule *m = winrun_module_at(pc);
    if (!m) return NULL;
    const RtFunc *fe = uw_lookup((const uint8_t *)m->base, (uint32_t)m->size, m->pdata_rva, m->pdata_size, (uint32_t)(pc - m->base));
    if (fe && base) *base = m->base;
    return fe;
}
static WINAPI_ void *RtlVirtualUnwind(uint32_t type, uint64_t base, uint64_t pc, const RtFunc *fe, WinContext *ctx, void **data, uint64_t *frame, void *ptrs) {
    WinModule *m = winrun_module_at(base);
    uint32_t hrva = 0, drva = 0;
    uint64_t fr = 0;
    char err[160];
    if (data) *data = NULL;
    if (!m || !fe || uw_unwind((const uint8_t *)m->base, (uint32_t)m->size, m->base, pc, fe, ctx, type, &hrva, &drva, &fr, err, sizeof err)) return NULL;
    if (frame) *frame = fr;
    if (!hrva) return NULL;
    if (data) *data = (void *)(m->base + drva);
    return (void *)(m->base + hrva);
}
/* RtlRestoreContext: the context as it is, or as a longjmp or a consolidation record says (restore_with) */
static WINAPI_ void RtlRestoreContext(WinContext *ctx, ExcRecord *rec) {
    WinContext c = *ctx;
    restore_with(&c, rec);
}
/* RtlPcToFileHeader: the base of the image that holds pc (a C runtime's exception code asks it), or NULL */
static WINAPI_ void *RtlPcToFileHeader(uint64_t pc, void **base) {
    WinModule *m = winrun_module_at(pc);
    void *b = m ? (void *)m->base : NULL;
    if (base) *base = b;
    return b;
}

/* ------------------------------------------------------------------ the assembly: signal entry, context capture and restore */

void winrun_seh_signal(int sig);
WINAPI_ void seh_RtlCaptureContext(WinContext *ctx);
WINAPI_ void seh_RaiseException(uint32_t code, uint32_t flags, uint32_t n, const uint64_t *args);
WINAPI_ void seh_RtlRaiseException(ExcRecord *rec);
WINAPI_ void seh_RtlUnwindEx(uint64_t frame, uint64_t ip, ExcRecord *rec, uint64_t retval, WinContext *ctx, void *history);
WINAPI_ void seh_RtlUnwind(uint64_t frame, uint64_t ip, ExcRecord *rec, uint64_t retval);

/* The register stores of a CONTEXT at reg (all but RSP, RIP and EFLAGS), shared by the three capture routines. */
#define SAVE_GPRS(reg) \
    "mov %rax, 0x78(" reg ")\n mov %rcx, 0x80(" reg ")\n mov %rdx, 0x88(" reg ")\n mov %rbx, 0x90(" reg ")\n mov %rsi, 0xa8(" reg ")\n mov %rdi, 0xb0(" reg ")\n" \
    "mov %r8, 0xb8(" reg ")\n mov %r9, 0xc0(" reg ")\n mov %r10, 0xc8(" reg ")\n mov %r11, 0xd0(" reg ")\n mov %r12, 0xd8(" reg ")\n mov %r13, 0xe0(" reg ")\n" \
    "mov %r14, 0xe8(" reg ")\n mov %r15, 0xf0(" reg ")\n"
#define SEGMENTS(reg) \
    "movl $0x10000f, 0x30(" reg ")\n movw $0x33, 0x38(" reg ")\n movw $0x2b, 0x3a(" reg ")\n movw $0x2b, 0x3c(" reg ")\n movw $0x53, 0x3e(" reg ")\n" \
    "movw $0x2b, 0x40(" reg ")\n movw $0x2b, 0x42(" reg ")\n"

__asm__(
    ".text\n"
    /* the signal handler (System V: rdi = signal, rsi = the saved TrapFrame, rdx = the fault address; the return address is the restorer, sigreturn).
     * Every register is free: sigreturn restores the program's from the frame. windows-console: the frame may be on the alternate stack; when
     * seh_signal_stack names another stack, the frame (the restorer, the TrapFrame, the mask and the number: 192 bytes) and the FXSAVE image move there,
     * and sigreturn later reads the copy (the kernel finds the frame through RSP). rbx = the frame, r14 = the FXSAVE image, r12 = signal, r13 = address. */
    ".globl winrun_seh_signal\nwinrun_seh_signal:\n"
    " cld\n mov %rsp, %rbx\n mov %edi, %r12d\n mov %rdx, %r13\n"
    " and $-16, %rsp\n sub $512, %rsp\n fxsave (%rsp)\n mov %rsp, %r14\n"
    " lea 8(%rbx), %rdi\n mov %r13, %rsi\n mov %r12d, %edx\n call seh_signal_stack\n"
    " test %rax, %rax\n jz 1f\n"
    " sub $512, %rax\n mov %rax, %r15\n mov %r14, %rsi\n mov %r15, %rdi\n mov $64, %ecx\n rep movsq\n"
    " lea -192(%r15), %rax\n and $-16, %rax\n sub $8, %rax\n mov %rbx, %rsi\n mov %rax, %rdi\n mov $24, %ecx\n rep movsq\n"
    " mov %rax, %rbx\n mov %r15, %r14\n"
    "1:\n mov %rbx, %rax\n cmp %r14, %rax\n jb 2f\n mov %r14, %rax\n2:\n and $-16, %rax\n mov %rax, %rsp\n"
    " mov %r12d, %edi\n lea 8(%rbx), %rsi\n mov %r13, %rdx\n mov %r14, %rcx\n call seh_on_signal\n"
    " fxrstor (%r14)\n mov %rbx, %rsp\n ret\n"

    /* winrun_restore_context(ctx) (System V: rdi): loads every register of the context and continues at its RIP on its RSP. The last four values are
     * put just below the target RSP first: Windows x64 has no red zone, nothing there belongs to anybody. */
    ".globl winrun_restore_context\nwinrun_restore_context:\n"
    " fxrstor 0x100(%rdi)\n"
    " mov 0x98(%rdi), %rax\n sub $32, %rax\n"
    " mov 0xb0(%rdi), %rcx\n mov %rcx, 0(%rax)\n"
    " mov 0x78(%rdi), %rcx\n mov %rcx, 8(%rax)\n"
    " mov 0x44(%rdi), %ecx\n and $0xcd5, %ecx\n or $0x202, %ecx\n mov %rcx, 16(%rax)\n"
    " mov 0xf8(%rdi), %rcx\n mov %rcx, 24(%rax)\n"
    " mov 0x80(%rdi), %rcx\n mov 0x88(%rdi), %rdx\n mov 0x90(%rdi), %rbx\n mov 0xa0(%rdi), %rbp\n mov 0xa8(%rdi), %rsi\n"
    " mov 0xb8(%rdi), %r8\n mov 0xc0(%rdi), %r9\n mov 0xc8(%rdi), %r10\n mov 0xd0(%rdi), %r11\n mov 0xd8(%rdi), %r12\n mov 0xe0(%rdi), %r13\n"
    " mov 0xe8(%rdi), %r14\n mov 0xf0(%rdi), %r15\n"
    " mov %rax, %rsp\n pop %rdi\n pop %rax\n popfq\n ret\n"

    /* RtlCaptureContext(ctx) (ms_abi: rcx): the caller's registers, RIP its return address, RSP as it is after the return */
    ".globl seh_RtlCaptureContext\nseh_RtlCaptureContext:\n"
    SAVE_GPRS("%rcx")
    " mov %rbp, 0xa0(%rcx)\n lea 8(%rsp), %rax\n mov %rax, 0x98(%rcx)\n mov (%rsp), %rax\n mov %rax, 0xf8(%rcx)\n"
    " pushfq\n pop %rax\n mov %eax, 0x44(%rcx)\n fxsave 0x100(%rcx)\n stmxcsr 0x34(%rcx)\n"
    SEGMENTS("%rcx")
    " mov 0x78(%rcx), %rax\n ret\n"

    /* seh_capture_call: the body of the Windows calls that need their caller's context (ms_abi arguments in rcx, rdx, r8, r9; r10 = the C function):
     * builds that CONTEXT on the stack and calls r10(rcx, rdx, r8, r9, &context) in the System V convention. */
    ".globl seh_capture_call\nseh_capture_call:\n"
    " push %rbp\n mov %rsp, %rbp\n sub $0x4e0, %rsp\n and $-16, %rsp\n"
    SAVE_GPRS("%rsp")
    " mov (%rbp), %rax\n mov %rax, 0xa0(%rsp)\n lea 16(%rbp), %rax\n mov %rax, 0x98(%rsp)\n mov 8(%rbp), %rax\n mov %rax, 0xf8(%rsp)\n"
    " pushfq\n pop %rax\n mov %eax, 0x44(%rsp)\n fxsave 0x100(%rsp)\n stmxcsr 0x34(%rsp)\n"
    SEGMENTS("%rsp")
    " mov %rcx, %rdi\n mov %rdx, %rsi\n mov %r8, %rdx\n mov %r9, %rcx\n mov %rsp, %r8\n call *%r10\n"
    " mov 0xa8(%rsp), %rsi\n mov 0xb0(%rsp), %rdi\n fxrstor 0x100(%rsp)\n mov %rbp, %rsp\n pop %rbp\n ret\n"

    ".globl seh_RaiseException\nseh_RaiseException:\n lea seh_raise(%rip), %r10\n jmp seh_capture_call\n"
    ".globl seh_RtlRaiseException\nseh_RtlRaiseException:\n lea seh_rtl_raise(%rip), %r10\n jmp seh_capture_call\n"
    ".globl seh_RtlUnwindEx\nseh_RtlUnwindEx:\n lea seh_unwind_api(%rip), %r10\n jmp seh_capture_call\n"
    ".globl seh_RtlUnwind\nseh_RtlUnwind:\n lea seh_unwind_api(%rip), %r10\n jmp seh_capture_call\n");

/* ------------------------------------------------------------------ set-up and the export tables */

void winrun_seh_init(void) {
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP };
    for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        struct sigaction a = { (sighandler_t)winrun_seh_signal, SA_NATIVE_FAULTS | SA_NATIVE_ONSTACK, 0 };
        if (sigaction(sigs[i], &a, NULL) && winrun_verbose) fprintf(stderr, "winrun: sigaction %d failed: hardware exceptions end the program\n", sigs[i]);
    }
}

#define X(name, fn) { name, (void *)fn }
const Win32Export seh_kernel32[] = {
    X("RaiseException", seh_RaiseException), X("RtlCaptureContext", seh_RtlCaptureContext), X("RtlLookupFunctionEntry", RtlLookupFunctionEntry),
    X("RtlVirtualUnwind", RtlVirtualUnwind), X("RtlUnwindEx", seh_RtlUnwindEx), X("RtlUnwind", seh_RtlUnwind), X("RtlRestoreContext", RtlRestoreContext),
    X("RtlPcToFileHeader", RtlPcToFileHeader),
    X("SetUnhandledExceptionFilter", SetUnhandledExceptionFilter), X("UnhandledExceptionFilter", UnhandledExceptionFilter),
    X("AddVectoredExceptionHandler", AddVectoredExceptionHandler),
    X("RemoveVectoredExceptionHandler", RemoveVectoredExceptionHandler), X("SetErrorMode", SetErrorMode), X("GetErrorMode", GetErrorMode),
    { NULL, NULL },
};
const Win32Export seh_ntdll[] = {
    X("__C_specific_handler", C_specific_handler), X("RtlCaptureContext", seh_RtlCaptureContext), X("RtlLookupFunctionEntry", RtlLookupFunctionEntry),
    X("RtlVirtualUnwind", RtlVirtualUnwind), X("RtlUnwindEx", seh_RtlUnwindEx), X("RtlUnwind", seh_RtlUnwind), X("RtlRestoreContext", RtlRestoreContext),
    X("RtlRaiseException", seh_RtlRaiseException), X("RtlPcToFileHeader", RtlPcToFileHeader), X("RtlAddVectoredExceptionHandler", AddVectoredExceptionHandler),
    X("RtlRemoveVectoredExceptionHandler", RemoveVectoredExceptionHandler),
    { NULL, NULL },
};
