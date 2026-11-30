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
#include "winrun.h"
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
typedef struct {                                /* DISPATCHER_CONTEXT (x64) */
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
typedef int (WINAPI_ *LangHandler)(ExcRecord *, uint64_t frame, WinContext *, DispatcherContext *);
typedef int32_t (WINAPI_ *Filter)(ExcPointers *, uint64_t frame);
typedef void (WINAPI_ *Termination)(uint8_t abnormal, uint64_t frame);
typedef int32_t (WINAPI_ *TopFilter)(ExcPointers *);

enum { ExceptionContinueExecution, ExceptionContinueSearch };
#define EXCEPTION_NONCONTINUABLE     0x01
#define EXCEPTION_UNWINDING          0x02
#define EXCEPTION_EXIT_UNWIND        0x04
#define EXCEPTION_TARGET_UNWIND      0x20
#define EXCEPTION_SOFTWARE_ORIGINATE 0x80      /* what Windows 11 sets on a RaiseException (the seh test program prints flags 128) */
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

#define SA_NATIVE_FAULTS 0x4                    /* kernel/sys/signal.c */

/* the dispatches in progress on this thread, innermost first (in the TEB's winrun part): RtlUnwindEx starts from the innermost one's exception context */
typedef struct Dispatch { struct Dispatch *prev; WinContext *ctx; int depth; } Dispatch;
#define TOP (*(Dispatch **)win32_seh_top())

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
    }
    return "exception";
}

/* Nobody handled it: the unhandled exception filter may still continue execution (returns); otherwise the process ends with the code, without
 * DLL_PROCESS_DETACH, as a Windows process does. */
static void unhandled(ExcRecord *rec, WinContext *ctx) {
    if (g_top_filter) {
        ExcPointers ep = { rec, ctx };
        if (g_top_filter(&ep) == EXCEPTION_CONTINUE_EXECUTION) return;
    }
    fflush(NULL);
    fprintf(stderr, "winrun: unhandled exception 0x%08x (%s) at 0x%llx\n", rec->code, code_name(rec->code), (unsigned long long)rec->address);
    _exit((int)rec->code);
}

/* ------------------------------------------------------------------ the dispatch */

/* 1 when a handler answered "continue execution" (ctx holds the context to go on with), 0 when no frame handled it */
static int dispatch(ExcRecord *rec, WinContext *ctx) {
    Dispatch d = { TOP, ctx, TOP ? TOP->depth + 1 : 0 };
    if (d.depth > 32) fatal("exceptions nested more than 32 deep");
    if (vectored(rec, ctx)) return 1;
    TOP = &d;
    uint64_t lo, hi;
    stack_bounds(&lo, &hi);
    WinContext cur = *ctx;
    int handled = 0;
    for (int n = 0; n < 1000000; n++) {
        Frame f;
        if (!step(&cur, UNW_FLAG_EHANDLER, &f, lo, hi)) break;
        if (!f.hrva) continue;
        DispatcherContext dc = { f.pc, f.m->base, f.fe, f.frame, 0, &cur, (void *)(f.m->base + f.hrva), (const void *)(f.m->base + f.drva), NULL, 0, 0 };
        if (((LangHandler)(f.m->base + f.hrva))(rec, f.frame, ctx, &dc) == ExceptionContinueExecution) { handled = 1; break; }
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

/* RtlUnwindEx's work: unwinds from the exception context of the innermost dispatch (when the caller is inside it) or from the caller's own context up
 * to the frame target_frame, running the termination handlers on the way, and continues there at target_ip with RAX = retval. */
static __attribute__((noreturn)) void do_unwind(uint64_t target_frame, uint64_t target_ip, ExcRecord *rec, uint64_t retval, const WinContext *caller) {
    WinContext ctx;
    Dispatch *d = TOP;
    if (d && (!caller || caller->r[REG_RSP] <= d->ctx->r[REG_RSP])) ctx = *d->ctx;
    else if (caller) ctx = *caller;
    else fatal("RtlUnwindEx outside a dispatch");
    ExcRecord local;
    if (!rec) {
        memset(&local, 0, sizeof local);
        local.code = STATUS_UNWIND;
        local.address = ctx.rip;
        rec = &local;
    }
    rec->flags |= EXCEPTION_UNWINDING | (target_frame ? 0 : EXCEPTION_EXIT_UNWIND);
    uint64_t lo, hi;
    stack_bounds(&lo, &hi);
    for (;;) {
        WinContext next = ctx;
        Frame f;
        if (!step(&next, UNW_FLAG_UHANDLER, &f, lo, hi) || (target_frame && f.frame > target_frame)) fatal("RtlUnwindEx: the target frame is not on the stack");
        if (f.frame == target_frame) rec->flags |= EXCEPTION_TARGET_UNWIND;
        if (f.hrva) {
            DispatcherContext dc = { f.pc, f.m->base, f.fe, f.frame, target_ip, &ctx, (void *)(f.m->base + f.hrva), (const void *)(f.m->base + f.drva), NULL, 0, 0 };
            ((LangHandler)(f.m->base + f.hrva))(rec, f.frame, &ctx, &dc);
        }
        if (f.frame == target_frame) break;
        ctx = next;
    }
    ctx.r[REG_RAX] = retval;
    ctx.rip = target_ip;
    while (TOP && (uint64_t)TOP < ctx.r[REG_RSP]) TOP = TOP->prev;         /* the dispatches below the target frame are over */
    winrun_restore_context(&ctx);
}

/* __C_specific_handler: the language-specific handler of C's __try. Its data is a scope table: a count, then (BeginAddress, EndAddress, HandlerAddress,
 * JumpTarget) RVAs, innermost scope first. A JumpTarget of 0 is a __finally (HandlerAddress its termination handler); otherwise an __except whose
 * filter is HandlerAddress (1: the constant EXCEPTION_EXECUTE_HANDLER). */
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

static void record_of_trap(ExcRecord *r, WinContext *c, int sig, uint64_t vector, uint64_t error, uint64_t addr) {
    memset(r, 0, sizeof *r);
    r->address = c->rip;
    switch (vector) {
    case 14:                                    /* #PF: read (0), write (1) or execute (8), and the address */
        r->code = STATUS_ACCESS_VIOLATION;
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
    ExcRecord rec;
    record_of_trap(&rec, &ctx, sig, tf[TF_VECTOR], tf[TF_ERROR], addr);
    if (winrun_verbose) fprintf(stderr, "winrun: exception 0x%08x at 0x%llx\n", rec.code, (unsigned long long)rec.address);
    dispatch_or_end(&rec, &ctx);
    for (int i = 0; i < 16; i++) tf[tf_of_reg[i]] = ctx.r[i];
    tf[TF_RIP] = ctx.rip;
    tf[TF_RFLAGS] = (tf[TF_RFLAGS] & ~(uint64_t)FLAGS_USER) | (ctx.eflags & FLAGS_USER);
    memcpy(fx, ctx.fxsave, 512);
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
static WINAPI_ void RtlRestoreContext(WinContext *ctx, ExcRecord *rec) { winrun_restore_context(ctx); }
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
    /* the signal handler (System V: rdi = signal, rsi = the saved TrapFrame, rdx = the fault address; the return address is the restorer, sigreturn) */
    ".globl winrun_seh_signal\nwinrun_seh_signal:\n"
    " push %rbp\n mov %rsp, %rbp\n sub $528, %rsp\n and $-16, %rsp\n"
    " fxsave (%rsp)\n mov %rsp, %rcx\n call seh_on_signal\n fxrstor (%rsp)\n"
    " mov %rbp, %rsp\n pop %rbp\n ret\n"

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
    "seh_capture_call:\n"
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
        struct sigaction a = { (sighandler_t)winrun_seh_signal, SA_NATIVE_FAULTS, 0 };
        if (sigaction(sigs[i], &a, NULL) && winrun_verbose) fprintf(stderr, "winrun: sigaction %d failed: hardware exceptions end the program\n", sigs[i]);
    }
}

#define X(name, fn) { name, (void *)fn }
const Win32Export seh_kernel32[] = {
    X("RaiseException", seh_RaiseException), X("RtlCaptureContext", seh_RtlCaptureContext), X("RtlLookupFunctionEntry", RtlLookupFunctionEntry),
    X("RtlVirtualUnwind", RtlVirtualUnwind), X("RtlUnwindEx", seh_RtlUnwindEx), X("RtlUnwind", seh_RtlUnwind), X("RtlRestoreContext", RtlRestoreContext),
    X("RtlPcToFileHeader", RtlPcToFileHeader),
    X("SetUnhandledExceptionFilter", SetUnhandledExceptionFilter), X("AddVectoredExceptionHandler", AddVectoredExceptionHandler),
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
