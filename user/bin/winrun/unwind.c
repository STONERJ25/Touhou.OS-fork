/* The x64 unwinder of winrun (docs/WINDOWS.md, W4), written from Microsoft Learn's "x64 exception handling" (see unwind.h). It does what the page's
 * "Unwind procedure" describes for a function that has a RUNTIME_FUNCTION entry: the prologue's operations are undone in the order the UNWIND_CODE array
 * lists them (the reverse of the prologue), the ones whose code offset lies after the current offset in a prologue are left out, a chained entry's
 * operations are all undone, and then the return address is popped (or, after UWOP_PUSH_MACHFRAME, the machine frame gives RIP and RSP).
 *
 * The offsets of UWOP_SAVE_NONVOL and UWOP_SAVE_XMM128 are from the frame's fixed stack allocation: when the function has a frame register and it is
 * established, the unwind starts from FrameRegister - 16 * FrameOffset (that value is also the establisher frame), so a function that changed RSP with a
 * dynamic allocation unwinds the same way. A RIP inside an epilogue is unwound by simulating the rest of the epilogue (epilogue(), below), as the
 * specification says, and gets no handler. No other implementation was looked at. */
#include <string.h>
#include "unwind.h"

#include <stdio.h>
#define FAIL(...) do { if (err && errlen) snprintf(err, errlen, __VA_ARGS__); return -1; } while (0)

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t stack64(uint64_t at) { uint64_t v; memcpy(&v, (const void *)(uintptr_t)at, 8); return v; }

const RtFunc *uw_lookup(const uint8_t *image, uint32_t image_size, uint32_t pdata_rva, uint32_t pdata_size, uint32_t rva) {
    if (!pdata_size || (uint64_t)pdata_rva + pdata_size > image_size || pdata_rva % 4) return NULL;
    const uint8_t *t = image + pdata_rva;
    size_t lo = 0, hi = pdata_size / 12;
    while (lo < hi) {                                           /* the entries are sorted by BeginAddress and do not overlap */
        size_t mid = lo + (hi - lo) / 2;
        uint32_t b = rd32(t + 12 * mid), e = rd32(t + 12 * mid + 4);
        if (rva < b) hi = mid;
        else if (rva >= e) lo = mid + 1;
        else return (const RtFunc *)(t + 12 * mid);
    }
    return NULL;
}

/* how many 16-bit slots an operation takes (0: not valid in this version) */
static unsigned slots(unsigned version, unsigned op, unsigned info) {
    switch (op) {
    case UWOP_PUSH_NONVOL: case UWOP_ALLOC_SMALL: case UWOP_SET_FPREG: case UWOP_PUSH_MACHFRAME: return 1;
    case UWOP_ALLOC_LARGE: return info == 0 ? 2 : info == 1 ? 3 : 0;
    case UWOP_SAVE_NONVOL: case UWOP_SAVE_XMM128: return 2;
    case UWOP_SAVE_NONVOL_FAR: case UWOP_SAVE_XMM128_FAR: return 3;
    case UWOP_EPILOG: return version == 2 ? 1 : 0;          /* version 2 describes its epilogues with these; version 1's codes 6 and 7 are obsolete */
    }
    return 0;
}

int uw_decode(const uint8_t *image, uint32_t image_size, uint32_t rva, UnwindInfo *ui, char *err, size_t errlen) {
    memset(ui, 0, sizeof *ui);
    if (rva % 4 || (uint64_t)rva + 4 > image_size) FAIL("unwind info at RVA 0x%x is not aligned or outside the image", rva);
    const uint8_t *u = image + rva;
    ui->version = u[0] & 7;
    ui->flags = u[0] >> 3;
    ui->prolog = u[1];
    ui->ncodes = u[2];
    ui->frame_reg = u[3] & 15;
    ui->frame_off = u[3] >> 4;
    if (ui->version != 1 && ui->version != 2) FAIL("unwind info at RVA 0x%x: version %u", rva, ui->version);
    uint64_t after = (uint64_t)rva + 4 + 2 * ((ui->ncodes + 1) & ~1u);
    if (after > image_size) FAIL("unwind info at RVA 0x%x: the codes run off the image", rva);
    if (ui->flags & UNW_FLAG_CHAININFO) {
        if (after + 12 > image_size) FAIL("unwind info at RVA 0x%x: the chained entry runs off the image", rva);
        ui->chained = (RtFunc){ rd32(image + after), rd32(image + after + 4), rd32(image + after + 8) };
        if (ui->chained.begin >= ui->chained.end || ui->chained.end > image_size) FAIL("unwind info at RVA 0x%x: a bad chained entry", rva);
    } else if (ui->flags & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER)) {
        if (after + 4 > image_size) FAIL("unwind info at RVA 0x%x: the handler runs off the image", rva);
        ui->handler_rva = rd32(image + after);
        ui->handler_data_rva = (uint32_t)(after + 4);
        if (ui->handler_rva >= image_size) FAIL("unwind info at RVA 0x%x: the handler 0x%x is outside the image", rva, ui->handler_rva);
    }
    const uint8_t *c = u + 4;
    for (unsigned k = 0; k < ui->ncodes;) {
        unsigned off = c[2 * k], op = c[2 * k + 1] & 15, info = c[2 * k + 1] >> 4, n = slots(ui->version, op, info);
        if (!n) FAIL("unwind info at RVA 0x%x: operation %u (info %u) is not valid in version %u", rva, op, info, ui->version);
        if (k + n > ui->ncodes) FAIL("unwind info at RVA 0x%x: operation %u needs %u slots past the end", rva, op, n);
        uint32_t v = 0;
        switch (op) {
        case UWOP_ALLOC_LARGE: v = info == 0 ? 8u * rd16(c + 2 * k + 2) : rd32(c + 2 * k + 2); break;
        case UWOP_ALLOC_SMALL: v = 8 * info + 8; break;
        case UWOP_SAVE_NONVOL: v = 8u * rd16(c + 2 * k + 2); break;
        case UWOP_SAVE_XMM128: v = 16u * rd16(c + 2 * k + 2); break;
        case UWOP_SAVE_NONVOL_FAR: case UWOP_SAVE_XMM128_FAR: v = rd32(c + 2 * k + 2); break;
        case UWOP_SET_FPREG: if (!ui->frame_reg) FAIL("unwind info at RVA 0x%x: UWOP_SET_FPREG without a frame register", rva); break;
        case UWOP_PUSH_MACHFRAME: if (info > 1) FAIL("unwind info at RVA 0x%x: UWOP_PUSH_MACHFRAME with info %u", rva, info); break;
        }
        ui->code[ui->nops].offset = off;
        ui->code[ui->nops].op = op;
        ui->code[ui->nops].info = info;
        ui->code[ui->nops].value = v;
        ui->nops++;
        k += n;
    }
    return 0;
}

/* The epilogue rule ("x64 exception handling", "Unwind procedure", and "Prolog and epilog": an epilogue is an optional `add rsp, constant` or
 * `lea rsp, [frame register + constant]`, then 8-byte pops of nonvolatile registers, then a `ret` or a jump that leaves the function). When the code at rva
 * is such a sequence (or the rest of one), RIP is in an epilogue and the frame is partly gone: the remaining instructions are simulated on ctx. 1 when
 * that was done, 0 when rva is not in an epilogue. */
static int epilogue(const uint8_t *image, uint32_t image_size, uint32_t rva, const RtFunc *fe, unsigned frame_reg, WinContext *ctx) {
    uint64_t at = rva, rsp = ctx->r[REG_RSP];
    int pops[16], npops = 0;
    #define BYTE(k) (at + (k) < image_size ? image[at + (k)] : 0x00)
    uint64_t new_rsp = rsp;
    if (BYTE(0) == 0x48 && BYTE(1) == 0x83 && BYTE(2) == 0xC4) { new_rsp = rsp + (uint8_t)BYTE(3); at += 4; }     /* add rsp, imm8 */
    else if (BYTE(0) == 0x48 && BYTE(1) == 0x81 && BYTE(2) == 0xC4) {                                                       /* add rsp, imm32 */
        new_rsp = rsp + (uint32_t)(BYTE(3) | BYTE(4) << 8 | BYTE(5) << 16 | (uint32_t)BYTE(6) << 24);
        at += 7;
    } else if ((BYTE(0) & 0xFE) == 0x48 && BYTE(1) == 0x8D && frame_reg && ((BYTE(2) >> 3) & 7) == 4) {                    /* lea rsp, [fp + disp] */
        unsigned mod = BYTE(2) >> 6, rm = (BYTE(2) & 7) | (BYTE(0) & 1) << 3;
        unsigned len = 3;
        if ((rm & 7) == 4) { if (BYTE(3) != 0x24) return 0; len++; }                                                     /* [r12 + disp]: an SIB without index */
        if (rm != frame_reg || mod == 0 || mod == 3) return 0;
        int64_t disp = mod == 1 ? (int8_t)BYTE(len) : (int32_t)(BYTE(len) | BYTE(len + 1) << 8 | BYTE(len + 2) << 16 | (uint32_t)BYTE(len + 3) << 24);
        new_rsp = ctx->r[frame_reg] + (uint64_t)disp;
        at += len + (mod == 1 ? 1 : 4);
    }
    for (;;) {                                                                  /* pop r64: 58+r, or 41 58+r for r8-r15 */
        if (BYTE(0) >= 0x58 && BYTE(0) <= 0x5F) { if (npops == 16) return 0; pops[npops++] = BYTE(0) - 0x58; at += 1; }
        else if (BYTE(0) == 0x41 && BYTE(1) >= 0x58 && BYTE(1) <= 0x5F) { if (npops == 16) return 0; pops[npops++] = 8 + BYTE(1) - 0x58; at += 2; }
        else break;
    }
    int end = BYTE(0) == 0xC3 || (BYTE(0) == 0xF3 && BYTE(1) == 0xC3) || (BYTE(0) == 0xFF && BYTE(1) == 0x25) || (BYTE(0) == 0x48 && BYTE(1) == 0xFF && BYTE(2) == 0x25);
    if (!end && (BYTE(0) == 0xE9 || BYTE(0) == 0xEB)) {                         /* a tail jump: only one that leaves the function ends an epilogue */
        int64_t d = BYTE(0) == 0xEB ? (int8_t)BYTE(1) : (int32_t)(BYTE(1) | BYTE(2) << 8 | BYTE(3) << 16 | (uint32_t)BYTE(4) << 24);
        uint64_t target = at + (BYTE(0) == 0xEB ? 2 : 5) + (uint64_t)d;
        end = target < fe->begin || target >= fe->end;
    }
    #undef BYTE
    if (!end) return 0;
    rsp = new_rsp;
    for (int i = 0; i < npops; i++) { ctx->r[pops[i]] = stack64(rsp); rsp += 8; }
    ctx->rip = stack64(rsp);
    ctx->r[REG_RSP] = rsp + 8;
    return 1;
}

int uw_unwind(const uint8_t *image, uint32_t image_size, uint64_t base, uint64_t pc, const RtFunc *fe, WinContext *ctx, unsigned type,
              uint32_t *handler_rva, uint32_t *data_rva, uint64_t *frame, char *err, size_t errlen) {
    UnwindInfo ui;                                              /* 2 KiB of the stack the dispatcher runs on (the program's own) */
    *handler_rva = *data_rva = 0;
    if (pc < base || pc - base >= image_size) FAIL("RIP 0x%llx is outside the image", (unsigned long long)pc);
    uint32_t rva = (uint32_t)(pc - base);
    if (rva < fe->begin || rva >= fe->end) FAIL("RIP 0x%llx is outside its function entry", (unsigned long long)pc);
    uint32_t off = rva - fe->begin;
    RtFunc cur = *fe;
    uint64_t rsp = ctx->r[REG_RSP];
    int machframe = 0;
    for (int depth = 0;; depth++) {
        if (depth == 32) FAIL("more than 32 chained unwind infos");
        if (uw_decode(image, image_size, cur.unwind, &ui, err, errlen)) return -1;
        int primary = depth == 0;
        int in_prolog = primary && off < ui.prolog;             /* a chained entry's prologue has run completely */
        if (primary && !in_prolog && epilogue(image, image_size, rva, fe, ui.frame_reg, ctx)) {
            *frame = rsp;                                       /* in an epilogue: simulated, and no handler is offered the exception */
            return 0;
        }
        if (ui.frame_reg) {
            int established = !in_prolog;
            for (unsigned k = 0; k < ui.nops && !established; k++) if (ui.code[k].op == UWOP_SET_FPREG && ui.code[k].offset <= off) established = 1;
            if (established) rsp = ctx->r[ui.frame_reg] - 16ull * ui.frame_off;
        }
        if (primary) *frame = rsp;
        for (unsigned k = 0; k < ui.nops; k++) {
            unsigned op = ui.code[k].op, info = ui.code[k].info;
            uint32_t v = ui.code[k].value;
            if (in_prolog && ui.code[k].offset > off) continue;  /* its instruction has not run yet */
            switch (op) {
            case UWOP_PUSH_NONVOL: ctx->r[info] = stack64(rsp); rsp += 8; break;
            case UWOP_ALLOC_LARGE: case UWOP_ALLOC_SMALL: rsp += v; break;
            case UWOP_SET_FPREG: rsp = ctx->r[ui.frame_reg] - 16ull * ui.frame_off; break;
            case UWOP_SAVE_NONVOL: case UWOP_SAVE_NONVOL_FAR: ctx->r[info] = stack64(rsp + v); break;
            case UWOP_SAVE_XMM128: case UWOP_SAVE_XMM128_FAR: memcpy(CTX_XMM(ctx, info), (const void *)(uintptr_t)(rsp + v), 16); break;
            case UWOP_PUSH_MACHFRAME: {                         /* RIP, CS, EFLAGS, RSP, SS pushed by the processor (with an error code first: info 1) */
                uint64_t at = rsp + (info ? 8 : 0);
                ctx->rip = stack64(at);
                ctx->eflags = (uint32_t)stack64(at + 16);
                rsp = stack64(at + 24);
                machframe = 1;
                break;
            }
            }
        }
        if (primary && !in_prolog && !(ui.flags & UNW_FLAG_CHAININFO) && (ui.flags & type & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER))) {
            *handler_rva = ui.handler_rva;
            *data_rva = ui.handler_data_rva;
        }
        if (!(ui.flags & UNW_FLAG_CHAININFO) || machframe) break;
        cur = ui.chained;
    }
    if (!machframe) { ctx->rip = stack64(rsp); rsp += 8; }
    ctx->r[REG_RSP] = rsp;
    return 0;
}
