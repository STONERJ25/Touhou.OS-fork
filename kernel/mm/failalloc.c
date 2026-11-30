/* Allocation failures on purpose (docs/HARDENING.md, third round: "Allocation failures on purpose").
 *
 * The ENOMEM paths of the system calls are code that never runs: on a machine with gigabytes nothing fails, and a test that fills the memory first only reaches the
 * paths of the allocation that happens to come last. With
 *
 *     failalloc=every:N[,after:M][,count:K][,uid:U]
 *
 * on the kernel command line the kernel heap (kmalloc, kzalloc, krealloc: every allocation behind a File, a Pipe, a socket queue, a Process, a table) and the page
 * allocator (pmm_alloc and its user class pmm_alloc_user: slab refills, page tables, kernel stacks, the copy fork makes, the pages exec and mmap map, tmpfs pages)
 * fail on purpose. Of the allocations that qualify, the first M succeed (default 0), from then on every Nth fails (N >= 1; 1 makes all of them fail), K times at most
 * (default 0: no end). An allocation qualifies when it is made
 *   - with interrupts on, that is in a system call or a kernel thread: never in an interrupt handler or a page fault (they run with interrupts off), whose callers
 *     have no error to hand anybody and would only turn the experiment into a dropped packet or a SIGSEGV;
 *   - by a task of a user process other than init (kernel threads have none, init's failure would be a panic), and with uid:U only of a process whose real user
 *     id is U: a supervisor that stays root can watch workers that run as U (user/test/allocfail.c does);
 *   - after the kernel has started (the word is read by an initcall, just before init runs).
 * The counting is global and deterministic for one sequence of calls: the same program with the same word fails the same allocations, unless other qualifying
 * processes run meanwhile. The first 8 failures are logged with the caller's address (`[Hardening] failalloc: ...`), so a crash that follows can be traced to the
 * allocation that started it; /proc/failalloc counts them all (`seen`, `failed`) and shows the rule. Root may write a new rule to /proc/failalloc at run time (the
 * same text as the word: the counts start again), or `off`: a test program arms the failures around the calls it means and disarms them before it checks that
 * everything came back.
 *
 * With the OOM killer on, a user page that fails on purpose asks the killer for room and the killer ends the biggest process, as it would for a real shortage: runs
 * that want clean ENOMEM answers add `oom=off`.
 *
 * Off unless the word is there: the hooks in kmalloc and the page allocator cost one test of a byte that never changes. */
#include "mm.h"
#include "kernel.h"
#include "cpu.h"
#include "arch.h"
#include "cmdline.h"
#include "process.h"
#include "initcall.h"

u8 g_failalloc_on;

typedef struct {
    u64 every, after, count;
    bool by_uid;
    u32 uid;
} Rule;

/* The rule and its counts. They change together, with interrupts off (arm), and the hook reads them the same way: a rule written by root while another task is
 * in the middle of the hook can never be seen half made (every = 0 would be a division by zero). */
static struct {
    Rule r;
    u64 seen, failed;
    bool logging;
} g_fa;

/* "every:N,after:M,count:K,uid:U" into *out: false when the text is not well formed. */
static bool parse(const char *s, Rule *out) {
    Rule r = { 0 };
    while (*s) {
        const char *key = s;
        while (*s && *s != ':' && *s != ',') s++;
        size_t klen = (size_t)(s - key);
        if (*s != ':') return false;
        s++;
        if (*s < '0' || *s > '9') return false;
        u64 v = 0;
        while (*s >= '0' && *s <= '9') { if (v < (1ULL << 40)) v = v * 10 + (u64)(*s - '0'); s++; }
        if (*s && *s != ',') return false;
        if (*s == ',') s++;
        if (klen == 5 && !strncmp(key, "every", 5)) r.every = v;
        else if (klen == 5 && !strncmp(key, "after", 5)) r.after = v;
        else if (klen == 5 && !strncmp(key, "count", 5)) r.count = v;
        else if (klen == 3 && !strncmp(key, "uid", 3)) { r.by_uid = true; r.uid = (u32)v; }
        else return false;
    }
    if (r.every < 1) return false;
    *out = r;
    return true;
}

bool failalloc_hit_slow(void *caller) {
    if (!(read_rflags() & RFLAGS_IF)) return false;                     /* an interrupt handler, a page fault, a section that holds a lock: never */
    Process *p = current ? current->proc : NULL;
    if (!p || p == g_init_proc) return false;
    u64 n = 0, k = 0;
    u64 fl = irq_save();
    bool hit = false;
    if (g_failalloc_on && (!g_fa.r.by_uid || p->ruid == g_fa.r.uid)) {
        n = ++g_fa.seen;
        if (n > g_fa.r.after && (n - g_fa.r.after) % g_fa.r.every == 0 && (!g_fa.r.count || g_fa.failed < g_fa.r.count)) { k = ++g_fa.failed; hit = true; }
    }
    irq_restore(fl);
    if (!hit) return false;
    if (k <= 8 && !g_fa.logging) {                                      /* the log line must not fail itself (it does not allocate today; the guard keeps it so) */
        g_fa.logging = true;
        u64 off = 0;
        const char *fn = ksym_lookup((u64)caller, &off);
        klog("Hardening", "failalloc: allocation %lu fails on purpose (failure %lu), pid %d '%s', from %s+%#lx", (unsigned long)n, (unsigned long)k, p->pid, p->name,
             fn ? fn : "?", (unsigned long)off);
        g_fa.logging = false;
    }
    return true;
}

void failalloc_stats(u64 *seen, u64 *failed) {
    u64 fl = irq_save();
    *seen = g_fa.seen;
    *failed = g_fa.failed;
    irq_restore(fl);
}

/* A new rule: the counts start again. False (and the old state kept) when the text is not a rule. */
static bool arm(const char *text) {
    Rule r;
    if (!parse(text, &r)) return false;
    u64 fl = irq_save();
    g_fa.r = r;
    g_fa.seen = g_fa.failed = 0;
    g_failalloc_on = 1;
    irq_restore(fl);
    char who[48];
    if (r.by_uid) snprintf(who, sizeof who, "the processes of user %u", r.uid);
    else strlcpy(who, "every process but init", sizeof who);
    klog("Hardening", "failalloc: every %lu. allocation fails after the first %lu (%lu times at most, 0: no end), for %s", (unsigned long)r.every,
         (unsigned long)r.after, (unsigned long)r.count, who);
    return true;
}

static size_t gen_failalloc(char *b, size_t cap) {
    u64 fl = irq_save();
    Rule r = g_fa.r;
    u64 seen = g_fa.seen, failed = g_fa.failed;
    bool on = g_failalloc_on;
    irq_restore(fl);
    return (size_t)snprintf(b, cap, "state: %s\nevery: %lu\nafter: %lu\ncount: %lu\nuid: %d\nseen: %lu\nfailed: %lu\n", on ? "on" : "off",
                            (unsigned long)r.every, (unsigned long)r.after, (unsigned long)r.count, r.by_uid ? (int)r.uid : -1,
                            (unsigned long)seen, (unsigned long)failed);
}

static ssize_t put_failalloc(const char *buf, size_t n) {
    char v[96];
    size_t len = n < sizeof v - 1 ? n : sizeof v - 1;
    memcpy(v, buf, len);
    v[len] = 0;
    while (len && (v[len - 1] == '\n' || v[len - 1] == ' ')) v[--len] = 0;
    if (!strcmp(v, "off")) {
        g_failalloc_on = 0;
        klog("Hardening", "failalloc: off (%lu allocations qualified, %lu failed)", (unsigned long)g_fa.seen, (unsigned long)g_fa.failed);
        return (ssize_t)n;
    }
    return arm(v) ? (ssize_t)n : -EINVAL;
}

int procfs_register_rw(const char *name, size_t (*gen)(char *buf, size_t cap), ssize_t (*wr)(const char *buf, size_t n));

static void failalloc_init(void) {
    procfs_register_rw("failalloc", gen_failalloc, put_failalloc);
    char v[96];
    if (!cmdline_value("failalloc", v, sizeof v)) return;
    if (!arm(v)) klog("Hardening", "failalloc=%s: not understood (failalloc=every:N[,after:M][,count:K][,uid:U]); nothing fails", v);
}
INITCALL(failalloc_init);
