/* The x64 unwind data of a PE32+ image (docs/WINDOWS.md, W4): our own declarations, written from Microsoft Learn's "x64 exception handling" (the
 * RUNTIME_FUNCTION entries of .pdata, UNWIND_INFO and its UNWIND_CODE array in .xdata, the unwind operations, chained unwind information, the unwind
 * procedure) and the CONTEXT layout of the "CONTEXT structure (winnt.h)" reference page. Pure C, no system calls: compiled into winrun and, for the host
 * tests, into tests/win/petool.c. */
#ifndef WINRUN_UNWIND_H
#define WINRUN_UNWIND_H
#include <stddef.h>
#include <stdint.h>

/* CONTEXT for x64: 1232 bytes, 16-byte aligned; the sixteen integer registers in the order of the unwind codes' register numbers (RAX 0, RCX 1, RDX 2,
 * RBX 3, RSP 4, RBP 5, RSI 6, RDI 7, R8 8 ... R15 15), the FXSAVE image at 0x100 (XMM0 at 0x1A0). */
typedef struct __attribute__((aligned(16))) {
    uint64_t home[6];                       /* P1Home .. P6Home */
    uint32_t flags, mxcsr;                  /* ContextFlags, MxCsr */
    uint16_t cs, ds, es, fs, gs, ss;
    uint32_t eflags;
    uint64_t dr[6];                         /* Dr0-Dr3, Dr6, Dr7 */
    uint64_t r[16];                         /* Rax .. R15 */
    uint64_t rip;
    uint8_t fxsave[512];                    /* FltSave (XMM_SAVE_AREA32) */
    uint8_t vector[26 * 16];                /* VectorRegister */
    uint64_t vector_control, debug_control, last_branch_to, last_branch_from, last_exception_to, last_exception_from;
} WinContext;
_Static_assert(sizeof(WinContext) == 0x4D0, "the x64 CONTEXT is 1232 bytes");
_Static_assert(offsetof(WinContext, r) == 0x78 && offsetof(WinContext, rip) == 0xF8 && offsetof(WinContext, fxsave) == 0x100, "CONTEXT offsets");
enum { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI };
#define CTX_XMM(c, n) ((c)->fxsave + 160 + 16 * (n))

typedef struct { uint32_t begin, end, unwind; } RtFunc;     /* RUNTIME_FUNCTION: RVAs */

#define UNW_FLAG_EHANDLER  1
#define UNW_FLAG_UHANDLER  2
#define UNW_FLAG_CHAININFO 4

enum { UWOP_PUSH_NONVOL, UWOP_ALLOC_LARGE, UWOP_ALLOC_SMALL, UWOP_SET_FPREG, UWOP_SAVE_NONVOL, UWOP_SAVE_NONVOL_FAR, UWOP_EPILOG, UWOP_SPARE,
       UWOP_SAVE_XMM128, UWOP_SAVE_XMM128_FAR, UWOP_PUSH_MACHFRAME };

/* One decoded UNWIND_INFO, as the host test compares it with llvm-readobj. */
typedef struct {
    unsigned version, flags, prolog, ncodes, frame_reg, frame_off;
    struct { uint8_t offset, op, info; uint32_t value; } code[256];     /* value: the size or the offset in bytes (scaled as the operation says) */
    unsigned nops;
    uint32_t handler_rva, handler_data_rva;     /* with UNW_FLAG_EHANDLER or UHANDLER */
    RtFunc chained;                             /* with UNW_FLAG_CHAININFO */
} UnwindInfo;

/* Every function: 0, or -1 with a one-line reason in err. image is the start of the image in memory, image_size its SizeOfImage. */
/* The entry of a sorted .pdata table that holds rva, or NULL (a leaf function, or an address outside every function). */
const RtFunc *uw_lookup(const uint8_t *image, uint32_t image_size, uint32_t pdata_rva, uint32_t pdata_size, uint32_t rva);
/* Decodes and checks the UNWIND_INFO at rva (every operation's slots, the register numbers, the handler or the chained entry inside the image). */
int uw_decode(const uint8_t *image, uint32_t image_size, uint32_t rva, UnwindInfo *ui, char *err, size_t errlen);
/* RtlVirtualUnwind's work: ctx is the context in the function of fe at pc (an address of the image at base); afterwards it is the caller's. The establisher
 * frame goes to *frame; when pc is past the prologue and the unwind info has a handler of a kind in type (UNW_FLAG_EHANDLER, UNW_FLAG_UHANDLER), its RVA
 * goes to *handler_rva and the RVA of its data to *data_rva (else 0). The stack is read through ctx's RSP: the caller checks that it is mapped. */
int uw_unwind(const uint8_t *image, uint32_t image_size, uint64_t base, uint64_t pc, const RtFunc *fe, WinContext *ctx, unsigned type,
              uint32_t *handler_rva, uint32_t *data_rva, uint64_t *frame, char *err, size_t errlen);

#endif
