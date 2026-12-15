/* C++ exceptions for the programs winrun runs (docs/WINDOWS.md, "C++ exceptions and RTTI"): the throwing and catching part of the built-in
 * vcruntime140.dll (_CxxThrowException, __CxxFrameHandler3, __std_terminate, __uncaught_exceptions, __current_exception), vcruntime140_1.dll's
 * __CxxFrameHandler4, and ucrtbase.dll's terminate, set_terminate and _get_terminate. Written from the public descriptions of the x64 MSVC C++ exception
 * data (an exception's throw information, catchable type array and catchable types; a function's information in the version 3 layout with its unwind
 * map, try block map, handler types and IP-to-state map, and in the compressed version 4 layout MSVC emits since 2019), from what clang emits for
 * x86_64-pc-windows-msvc, from Microsoft Learn's pages on set_terminate, terminate and abort, and from what Windows 11 does with our own test programs
 * (tests/win/cxxsrc, whose output it records). No implementation's code was looked at.
 *
 * A throw raises exception 0xE06D7363 with four parameters (a magic number, the object, its throw information, the image base its RVAs count from) from
 * the context of the function that throws, and seh.c dispatches it. A function with try blocks or objects to destroy names __CxxFrameHandler3 (or 4) as
 * its handler, its data the function's tables. The handler finds the frame's state (the IP-to-state map: which objects live and which try block holds
 * the IP), looks for a try block around that state whose handler takes the exception's type (catchable type by catchable type: the same type descriptor
 * or the same decorated name, a reference where only a reference may take it, the qualifiers), builds the catch object (Windows does this before the
 * frames in between are unwound: tests/win/cxxsrc/eh.cpp case 2 sees the copy constructor before their destructors), and calls RtlUnwindEx to the frame
 * with a STATUS_UNWIND_CONSOLIDATE record: every frame on the way runs its cleanups (the unwind map from its state down: destructor funclets, and in
 * version 4 destructors called directly), the target frame down to the try block's low state, and then seh.c calls catch_block (below) with the record,
 * on the stack below everything, so the exception object (in the frame of the thrower) is still there. catch_block calls the catch funclet with the
 * frame, takes the continuation address it returns, destroys the exception object and returns the address; the target frame goes on there.
 *
 * Funclets: clang (and MSVC) put each catch block and each cleanup in a function of its own that gets the frame of its parent function in RDX. A catch
 * funclet has the parent's handler and tables; its frame has a state of the parent's state machine (its IP-to-state entries), and its establisher frame
 * leads to the parent's frame through a slot at a fixed displacement (dispFrame). While a catch block of try block T runs, an exception raised inside it
 * meets the funclet's frame, where only the try blocks inside T's catch blocks may take it, and then (seh.c walks from a consolidation callback to its
 * target frame) the frame of the function itself, whose state is then the one outside T (kept below in the CatchRec of that catch block, not in the
 * frame), so that T's handlers do not see it again and the objects T's try body made are not destroyed twice. An exception that leaves a catch block
 * destroys that catch block's exception object when the unwind passes it (Windows 11's order, eh.cpp case 11), unless it is the same exception
 * thrown again (throw;) or another catch block still handles it (eh.cpp case 13).
 *
 * std::terminate: an exception that leaves a destructor while the unwind runs it, or the copy constructor of a catch object, or a noexcept function
 * (clang: a cleanup that calls __std_terminate; version 4: the function's NoExcept flag) calls terminate: the thread's terminate handler, then abort,
 * which ends the process with a fast fail (0xC0000409), as Windows 11's ucrtbase does. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "winrun.h"
#include "seh.h"
#include "cxx.h"

/* ------------------------------------------------------------------ the exception data (x64: RVAs) */

#define FI_EHS      1                           /* FuncInfo3 EHFlags: compiled with /EHs (catch (...) takes C++ exceptions only) */
#define FI_NOEXCEPT 4                           /* the function is noexcept */
#define HT_CONST     0x01
#define HT_VOLATILE  0x02
#define HT_UNALIGNED 0x04
#define HT_REFERENCE 0x08
#define CT_SIMPLE       0x01                    /* a scalar or a pointer: copied, a pointer adjusted */
#define CT_BYREF_ONLY   0x02
#define CT_VIRTUAL_BASE 0x04                    /* the copy constructor takes a third argument */
#define TI_CONST     1
#define TI_VOLATILE  2
#define TI_UNALIGNED 4

typedef struct { uint32_t magic; int32_t max_state, unwind_map; uint32_t ntry; int32_t try_map; uint32_t nip; int32_t ip_map, unwind_help, es_types, flags; } FuncInfo3;
typedef struct { int32_t to, action; } UnwindEntry3;
typedef struct { int32_t low, high, catch_high, nhandlers, handlers; } TryBlock3;
typedef struct { uint32_t adjectives; int32_t type, object, handler, frame; } HandlerType3;
typedef struct { int32_t ip, state; } IpState3;

/* the tables of one function, whichever layout they came in */
enum { UW_NONE, UW_DTOR_OBJ, UW_DTOR_PTR, UW_FUNCLET };    /* (version 4's numbers) */
typedef struct { int to, kind; uint32_t action, object; } Uw;
typedef struct { uint32_t adjectives, type, handler, frame; int32_t object; uint32_t ncont; uint64_t cont[2]; } Handler;
typedef struct { int low, high, catch_high, nh; Handler *h; } TryBlock;
typedef struct { uint32_t ip; int state; } IpState;
typedef struct {
    int fh4, nstates, ntry, nip;
    Uw *uw;
    TryBlock *tb;
    IpState *ip;                                /* sorted: from ip on (an RVA; version 4: an offset from ip_base) the state is state */
    uint64_t ip_base;
    uint32_t flags;                             /* FI_EHS, FI_NOEXCEPT */
    int is_catch;                               /* version 4: the tables of a catch funclet, whose parent frame is at disp_frame */
    uint32_t disp_frame;
    void *mem;
} Tables;

/* ------------------------------------------------------------------ per thread: the catch blocks that run, the terminate handler */

/* A catch block that runs (or ran, until an exception left it and the stack it lived on is gone): its record lives in the frame of catch_block, below the
 * frame the catch block belongs to, so the list is ordered from the innermost (lowest address) out. */
typedef struct CatchRec {
    struct CatchRec *prev;
    uint64_t frame;                             /* the frame whose code goes on after the catch block (RtlUnwindEx's target) */
    int state;                                  /* that frame's state while the catch block runs: the state outside its try block */
    int abandoned;                              /* an exception left the catch block */
    ExcRecord *rec;                             /* the exception it handles */
    uint64_t obj, ti, tbase;                    /* a C++ exception's object, throw information and image base */
    WinContext *ctx;
} CatchRec;
typedef struct {
    CatchRec *catches;
    void *terminate;                            /* set_terminate's handler; NULL: the default one */
    int64_t uncaught;                           /* thrown and not caught yet (__uncaught_exceptions) */
    void *cur_rec, *cur_ctx;                    /* __current_exception, __current_exception_context */
    int processing;                             /* __processing_throw's counter (msvcp140.dll's exception_ptr code keeps it) */
} CxxThread;
_Static_assert(sizeof(CxxThread) <= 64, "the C++ runtime's per-thread state fits the TEB's winrun part");
static CxxThread *thread(void) { return win32_cxx_thread(); }

int cxx_is_exception(const ExcRecord *r) {
    return r->code == CXX_EXCEPTION && r->nparams >= 3 &&
           (r->info[0] == CXX_MAGIC || r->info[0] == CXX_MAGIC + 1 || r->info[0] == CXX_MAGIC + 2 || r->info[0] == CXX_MAGIC_PURE);
}

/* ------------------------------------------------------------------ terminate and abort (ucrtbase) */

static __attribute__((noreturn)) void do_abort(void) {
    fflush(NULL);
    fprintf(stderr, "winrun: abort() (std::terminate): a fast fail, the process ends with 0xc0000409\n");
    winrun_exit(STATUS_STACK_BUFFER_OVERRUN);
}
static WINAPI_ void default_terminate(void) { do_abort(); }
static void call_handler(void *h) { ((void (WINAPI_ *)(void))h)(); }
static void handler_escaped(void *arg, ExcRecord *rec) { (void)arg; (void)rec; do_abort(); }
/* terminate: the thread's handler (an exception that leaves it ends the process too), then abort if it returns */
static WINAPI_ __attribute__((noreturn)) void terminate_(void) {
    void *h = thread()->terminate;
    if (h && h != (void *)default_terminate) seh_guarded(call_handler, h, handler_escaped, NULL);
    do_abort();
}
void cxx_terminate(void) { terminate_(); }
/* set_terminate: per thread, as Microsoft documents it; the default handler (abort) is what a new thread has, and _get_terminate shows it */
static WINAPI_ void *set_terminate_(void *h) {
    CxxThread *t = thread();
    void *old = t->terminate ? t->terminate : (void *)default_terminate;
    t->terminate = h == (void *)default_terminate ? NULL : h;
    return old;
}
static WINAPI_ void *get_terminate_(void) { void *h = thread()->terminate; return h ? h : (void *)default_terminate; }
static WINAPI_ void abort_(void) { do_abort(); }
/* _purecall: a pure virtual function called (an object under construction or destruction): abort */
static WINAPI_ void purecall_(void) {
    fflush(NULL);
    fprintf(stderr, "winrun: a pure virtual function was called\n");
    do_abort();
}

/* the hook of a guarded call (seh.c) that a C++ exception must not leave: a destructor during unwinding, a catch object's copy constructor */
static void must_not_escape(void *arg, ExcRecord *rec) {
    (void)arg;
    if (cxx_is_exception(rec)) terminate_();
}

/* ------------------------------------------------------------------ reading the tables */

static int in_image(const WinModule *m, uint64_t addr, uint64_t size) { return addr >= m->base && size <= m->size && addr - m->base <= m->size - size; }

/* version 4's compressed numbers: the low bits of the first byte give the length (0: 1 byte, 01: 2, 011: 3, 0111: 4, 1111: 5), the value is the
 * little-endian number shifted right by the length (5 bytes: the four after the first) */
typedef struct { const uint8_t *p, *end; int bad; } Rd;
static uint32_t rd_u(Rd *r) {
    if (r->p >= r->end) { r->bad = 1; return 0; }
    uint8_t b = r->p[0];
    int n = !(b & 1) ? 1 : (b & 3) == 1 ? 2 : (b & 7) == 3 ? 3 : (b & 15) == 7 ? 4 : 5;
    if (r->end - r->p < n) { r->bad = 1; return 0; }
    uint32_t v;
    if (n == 5) v = r->p[1] | (uint32_t)r->p[2] << 8 | (uint32_t)r->p[3] << 16 | (uint32_t)r->p[4] << 24;
    else {
        uint32_t x = 0;
        for (int i = n - 1; i >= 0; i--) x = x << 8 | r->p[i];
        v = x >> n;
    }
    r->p += n;
    return v;
}
static int32_t rd_i(Rd *r) {
    if (r->end - r->p < 4) { r->bad = 1; return 0; }
    int32_t v = (int32_t)(r->p[0] | (uint32_t)r->p[1] << 8 | (uint32_t)r->p[2] << 16 | (uint32_t)r->p[3] << 24);
    r->p += 4;
    return v;
}

#define MAX_STATES 100000
#define MAX_TRY 10000
#define MAX_HANDLERS 100000

/* one block for the arrays of a function's tables */
static int alloc_tables(Tables *t, int nstates, int ntry, int nhandlers, int nip) {
    size_t sz = (size_t)nstates * sizeof(Uw) + (size_t)ntry * sizeof(TryBlock) + (size_t)nhandlers * sizeof(Handler) + (size_t)nip * sizeof(IpState) + 16;
    char *p = calloc(1, sz);
    if (!p) return -1;
    t->mem = p;
    t->uw = (Uw *)p;
    p += (size_t)nstates * sizeof(Uw);
    t->tb = (TryBlock *)p;
    p += (size_t)ntry * sizeof(TryBlock);
    Handler *h = (Handler *)p;
    p += (size_t)nhandlers * sizeof(Handler);
    t->ip = (IpState *)p;
    if (ntry) t->tb[0].h = h;
    return 0;
}

static int load_fh3(Tables *t, const WinModule *m, uint32_t rva) {
    uint64_t base = m->base;
    const FuncInfo3 *fi = (const FuncInfo3 *)(base + rva);
    if (!in_image(m, (uint64_t)fi, sizeof *fi) || fi->magic < CXX_MAGIC || fi->magic > CXX_MAGIC + 2) return -1;
    int ns = fi->max_state, nt = (int)fi->ntry, ni = (int)fi->nip;
    if (ns < 0 || ns > MAX_STATES || nt < 0 || nt > MAX_TRY || ni < 0 || ni > MAX_STATES * 4) return -1;
    const UnwindEntry3 *uw = (const UnwindEntry3 *)(base + (uint32_t)fi->unwind_map);
    const TryBlock3 *tb = (const TryBlock3 *)(base + (uint32_t)fi->try_map);
    const IpState3 *ip = (const IpState3 *)(base + (uint32_t)fi->ip_map);
    if ((ns && !in_image(m, (uint64_t)uw, (uint64_t)ns * sizeof *uw)) || (nt && !in_image(m, (uint64_t)tb, (uint64_t)nt * sizeof *tb)) ||
        (ni && !in_image(m, (uint64_t)ip, (uint64_t)ni * sizeof *ip)))
        return -1;
    int nh = 0;
    for (int i = 0; i < nt; i++) {
        if (tb[i].nhandlers < 0 || tb[i].nhandlers > MAX_HANDLERS - nh) return -1;
        if (tb[i].nhandlers && !in_image(m, base + (uint32_t)tb[i].handlers, (uint64_t)tb[i].nhandlers * sizeof(HandlerType3))) return -1;
        nh += tb[i].nhandlers;
    }
    if (alloc_tables(t, ns, nt, nh, ni)) return -1;
    t->nstates = ns;
    t->ntry = nt;
    t->nip = ni;
    t->flags = fi->magic >= CXX_MAGIC + 2 ? (uint32_t)fi->flags : 0;
    for (int i = 0; i < ns; i++) {
        t->uw[i].to = uw[i].to;
        t->uw[i].kind = uw[i].action ? UW_FUNCLET : UW_NONE;
        t->uw[i].action = (uint32_t)uw[i].action;
    }
    Handler *h = t->ntry ? t->tb[0].h : NULL;
    for (int i = 0; i < nt; i++) {
        t->tb[i] = (TryBlock){ tb[i].low, tb[i].high, tb[i].catch_high, tb[i].nhandlers, h };
        const HandlerType3 *ht = (const HandlerType3 *)(base + (uint32_t)tb[i].handlers);
        for (int j = 0; j < tb[i].nhandlers; j++, h++)
            *h = (Handler){ ht[j].adjectives, (uint32_t)ht[j].type, (uint32_t)ht[j].handler, (uint32_t)ht[j].frame, ht[j].object, 0, { 0, 0 } };
    }
    for (int i = 0; i < ni; i++) t->ip[i] = (IpState){ (uint32_t)ip[i].ip, ip[i].state };
    t->ip_base = 0;
    return 0;
}

/* version 4 (vcruntime140_1.dll): a header byte (1 a catch funclet, 2 separated code, 4 BBT flags, 8 an unwind map, 0x10 a try block map, 0x20 /EHs,
 * 0x40 noexcept), the BBT flags, the RVAs of the unwind map, the try block map and the IP-to-state map, a catch funclet's dispFrame. The unwind map: a
 * count, then per state its kind in the low two bits of a number whose rest is how many bytes back from this entry the entry of the state it goes to
 * starts (a place before the first entry: state -1), and the funclet or destructor RVA and the object's frame offset as the kind needs. The try block map: a count, then low,
 * high, catch high and the RVA of the handlers: a count, then per handler a header (1 adjectives, 2 a type, 4 a catch object, 8 continuation addresses
 * as RVAs, 0x30 how many: 0 to 2), those fields and the funclet's RVA. The IP-to-state map: a count, then per entry the IP's distance from the one before
 * (the first from the function's start) and the state plus one. */
static int load_fh4(Tables *t, const WinModule *m, uint32_t rva, uint32_t func_rva) {
    uint64_t base = m->base;
    const uint8_t *end = (const uint8_t *)(base + m->size);
    if (!in_image(m, base + rva, 1)) return -1;
    Rd r = { (const uint8_t *)(base + rva), end, 0 };
    uint8_t hdr = *r.p++;
    if (hdr & 4) rd_u(&r);
    uint32_t uw_rva = (hdr & 8) ? (uint32_t)rd_i(&r) : 0, tb_rva = (hdr & 0x10) ? (uint32_t)rd_i(&r) : 0, ip_rva = (uint32_t)rd_i(&r);
    t->is_catch = hdr & 1;
    if (t->is_catch) t->disp_frame = rd_u(&r);
    t->flags = ((hdr & 0x20) ? FI_EHS : 0) | ((hdr & 0x40) ? FI_NOEXCEPT : 0);
    if (r.bad) return -1;
    /* the sizes first, then the block */
    Rd u = { (const uint8_t *)(base + uw_rva), end, 0 }, b = { (const uint8_t *)(base + tb_rva), end, 0 };
    int ns = uw_rva ? (int)rd_u(&u) : 0, nt = tb_rva ? (int)rd_u(&b) : 0, nh = 0;
    if (u.bad || b.bad || ns > MAX_STATES || nt > MAX_TRY || (uw_rva && !in_image(m, base + uw_rva, 1)) || (tb_rva && !in_image(m, base + tb_rva, 1))) return -1;
    Rd bb = b;
    for (int i = 0; i < nt; i++) {
        rd_u(&bb); rd_u(&bb); rd_u(&bb);
        uint32_t hrva = (uint32_t)rd_i(&bb);
        Rd hr = { (const uint8_t *)(base + hrva), end, 0 };
        if (bb.bad || !in_image(m, base + hrva, 1)) return -1;
        int n = (int)rd_u(&hr);
        if (hr.bad || n > MAX_HANDLERS - nh) return -1;
        nh += n;
    }
    if (hdr & 2) {                              /* separated code: a table of (segment RVA, IP map RVA); this function's segment starts where it does */
        Rd s = { (const uint8_t *)(base + ip_rva), end, 0 };
        uint32_t nseg = rd_u(&s), found = 0;
        for (uint32_t i = 0; i < nseg && !s.bad && i < 4096; i++) {
            uint32_t seg = (uint32_t)rd_i(&s), map = (uint32_t)rd_i(&s);
            if (seg == func_rva) { ip_rva = map; found = 1; break; }
        }
        if (!found) return -1;
    }
    if (!in_image(m, base + ip_rva, 1)) return -1;
    Rd ipr = { (const uint8_t *)(base + ip_rva), end, 0 };
    int ni = (int)rd_u(&ipr);
    if (ipr.bad || ni > MAX_STATES * 4 || alloc_tables(t, ns, nt, nh, ni)) return -1;
    t->nstates = ns;
    t->ntry = nt;
    t->nip = ni;
    /* the unwind map: each entry's offset, then the state it goes to found by offset */
    uint32_t *off = ns ? malloc((size_t)ns * sizeof *off) : NULL;
    if (ns && !off) return -1;
    const uint8_t *start = u.p;
    for (int i = 0; i < ns; i++) {
        off[i] = (uint32_t)(u.p - start);
        uint32_t v = rd_u(&u), next = v >> 2;
        Uw *e = &t->uw[i];
        e->kind = (int)(v & 3);
        if (e->kind == UW_FUNCLET) e->action = (uint32_t)rd_i(&u);
        else if (e->kind == UW_DTOR_OBJ || e->kind == UW_DTOR_PTR) { e->action = (uint32_t)rd_i(&u); e->object = rd_u(&u); }
        /* the state it goes to: the entry that begins `next` bytes before this one; a place before the first entry is state -1 (Windows 11's
         * vcruntime140_1.dll reads tools/fh4conv.py's byte before the map's count so; 0, this entry itself, loops for ever there) */
        int64_t target = (int64_t)off[i] - next;
        e->to = target < 0 ? -1 : -2;
        for (int j = i - 1; j >= 0 && e->to == -2; j--) if (off[j] == target) e->to = j;
        if (u.bad || !next || e->to == -2) { free(off); return -1; }
    }
    free(off);
    Handler *h = nt ? t->tb[0].h : NULL;
    for (int i = 0; i < nt; i++) {
        TryBlock *tb = &t->tb[i];
        tb->low = (int)rd_u(&b);
        tb->high = (int)rd_u(&b);
        tb->catch_high = (int)rd_u(&b);
        uint32_t hrva = (uint32_t)rd_i(&b);
        Rd hr = { (const uint8_t *)(base + hrva), end, 0 };
        tb->nh = (int)rd_u(&hr);
        tb->h = h;
        for (int j = 0; j < tb->nh; j++, h++) {
            if (hr.p >= end) return -1;
            uint8_t hh = *hr.p++;
            h->adjectives = (hh & 1) ? rd_u(&hr) : 0;
            h->type = (hh & 2) ? (uint32_t)rd_i(&hr) : 0;
            h->object = (hh & 4) ? (int32_t)rd_u(&hr) : 0;
            h->handler = (uint32_t)rd_i(&hr);
            h->ncont = (hh >> 4) & 3;
            if (h->ncont > 2) return -1;
            for (uint32_t k = 0; k < h->ncont; k++)
                h->cont[k] = (hh & 8) ? base + (uint32_t)rd_i(&hr) : base + func_rva + rd_u(&hr);
        }
        if (hr.bad || b.bad) return -1;
    }
    uint32_t ip = 0;
    for (int i = 0; i < ni; i++) {
        ip += rd_u(&ipr);
        t->ip[i].ip = ip;
        t->ip[i].state = (int)rd_u(&ipr) - 1;
    }
    if (ipr.bad) return -1;
    t->ip_base = base + func_rva;
    t->fh4 = 1;
    return 0;
}

static int load_tables(Tables *t, const WinModule *m, const DispatcherContext *dc, int fh4) {
    memset(t, 0, sizeof *t);
    if (!in_image(m, (uint64_t)dc->handler_data, 4)) return -1;
    uint32_t rva = *(const uint32_t *)dc->handler_data;
    int r = fh4 ? load_fh4(t, m, rva, dc->function_entry->begin) : load_fh3(t, m, rva);
    if (r) {
        free(t->mem);
        t->mem = NULL;
        if (winrun_verbose) fprintf(stderr, "winrun: %s: damaged C++ exception tables at RVA 0x%x (FH%d)\n", m->name, rva, fh4 ? 4 : 3);
    }
    return r;
}

/* the state at pc: the last IP-to-state entry at or before it, -1 before the first */
static int state_at(const Tables *t, uint64_t pc, uint64_t image_base) {
    uint64_t at = pc - (t->fh4 ? t->ip_base : image_base);
    int lo = 0, hi = t->nip - 1, s = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (t->ip[mid].ip <= at) { s = t->ip[mid].state; lo = mid + 1; }
        else hi = mid - 1;
    }
    return s;
}

/* ------------------------------------------------------------------ unwinding a frame's states */

typedef struct { const Uw *u; uint64_t base, parent; } Cleanup;
static void run_cleanup(void *arg) {
    const Cleanup *c = arg;
    uint64_t fn = c->base + c->u->action;
    switch (c->u->kind) {
    case UW_FUNCLET: ((void (WINAPI_ *)(uint64_t, uint64_t))fn)(c->parent, c->parent); break;
    case UW_DTOR_OBJ: ((void (WINAPI_ *)(uint64_t))fn)(c->parent + c->u->object); break;
    case UW_DTOR_PTR: ((void (WINAPI_ *)(uint64_t))fn)(*(uint64_t *)(c->parent + c->u->object)); break;
    }
}
/* the states from `from` down while they are above both `to` and `floor`: each one's cleanup, as a guarded call */
static void unwind_states(const Tables *t, uint64_t base, uint64_t parent, int from, int to, int floor) {
    int s = from;
    for (int n = 0; s > to && s > floor && s >= 0 && s < t->nstates && n <= t->nstates; n++) {
        const Uw *u = &t->uw[s];
        s = u->to;
        if (u->kind != UW_NONE) {
            Cleanup c = { u, base, parent };
            seh_guarded(run_cleanup, &c, must_not_escape, NULL);
        }
    }
}

/* ------------------------------------------------------------------ catching */

static uint64_t adjust(uint64_t p, const CatchableType *c) {
    uint64_t r = p + (int64_t)c->mdisp;
    if (c->pdisp >= 0) r += (int64_t)*(const int32_t *)(*(const uint64_t *)(p + c->pdisp) + c->vdisp) + c->pdisp;
    return r;
}

static int ellipsis(const Handler *h, uint64_t base) { return !h->type || !((const TypeDescriptor *)(base + h->type))->name[0]; }

/* does handler h (of the image at base) take catchable type c of the exception thrown with ti? */
static int type_match(const Handler *h, uint64_t base, const CatchableType *c, uint64_t tbase, const ThrowInfo *ti) {
    if (ellipsis(h, base)) return 1;
    const TypeDescriptor *ht = (const TypeDescriptor *)(base + h->type), *ct = (const TypeDescriptor *)(tbase + (uint32_t)c->type);
    if (ht != ct && strcmp(ht->name, ct->name)) return 0;
    if ((c->properties & CT_BYREF_ONLY) && !(h->adjectives & HT_REFERENCE)) return 0;
    if ((ti->attributes & TI_CONST) && !(h->adjectives & HT_CONST)) return 0;
    if ((ti->attributes & TI_VOLATILE) && !(h->adjectives & HT_VOLATILE)) return 0;
    if ((ti->attributes & TI_UNALIGNED) && !(h->adjectives & HT_UNALIGNED)) return 0;
    return 1;
}

/* 1 when h takes the C++ exception rec; *conv is the catchable type that matched (NULL for catch (...)) */
static int handler_takes(const Handler *h, uint64_t base, const ExcRecord *rec, const CatchableType **conv) {
    *conv = NULL;
    if (ellipsis(h, base)) return 1;
    const ThrowInfo *ti = (const ThrowInfo *)rec->info[2];
    uint64_t tbase = rec->info[3];
    const CatchableArray *ca = (const CatchableArray *)(tbase + (uint32_t)ti->catchable);
    for (int k = 0; k < ca->n; k++) {
        const CatchableType *c = (const CatchableType *)(tbase + (uint32_t)ca->types[k]);
        if (type_match(h, base, c, tbase, ti)) { *conv = c; return 1; }
    }
    return 0;
}

typedef struct { uint64_t slot, src, fn; int virt; } CopyCall;
static void run_copy(void *arg) {
    const CopyCall *k = arg;
    if (k->virt) ((void (WINAPI_ *)(uint64_t, uint64_t, int))k->fn)(k->slot, k->src, 1);
    else ((void (WINAPI_ *)(uint64_t, uint64_t))k->fn)(k->slot, k->src);
}
/* the catch object in the frame: a reference to the (adjusted) exception object, a copy of a scalar or pointer (a pointer adjusted to the base it is caught
 * as), or a class copied by its copy constructor (or byte by byte when it has none) */
static void build_catch_object(const ExcRecord *rec, uint64_t slot, const Handler *h, const CatchableType *c) {
    uint64_t obj = rec->info[1], tbase = rec->info[3];
    if (h->adjectives & HT_REFERENCE) { *(uint64_t *)slot = adjust(obj, c); return; }
    if (c->properties & CT_SIMPLE) {
        memcpy((void *)slot, (const void *)obj, (size_t)c->size);
        if (c->size == 8 && *(uint64_t *)slot) *(uint64_t *)slot = adjust(*(uint64_t *)slot, c);
        return;
    }
    uint64_t src = adjust(obj, c);
    if (c->copy) {
        CopyCall k = { slot, src, tbase + (uint32_t)c->copy, (c->properties & CT_VIRTUAL_BASE) != 0 };
        seh_guarded(run_copy, &k, must_not_escape, NULL);
    } else memcpy((void *)slot, (const void *)src, (size_t)c->size);
}

static void run_destructor(void *arg) {
    const CatchRec *r = arg;
    const ThrowInfo *ti = (const ThrowInfo *)r->ti;
    ((void (WINAPI_ *)(uint64_t))(r->tbase + (uint32_t)ti->destructor))(r->obj);
}
/* the exception object of a catch block that ends (or is left), unless another catch block that still runs handles the same object */
static void release_object(CatchRec *r, uint64_t moving) {
    if (!r->obj || !r->ti || r->obj == moving) return;
    for (const CatchRec *o = r->prev; o; o = o->prev)
        if (!o->abandoned && o->obj == r->obj) return;
    const ThrowInfo *ti = (const ThrowInfo *)r->ti;
    if (ti->destructor) seh_guarded(run_destructor, r, must_not_escape, NULL);
    r->obj = 0;
}

/* the consolidation record of a catch (seh.c calls catch_block with it once the frames are unwound) */
enum { CI_CALLBACK, CI_PARENT, CI_FUNCLET, CI_TARGET_STATE, CI_OUTSIDE_STATE, CI_EXCEPTION, CI_FRAME, CI_NCONT, CI_CONT0, CI_CONT1, CI_MAGIC, CI_CONTEXT,
       CI_COUNT };
#define CONSOLIDATION_MAGIC 0x43585843617463ull         /* "CatCXXC": ours */

static WINAPI_ void *catch_block(ExcRecord *cons);
static int ours(const ExcRecord *r) {
    return r->code == STATUS_UNWIND_CONSOLIDATE && r->nparams == CI_COUNT && r->info[CI_MAGIC] == CONSOLIDATION_MAGIC && r->info[CI_CALLBACK] == (uint64_t)catch_block;
}

/* an exception (or an unwind) leaves the catch block of r: its exception object goes now, unless that is the exception leaving (throw;) */
static void catch_left(void *arg, ExcRecord *why) {
    CatchRec *r = arg;
    r->abandoned = 1;
    uint64_t moving = 0;
    if (why && ours(why) && why->info[CI_EXCEPTION] && cxx_is_exception((ExcRecord *)why->info[CI_EXCEPTION])) moving = ((ExcRecord *)why->info[CI_EXCEPTION])->info[1];
    else if (why && cxx_is_exception(why)) moving = why->info[1];
    release_object(r, moving);
}

/* seh.c's consolidation callback, on the stack below the unwound frames: the catch funclet with the frame of its function, then the exception object */
static WINAPI_ void *catch_block(ExcRecord *cons) {
    CxxThread *th = thread();
    ExcRecord *x = (ExcRecord *)cons->info[CI_EXCEPTION];
    CatchRec r = { th->catches, cons->info[CI_FRAME], (int)(int64_t)cons->info[CI_OUTSIDE_STATE], 0, x, 0, 0, 0, NULL };
    if (x && cxx_is_exception(x)) { r.obj = x->info[1]; r.ti = x->info[2]; r.tbase = x->info[3]; }
    th->catches = &r;
    if (th->uncaught > 0) th->uncaught--;
    void *saved_rec = th->cur_rec, *saved_ctx = th->cur_ctx;
    th->cur_rec = x;                            /* (msvcp140.dll's std::current_exception reads both) */
    th->cur_ctx = (void *)cons->info[CI_CONTEXT];
    seh_consolidation_hook(catch_left, &r);
    uint64_t parent = cons->info[CI_PARENT];
    uint64_t cont = ((uint64_t (WINAPI_ *)(uint64_t, uint64_t))cons->info[CI_FUNCLET])(r.obj, parent);
    if (cons->info[CI_NCONT] && cont < cons->info[CI_NCONT]) cont = cons->info[CI_CONT0 + cont];      /* version 4: the funclet chose one */
    th = thread();
    th->catches = r.prev;                       /* (and any record of a catch block inside it, whose stack is gone) */
    th->cur_rec = saved_rec;
    th->cur_ctx = saved_ctx;
    release_object(&r, 0);
    return (void *)cont;
}

void cxx_cut(uint64_t rsp) {
    CxxThread *th = thread();
    while (th->catches && (uint64_t)th->catches < rsp) th->catches = th->catches->prev;
}

/* the frame handler's decision: catch it here (does not return) */
static __attribute__((noreturn)) void catch_here(ExcRecord *rec, WinContext *ctx, uint64_t frame, uint64_t parent, const DispatcherContext *dc, Tables *t,
                                                 const TryBlock *b, const Handler *h, const CatchableType *conv) {
    uint64_t base = dc->image_base;
    if (conv && h->object) build_catch_object(rec, parent + (int64_t)h->object, h, conv);
    ExcRecord cons;
    memset(&cons, 0, sizeof cons);
    cons.code = STATUS_UNWIND_CONSOLIDATE;
    cons.flags = EXCEPTION_NONCONTINUABLE;
    cons.nparams = CI_COUNT;
    cons.info[CI_CALLBACK] = (uint64_t)catch_block;
    cons.info[CI_PARENT] = parent;
    cons.info[CI_FUNCLET] = base + h->handler;
    cons.info[CI_TARGET_STATE] = (uint64_t)(int64_t)b->low;
    cons.info[CI_OUTSIDE_STATE] = (uint64_t)(int64_t)(b->low >= 0 && b->low < t->nstates ? t->uw[b->low].to : -1);
    cons.info[CI_EXCEPTION] = (uint64_t)rec;
    cons.info[CI_FRAME] = frame;
    cons.info[CI_NCONT] = h->ncont;
    cons.info[CI_CONT0] = h->cont[0];
    cons.info[CI_CONT1] = h->cont[1];
    cons.info[CI_MAGIC] = CONSOLIDATION_MAGIC;
    cons.info[CI_CONTEXT] = (uint64_t)ctx;      /* the exception's context (in the frame of the code that raised it, above all of this) */
    free(t->mem);
    seh_unwind(frame, dc->control_pc, &cons, 0);
}

/* __CxxFrameHandler3 and 4 */
static int frame_handler(ExcRecord *rec, uint64_t frame, WinContext *ctx, DispatcherContext *dc, int fh4) {
    WinModule *m = winrun_module_at(dc->image_base);
    Tables t;
    if (!m || load_tables(&t, m, dc, fh4)) return ExceptionContinueSearch;
    uint64_t base = dc->image_base;
    /* a catch funclet. Version 3: the try block one of whose handlers begins where this function does; its function's frame is in a slot of this one
     * (the handler's dispFrame), and only its catch blocks' states are this frame's (wlo < state <= whi). Version 4: the tables say so, and they are
     * the funclet's own: its catch blocks' states numbered from 0 and ending at -1 (what Windows 11's vcruntime140_1.dll expects: tools/fh4conv.py) */
    const TryBlock *ftb = NULL;
    const Handler *fh = NULL;
    uint32_t begin = dc->function_entry->begin;
    if (!fh4)
        for (int i = 0; i < t.ntry && !fh; i++)
            for (int j = 0; j < t.tb[i].nh; j++)
                if (t.tb[i].h[j].handler == begin) { ftb = &t.tb[i]; fh = &t.tb[i].h[j]; break; }
    uint64_t parent = frame;
    int wlo = -2, whi = INT_MAX, funclet = fh || t.is_catch;
    if (fh) {
        parent = *(const uint64_t *)(frame + fh->frame);
        wlo = ftb->high;
        whi = ftb->catch_high;
    } else if (t.is_catch) parent = *(const uint64_t *)(frame + t.disp_frame);
    const CatchRec *cr = NULL;
    for (const CatchRec *r = thread()->catches; r; r = r->prev)
        if (r->frame == frame) { cr = r; break; }
    int state = cr ? cr->state : state_at(&t, dc->control_pc, base);

    if (rec->flags & (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND)) {
        int to = wlo;                           /* the frame is left: everything it made goes (a funclet: its catch block's objects) */
        if ((rec->flags & EXCEPTION_TARGET_UNWIND) && ours(rec) && rec->info[CI_FRAME] == frame) to = (int)(int64_t)rec->info[CI_TARGET_STATE];
        else if (rec->flags & EXCEPTION_TARGET_UNWIND) to = state_at(&t, dc->target_ip, base);    /* (a longjmp into this frame) */
        unwind_states(&t, base, parent, state, to, wlo);
        free(t.mem);
        return ExceptionContinueSearch;
    }

    int cxx = cxx_is_exception(rec);
    if ((!cxx && (t.flags & FI_EHS)) || (cxx && !rec->info[2])) {      /* not ours under /EHs; a rethrow with nothing to throw */
        free(t.mem);
        return ExceptionContinueSearch;
    }
    for (int i = 0; i < t.ntry; i++) {
        const TryBlock *b = &t.tb[i];
        if (state < b->low || state > b->high || b->low <= wlo || b->catch_high > whi) continue;
        for (int j = 0; j < b->nh; j++) {
            const Handler *h = &b->h[j];
            const CatchableType *conv = NULL;
            if (cxx ? handler_takes(h, base, rec, &conv) : ellipsis(h, base)) catch_here(rec, ctx, frame, parent, dc, &t, b, h, conv);
        }
    }
    free(t.mem);
    if (cxx && !funclet && (t.flags & FI_NOEXCEPT)) terminate_();      /* an exception leaves a noexcept function */
    return ExceptionContinueSearch;
}

static WINAPI_ int CxxFrameHandler3(ExcRecord *rec, uint64_t frame, WinContext *ctx, DispatcherContext *dc) { return frame_handler(rec, frame, ctx, dc, 0); }
static WINAPI_ int CxxFrameHandler4(ExcRecord *rec, uint64_t frame, WinContext *ctx, DispatcherContext *dc) { return frame_handler(rec, frame, ctx, dc, 1); }

/* ------------------------------------------------------------------ throwing */

/* the body of _CxxThrowException(object, throw information), with its caller's context (seh_capture_call). throw; is (NULL, NULL): the exception of the
 * innermost catch block that still runs (none: it goes out as it is, and nobody catches it). */
__attribute__((noreturn)) void cxx_throw(uint64_t obj, uint64_t ti, uint64_t a3, uint64_t a4, WinContext *ctx) {
    (void)a3;
    (void)a4;
    CxxThread *th = thread();
    uint64_t args[4] = { CXX_MAGIC, obj, ti, 0 };
    if (!obj && !ti) {
        for (const CatchRec *r = th->catches; r; r = r->prev)
            if (!r->abandoned && r->obj) { args[1] = r->obj; args[2] = r->ti; args[3] = r->tbase; break; }
    } else {
        WinModule *m = winrun_module_at(ti);
        args[3] = m ? m->base : 0;
        if (((const ThrowInfo *)ti)->attributes & 8) args[0] = CXX_MAGIC_PURE;
    }
    if (args[2]) th->uncaught++;
    if (winrun_verbose) {                       /* the type: the first catchable type's decorated name */
        const char *what = obj || ti ? "" : " (throw; with no exception)";
        if (args[2]) {
            const CatchableArray *ca = (const CatchableArray *)(args[3] + (uint32_t)((const ThrowInfo *)args[2])->catchable);
            if (ca->n > 0) what = ((const TypeDescriptor *)(args[3] + (uint32_t)((const CatchableType *)(args[3] + (uint32_t)ca->types[0]))->type))->name;
        }
        fprintf(stderr, "winrun: C++ %s %s at 0x%llx\n", obj || ti ? "throw" : "rethrow", what, (unsigned long long)ctx->rip);
    }
    seh_raise(CXX_EXCEPTION, EXCEPTION_NONCONTINUABLE, 4, args, ctx);
}

/* a throw of the runtime itself (rtti.c: std::bad_cast, std::bad_typeid), its tables at tbase, from the context of the program's call */
__attribute__((noreturn)) void cxx_throw_builtin(void *obj, const ThrowInfo *ti, uint64_t tbase, WinContext *ctx) {
    uint64_t args[4] = { CXX_MAGIC, (uint64_t)obj, (uint64_t)ti, tbase };
    thread()->uncaught++;
    seh_raise(CXX_EXCEPTION, EXCEPTION_NONCONTINUABLE, 4, args, ctx);
}

WINAPI_ void cxx_CxxThrowException(void *obj, const void *ti);
__asm__(".text\n.globl cxx_CxxThrowException\ncxx_CxxThrowException:\n lea cxx_throw(%rip), %r10\n jmp seh_capture_call\n");

static WINAPI_ int uncaught_exceptions(void) { return (int)thread()->uncaught; }
static WINAPI_ int uncaught_exception(void) { return thread()->uncaught > 0; }
static WINAPI_ void **current_exception(void) { return &thread()->cur_rec; }
static WINAPI_ void **current_exception_context(void) { return &thread()->cur_ctx; }
static WINAPI_ int *processing_throw(void) { return &thread()->processing; }
/* __AdjustPointer(object, displacement): a pointer to a base as a catchable type's displacement says (msvcp140.dll's exception_ptr code calls it) */
static WINAPI_ void *adjust_pointer(void *p, const int32_t *pmd) {
    CatchableType c = { 0, 0, pmd[0], pmd[1], pmd[2], 0, 0 };
    return (void *)adjust((uint64_t)p, &c);
}

/* ------------------------------------------------------------------ what vcruntime140.dll has besides: the memory and string functions */

static WINAPI_ void *v_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
static WINAPI_ void *v_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
static WINAPI_ void *v_memset(void *d, int c, size_t n) { return memset(d, c, n); }
static WINAPI_ int v_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
static WINAPI_ void *v_memchr(const void *s, int c, size_t n) { return memchr(s, c, n); }
static WINAPI_ char *v_strchr(const char *s, int c) { return strchr(s, c); }
static WINAPI_ char *v_strrchr(const char *s, int c) { return strrchr(s, c); }
static WINAPI_ char *v_strstr(const char *a, const char *b) { return strstr(a, b); }
static WINAPI_ uint16_t *v_wcschr(const uint16_t *s, uint16_t c) {
    for (;; s++) { if (*s == c) return (uint16_t *)s; if (!*s) return NULL; }
}
static WINAPI_ uint16_t *v_wcsrchr(const uint16_t *s, uint16_t c) {
    const uint16_t *last = NULL;
    for (;; s++) { if (*s == c) last = s; if (!*s) return (uint16_t *)last; }
}
static WINAPI_ uint16_t *v_wcsstr(const uint16_t *a, const uint16_t *b) {
    if (!*b) return (uint16_t *)a;
    for (; *a; a++) {
        size_t i = 0;
        while (b[i] && a[i] == b[i]) i++;
        if (!b[i]) return (uint16_t *)a;
    }
    return NULL;
}

#define X(name, fn) { name, (void *)fn }
const Win32Export cxx_vcruntime_exports[] = {
    X("_CxxThrowException", cxx_CxxThrowException), X("__CxxFrameHandler3", CxxFrameHandler3), X("__CxxFrameHandler4", CxxFrameHandler4),
    X("__std_terminate", terminate_), X("_purecall", purecall_), X("__uncaught_exceptions", uncaught_exceptions),
    X("__uncaught_exception", uncaught_exception), X("__current_exception", current_exception),
    X("__current_exception_context", current_exception_context), X("__processing_throw", processing_throw), X("__AdjustPointer", adjust_pointer),
    X("memcpy", v_memcpy), X("memmove", v_memmove), X("memset", v_memset), X("memcmp", v_memcmp), X("memchr", v_memchr), X("strchr", v_strchr),
    X("strrchr", v_strrchr), X("strstr", v_strstr), X("wcschr", v_wcschr), X("wcsrchr", v_wcsrchr), X("wcsstr", v_wcsstr),
    { NULL, NULL },
};
const Win32Export cxx_vcruntime1_exports[] = {
    X("__CxxFrameHandler4", CxxFrameHandler4),
    { NULL, NULL },
};
const Win32Export cxx_ucrtbase_exports[] = {
    X("terminate", terminate_), X("set_terminate", set_terminate_), X("_get_terminate", get_terminate_), X("abort", abort_),
    X("__std_terminate", terminate_),
    { NULL, NULL },
};
