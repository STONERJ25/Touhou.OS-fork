/* In-kernel self tests, run with "selftest" on the command line. Prints SELFTEST PASS/FAIL and exits QEMU. */
#include "kernel.h"
#include "mm.h"
#include "task.h"
#include "irq.h"
#include "cpu.h"
#include "arch.h"
#include "futex.h"
#include "fbcon.h"
#include "fb.h"
#include "pci.h"
#include "smp.h"
#include "spinlock.h"

static int g_failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { g_failures++; printk("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

static void test_pmm(void) {
    klog("selftest", "pmm");
    u64 before = pmm_free_pages_count();
    paddr_t a = pmm_alloc(0), b = pmm_alloc(3), c = pmm_alloc(9);
    CHECK(a && b && c, );
    CHECK(!(b & (8 * PAGE_SIZE - 1)), );
    CHECK(!(c & (512 * PAGE_SIZE - 1)), );
    CHECK(pmm_free_pages_count() == before - 1 - 8 - 512, );
    memset(phys_to_virt(c), 0xAB, 512 * PAGE_SIZE);
    pmm_free(a, 0);
    pmm_free(b, 3);
    pmm_free(c, 9);
    CHECK(pmm_free_pages_count() == before, );
    paddr_t z = pmm_alloc_page_zeroed();
    CHECK(z && *(u64 *)phys_to_virt(z) == 0, );
    pmm_free_page(z);
}

static void test_heap(void) {
    klog("selftest", "heap");
    void *p[200];
    u64 used = heap_bytes_in_use();
    for (int i = 0; i < 200; i++) {
        size_t sz = (size_t)(i * 37 % 3000) + 1;
        p[i] = kmalloc(sz);
        CHECK(p[i], );
        memset(p[i], i, sz);
    }
    for (int i = 0; i < 200; i++) {
        size_t sz = (size_t)(i * 37 % 3000) + 1;
        u8 *q = p[i];
        CHECK(q[0] == (u8)i && q[sz - 1] == (u8)i, );
        kfree(p[i]);
    }
    CHECK(heap_bytes_in_use() == used, );
    char *s = kmalloc(10);
    strcpy(s, "gensokyo");
    s = krealloc(s, 5000);
    CHECK(!strcmp(s, "gensokyo"), );
    kfree(s);
    void *big = kzalloc(1 << 20);
    CHECK(big && ((u8 *)big)[(1 << 20) - 1] == 0, );
    kfree(big);
}

static volatile u64 g_spin_count, g_sleep_count;
static volatile bool g_stop;

static void spinner(void *arg) {
    (void)arg;
    while (!g_stop) g_spin_count++;          /* never yields: only preemption can let anyone else run */
}

static void sleeper(void *arg) {
    (void)arg;
    while (!g_stop) {
        task_sleep_ms(10);
        g_sleep_count++;
    }
}

static Semaphore g_items;
static Mutex g_mutex;
static int g_produced, g_consumed;

static void producer(void *arg) {
    (void)arg;
    for (int i = 0; i < 50; i++) {
        mutex_lock(&g_mutex);
        g_produced++;
        mutex_unlock(&g_mutex);
        sem_post(&g_items);
        if (i % 7 == 0) task_sleep_ms(1);
    }
}

static void consumer(void *arg) {
    (void)arg;
    for (int i = 0; i < 50; i++) {
        sem_wait(&g_items);
        mutex_lock(&g_mutex);
        g_consumed++;
        mutex_unlock(&g_mutex);
    }
}

static void test_sched(void) {
    klog("selftest", "scheduler: preemption, sleep, semaphore");
    g_stop = false;
    g_spin_count = g_sleep_count = 0;
    task_create_detached("spinner", spinner, NULL);
    task_create_detached("sleeper", sleeper, NULL);
    sem_init(&g_items, 0);
    mutex_init(&g_mutex);
    task_create_detached("producer", producer, NULL);
    task_create_detached("consumer", consumer, NULL);

    task_sleep_ms(400);
    g_stop = true;
    CHECK(g_spin_count > 1000, );
    CHECK(g_sleep_count >= 15, );
    klog("selftest", "spinner=%lu sleeper=%lu produced=%d consumed=%d", (unsigned long)g_spin_count,
         (unsigned long)g_sleep_count, g_produced, g_consumed);
    CHECK(g_produced == 50 && g_consumed == 50, );
    task_sleep_ms(50);
    CHECK(task_count() == 2, );              /* kmain + idle are left once detached tasks are reaped */
}

/* The kernel's relative waits count in ticks (kernel/sched/task.c, task_sleep_ms): drivers take N sleeps of 1 ms for N milliseconds and poll once per
 * sleep. From the rounded-up uptime (1e013e0, 2026-11-30) a 1 ms sleep took mostly two ticks and sem_wait_timeout(1) three, and the USB sticks' bring-up
 * overran the boot's rendezvous. A deadline a caller took from the rounded-up uptime and hands over as deadline - uptime_ms() (as poll, epoll,
 * timerfd and the socket timeouts do) must still never come early. Run while nothing else wants the CPU, so every sleeper runs at its tick. */
static void test_sleep_ticks(void) {
    klog("selftest", "sleeps: one tick per millisecond, deadlines never early");
    enum { N = 100 };
    u64 t0 = timer_ticks();
    for (int i = 0; i < N; i++) task_sleep_ms(1);
    u64 sleep_ticks = timer_ticks() - t0;
    Semaphore s;
    sem_init(&s, 0);
    int posted = 0;
    t0 = timer_ticks();
    for (int i = 0; i < N; i++) posted += sem_wait_timeout(&s, 1);
    u64 sem_ticks = timer_ticks() - t0;
    WaitQueue wq;
    wq_init(&wq);
    int early = 0;
    for (int i = 0; i < 10; i++) {
        u64 start = uptime_ns(), deadline = uptime_ms_ceil() + 3;
        u64 f = irq_save();
        wq_block_timeout(&wq, deadline - uptime_ms());
        irq_restore(f);
        if (uptime_ns() < start + 3000000) early++;
    }
    klog("selftest", "%d sleeps of 1 ms took %lu ticks, %d semaphore waits of 1 ms %lu; deadlines early: %d of 10", N, (unsigned long)sleep_ticks, N,
         (unsigned long)sem_ticks, early);
    /* In QEMU 100 to 103 ticks each; with the rounded-up base 175 and 245 (2026-12-01: a sleep took two ticks unless the tick came late in its
     * millisecond), so the bound sits halfway. */
    CHECK(sleep_ticks >= N && sleep_ticks < N * 7 / 5, );
    CHECK(posted == 0 && sem_ticks >= N && sem_ticks < N * 7 / 5, );
    CHECK(early == 0, );
}

static void test_vmm(void) {
    klog("selftest", "vmm: user mappings");
    paddr_t pml4 = vmm_new_user_pml4();
    CHECK(pml4, );
    paddr_t pg = pmm_alloc_page_zeroed();
    CHECK(vmm_map(pml4, 0x400000, pg, PTE_U | PTE_W | PTE_NX) == 0, );
    u64 flags = 0;
    CHECK((vmm_translate(pml4, 0x400123, &flags) & PTE_ADDR) == pg, );
    CHECK(flags & PTE_U, );
    CHECK(vmm_unmap(pml4, 0x400000) == pg, );
    CHECK(vmm_translate(pml4, 0x400000, NULL) == 0, );
    pmm_free_page(pg);
    vmm_free_user_pml4(pml4);
}

void selftest_run(void) {
    printk("SELFTEST BEGIN\n");
    test_pmm();
    test_heap();
    test_vmm();
    g_failures += futex_selftest();             /* kernel/sys/futex.c */
    g_failures += fbcon_selftest();             /* kernel/gfx/fbcon.c: the diff renderer must leave the screen equal to the grid */
    g_failures += fb_tune_selftest();           /* kernel/gfx/fbtune.c: MTRR decisions over made-up firmware layouts, the update sequence on the real registers */
    g_failures += pci_selftest();               /* kernel/drivers/pci.c: BAR sizes from read-backs, waking a function from D3hot */
    g_failures += irq_selftest();               /* kernel/arch/x86_64/irq.c: the device vectors, a self IPI through them, IrqWait, the I/O APIC's entries */
    test_sleep_ticks();
    test_sched();
    g_failures += spinlock_selftest();          /* kernel/sched/spinlock.c: tickets, lock order, Giant's depth across schedule(), the sequence count */
    g_failures += smp_selftest();               /* kernel/arch/x86_64/smp.c: the processor list, the TSC verdict, then the others started, sent an NMI and parked */
    if (g_failures) {
        printk("SELFTEST FAIL (%d failures)\n", g_failures);
        qemu_exit(1);
    }
    printk("SELFTEST PASS\n");
    qemu_exit(0);
}
