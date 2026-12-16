/*
 * sigframe_probe: signal frames that point outside the user half, as a real Linux answers them (sigaction(2), sigreturn(2), signal(7)): a handler that changes
 * the rip in its ucontext to an address the program cannot run (an address of the kernel half, the first one past the user half, one that is not canonical)
 * and returns, so that rt_sigreturn restores it; and sigaction with a handler at such an address, then the signal raised. What the program can see is printed:
 * whether a SIGSEGV comes, its si_code, whether si_addr and the context's rip name the bad address, the return value of sigaction, and how a child without a
 * SIGSEGV handler ends. Each case runs in a child of its own; the parent prints. A real Linux prints the same lines (tools/linux-oracle.py); tests/
 * case_followups_linux.py compares (follow-up to finding 13 of docs/reviews/2026-12-15-linux-abi.md, and its findings 3 and 4).
 */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

static const struct { const char *what; uintptr_t addr; } BAD[] = {
    { "an address of the kernel half", 0xffffffff81000000UL },
    { "the lowest address of the kernel half", 0xffff800000000000UL },
    { "the first address past the user half (not canonical)", 0x0000800000000000UL },
    { "an address that is not canonical", 0x8000000000000000UL },
};

static sigjmp_buf g_jb;
static volatile uintptr_t g_bad;
static volatile int g_segv, g_code;
static volatile uintptr_t g_addr, g_rip;

static void on_segv(int sig, siginfo_t *si, void *ucv) {
    ucontext_t *uc = ucv;
    g_segv = sig;
    g_code = si->si_code;
    g_addr = (uintptr_t)si->si_addr;
    g_rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    siglongjmp(g_jb, 1);
}

static void on_usr1_forge(int sig, siginfo_t *si, void *ucv) {
    (void)sig; (void)si;
    ucontext_t *uc = ucv;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)g_bad;        /* rt_sigreturn restores this */
}

static int install(int sig, void (*fn)(int, siginfo_t *, void *)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fn;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL);
}

static const char *code_name(int c) {
    return c == SEGV_MAPERR ? "SEGV_MAPERR" : c == SEGV_ACCERR ? "SEGV_ACCERR" : c == SI_KERNEL ? "SI_KERNEL" : "another";
}

static void report_segv(void) {
    if (!g_segv) { printf("  no SIGSEGV\n"); return; }
    printf("  SIGSEGV, si_code %s, si_addr %s, the context's rip %s\n", code_name(g_code), g_addr == g_bad ? "the bad address" : g_addr == 0 ? "0" : "another",
           g_rip == g_bad ? "the bad address" : "another");
}

/* a child: the SIGUSR1 handler puts the bad address into the rip its frame returns to */
static void child_sigreturn(void) {
    install(SIGSEGV, on_segv);
    install(SIGUSR1, on_usr1_forge);
    if (sigsetjmp(g_jb, 1) == 0) {
        raise(SIGUSR1);
        printf("  rt_sigreturn returned to the program\n");
    }
    report_segv();
    fflush(stdout);
    _exit(0);
}

/* a child: sigaction with the bad address as the handler, then the signal; with a SIGSEGV handler of its own when `catch` */
static void child_handler(int catch) {
    if (catch) install(SIGSEGV, on_segv);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = (void (*)(int))g_bad;
    sigemptyset(&sa.sa_mask);
    int rc = sigaction(SIGUSR1, &sa, NULL);
    printf("  sigaction: %s\n", rc == 0 ? "0" : "-1");
    fflush(stdout);
    if (rc != 0) _exit(3);
    if (sigsetjmp(g_jb, 1) == 0) {
        raise(SIGUSR1);
        printf("  the program went on after the signal\n");
    }
    report_segv();
    fflush(stdout);
    _exit(0);
}

static void wait_for(pid_t pid) {
    int st = 0;
    waitpid(pid, &st, 0);
    if (WIFEXITED(st)) printf("  the child exited with %d\n", WEXITSTATUS(st));
    else if (WIFSIGNALED(st)) printf("  the child was killed by signal %d\n", WTERMSIG(st));
    fflush(stdout);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (unsigned i = 0; i < sizeof BAD / sizeof BAD[0]; i++) {
        g_bad = BAD[i].addr;
        printf("-- rt_sigreturn to %s\n", BAD[i].what);
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) child_sigreturn();
        wait_for(pid);
        printf("-- a handler at %s, and a SIGSEGV handler\n", BAD[i].what);
        fflush(stdout);
        if ((pid = fork()) == 0) child_handler(1);
        wait_for(pid);
        printf("-- a handler at %s, and no SIGSEGV handler\n", BAD[i].what);
        fflush(stdout);
        if ((pid = fork()) == 0) child_handler(0);
        wait_for(pid);
    }
    return 0;
}
