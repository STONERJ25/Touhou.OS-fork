/* gsspin: a program with a TEB behind gs: that the kernel interrupts while it spins (SMP phase B, docs/SMP.md: the NMI test with a TEB in GS).
 *
 * Run by tests/case_smp.py as /ScarletDevilMansion/lib/kernel-tests/gsspin SECONDS while the test sends NMIs (QMP inject-nmi). The program puts a
 * block with two known words behind its GS base (SYS_gsbase, as winrun does with a Windows program's TEB) and reads gs:[0] and gs:[8] in a tight
 * loop; now and then it asks the kernel for its GS base (a system call, so that some NMIs land in the kernel while the base waits in
 * IA32_KERNEL_GS_BASE). Every entry into the kernel swaps its GS base out and back (isr.asm, syscall.asm); an NMI, which can arrive anywhere, must
 * leave it exactly as it was. A wrong word, a changed base or a crash is a failure. Prints "gsspin: N reads, M system calls, base intact" and exits
 * 0, or a line with FAILED and exits 1. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <gensokyo.h>

static uint64_t g_teb[4] = { 0x5445425445425445ull, 0x0123456789abcdefull, 0, 0 };

static inline uint64_t gs_word(int i) {
    uint64_t v;
    if (i == 0) __asm__ volatile("movq %%gs:0, %0" : "=r"(v));
    else __asm__ volatile("movq %%gs:8, %0" : "=r"(v));
    return v;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 5;
    gap_set_gsbase(g_teb);
    printf("gsspin: spinning for %d s with gs at %p\n", secs, (void *)g_teb);
    fflush(stdout);
    unsigned long long reads = 0, calls = 0;
    double end = now_s() + secs;
    while (now_s() < end) {
        for (int i = 0; i < 200000; i++) {
            uint64_t a = gs_word(0), b = gs_word(1);
            if (a != g_teb[0] || b != g_teb[1]) {
                printf("gsspin: FAILED after %llu reads: gs:[0] = %#llx, gs:[8] = %#llx\n", reads, (unsigned long long)a, (unsigned long long)b);
                return 1;
            }
            reads++;
        }
        if (gap_get_gsbase() != (void *)g_teb) {
            printf("gsspin: FAILED: the kernel says the GS base is %p\n", gap_get_gsbase());
            return 1;
        }
        calls++;
    }
    printf("gsspin: %llu reads, %llu system calls, base intact\n", reads, calls);
    return 0;
}
