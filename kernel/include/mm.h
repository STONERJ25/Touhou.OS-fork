/* Memory management: physical frames (buddy allocator), kernel page tables, kernel heap. */
#ifndef K_MM_H
#define K_MM_H

#include "types.h"
#include "bootinfo.h"

/* ---- physical memory manager ---- */
#define PMM_MAX_ORDER 12            /* largest block: 4096 pages = 16 MiB */

#define PG_FREE     0x01            /* head of a free buddy block */
#define PG_RESERVED 0x02
#define PG_SLAB     0x04
#define PG_LARGE    0x08            /* head of a multi-page kmalloc allocation */
#define PG_USED     0x10
#define PG_POISON   0x20            /* "pagedebug": the page was filled with 0x6B when it was freed (kernel/mm/pmm.c) */

typedef struct Page {
    u32 next, prev;                 /* buddy free list links (page frame numbers) */
    u8  order;
    u8  flags;
    u8  slab_class;
    u8  pad;
    u32 refcount;
} Page;

const BootMemRegion *boot_mmap(u32 *count);
void    boot_mmap_save(const BootInfo *bi);          /* copies the loader's region list into kernel memory */
void    boot_mmap_report(void);                      /* log lines: how much memory of which kind, where RAM ends */

void    pmm_init(void);
paddr_t pmm_alloc(unsigned order);                  /* 0 on failure */
paddr_t pmm_alloc_below(unsigned order, paddr_t limit);     /* the whole block lies below limit (32-bit DMA); 0 on failure */
paddr_t pmm_alloc_user(unsigned order);             /* memory for a user process: 0 when the free pages would fall below the reserve (pmm_reserve_pages), which only the kernel's own pmm_alloc may use */
paddr_t pmm_alloc_page_user_zeroed(void);
u64     pmm_reserve_pages(void);
void    pmm_free(paddr_t p, unsigned order);
paddr_t pmm_alloc_page(void);
paddr_t pmm_alloc_page_zeroed(void);
void    pmm_free_page(paddr_t p);                   /* drops one reference; frees when it was the last */
void    pmm_get_page(paddr_t p);                    /* takes an extra reference on an allocated page */
bool    pmm_page_managed(paddr_t p);                /* ordinary allocated RAM, not device memory */
void    pmm_add_region(paddr_t base, u64 length);   /* hand memory to the allocator (boot reclaim) */
u64     pmm_total_pages(void);
u64     pmm_free_pages_count(void);
Page   *pmm_page(paddr_t p);
paddr_t pmm_ram_top(void);
void    pmm_reclaim_boot_memory(void);              /* frees BOOT_RECLAIMABLE regions; call after the boot page tables are gone */
void    pmm_set_reclaim(u64 (*fn)(u64 want));       /* called (interrupts off) when the free pages run low: the page cache gives back what nobody maps */

/* ---- the out-of-memory killer (kernel/mm/oom.c, docs/HARDENING.md) ---- */
paddr_t oom_alloc_user_page(bool zero, bool can_sleep);     /* pmm_alloc_user, and when the reserve is reached: kill one process, wait for its memory (if can_sleep), try once more; 0 if there is none */
bool    oom_make_room(bool can_sleep);                      /* the killer alone: true when memory may be there again */
bool    oom_wait_for_pages(u64 npages);                     /* before a writer takes a lock: room for npages above the reserve, killing and waiting if need be */
bool    oom_current_is_dying(void);                         /* the running process has been picked (SIGKILL pending or exiting) */
u64     oom_kill_count(void);

/* ---- virtual memory ---- */
#define PTE_P    BIT(0)
#define PTE_W    BIT(1)
#define PTE_U    BIT(2)
#define PTE_PWT  BIT(3)
#define PTE_PCD  BIT(4)
#define PTE_A    BIT(5)
#define PTE_D    BIT(6)
#define PTE_PS   BIT(7)
#define PTE_G    BIT(8)
#define PTE_COW  BIT(9)             /* software: copy-on-write */
#define PTE_NX   BIT(63)
#define PTE_ADDR 0x000FFFFFFFFFF000UL

#define KERNEL_MMIO_BASE   0xFFFFC00000000000UL
#define KERNEL_STACK_BASE  0xFFFFC80000000000UL

void    vmm_init(void);
paddr_t vmm_kernel_pml4(void);
paddr_t vmm_new_user_pml4(void);                    /* kernel half shared, user half empty */
void    vmm_free_user_pml4(paddr_t pml4);           /* frees user page tables and the user pages they map */
int     vmm_map(paddr_t pml4, u64 virt, paddr_t phys, u64 flags);       /* 4 KiB page; 0 on success */
paddr_t vmm_unmap(paddr_t pml4, u64 virt);          /* returns the physical page that was mapped, or 0 */
paddr_t vmm_translate(paddr_t pml4, u64 virt, u64 *flags);              /* 0 if unmapped */
u64     vmm_count_present(paddr_t pml4, u64 start, u64 end, u64 need, bool (*skip)(paddr_t frame));   /* mapped user pages of [start, end) with the flags `need` */
void    vmm_switch(paddr_t pml4);
void   *ioremap(paddr_t phys, size_t size, u64 flags);                  /* flags: PTE_PCD for UC, PTE_PWT for WC (PAT) */
void   *kstack_alloc(size_t size);                  /* guard-paged kernel stack, returns the LOW address */
void    kstack_free(void *base, size_t size);
int     kstack_slots_used(void);                    /* stacks alive (statistics) */

/* ---- kernel heap ---- */
void  *kmalloc(size_t size);
void  *kzalloc(size_t size);
void  *krealloc(void *p, size_t size);
void   kfree(void *p);
size_t kmalloc_usable(void *p);
u64    heap_bytes_in_use(void);
u64    heap_slab_pages(void);                       /* pages the small-object slabs hold (they are never given back) */
void   pmm_init_debug(void);                        /* "pagedebug" on the command line: fill freed pages with 0x6B and check the fill when they are handed out again */
void   heap_init_debug(void);                       /* "heapdebug" on the command line: poison freed memory; call before the first allocation */
bool   heap_object_freed(const void *p);            /* p is a heap object that is free right now (the fdrace knob's check: freed under its user?) */

/* ---- allocation failures on purpose (kernel/mm/failalloc.c, "failalloc=" on the command line, docs/HARDENING.md) ---- */
extern u8 g_failalloc_on;
bool   failalloc_hit_slow(void *caller);
static inline bool failalloc_hit(void *caller) { return __builtin_expect(g_failalloc_on, 0) && failalloc_hit_slow(caller); }      /* this allocation is to fail */
void   failalloc_stats(u64 *seen, u64 *failed);     /* allocations that qualified so far, and how many of them failed */

#endif
