/*
 * The page cache and the shared zero page (docs/PAGECACHE.md).
 *
 * A private file mapping (mmap without MAP_SHARED, every PT_LOAD segment of a program and of its interpreter) used to be read in full when it was made: each process
 * that mapped libc.so.6 paid 2 MB and the time to read them. Now a mapping only remembers its file (Vma.mfile, a File reference) and the page-fault handler asks this
 * file for the page it needs when it is first touched. Every mapping of the same file page gets the same physical page, read-only and marked copy-on-write
 * (docs/COW.md): the first write gives the writer a copy of its own (uvm_cow_break), so neither the file nor anybody else sees it.
 *
 * Where the pages come from:
 *   * a file system that keeps file data in pages of its own and hands them out for MAP_SHARED (tmpfs: VNodeOps.mmap_phys): those pages ARE the cache. Nothing is read
 *     or copied, write() and MAP_SHARED writers change the very page a private mapping shows until it writes, which is what Linux shows (the page cache is one copy).
 *   * any other file system (ext4, FAT, NTFS): one PageCache per vnode (VNode.pcache), a table of pages indexed by the page number in the file, filled on first use through
 *     the file system's read operation, holding one reference on each page. The vnode is the file's identity: ext4 keeps one vnode per live inode, FAT one per node,
 *     and a mapping holds a File (and so the vnode) for as long as it exists. write() copies the new bytes into the cached pages (vfs.c calls pagecache_wrote after the
 *     file system has them), a truncation drops the pages beyond the new end and zeroes the tail of the last one; a fill that read the file while a write was on its way
 *     sees the generation change and reads again.
 *
 * Memory pressure: a cached page that no mapping holds any more (reference count 1: only the table's) is given back by pagecache_shrink, which the page allocator calls
 * when free memory comes near the reserve, before an allocation fails and so before the OOM killer is asked (kernel/mm/pmm.c). The reserve itself is untouched: cache
 * pages are allocated as user pages (oom_alloc_user_page).
 *
 * Locking: the tables are changed and read with interrupts off (one CPU runs kernel code: docs/COW.md), and nothing that sleeps happens inside: the read of the file and
 * the allocation of a page happen between two such sections. That is what lets the allocator call pagecache_shrink from anywhere.
 *
 * The zero page: a read fault on untouched anonymous memory maps one global page of zeros, read-only and marked copy-on-write; a write gets a page of its own (a fresh
 * one for a not-present page, a copy through uvm_cow_break for the zero page). The page keeps one reference of its own forever, so its count never reaches 1 and it is
 * never made writable in place.
 *
 * Written from the design above and the Intel SDM (vol. 3A 4.5, the page-table entry); no code from other systems.
 */
#include "pagecache.h"
#include "kernel.h"
#include "mm.h"
#include "vfs.h"
#include "cpu.h"
#include "cmdline.h"
#include "initcall.h"

#define PC_MAX_PAGES (1UL << 19)                /* 2 GiB of one file are cached (a table of 4 MiB at most); a page beyond is read into a page of its own, uncached */
#define PC_FILL_TRIES 4                         /* fills that a stream of writes may spoil before one is handed out uncached */

struct PageCache {
    struct VNode *vn;
    paddr_t *slot;                              /* slot[i]: the page with the bytes at i * 4096, or 0 */
    u64 cap;                                    /* entries in slot */
    u64 held;                                   /* pages in slot */
    u64 gen;                                    /* changes with every write and truncation */
    PageCache *next, *prev;                     /* every cache (pagecache_shrink walks them) */
};

static PageCache *g_caches;
static u64 g_cached;                            /* pages held by all tables */
static u64 g_fills, g_hits, g_fs_pages, g_shrunk, g_uncached, g_zero_maps;
static paddr_t g_zero;
static int g_enabled = -1, g_zero_enabled = -1;

static int switch_value(const char *key, int *cache) {
    if (*cache < 0) {
        char v[8];
        *cache = 1;
        if (cmdline_value(key, v, sizeof v) && !strcmp(v, "off")) *cache = 0;
    }
    return *cache;
}

bool pagecache_enabled(void) { return switch_value("pagecache", &g_enabled) != 0; }
bool zeropage_enabled(void) { return switch_value("zeropage", &g_zero_enabled) != 0; }

static bool fs_has_pages(const VNode *v) { return v->ops && v->ops->mmap_phys && S_ISREG(v->mode); }

bool pagecache_lazy_ok(const VNode *v) {
    if (!v || !S_ISREG(v->mode) || !v->ops) return false;
    if (fs_has_pages(v)) return true;
    return v->ops->read && v->mount && v->mount->type != &g_procfs_type;
}

paddr_t zero_page(void) {
    if (!g_zero) {
        paddr_t p = pmm_alloc_page_zeroed();    /* the kernel's own: it lives as long as the machine */
        u64 f = irq_save();
        if (!g_zero) { g_zero = p; p = 0; }
        irq_restore(f);
        if (p) pmm_free_page(p);
    }
    if (g_zero) __atomic_add_fetch(&g_zero_maps, 1, __ATOMIC_RELAXED);
    return g_zero;
}

bool pagecache_is_zero_page(paddr_t p) { return g_zero && p == g_zero; }

/* ---- the tables of the file systems without pages of their own ---- */

static PageCache *cache_of(VNode *v) {
    if (v->pcache) return v->pcache;
    PageCache *pc = kzalloc(sizeof *pc);
    if (!pc) return NULL;
    pc->vn = v;
    u64 f = irq_save();
    if (v->pcache) {                            /* somebody else was quicker */
        irq_restore(f);
        kfree(pc);
        return v->pcache;
    }
    v->pcache = pc;
    pc->next = g_caches;
    if (g_caches) g_caches->prev = pc;
    g_caches = pc;
    irq_restore(f);
    return pc;
}

/* The table covers page idx afterwards (false: no memory for it). Allocates outside the interrupt-off section and swaps the tables inside it. */
static bool cover(PageCache *pc, u64 idx) {
    if (idx < pc->cap) return true;
    if (idx >= PC_MAX_PAGES) return false;
    u64 ncap = MAX(idx + 1, pc->cap * 2);
    if (ncap < 16) ncap = 16;
    if (ncap > PC_MAX_PAGES) ncap = PC_MAX_PAGES;
    paddr_t *nt = kzalloc((size_t)ncap * sizeof *nt);
    if (!nt) return false;
    u64 f = irq_save();
    paddr_t *old = NULL;
    if (ncap > pc->cap) {
        if (pc->slot) memcpy(nt, pc->slot, (size_t)pc->cap * sizeof *nt);
        old = pc->slot;
        pc->slot = nt;
        pc->cap = ncap;
        nt = NULL;
    }
    irq_restore(f);
    kfree(nt);
    kfree(old);
    return true;
}

static int read_page(File *file, u64 off, paddr_t *out) {
    paddr_t p = oom_alloc_user_page(true, (read_rflags() & RFLAGS_IF) != 0);   /* the page belongs to the users: the reserve and the OOM killer decide (kernel/mm/oom.c) */
    if (!p) return -ENOMEM;
    VNode *v = file->vn;
    u8 *dst = phys_to_virt(p);
    size_t done = 0;
    while (done < PAGE_SIZE) {                  /* a short read is the end of the file: the rest of the page stays zero */
        ssize_t r = v->ops->read(v, file, dst + done, PAGE_SIZE - done, off + done);
        if (r < 0) { pmm_free_page(p); return (int)r; }
        if (r == 0) break;
        done += (size_t)r;
    }
    *out = p;
    return 0;
}

int pagecache_get(File *file, u64 idx, paddr_t *out) {
    *out = 0;
    VNode *v = file->vn;
    if (!v || idx >= (1UL << (63 - PAGE_SHIFT))) return 0;
    u64 off = idx << PAGE_SHIFT;
    if (fs_has_pages(v)) {
        if (off >= v->size) return 0;           /* beyond the end: zeros (Linux would send SIGBUS) */
        paddr_t pa;
        int rc;
        if (v->ops->cache_page) {
            rc = v->ops->cache_page(v, off, &pa);       /* the reference comes with the page, taken under the file system's lock */
            if (!rc && !pmm_page_managed(pa)) rc = -ENODEV;     /* (never for tmpfs: its pages are RAM) */
        } else {
            rc = v->ops->mmap_phys(v, off, &pa);        /* (a file system without cache_page: the reference is taken after its lock is gone) */
            if (!rc && !pmm_page_managed(pa)) rc = -ENODEV;
            if (!rc) pmm_get_page(pa);
        }
        if (rc == -EINVAL) return 0;            /* truncated meanwhile */
        if (rc) return rc;
        __atomic_add_fetch(&g_fs_pages, 1, __ATOMIC_RELAXED);
        *out = pa;
        return 0;
    }
    if (!v->ops || !v->ops->read) return -ENODEV;
    PageCache *pc = cache_of(v);
    for (int tries = 0; ; tries++) {
        u64 gen = 0;
        if (pc) {
            u64 f = irq_save();
            paddr_t p = idx < pc->cap ? pc->slot[idx] : 0;
            if (p) {
                pmm_get_page(p);
                irq_restore(f);
                __atomic_add_fetch(&g_hits, 1, __ATOMIC_RELAXED);
                *out = p;
                return 0;
            }
            gen = pc->gen;
            irq_restore(f);
        }
        paddr_t np;
        int rc = read_page(file, off, &np);
        if (rc) return rc;
        if (!pc || tries >= PC_FILL_TRIES || !cover(pc, idx)) {     /* no table (no memory for one, or a page beyond PC_MAX_PAGES): the page is the caller's alone */
            __atomic_add_fetch(&g_uncached, 1, __ATOMIC_RELAXED);
            *out = np;
            return 0;
        }
        u64 f = irq_save();
        if (pc->gen != gen || pc->slot[idx]) {  /* a write, a truncation or another fill came in between: what was read may be old; look again */
            irq_restore(f);
            pmm_free_page(np);
            continue;
        }
        pc->slot[idx] = np;
        pc->held++;
        g_cached++;
        pmm_get_page(np);                       /* the table's reference; the caller has the other */
        irq_restore(f);
        __atomic_add_fetch(&g_fills, 1, __ATOMIC_RELAXED);
        *out = np;
        return 0;
    }
}

void pagecache_wrote(VNode *v, u64 off, const void *buf, size_t n) {
    PageCache *pc = v->pcache;
    if (!pc || !n) return;
    u64 f = irq_save();
    pc->gen++;
    for (size_t done = 0; done < n; ) {
        u64 pos = off + done, idx = pos >> PAGE_SHIFT;
        size_t po = (size_t)(pos & (PAGE_SIZE - 1)), chunk = MIN(n - done, PAGE_SIZE - po);
        if (idx < pc->cap && pc->slot[idx]) memcpy((u8 *)phys_to_virt(pc->slot[idx]) + po, (const u8 *)buf + done, chunk);     /* every mapping that has not written its copy sees it */
        done += chunk;
    }
    irq_restore(f);
}

void pagecache_truncated(VNode *v, u64 size) {
    PageCache *pc = v->pcache;
    if (!pc) return;
    u64 keep = (size + PAGE_SIZE - 1) >> PAGE_SHIFT;
    u64 f = irq_save();
    pc->gen++;
    for (u64 i = keep; i < pc->cap; i++) {
        if (!pc->slot[i]) continue;
        pmm_free_page(pc->slot[i]);             /* the table's reference: a mapping keeps its own page */
        pc->slot[i] = 0;
        pc->held--;
        g_cached--;
    }
    if ((size & (PAGE_SIZE - 1)) && (size >> PAGE_SHIFT) < pc->cap && pc->slot[size >> PAGE_SHIFT])
        memset((u8 *)phys_to_virt(pc->slot[size >> PAGE_SHIFT]) + (size & (PAGE_SIZE - 1)), 0, PAGE_SIZE - (size & (PAGE_SIZE - 1)));
    irq_restore(f);
}

void pagecache_release(VNode *v) {
    PageCache *pc = v->pcache;
    if (!pc) return;
    u64 f = irq_save();
    v->pcache = NULL;
    if (pc->prev) pc->prev->next = pc->next; else g_caches = pc->next;
    if (pc->next) pc->next->prev = pc->prev;
    for (u64 i = 0; i < pc->cap; i++)
        if (pc->slot[i]) { pmm_free_page(pc->slot[i]); g_cached--; }
    irq_restore(f);
    kfree(pc->slot);
    kfree(pc);
}

u64 pagecache_shrink(u64 want) {
    u64 got = 0;
    u64 f = irq_save();
    for (PageCache *pc = g_caches; pc && got < want; pc = pc->next) {
        for (u64 i = 0; i < pc->cap && got < want; i++) {
            paddr_t p = pc->slot[i];
            if (!p) continue;
            Page *pg = pmm_page(p);
            if (!pg || pg->refcount != 1) continue;     /* mapped somewhere: giving it back would free nothing */
            pc->slot[i] = 0;
            pc->held--;
            pc->gen++;
            g_cached--;
            pmm_free_page(p);
            got++;
        }
    }
    g_shrunk += got;
    irq_restore(f);
    return got;
}

u64 pagecache_pages(void) { return g_cached; }

u64 pagecache_unmapped_pages(void) {
    u64 n = 0;
    u64 f = irq_save();
    for (PageCache *pc = g_caches; pc; pc = pc->next)
        for (u64 i = 0; i < pc->cap; i++) {
            Page *pg = pc->slot[i] ? pmm_page(pc->slot[i]) : NULL;
            if (pg && pg->refcount == 1) n++;
        }
    irq_restore(f);
    return n;
}

/* /proc/pagecache: what the cache holds and has done (the tests read it). */
static size_t gen_pagecache(char *b, size_t cap) {
    u64 files = 0;
    u64 f = irq_save();
    for (PageCache *pc = g_caches; pc; pc = pc->next) files++;
    irq_restore(f);
    Page *zp = g_zero ? pmm_page(g_zero) : NULL;
    return (size_t)snprintf(b, cap, "enabled: %s\nzero_page: %s\nfiles: %lu\ncached_pages: %lu\nunmapped_pages: %lu\nfills: %lu\nhits: %lu\nfs_pages: %lu\nuncached: %lu\n"
                            "shrunk: %lu\nzero_maps: %lu\nzero_refs: %lu\n", pagecache_enabled() ? "on" : "off (pagecache=off)",
                            zeropage_enabled() ? "on" : "off (zeropage=off)", (unsigned long)files, (unsigned long)g_cached, (unsigned long)pagecache_unmapped_pages(),
                            (unsigned long)g_fills, (unsigned long)g_hits, (unsigned long)g_fs_pages, (unsigned long)g_uncached, (unsigned long)g_shrunk,
                            (unsigned long)g_zero_maps, (unsigned long)(zp ? zp->refcount : 0));
}

static void pagecache_init(void) {
    procfs_register("pagecache", gen_pagecache);
    pmm_set_reclaim(pagecache_shrink);
}
INITCALL(pagecache_init);
