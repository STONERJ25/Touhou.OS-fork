/* RTTI for the programs winrun runs (docs/WINDOWS.md, "C++ exceptions and RTTI"): the built-in vcruntime140.dll's __RTtypeid, __RTDynamicCast,
 * __RTCastToVoid, __std_type_info_name, __std_type_info_compare, __std_type_info_hash, __std_type_info_destroy_list, __std_exception_copy and
 * __std_exception_destroy, and the runtime's own exception classes (std::exception, std::bad_cast, std::bad_typeid, std::__non_rtti_object) with their
 * vftables, RTTI and throw information. Written from the public descriptions of the x64 MSVC RTTI data (the complete object locator before each vftable,
 * the class hierarchy descriptor, the base class array and its descriptors with their displacements and attributes), from the C++ standard's rules for
 * dynamic_cast ([expr.dynamic.cast]) and typeid, from the public descriptions of Microsoft's name decoration for the type names, and from what Windows 11
 * prints for tests/win/cxxsrc/rtti.cpp (which also showed the hash: FNV-1a over the decorated name, folded). No implementation's code was looked at. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "winrun.h"
#include "seh.h"
#include "cxx.h"

typedef struct { uint32_t signature, offset, cd_offset; int32_t type, hierarchy, self; } ObjectLocator;      /* signature 1: RVAs, self finds the base */
typedef struct { uint32_t signature, attributes, nbases; int32_t bases; } Hierarchy;                          /* attributes: 1 multiple, 2 virtual bases */
typedef struct { int32_t type; uint32_t ncontained; int32_t mdisp, pdisp, vdisp; uint32_t attributes; int32_t hierarchy; } BaseClass;
#define BCD_NOTVISIBLE        0x01              /* on a private or protected path from the complete class */
#define BCD_AMBIGUOUS         0x02
#define BCD_PRIVORPROTBASE    0x04              /* inherited privately or protectedly by its own derived class */
#define BCD_PRIVORPROTINCOMPOBJ 0x08

/* ------------------------------------------------------------------ the complete object */

typedef struct {
    uint64_t base;                              /* the image the locator's RVAs count from */
    const ObjectLocator *col;
    const Hierarchy *h;
    uint64_t complete;                          /* the complete object */
} Obj;

/* the complete object of a polymorphic subobject at p (whose vfptr is its first field): 0 when its vftable has no usable locator */
static int find_complete(uint64_t p, Obj *o) {
    const uint64_t *vft = *(const uint64_t *const *)p;
    const ObjectLocator *col = (const ObjectLocator *)vft[-1];
    WinModule *m = winrun_module_at((uint64_t)col);
    uint64_t base = (uint64_t)col - (uint32_t)col->self;
    if (col->signature != 1 || (m && m->base != base)) return 0;
    o->base = base;
    o->col = col;
    o->h = (const Hierarchy *)(base + (uint32_t)col->hierarchy);
    o->complete = p - col->offset;
    if (col->cd_offset) o->complete -= *(const int32_t *)(p - col->cd_offset);
    return 1;
}
static const BaseClass *bcd(const Obj *o, uint32_t i) {
    const int32_t *arr = (const int32_t *)(o->base + (uint32_t)o->h->bases);
    return (const BaseClass *)(o->base + (uint32_t)arr[i]);
}
static int same_type(const Obj *o, const BaseClass *b, const TypeDescriptor *t) {
    const TypeDescriptor *bt = (const TypeDescriptor *)(o->base + (uint32_t)b->type);
    return bt == t || !strcmp(bt->name, t->name);
}
/* the offset of base i's subobject in the complete object (through the virtual base table when it is a virtual base or inside one) */
static int64_t bcd_offset(const Obj *o, const BaseClass *b) {
    int64_t off = b->mdisp;
    if (b->pdisp >= 0) off += (int64_t)*(const int32_t *)(*(const uint64_t *)(o->complete + b->pdisp) + b->vdisp) + b->pdisp;
    return off;
}

/* ------------------------------------------------------------------ the runtime's own exception classes */

/* { vfptr, what, owned }: the layout of std::exception the compiler sees in a program (tests/win/cxxsrc/cxx.h) */
typedef struct { const void *vfptr; const char *what; uint8_t owned; } Exception;

static void data_copy(const Exception *from, Exception *to) {
    to->what = NULL;
    to->owned = 0;
    if (from->owned && from->what) {
        char *s = strdup(from->what);
        if (s) { to->what = s; to->owned = 1; }
    } else to->what = from->what;
}
static void data_destroy(Exception *e) {
    if (e->owned) free((void *)e->what);
    e->what = NULL;
    e->owned = 0;
}
static WINAPI_ void std_exception_copy(const Exception *from_data, Exception *to_data) {
    /* the arguments point at the data part (what, owned) of two exceptions */
    const Exception *from = (const Exception *)((const char *)from_data - 8);
    Exception *to = (Exception *)((char *)to_data - 8);
    data_copy(from, to);
}
static WINAPI_ void std_exception_destroy(Exception *data) { data_destroy((Exception *)((char *)data - 8)); }

enum { C_EXCEPTION, C_BAD_CAST, C_BAD_TYPEID, C_NON_RTTI, NCLASSES };
static const char *const class_names[NCLASSES] = { ".?AVexception@std@@", ".?AVbad_cast@std@@", ".?AVbad_typeid@std@@", ".?AV__non_rtti_object@std@@" };
static const int class_parent[NCLASSES] = { -1, C_EXCEPTION, C_EXCEPTION, C_BAD_TYPEID };

/* everything the classes need with RVAs, in one block whose image base is below winrun's own code (all of it is in the first few MiB) */
static uint8_t g_blk[4096] __attribute__((aligned(16)));
static uint64_t g_base;
static size_t g_used;
static const void *g_vft[NCLASSES];             /* each class's vftable (slot 0 the deleting destructor, slot 1 what) */
static const ThrowInfo *g_throw[NCLASSES];
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static WINAPI_ void *exc_deleting_dtor(Exception *e, unsigned flags) { (void)flags; data_destroy(e); return e; }
static WINAPI_ const char *exc_what(const Exception *e) { return e->what ? e->what : "Unknown exception"; }
static WINAPI_ void exc_dtor(Exception *e) { data_destroy(e); }
#define COPY(n, c) static WINAPI_ Exception *copy_##n(Exception *to, const Exception *from) { data_copy(from, to); to->vfptr = g_vft[c]; return to; }
COPY(exception, C_EXCEPTION)
COPY(bad_cast, C_BAD_CAST)
COPY(bad_typeid, C_BAD_TYPEID)
COPY(non_rtti, C_NON_RTTI)
static void *const copies[NCLASSES] = { (void *)copy_exception, (void *)copy_bad_cast, (void *)copy_bad_typeid, (void *)copy_non_rtti };

static void *place(size_t size) {
    g_used = (g_used + 15) & ~(size_t)15;
    if (g_used + size > sizeof g_blk) { fprintf(stderr, "winrun: the C++ runtime's tables do not fit\n"); _exit(127); }
    void *p = g_blk + g_used;
    g_used += size;
    return p;
}
static int32_t rva(const void *p) { return (int32_t)((uint64_t)p - g_base); }

static void build_classes(void) {
    uint64_t lo = (uint64_t)g_blk;
    const void *fns[] = { (void *)exc_deleting_dtor, (void *)exc_what, (void *)exc_dtor, copies[0], copies[1], copies[2], copies[3] };
    for (unsigned i = 0; i < sizeof fns / sizeof fns[0]; i++) if ((uint64_t)fns[i] < lo) lo = (uint64_t)fns[i];
    g_base = lo & ~0xFFFull;
    TypeDescriptor *td[NCLASSES];
    BaseClass *self_bcd[NCLASSES];
    for (int c = 0; c < NCLASSES; c++) {
        size_t n = strlen(class_names[c]) + 1;
        td[c] = place(sizeof(TypeDescriptor) + n);
        memcpy(td[c]->name, class_names[c], n);
    }
    for (int c = 0; c < NCLASSES; c++) {
        int depth = 0;
        for (int k = c; k >= 0; k = class_parent[k]) depth++;
        Hierarchy *h = place(sizeof *h);
        int32_t *arr = place(sizeof(int32_t) * (size_t)depth);
        int i = 0;
        for (int k = c; k >= 0; k = class_parent[k], i++) {
            BaseClass *b = place(sizeof *b);
            *b = (BaseClass){ rva(td[k]), (uint32_t)(depth - i - 1), 0, -1, 0, 0x40, rva(h) };
            arr[i] = rva(b);
            if (k == c) self_bcd[c] = b;
        }
        *h = (Hierarchy){ 0, 0, (uint32_t)depth, rva(arr) };
        ObjectLocator *col = place(sizeof *col);
        *col = (ObjectLocator){ 1, 0, 0, rva(td[c]), rva(h), rva(col) };
        const void **vft = place(3 * sizeof(void *));
        vft[0] = col;
        vft[1] = (void *)exc_deleting_dtor;
        vft[2] = (void *)exc_what;
        g_vft[c] = vft + 1;
        (void)self_bcd;
    }
    for (int c = 0; c < NCLASSES; c++) {
        int depth = 0;
        for (int k = c; k >= 0; k = class_parent[k]) depth++;
        CatchableArray *ca = place(sizeof(CatchableArray) + sizeof(int32_t) * (size_t)depth);
        ca->n = depth;
        int i = 0;
        for (int k = c; k >= 0; k = class_parent[k], i++) {
            CatchableType *ct = place(sizeof *ct);
            *ct = (CatchableType){ 0, rva(td[k]), 0, -1, 0, (int32_t)sizeof(Exception), rva(copies[k]) };
            ca->types[i] = rva(ct);
        }
        ThrowInfo *ti = place(sizeof *ti);
        *ti = (ThrowInfo){ 0, rva((void *)exc_dtor), 0, rva(ca) };
        g_throw[c] = ti;
    }
}

/* throws one of them (a string literal as its message) from the program's context */
static __attribute__((noreturn)) void throw_builtin(int c, const char *what, WinContext *ctx) {
    pthread_once(&g_once, build_classes);
    Exception e = { g_vft[c], what, 0 };
    cxx_throw_builtin(&e, g_throw[c], g_base, ctx);
}

/* ------------------------------------------------------------------ typeid, dynamic_cast */

/* __RTtypeid(object): the type descriptor of a polymorphic object's complete class; a null pointer throws std::bad_typeid, an object without RTTI
 * std::__non_rtti_object (entered through seh_capture_call: ctx is the program's call) */
void *rt_typeid(uint64_t p, uint64_t a2, uint64_t a3, uint64_t a4, WinContext *ctx) {
    (void)a2; (void)a3; (void)a4;
    if (!p) throw_builtin(C_BAD_TYPEID, "Attempted a typeid of nullptr pointer!", ctx);
    Obj o;
    if (!find_complete(p, &o)) throw_builtin(C_NON_RTTI, "Bad read pointer - no RTTI data!", ctx);
    return (void *)(o.base + (uint32_t)o.col->type);
}

/* __RTCastToVoid(object): the complete object (dynamic_cast<void *>) */
static WINAPI_ void *rt_cast_to_void(uint64_t p) {
    Obj o;
    if (!p || !find_complete(p, &o)) return NULL;
    return (void *)o.complete;
}

/* is base class j (in the array) inside the subtree of entry i (the bases of i follow it, ncontained of them)? */
static int contains(const Obj *o, uint32_t i, uint32_t j) { return j > i && j <= i + bcd(o, i)->ncontained; }
/* is the path from entry i down to entry j (inside it) public? Every entry on the way below i must not be a private or protected base of its parent. */
static int public_path(const Obj *o, uint32_t i, uint32_t j) {
    uint32_t k = i;
    while (k != j) {
        uint32_t next = k + 1, found = 0;
        while (next <= k + bcd(o, k)->ncontained) {      /* the direct bases of k, one subtree each */
            if (contains(o, next, j) || next == j) {
                if (bcd(o, next)->attributes & BCD_PRIVORPROTBASE) return 0;
                k = next;
                found = 1;
                break;
            }
            next += bcd(o, next)->ncontained + 1;
        }
        if (!found) return 0;
    }
    return 1;
}

/* __RTDynamicCast(p, vfdelta, source type, target type, is a reference): [expr.dynamic.cast]/8. p points at the vfptr of a subobject of static type
 * src (vfdelta before it is the subobject); the result is the target's subobject: a downcast (the source subobject is a public base of exactly one target
 * subobject that contains it), else a cross-cast (the source is a public base of the complete object, and the target an unambiguous public base of it).
 * A failed reference cast throws std::bad_cast. */
void *rt_dynamic_cast(uint64_t p, uint64_t vfdelta, uint64_t src, uint64_t dst, WinContext *ctx) {
    int is_ref = (int)*(const uint64_t *)(ctx->r[REG_RSP] + 32);       /* the fifth argument, on the caller's stack after the shadow space */
    if (!p) return NULL;
    Obj o;
    if (!find_complete(p, &o)) throw_builtin(C_NON_RTTI, "Access violation - no RTTI data!", ctx);
    uint64_t sub = p - (int32_t)vfdelta;
    int64_t sub_off = (int64_t)(sub - o.complete);
    const TypeDescriptor *s = (const TypeDescriptor *)src, *t = (const TypeDescriptor *)dst;
    uint32_t n = o.h->nbases, si = n;
    for (uint32_t i = 0; i < n; i++)
        if (same_type(&o, bcd(&o, i), s) && bcd_offset(&o, bcd(&o, i)) == sub_off) { si = i; break; }
    void *result = NULL;
    if (si < n) {
        /* a downcast (or the same type): target subobjects that contain the source through a public path */
        uint32_t found = n, count = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (!same_type(&o, bcd(&o, i), t)) continue;
            if ((i == si || contains(&o, i, si)) && public_path(&o, i, si)) {
                int64_t off = bcd_offset(&o, bcd(&o, i));
                if (!count || bcd_offset(&o, bcd(&o, found)) != off) count++;
                found = i;
            }
        }
        if (count == 1) result = (void *)(o.complete + bcd_offset(&o, bcd(&o, found)));
        else if (!count && !(bcd(&o, si)->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTINCOMPOBJ))) {
            /* a cross-cast: the target must be an unambiguous public base of the complete object */
            uint32_t ti = n, tcount = 0;
            for (uint32_t i = 0; i < n; i++) {
                if (!same_type(&o, bcd(&o, i), t)) continue;
                if (!tcount || bcd_offset(&o, bcd(&o, ti)) != bcd_offset(&o, bcd(&o, i))) tcount++;
                ti = i;
            }
            if (tcount == 1 && !(bcd(&o, ti)->attributes & (BCD_NOTVISIBLE | BCD_AMBIGUOUS | BCD_PRIVORPROTINCOMPOBJ)))
                result = (void *)(o.complete + bcd_offset(&o, bcd(&o, ti)));
        }
    }
    if (!result && is_ref) throw_builtin(C_BAD_CAST, "Bad dynamic_cast!", ctx);
    return result;
}

WINAPI_ void *rtti_RTtypeid(void *p);
WINAPI_ void *rtti_RTDynamicCast(void *p, long vfdelta, void *src, void *dst, int is_ref);
__asm__(".text\n"
        ".globl rtti_RTtypeid\nrtti_RTtypeid:\n lea rt_typeid(%rip), %r10\n jmp seh_capture_call\n"
        ".globl rtti_RTDynamicCast\nrtti_RTDynamicCast:\n lea rt_dynamic_cast(%rip), %r10\n jmp seh_capture_call\n");

/* ------------------------------------------------------------------ type_info */

/* the decorated name of a type as Microsoft's undecorator shows it for type_info::name (tests/win/cxxsrc/rtti.cpp lists what Windows 11 prints): built-in
 * types, classes, structs, unions and enums with their namespaces and template arguments, pointers (with __ptr64 and their target's qualifiers), arrays.
 * The decoration remembers the first ten names of a scope (the parts of qualified names, a template instance as one name) and a digit refers back to one;
 * a template's arguments are a scope of their own whose name 0 is the template's name (Windows 11: Tri<Extra1,Extra1 *> is ?$Tri@UExtra1@@PEAU1@@). */
typedef struct { char buf[4096]; size_t used; } NameStore;
typedef struct {
    const char *p;
    char *out;
    size_t len, cap;
    int bad;
    const char *names[10];
    size_t nlen[10];
    int nnames;
    NameStore *store;
} Und;
static void put(Und *u, const char *s, size_t n) {
    if (u->len + n + 1 > u->cap) { u->bad = 1; return; }
    memcpy(u->out + u->len, s, n);
    u->len += n;
    u->out[u->len] = 0;
}
static void puts_(Und *u, const char *s) { put(u, s, strlen(s)); }
static char last(const Und *u) { return u->len ? u->out[u->len - 1] : 0; }
static void remember(Und *u, const char *s, size_t n) {
    if (u->nnames == 10) return;
    NameStore *st = u->store;
    if (st->used + n + 1 > sizeof st->buf) { u->bad = 1; return; }
    char *k = st->buf + st->used;
    memcpy(k, s, n);
    k[n] = 0;
    st->used += n + 1;
    u->names[u->nnames] = k;
    u->nlen[u->nnames++] = n;
}

static long long number(Und *u) {
    int neg = 0;
    if (*u->p == '?') { neg = 1; u->p++; }
    long long v = 0;
    if (*u->p >= '0' && *u->p <= '9') v = *u->p++ - '0' + 1;
    else {
        while (*u->p >= 'A' && *u->p <= 'P') v = v * 16 + (*u->p++ - 'A');
        if (*u->p != '@') { u->bad = 1; return 0; }
        u->p++;
    }
    return neg ? -v : v;
}
static void type(Und *u);

/* one part of a qualified name into the output, remembered in the scope's names: NAME@, a back-reference digit, or a template instance ?$NAME@ARGS@ */
static void fragment(Und *u) {
    size_t start = u->len;
    if (*u->p >= '0' && *u->p <= '9') {
        int i = *u->p++ - '0';
        if (i >= u->nnames) { u->bad = 1; return; }
        put(u, u->names[i], u->nlen[i]);
        return;
    }
    if (u->p[0] == '?' && u->p[1] == '$') {
        u->p += 2;
        const char *at = strchr(u->p, '@');
        if (!at || at == u->p) { u->bad = 1; return; }
        Und args = *u;                          /* the arguments' scope: the template's name first */
        args.nnames = 0;
        remember(&args, u->p, (size_t)(at - u->p));
        put(&args, u->p, (size_t)(at - u->p));
        args.p = at + 1;
        puts_(&args, "<");
        for (int first = 1; *args.p && *args.p != '@' && !args.bad; first = 0) {
            if (!first) puts_(&args, ",");
            if (args.p[0] == '$' && args.p[1] == '0') {
                args.p += 2;
                char num[32];
                snprintf(num, sizeof num, "%lld", number(&args));
                puts_(&args, num);
            } else type(&args);
        }
        if (*args.p != '@') args.bad = 1;
        else args.p++;
        if (last(&args) == '>') puts_(&args, " ");
        puts_(&args, ">");
        u->p = args.p;
        u->len = args.len;
        u->bad |= args.bad;
    } else {
        const char *at = strchr(u->p, '@');
        if (!at || at == u->p) { u->bad = 1; return; }
        put(u, u->p, (size_t)(at - u->p));
        u->p = at + 1;
    }
    if (!u->bad) remember(u, u->out + start, u->len - start);
}

/* NAME@SCOPE@...@@ (innermost first), printed SCOPE::NAME; its parts are names of the scope it appears in */
static void qualified(Und *u) {
    char parts[8][512];
    size_t lens[8];
    int n = 0;
    while (*u->p && *u->p != '@' && !u->bad) {
        if (n == 8) { u->bad = 1; return; }
        char *out = u->out;
        size_t len = u->len, cap = u->cap;
        u->out = parts[n];
        u->len = 0;
        u->cap = sizeof parts[n];
        fragment(u);
        lens[n++] = u->len;
        u->out = out;
        u->len = len;
        u->cap = cap;
    }
    if (u->bad || *u->p != '@') { u->bad = 1; return; }
    u->p++;
    for (int i = n - 1; i >= 0; i--) {
        put(u, parts[i], lens[i]);
        if (i) puts_(u, "::");
    }
}

static const char *cv_name(char c) {
    switch (c) {
    case 'A': return "";
    case 'B': return " const";
    case 'C': return " volatile";
    case 'D': return " const volatile";
    }
    return NULL;
}

static void type(Und *u) {
    static const char *const simple[] = { ['C'] = "signed char", ['D'] = "char", ['E'] = "unsigned char", ['F'] = "short", ['G'] = "unsigned short",
                                          ['H'] = "int", ['I'] = "unsigned int", ['J'] = "long", ['K'] = "unsigned long", ['M'] = "float",
                                          ['N'] = "double", ['O'] = "long double", ['X'] = "void" };
    char c = *u->p;
    if (!c) { u->bad = 1; return; }
    if (c >= 'C' && c <= 'X' && simple[(int)c]) { u->p++; puts_(u, simple[(int)c]); return; }
    if (c == '_') {
        static const char *const ext[] = { ['J'] = "__int64", ['K'] = "unsigned __int64", ['N'] = "bool", ['W'] = "wchar_t", ['S'] = "char16_t",
                                           ['U'] = "char32_t", ['Q'] = "char8_t" };
        char d = u->p[1];
        if (d >= 'J' && d <= 'W' && ext[(int)d]) { u->p += 2; puts_(u, ext[(int)d]); return; }
        u->bad = 1;
        return;
    }
    if (c == '?') {                             /* a type with its qualifiers (at the top of a type_info name: none) */
        const char *q = cv_name(u->p[1]);
        if (!q) { u->bad = 1; return; }
        u->p += 2;
        type(u);
        puts_(u, q);
        return;
    }
    if (c == 'U' || c == 'V' || c == 'T') {
        u->p++;
        puts_(u, c == 'U' ? "struct " : c == 'V' ? "class " : "union ");
        qualified(u);
        return;
    }
    if (c == 'W' && u->p[1] >= '0' && u->p[1] <= '7') {
        u->p += 2;
        puts_(u, "enum ");
        qualified(u);
        return;
    }
    if (c == 'P' || c == 'Q' || c == 'R' || c == 'S' || c == 'A') {    /* a pointer (Q R S: itself const, volatile, both) or a reference */
        u->p++;
        int ptr64 = 0;
        if (*u->p == 'E') { ptr64 = 1; u->p++; }
        const char *q = cv_name(*u->p);
        if (!q) { u->bad = 1; return; }
        u->p++;
        type(u);
        puts_(u, q);
        puts_(u, c == 'A' ? " &" : " *");
        if (ptr64) puts_(u, " __ptr64");
        if (c == 'Q') puts_(u, " const");
        else if (c == 'R') puts_(u, " volatile");
        else if (c == 'S') puts_(u, " const volatile");
        return;
    }
    if (c == '$' && u->p[1] == '$') {
        if (u->p[2] == 'T') { u->p += 3; puts_(u, "std::nullptr_t"); return; }
        if (u->p[2] == 'B' && u->p[3] == 'Y') {          /* an array: the number of dimensions, each one, the element */
            u->p += 4;
            long long nd = number(u);
            long long dims[8];
            if (nd < 1 || nd > 8) { u->bad = 1; return; }
            for (long long i = 0; i < nd; i++) dims[i] = number(u);
            type(u);
            puts_(u, " ");
            for (long long i = 0; i < nd; i++) {
                char num[40];
                snprintf(num, sizeof num, "[%lld]", dims[i]);
                puts_(u, num);
            }
            return;
        }
    }
    u->bad = 1;                                 /* (a back-reference to a type, as in function types: not in the names typeid gives here) */
}

/* the undecorated name of a type_info's decorated name (without its leading dot), or NULL */
static char *undecorate(const char *decorated) {
    size_t cap = strlen(decorated) * 4 + 256;
    char *out = malloc(cap);
    if (!out) return NULL;
    NameStore *store = malloc(sizeof *store);
    if (!store) { free(out); return NULL; }
    store->used = 0;
    Und u = { decorated, out, 0, cap, 0, { NULL }, { 0 }, 0, store };
    out[0] = 0;
    type(&u);
    free(store);
    if (u.bad || *u.p) { free(out); return NULL; }
    return out;
}

typedef struct { const char *undecorated; char decorated[1]; } TypeInfoData;

/* __std_type_info_name: made once per type descriptor (the pointer is kept in it), never freed before the process ends */
static WINAPI_ const char *std_type_info_name(TypeInfoData *d, void *root) {
    (void)root;
    const char *have = __atomic_load_n(&d->undecorated, __ATOMIC_ACQUIRE);
    if (have) return have;
    char *s = undecorate(d->decorated + 1);
    if (!s) s = strdup(d->decorated + 1);
    if (!s) return d->decorated;
    const char *expected = NULL;
    if (!__atomic_compare_exchange_n(&d->undecorated, &expected, s, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { free(s); return expected; }
    return s;
}
/* __std_type_info_compare: the same descriptor, or the same decorated name (after its leading dot) */
static WINAPI_ int std_type_info_compare(const TypeInfoData *a, const TypeInfoData *b) {
    if (a == b) return 0;
    return strcmp(a->decorated + 1, b->decorated + 1);
}
/* __std_type_info_hash: FNV-1a (64 bits) over the decorated name after its leading dot, the high half folded into the low one (what Windows 11 gives) */
static WINAPI_ uint64_t std_type_info_hash(const TypeInfoData *d) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const unsigned char *p = (const unsigned char *)d->decorated + 1; *p; p++) h = (h ^ *p) * 0x100000001b3ull;
    return h ^ (h >> 32);
}
static WINAPI_ void std_type_info_destroy_list(void *root) { (void)root; }

#define X(name, fn) { name, (void *)fn }
const Win32Export rtti_vcruntime_exports[] = {
    X("__RTtypeid", rtti_RTtypeid), X("__RTDynamicCast", rtti_RTDynamicCast), X("__RTCastToVoid", rt_cast_to_void),
    X("__std_type_info_name", std_type_info_name), X("__std_type_info_compare", std_type_info_compare), X("__std_type_info_hash", std_type_info_hash),
    X("__std_type_info_destroy_list", std_type_info_destroy_list), X("__std_exception_copy", std_exception_copy),
    X("__std_exception_destroy", std_exception_destroy),
    { NULL, NULL },
};
