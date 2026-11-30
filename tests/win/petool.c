/* Host driver for winrun's PE parser and unwinder (user/bin/winrun/pe.c, unwind.c), built by tests/host/test_winrun.py with gcc and the address and
 * undefined-behaviour sanitizers. It runs every stage the loader runs that does not need the target's memory: parse, build the image in a buffer, walk the
 * imports, apply the relocations for a move, read the TLS directory, decode the unwind information of every function, look up the exports.
 *
 *     petool FILE                 prints what it found (or "refused: REASON"), in a form the test compares with llvm-readobj
 *     petool --dll FILE           the same for a DLL, with its exports (by name and by ordinal)
 *     petool --fuzz FILE SEED N   N damaged copies of FILE (truncations, flipped bits, overwritten fields near the headers), every one parsed and loaded;
 *                                 prints "accepted A refused R": a crash or a sanitizer report is the failure
 *     petool --unwind-selftest    unwinds a hand-made function (pushes, an allocation, a frame register, a saved register and xmm6) from inside its
 *                                 prologue and from its body (after a dynamic allocation moved RSP), and a chained entry; prints "unwind ok" */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pe.h"
#include "unwind.h"

static int print_import(void *ctx, const PeImport *imp) {
    (void)ctx;
    if (imp->name) printf("import %s %s 0x%x\n", imp->dll, imp->name, imp->iat_rva);
    else printf("import %s #%u 0x%x\n", imp->dll, imp->ordinal, imp->iat_rva);
    return 0;
}

static int count_import(void *ctx, const PeImport *imp) {
    size_t n = strlen(imp->dll) + (imp->name ? strlen(imp->name) : 0);
    *(size_t *)ctx += n;
    return 0;
}

static const char *const regs[16] = { "RAX", "RCX", "RDX", "RBX", "RSP", "RBP", "RSI", "RDI", "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15" };

/* one unwind code in llvm-readobj's words */
static void print_code(const UnwindInfo *ui, unsigned k) {
    unsigned off = ui->code[k].offset, info = ui->code[k].info;
    uint32_t v = ui->code[k].value;
    switch (ui->code[k].op) {
    case UWOP_PUSH_NONVOL: printf("uwcode 0x%02X: PUSH_NONVOL reg=%s\n", off, regs[info]); break;
    case UWOP_ALLOC_LARGE: printf("uwcode 0x%02X: ALLOC_LARGE size=%u\n", off, v); break;
    case UWOP_ALLOC_SMALL: printf("uwcode 0x%02X: ALLOC_SMALL size=%u\n", off, v); break;
    case UWOP_SET_FPREG: printf("uwcode 0x%02X: SET_FPREG reg=%s, offset=0x%X\n", off, regs[ui->frame_reg], 16 * ui->frame_off); break;
    case UWOP_SAVE_NONVOL: printf("uwcode 0x%02X: SAVE_NONVOL reg=%s, offset=0x%X\n", off, regs[info], v); break;
    case UWOP_SAVE_NONVOL_FAR: printf("uwcode 0x%02X: SAVE_NONVOL_FAR reg=%s, offset=0x%X\n", off, regs[info], v); break;
    case UWOP_SAVE_XMM128: printf("uwcode 0x%02X: SAVE_XMM128 reg=XMM%u, offset=0x%X\n", off, info, v); break;
    case UWOP_SAVE_XMM128_FAR: printf("uwcode 0x%02X: SAVE_XMM128_FAR reg=XMM%u, offset=0x%X\n", off, info, v); break;
    case UWOP_PUSH_MACHFRAME: printf("uwcode 0x%02X: PUSH_MACHFRAME %s\n", off, info ? "w/ error code" : "w/o error code"); break;
    default: printf("uwcode 0x%02X: op %u\n", off, ui->code[k].op); break;
    }
}

/* All stages; 0 when the file is accepted, -1 when refused (err says why). */
static int load(const uint8_t *f, size_t len, int verbose, int dll, char *err, size_t errlen) {
    static PeImage pe;
    if ((dll ? pe_parse_dll : pe_parse)(&pe, f, len, err, errlen)) return -1;
    uint8_t *img = calloc(1, pe.size_of_image);
    if (!img) { snprintf(err, errlen, "no memory"); return -1; }
    pe_build(&pe, img);
    int rc = 0;
    size_t sum = 0;
    if (pe_imports(&pe, img, verbose ? print_import : count_import, &sum, err, errlen)) rc = -1;
    unsigned n = 0;
    uint64_t delta = pe.ndirs > PE_DIR_BASERELOC && pe.dir_size[PE_DIR_BASERELOC] ? 0x7650000ull : 0;     /* a move, when the image can be moved */
    if (!rc && pe_relocate(&pe, img, delta, &n, err, errlen)) rc = -1;
    if (!rc && verbose) {
        printf("base 0x%llx entry 0x%x size 0x%x headers 0x%x subsystem %u\n", (unsigned long long)pe.image_base, pe.entry_rva, pe.size_of_image,
               pe.size_of_headers, pe.subsystem);
        for (unsigned i = 0; i < pe.nsections; i++)
            printf("section %s 0x%x 0x%x 0x%x 0x%x 0x%x\n", pe.sec[i].name, pe.sec[i].vaddr, pe.sec[i].vsize, pe.sec[i].raw_off, pe.sec[i].raw_size, pe.sec[i].chars);
        printf("relocs %u\n", n);
    }
    /* W4: the TLS directory, at the moved base (its VAs were relocated with everything else); printed at the preferred base, as llvm-readobj does */
    PeTls tls;
    uint64_t at = pe.image_base + delta;
    int t = rc ? 0 : pe_tls(&pe, img, at, &tls, err, errlen);
    if (t < 0) rc = -1;
    if (t > 0 && verbose)
        printf("tls 0x%llx 0x%llx 0x%llx 0x%llx 0x%x 0x%x %u\n", (unsigned long long)(tls.start - delta), (unsigned long long)(tls.end - delta),
               (unsigned long long)(tls.index_va - delta), (unsigned long long)(tls.callbacks_va ? tls.callbacks_va - delta : 0), tls.zero_fill,
               tls.characteristics, tls.ncallbacks);
    /* W4: every function entry of .pdata and its unwind information */
    if (!rc && pe.ndirs > 3 && pe.dir_size[3]) {
        static UnwindInfo ui;
        uint32_t prva = pe.dir_rva[3], psize = pe.dir_size[3];
        for (uint32_t k = 0; k + 12 <= psize && (uint64_t)prva + k + 12 <= pe.size_of_image; k += 12) {
            RtFunc fe;
            memcpy(&fe, img + prva + k, 12);
            if (uw_lookup(img, pe.size_of_image, prva, psize, fe.begin) != (const RtFunc *)(img + prva + k)) {
                if (verbose) printf("lookup of 0x%x does not find its entry\n", fe.begin);
                rc = -1;
                snprintf(err, errlen, "the function table is not sorted");
                break;
            }
            if (uw_decode(img, pe.size_of_image, fe.unwind, &ui, err, errlen)) { rc = -1; break; }
            if (!verbose) continue;
            printf("func 0x%llx 0x%llx 0x%llx\n", (unsigned long long)(pe.image_base + fe.begin), (unsigned long long)(pe.image_base + fe.end),
                   (unsigned long long)(pe.image_base + fe.unwind));
            unsigned slots = (unsigned)((const uint8_t *)img)[fe.unwind + 2];
            printf("unwind %u 0x%x %u %u 0x%x %u", ui.version, ui.flags, ui.prolog, ui.frame_reg, ui.frame_off, slots);
            if (ui.flags & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER) && !(ui.flags & UNW_FLAG_CHAININFO))
                printf(" handler 0x%llx", (unsigned long long)(pe.image_base + ui.handler_rva));
            printf("\n");
            for (unsigned c = 0; c < ui.nops; c++) print_code(&ui, c);
        }
    }
    /* W4: the exports of a DLL, every ordinal and every name looked up through pe_export */
    if (!rc && pe.ndirs > 0 && pe.dir_size[0] && pe.dir_rva[0] + 40ull <= pe.size_of_image) {
        const uint8_t *d = img + pe.dir_rva[0];
        uint32_t obase, neat, nnames, names;
        memcpy(&obase, d + 16, 4); memcpy(&neat, d + 20, 4); memcpy(&nnames, d + 24, 4); memcpy(&names, d + 32, 4);
        for (uint32_t i = 0; i < neat && i < 70000 && !rc; i++) {
            uint32_t rva;
            const char *fwd;
            int r = pe_export(img, pe.size_of_image, pe.dir_rva[0], pe.dir_size[0], NULL, obase + i, &rva, &fwd, err, errlen);
            if (r < 0) rc = -1;
            if (!r && verbose) printf("export #%u 0x%x\n", obase + i, rva);
        }
        for (uint32_t i = 0; i < nnames && !rc && (uint64_t)names + 4ull * nnames <= pe.size_of_image; i++) {
            uint32_t nr, rva;
            memcpy(&nr, img + names + 4 * i, 4);
            if (nr >= pe.size_of_image || !memchr(img + nr, 0, pe.size_of_image - nr)) { snprintf(err, errlen, "bad export name"); rc = -1; break; }
            const char *fwd;
            int r = pe_export(img, pe.size_of_image, pe.dir_rva[0], pe.dir_size[0], (const char *)img + nr, 0, &rva, &fwd, err, errlen);
            if (r < 0) rc = -1;
            if (!r && verbose) printf("export %s 0x%x\n", (const char *)img + nr, rva);
        }
    }
    free(img);
    return rc;
}

static uint8_t *slurp(const char *path, size_t *len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { perror(path); exit(2); }
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t *b = malloc(n ? n : 1);
    if (fread(b, 1, n, fp) != (size_t)n) exit(2);
    fclose(fp);
    *len = (size_t)n;
    return b;
}

static uint64_t rng;
static uint32_t rnd(void) { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(rng >> 33); }

/* ---------------------------------------------------------------------- the unwind self-test: a function written down from the specification's tables
 *
 *     0: push rbp                  code (1, PUSH_NONVOL RBP)
 *     1: push rbx                  code (2, PUSH_NONVOL RBX)
 *     2: sub rsp, 0x40             code (6, ALLOC_SMALL 0x40)
 *     6: lea rbp, [rsp+0x20]       code (11, SET_FPREG), frame register RBP, frame offset 2 (0x20)
 *    11: mov [rsp+0x30], rsi       code (16, SAVE_NONVOL RSI at 0x30)
 *    16: movaps [rsp+0x10], xmm6   code (22, SAVE_XMM128 XMM6 at 0x10); the prologue is 22 bytes
 * With S the RSP after the allocation: xmm6 at S+0x10, rsi at S+0x30, rbx at S+0x40, rbp at S+0x48, the return address at S+0x50. */
static int fails;
#define CHECK(c) do { if (!(c)) { printf("unwind selftest: %s failed (line %d)\n", #c, __LINE__); fails++; } } while (0)

static int selftest(void) {
    static uint8_t img[0x3000];
    static uint64_t stack[64];
    uint8_t *u = img + 0x1000;
    const uint8_t codes[] = { 22, UWOP_SAVE_XMM128 | 6 << 4, 1, 0, 16, UWOP_SAVE_NONVOL | 6 << 4, 6, 0, 11, UWOP_SET_FPREG, 6, UWOP_ALLOC_SMALL | 7 << 4,
                              2, UWOP_PUSH_NONVOL | 3 << 4, 1, UWOP_PUSH_NONVOL | 5 << 4 };
    u[0] = 1 | UNW_FLAG_EHANDLER << 3;
    u[1] = 22;
    u[2] = 8;
    u[3] = 5 | 2 << 4;
    memcpy(u + 4, codes, sizeof codes);
    uint32_t handler = 0x2080;
    memcpy(u + 4 + 16, &handler, 4);
    RtFunc fe = { 0x2000, 0x2100, 0x1000 };
    memcpy(img + 0x1800, &fe, 12);
    /* a second entry: a fragment of the function (its own ALLOC_SMALL 0x10), chained to the first */
    uint8_t *c = img + 0x1100;
    c[0] = 1 | UNW_FLAG_CHAININFO << 3;
    c[1] = 0;
    c[2] = 1;                                                   /* one slot, padded to two: the chained entry follows at +8 */
    c[3] = 0;
    c[4] = 0; c[5] = UWOP_ALLOC_SMALL | 1 << 4;               /* 16 bytes */
    memcpy(c + 8, &fe, 12);
    RtFunc frag = { 0x2200, 0x2240, 0x1100 };
    memcpy(img + 0x180C, &frag, 12);
    CHECK(uw_lookup(img, sizeof img, 0x1800, 24, 0x2050) == (const RtFunc *)(img + 0x1800));
    CHECK(uw_lookup(img, sizeof img, 0x1800, 24, 0x2210) == (const RtFunc *)(img + 0x180C));
    CHECK(uw_lookup(img, sizeof img, 0x1800, 24, 0x2150) == NULL);

    uint64_t S = (uint64_t)(uintptr_t)&stack[16];
    uint64_t *s = &stack[16];
    s[0x30 / 8] = 0x5151;                                       /* rsi */
    s[0x40 / 8] = 0xB0B0;                                       /* rbx */
    s[0x48 / 8] = 0xBEBE;                                       /* rbp */
    s[0x50 / 8] = 0x140009999;                                  /* the return address */
    s[0x10 / 8] = 0x1111222233334444ull;                        /* xmm6, low half */
    s[0x18 / 8] = 0x5555666677778888ull;
    uint64_t base = 0x140000000;
    uint32_t h, data;
    uint64_t frame;
    WinContext ctx;
    char err[160];

    /* the body, after a dynamic allocation: RSP is 0x100 below S, the frame register still says where S is */
    memset(&ctx, 0, sizeof ctx);
    ctx.r[REG_RSP] = S - 0x100;
    ctx.r[REG_RBP] = S + 0x20;
    CHECK(uw_unwind(img, sizeof img, base, base + 0x2030, &fe, &ctx, UNW_FLAG_EHANDLER, &h, &data, &frame, err, sizeof err) == 0);
    CHECK(frame == S);
    CHECK(ctx.r[REG_RSI] == 0x5151 && ctx.r[REG_RBX] == 0xB0B0 && ctx.r[REG_RBP] == 0xBEBE);
    CHECK(ctx.rip == 0x140009999 && ctx.r[REG_RSP] == S + 0x58);
    CHECK(!memcmp(CTX_XMM(&ctx, 6), &s[2], 16));
    CHECK(h == 0x2080 && data == 0x1000 + 4 + 16 + 4);
    /* the same with only UNW_FLAG_UHANDLER asked for: no handler */
    memset(&ctx, 0, sizeof ctx);
    ctx.r[REG_RSP] = S;
    ctx.r[REG_RBP] = S + 0x20;
    CHECK(uw_unwind(img, sizeof img, base, base + 0x2030, &fe, &ctx, UNW_FLAG_UHANDLER, &h, &data, &frame, err, sizeof err) == 0 && h == 0);

    /* in the prologue after the sub (offset 6): the frame register is not set up, RSI and XMM6 not saved yet; no handler in a prologue */
    memset(&ctx, 0, sizeof ctx);
    ctx.r[REG_RSP] = S;
    ctx.r[REG_RSI] = 0x77;
    ctx.r[REG_RBP] = 0xDEAD;
    CHECK(uw_unwind(img, sizeof img, base, base + 0x2006, &fe, &ctx, UNW_FLAG_EHANDLER, &h, &data, &frame, err, sizeof err) == 0);
    CHECK(frame == S && h == 0);
    CHECK(ctx.r[REG_RSI] == 0x77 && ctx.r[REG_RBX] == 0xB0B0 && ctx.r[REG_RBP] == 0xBEBE && ctx.rip == 0x140009999 && ctx.r[REG_RSP] == S + 0x58);

    /* after the first push only (offset 1): RSP = S + 0x48 */
    memset(&ctx, 0, sizeof ctx);
    ctx.r[REG_RSP] = S + 0x48;
    ctx.r[REG_RBX] = 0x99;
    CHECK(uw_unwind(img, sizeof img, base, base + 0x2001, &fe, &ctx, UNW_FLAG_EHANDLER, &h, &data, &frame, err, sizeof err) == 0);
    CHECK(ctx.r[REG_RBX] == 0x99 && ctx.r[REG_RBP] == 0xBEBE && ctx.rip == 0x140009999 && ctx.r[REG_RSP] == S + 0x58);

    /* the chained fragment: its own 16 bytes, then all of the function's prologue */
    memset(&ctx, 0, sizeof ctx);
    ctx.r[REG_RSP] = S - 0x10;
    ctx.r[REG_RBP] = S + 0x20;
    CHECK(uw_unwind(img, sizeof img, base, base + 0x2210, &frag, &ctx, UNW_FLAG_EHANDLER, &h, &data, &frame, err, sizeof err) == 0);
    CHECK(ctx.r[REG_RSI] == 0x5151 && ctx.r[REG_RBX] == 0xB0B0 && ctx.r[REG_RBP] == 0xBEBE && ctx.rip == 0x140009999 && ctx.r[REG_RSP] == S + 0x58);
    CHECK(h == 0);                                              /* a chained entry gives no handler */

    /* the epilogue rule: RIP inside "add rsp, 0x40; pop rbx; pop rbp; ret" (at 0x2040), "lea rsp, [rbp+0x20]; pop rbx; pop rbp; ret" (0x2060),
     * "pop rbx; pop rbp; jmp out of the function" (0x2070); the rest of the epilogue is simulated, the prologue is not undone, no handler */
    const uint8_t ep1[] = { 0x48, 0x83, 0xC4, 0x40, 0x5B, 0x5D, 0xC3 }, ep2[] = { 0x48, 0x8D, 0x65, 0x20, 0x5B, 0x5D, 0xC3 };
    const uint8_t ep3[] = { 0x5B, 0x5D, 0xE9, 0x89, 0x03, 0x00, 0x00 }, inside[] = { 0x5B, 0x5D, 0xE9, 0x00, 0x00, 0x00, 0x00 };
    memcpy(img + 0x2040, ep1, sizeof ep1);
    memcpy(img + 0x2060, ep2, sizeof ep2);
    memcpy(img + 0x2070, ep3, sizeof ep3);
    memcpy(img + 0x2090, inside, sizeof inside);
    struct { uint32_t rva; uint64_t rsp; } eps[] = { { 0x2040, S }, { 0x2044, S + 0x40 }, { 0x2045, S + 0x48 }, { 0x2046, S + 0x50 }, { 0x2060, S - 0x80 },
                                                     { 0x2070, S + 0x40 }, { 0x2071, S + 0x48 } };
    for (unsigned i = 0; i < sizeof eps / sizeof eps[0]; i++) {
        memset(&ctx, 0, sizeof ctx);
        ctx.r[REG_RSP] = eps[i].rsp;
        ctx.r[REG_RBP] = eps[i].rva >= 0x2045 && eps[i].rva != 0x2060 && eps[i].rva != 0x2070 ? 0xBEBE : S + 0x20;
        ctx.r[REG_RBX] = eps[i].rva >= 0x2045 && eps[i].rva != 0x2060 && eps[i].rva != 0x2070 ? 0xB0B0 : 0x99;
        ctx.r[REG_RSI] = 0x77;
        int r = uw_unwind(img, sizeof img, base, base + eps[i].rva, &fe, &ctx, UNW_FLAG_EHANDLER, &h, &data, &frame, err, sizeof err);
        if (r || h || ctx.r[REG_RBX] != 0xB0B0 || ctx.r[REG_RBP] != 0xBEBE || ctx.rip != 0x140009999 || ctx.r[REG_RSP] != S + 0x58 || ctx.r[REG_RSI] != 0x77) {
            printf("unwind selftest: the epilogue at 0x%x unwinds wrong (rbx %llx rbp %llx rip %llx rsp-S %llx rsi %llx h %x)\n", eps[i].rva,
                   (unsigned long long)ctx.r[REG_RBX], (unsigned long long)ctx.r[REG_RBP], (unsigned long long)ctx.rip,
                   (unsigned long long)(ctx.r[REG_RSP] - S), (unsigned long long)ctx.r[REG_RSI], h);
            fails++;
        }
    }
    /* "pop rbx; pop rbp; jmp" to a place inside the function is not an epilogue: the prologue is undone (RSI from its save slot) */
    memset(&ctx, 0, sizeof ctx);
    ctx.r[REG_RSP] = S;
    ctx.r[REG_RBP] = S + 0x20;
    CHECK(uw_unwind(img, sizeof img, base, base + 0x2090, &fe, &ctx, UNW_FLAG_EHANDLER, &h, &data, &frame, err, sizeof err) == 0);
    CHECK(ctx.r[REG_RSI] == 0x5151 && h == 0x2080);

    /* damaged: a version 3, an operation that needs more slots than there are, a pc outside the entry */
    u[0] = 3;
    CHECK(uw_unwind(img, sizeof img, base, base + 0x2030, &fe, &ctx, UNW_FLAG_EHANDLER, &h, &data, &frame, err, sizeof err) < 0);
    u[0] = 1;
    u[2] = 1;                                                   /* SAVE_XMM128 needs two slots */
    UnwindInfo ui;
    CHECK(uw_decode(img, sizeof img, 0x1000, &ui, err, sizeof err) < 0);
    u[2] = 8;
    CHECK(uw_unwind(img, sizeof img, base, base + 0x2100, &fe, &ctx, UNW_FLAG_EHANDLER, &h, &data, &frame, err, sizeof err) < 0);
    if (!fails) printf("unwind ok\n");
    return fails ? 1 : 0;
}

int main(int argc, char **argv) {
    char err[256];
    if (argc == 2 && !strcmp(argv[1], "--unwind-selftest")) return selftest();
    if (argc == 2 || (argc == 3 && !strcmp(argv[1], "--dll"))) {
        size_t len;
        uint8_t *f = slurp(argv[argc - 1], &len);
        if (load(f, len, 1, argc == 3, err, sizeof err)) printf("refused: %s\n", err);
        free(f);
        return 0;
    }
    if (argc != 5 || strcmp(argv[1], "--fuzz")) { fprintf(stderr, "usage: petool FILE | petool --dll FILE | petool --fuzz FILE SEED N | petool --unwind-selftest\n"); return 2; }
    size_t len;
    uint8_t *orig = slurp(argv[2], &len);
    rng = strtoull(argv[3], NULL, 0);
    long count = strtol(argv[4], NULL, 0);
    long acc = 0, ref = 0;
    int dll = len > 0x200 && (orig[0x3C] | orig[0x3D] << 8) + 23 < (long)len && (orig[(orig[0x3C] | orig[0x3D] << 8) + 23] & 0x20);
    for (long i = 0; i < count; i++) {
        size_t n = len;
        uint8_t *f = malloc(len);                       /* exactly the damaged length: the sanitizer sees any read past it */
        memcpy(f, orig, len);
        switch (rnd() % 4) {
        case 0: n = rnd() % (len + 1); break;           /* truncated */
        case 1: for (int k = 1 + rnd() % 8; k--;) f[rnd() % len] ^= (uint8_t)(1u << (rnd() % 8)); break;           /* bits flipped anywhere */
        case 2: for (int k = 1 + rnd() % 4; k--;) { size_t at = rnd() % (len < 1024 ? len : 1024); f[at] ^= (uint8_t)(1u << (rnd() % 8)); } break;   /* in the headers */
        case 3: { size_t at = rnd() % (len < 1024 ? len - 4 : 1020); uint32_t v = rnd() % 4 ? rnd() : rnd() % 0x4000; memcpy(f + at, &v, 4); break; }  /* a field overwritten */
        }
        uint8_t *g = malloc(n ? n : 1);
        memcpy(g, f, n);
        if (load(g, n, 0, dll, err, sizeof err)) ref++; else acc++;
        free(g);
        free(f);
    }
    printf("accepted %ld refused %ld\n", acc, ref);
    free(orig);
    return 0;
}
