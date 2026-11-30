/* The page cache and the shared zero page (kernel/mm/pagecache.c, docs/PAGECACHE.md). */
#ifndef K_PAGECACHE_H
#define K_PAGECACHE_H

#include "types.h"

struct VNode;
struct File;
typedef struct PageCache PageCache;

/* "pagecache=off" / "zeropage=off" on the kernel command line: private file mappings and the ELF loaders copy the file when the mapping is made, and a read of untouched
 * anonymous memory gets a page of its own, as before the cache existed. Read once. */
bool pagecache_enabled(void);
bool zeropage_enabled(void);

/* Whether a mapping of this file can be filled page by page when it is touched: a regular file of a file system that has its own pages (tmpfs) or a read operation that
 * gives the same bytes every time (not /proc, whose files are made up at each read). */
bool pagecache_lazy_ok(const struct VNode *v);

/* The page that holds the bytes [idx * 4096, idx * 4096 + 4096) of the file f was opened on, with one reference for the caller (pmm_free_page drops it). 0 and *out set;
 * 0 and *out == 0 when the page lies beyond the end of the file (the caller maps zeros); or -errno. May sleep (the file system's read, the OOM killer). The page is shared:
 * whoever maps it maps it read-only and marked copy-on-write (docs/COW.md). */
int  pagecache_get(struct File *f, u64 idx, paddr_t *out);

/* The VFS hooks (kernel/fs/vfs.c): bytes written through write(), a new size, the vnode going away. */
void pagecache_wrote(struct VNode *v, u64 off, const void *buf, size_t n);
void pagecache_truncated(struct VNode *v, u64 size);
void pagecache_release(struct VNode *v);

/* Memory pressure (kernel/mm/pmm.c calls it before an allocation would fail): gives back up to `want` cached pages that nobody maps. Returns how many went. Runs with
 * interrupts off, allocates nothing. */
u64  pagecache_shrink(u64 want);

u64  pagecache_pages(void);             /* pages the caches hold now (/proc/meminfo Cached, with tmpfs) */
u64  pagecache_unmapped_pages(void);    /* those of them that nobody maps: what pagecache_shrink could give back (MemAvailable) */

/* The shared zero page: one page of zeros, never written, mapped read-only and copy-on-write wherever untouched anonymous memory is read. 0 if it could not be made. */
paddr_t zero_page(void);
bool    pagecache_is_zero_page(paddr_t p);       /* (accounting: the zero page is nobody's resident memory) */

#endif
