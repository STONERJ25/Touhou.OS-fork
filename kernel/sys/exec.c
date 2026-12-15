/* execve: ELF64 loading into a fresh address space, argument/environment stack, shebang scripts. */
#include "process.h"
#include "kernel.h"
#include "cpu.h"
#include "elf.h"
#include "linux.h"
#include "cmdline.h"
#include "initcall.h"
#include "pagecache.h"
#include "syspaths.h"

#define AT_NULL   0
#define AT_PAGESZ 6

int exec_read_exact(File *f, u64 off, void *buf, size_t n) {
    f->off = off;
    size_t done = 0;
    while (done < n) {
        ssize_t r = vfs_read(f, (u8 *)buf + done, n - done);
        if (r < 0) return (int)r;
        if (r == 0) return -ENOEXEC;
        done += (size_t)r;
    }
    return 0;
}

/* ---- ELF files: the program headers, and the segments mapped at a load bias. The native loader maps an ET_EXEC where it says; the Linux personality (kernel/linux/loader.c)
 * also maps an ET_DYN at a base it picks, and a second file, the interpreter, beside the program. Written from the ELF specification (program headers, "Program Loading"). */

int elf_read_headers(File *f, bool allow_dyn, ElfFile *e) {
    memset(e, 0, sizeof *e);
    if (exec_read_exact(f, 0, &e->eh, sizeof e->eh)) return -ENOEXEC;
    const Elf64_Ehdr *eh = &e->eh;
    if (!elf64_check(eh) || eh->e_phnum == 0 || eh->e_phnum > 64) return -ENOEXEC;
    if (eh->e_type != ET_EXEC && !(allow_dyn && eh->e_type == ET_DYN)) return -ENOEXEC;
    e->ph = kmalloc(eh->e_phnum * sizeof *e->ph);
    if (!e->ph) return -ENOMEM;
    int rc = exec_read_exact(f, eh->e_phoff, e->ph, eh->e_phnum * sizeof *e->ph);
    e->lo = ~0UL;
    e->align = PAGE_SIZE;
    for (int i = 0; !rc && i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = &e->ph[i];
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        if (ph->p_vaddr >= USER_TOP || ph->p_memsz > USER_TOP - ph->p_vaddr || ph->p_filesz > ph->p_memsz) { rc = -ENOEXEC; break; }
        e->lo = MIN(e->lo, ALIGN_DOWN(ph->p_vaddr, PAGE_SIZE));
        e->hi = MAX(e->hi, ALIGN_UP(ph->p_vaddr + ph->p_memsz, PAGE_SIZE));
        if (ph->p_align > e->align && ph->p_align <= (1UL << 30) && !(ph->p_align & (ph->p_align - 1))) e->align = ph->p_align;
    }
    if (!rc && !e->hi) rc = -ENOEXEC;                       /* nothing to load */
    if (rc) elf_free_headers(e);
    return rc;
}

void elf_free_headers(ElfFile *e) {
    kfree(e->ph);
    e->ph = NULL;
}

/* Maps every PT_LOAD segment of f at (its address + bias), fills the pages from the file and says where the entry point and the program headers ended up. */
int elf_map(File *f, AddrSpace *as, const ElfFile *e, u64 bias, ElfMapped *m) {
    const Elf64_Ehdr *eh = &e->eh;
    if (bias >= USER_TOP || e->lo + bias < 0x1000 || e->hi + bias > USER_TOP) return -ENOEXEC;
    memset(m, 0, sizeof *m);
    int rc = 0;
    for (int i = 0; !rc && i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = &e->ph[i];
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        u64 vaddr = ph->p_vaddr + bias, filesz = ph->p_filesz;
        u64 start = ALIGN_DOWN(vaddr, PAGE_SIZE), end = ALIGN_UP(vaddr + ph->p_memsz, PAGE_SIZE);
        u32 prot = ((ph->p_flags & PF_R) ? PROT_READ : 0) | ((ph->p_flags & PF_W) ? PROT_WRITE : 0) |
                   ((ph->p_flags & PF_X) ? PROT_EXEC : 0);
        if (!prot) prot = PROT_READ;
        if (ph->p_offset <= eh->e_phoff && eh->e_phoff + (u64)eh->e_phnum * eh->e_phentsize <= ph->p_offset + filesz)
            m->phdr = vaddr + (eh->e_phoff - ph->p_offset);                /* the segment that holds the program headers maps them too */
        rc = uvm_map(as, start, end - start, prot, VMA_FILE);
        if (rc) { rc = rc == -EEXIST ? -ENOEXEC : rc; break; }
        uvm_set_file(as, start, end - start, f->path, true, f->vn->mount ? f->vn->mount->id : 0, f->vn->ino,
                     ph->p_offset >= vaddr - start ? ph->p_offset - (vaddr - start) : 0);       /* what /proc/<pid>/maps names the segment */
        /* Only the pages that hold file data are allocated now. What lies beyond them (the .bss: p_memsz - p_filesz) stays demand-zero like any mmap region: a page
         * is allocated, zeroed and mapped by uvm_fault the first time it is touched (by the program or by a system call that reads or writes it), and a fork does not copy
         * the pages that were never touched. A program with a .bss of hundreds of megabytes costs what it uses; before this, every page of it was allocated at exec. The page
         * that holds the end of the file data and the start of the .bss is among the populated ones, so the bytes after the data in it are zero.
         *
         * With the page cache (docs/PAGECACHE.md) not even the file data is read now: the whole pages of it come from the cache when they are first touched, shared by every
         * process that runs the file and copied at the first write (the data, RELRO before mprotect). Only the page where the data ends and the .bss begins is still filled
         * here, as a page of its own, because its tail must read as zeros. A segment whose offset and address differ modulo the page size (no linker makes one) is read. */
        u64 fend = vaddr + filesz, data_end = filesz ? ALIGN_UP(fend, PAGE_SIZE) : start, lazy_end = start;
        if (filesz && pagecache_enabled() && pagecache_lazy_ok(f->vn) && ((ph->p_offset ^ vaddr) & (PAGE_SIZE - 1)) == 0)
            lazy_end = ph->p_memsz > filesz ? ALIGN_DOWN(fend, PAGE_SIZE) : data_end;
        if (lazy_end > start) uvm_attach_file(as, start, f, ph->p_offset - (vaddr - start), lazy_end);
        rc = data_end > lazy_end ? uvm_populate(as, lazy_end, data_end - lazy_end) : 0;
        if (rc) break;
        u64 va = MAX(vaddr, lazy_end), remaining = fend > va ? fend - va : 0, foff = ph->p_offset + (va - vaddr);
        while (remaining && !rc) {
            u64 chunk = MIN(remaining, PAGE_SIZE - (va & (PAGE_SIZE - 1)));
            paddr_t pa = vmm_translate(as->pml4, va, NULL);
            rc = pa ? exec_read_exact(f, foff, phys_to_virt(pa), (size_t)chunk) : -EFAULT;
            va += chunk;
            foff += chunk;
            remaining -= chunk;
        }
        if (end > m->hi) m->hi = end;
    }
    if (rc) return rc;
    if (eh->e_entry + bias < 0x1000 || eh->e_entry + bias >= USER_TOP) return -ENOEXEC;
    m->entry = eh->e_entry + bias;
    return 0;
}

/* The native loader: a static, fixed-address program. img (may be NULL) gets what the Linux personality's auxiliary vector needs: where the program headers ended up in
 * memory, their size and count. (A Linux program is loaded by linux_load_elf, which also handles position-independent programs and interpreters.) */
static int load_elf(File *f, AddrSpace *as, u64 *entry_out, LinuxImage *img) {
    ElfFile e;
    int rc = elf_read_headers(f, false, &e);
    if (rc) return rc;
    if (e.lo < 0x1000 || e.eh.e_phnum > 32) rc = -ENOEXEC;
    ElfMapped m;
    if (!rc) rc = elf_map(f, as, &e, 0, &m);
    if (!rc) {
        as->brk_start = as->brk = m.hi;
        *entry_out = m.entry;
        if (img) {
            img->entry = m.entry;
            img->phdr = m.phdr;
            img->phent = e.eh.e_phentsize;
            img->phnum = e.eh.e_phnum;
        }
    }
    elf_free_headers(&e);
    return rc;
}

/* Measures one vector: entries and bytes (NULs included). The callers (execve, the kernel itself) keep within the limits already; this
 * checks again so that no size computed below can overflow, whoever calls. */
static int measure_vector(char *const v[], int *count, size_t *bytes) {
    *count = 0;
    for (; v && v[*count]; (*count)++) {
        size_t l = strlen(v[*count]) + 1;
        if (*count >= EXEC_MAX_ARGS || l > EXEC_MAX_STRING || *bytes > EXEC_MAX_TOTAL - l) return -E2BIG;
        *bytes += l;
    }
    return 0;
}

/* Lays the arguments out at the top of a fresh user stack, strings first (environment above the arguments), then the table
 * argc, argv[], NULL, envp[], NULL, auxv below them. The pages the arguments need are populated before anything is written;
 * the rest of the 8 MiB stack mapping is faulted in on demand. Nothing is staged in kernel memory: strings and pointers go
 * straight to their places, so even 32768 arguments need no big temporary allocation. */
static int build_stack(AddrSpace *as, char *const argv[], char *const envp[], u64 *sp_out, int *argc_out,
                       u64 *argv_out, u64 *envp_out) {
    int argc, envc;
    size_t bytes = 0;
    int rc = measure_vector(argv, &argc, &bytes);
    if (!rc) rc = measure_vector(envp, &envc, &bytes);
    if (rc) return rc;
    size_t words = 1 + (size_t)argc + 1 + (size_t)envc + 1 + 4;         /* argc, argv, NULL, envp, NULL, two auxv pairs */
    size_t table = words * 8;
    if (table > EXEC_MAX_TOTAL || bytes > EXEC_MAX_TOTAL - table) return -E2BIG;

    u64 strings_low = USER_STACK_TOP - bytes;
    u64 sp = ((strings_low & ~0xFUL) - table) & ~0xFUL;
    u64 used = USER_STACK_TOP - sp;
    u64 populate = MAX((u64)USER_STACK_INIT, ALIGN_UP(used, PAGE_SIZE) + PAGE_SIZE);    /* what the arguments need, plus a page for the program */
    if (populate > USER_STACK_MAX / 2) return -E2BIG;
    rc = uvm_map(as, USER_STACK_TOP - USER_STACK_MAX, USER_STACK_MAX, PROT_READ | PROT_WRITE, VMA_STACK);
    if (!rc) rc = uvm_populate(as, USER_STACK_TOP - populate, populate);
    if (rc) return rc;

    u64 argv_slots = sp + 8;
    u64 envp_slots = argv_slots + (u64)(argc + 1) * 8;
    u64 p = USER_STACK_TOP;
    for (int i = envc - 1; i >= 0 && !rc; i--) {
        size_t len = strlen(envp[i]) + 1;
        p -= len;
        rc = uvm_write(as, p, envp[i], len);
        if (!rc) rc = uvm_write(as, envp_slots + (u64)i * 8, &p, sizeof p);
    }
    for (int i = argc - 1; i >= 0 && !rc; i--) {
        size_t len = strlen(argv[i]) + 1;
        p -= len;
        rc = uvm_write(as, p, argv[i], len);
        if (!rc) rc = uvm_write(as, argv_slots + (u64)i * 8, &p, sizeof p);
    }
    if (rc) return rc;

    u64 argc64 = (u64)argc, zero = 0;
    rc = uvm_write(as, sp, &argc64, sizeof argc64);
    if (!rc) rc = uvm_write(as, argv_slots + (u64)argc * 8, &zero, sizeof zero);
    u64 tail = envp_slots + (u64)envc * 8;
    const u64 closing[5] = { 0, AT_PAGESZ, PAGE_SIZE, AT_NULL, 0 };   /* the NULL ending envp, then the auxiliary vector */
    if (!rc) rc = uvm_write(as, tail, closing, sizeof closing);
    if (rc) return rc;
    *sp_out = sp;
    *argc_out = argc;
    *argv_out = argv_slots;
    *envp_out = envp_slots;
    return 0;
}

static const char *base_name(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

#define EXEC_SCRIPT_DEPTH 3                     /* #! chains followed before giving up with ELOOP */

/* The canonical form of an absolute path: every symbolic link along it replaced by what it says, "." and ".." folded, read in the tree that root is the top of (NULL: the calling
 * process's own, whose credentials the lookups use). A part that cannot be looked up is kept as it is, and so is a link that cannot be read; at most 20 links are followed. A link
 * is followed only when the path it leads to can be found from the top of the tree: the real /tmp is a link to /BambooForest, which a Linux program in the Linux root cannot see, so
 * for it /tmp stays /tmp, the one name that works there. In the real tree /tmp and /home stay as they are written too: a Linux program sees them as directories (kernel/fs/vfs.c,
 * is_shared_place), so the name in maps and /proc/<pid>/exe is the same whichever personality started the program. */
void path_canonical(VNode *root, const char *in, char *out, size_t n) {
    char *cur = kmalloc(PATH_MAX), *rest = kmalloc(PATH_MAX), *tmp = kmalloc(PATH_MAX), *trial = kmalloc(PATH_MAX);     /* four single pages, not one block of 16 KiB */
    if (!cur || !rest || !tmp || !trial) {
        strlcpy(out, in, n);
        kfree(cur); kfree(rest); kfree(tmp); kfree(trial);
        return;
    }
    const Cred *cred = current->proc ? &current->proc->cred : NULL;
    bool real_tree = root ? root == vfs_root() : !(current->proc && current->proc->root);
    cur[0] = 0;
    strlcpy(rest, in, PATH_MAX);
    size_t ro = 0;
    int links = 0;
    for (;;) {
        while (rest[ro] == '/') ro++;
        if (!rest[ro]) break;
        size_t cl = 0;
        while (rest[ro + cl] && rest[ro + cl] != '/') cl++;
        if (cl > GNAME_MAX) { strlcat(cur, "/", PATH_MAX); strlcat(cur, rest + ro, PATH_MAX); break; }
        char comp[GNAME_MAX + 1];
        memcpy(comp, rest + ro, cl);
        comp[cl] = 0;
        ro += cl;
        if (!strcmp(comp, ".")) continue;
        if (!strcmp(comp, "..")) { char *sl = strrchr(cur, '/'); if (sl) *sl = 0; continue; }
        size_t before = strlen(cur);
        strlcat(cur, "/", PATH_MAX);
        strlcat(cur, comp, PATH_MAX);
        if (real_tree && before == 0 && (!strcmp(comp, "tmp") || !strcmp(comp, "home"))) continue;      /* the shared places of the one tree are directories to a Linux program (vfs.c, is_shared_place): their names stay */
        VNode *v;
        if (vfs_lookup_root(root, cur, NULL, cred, LOOKUP_NOFOLLOW, &v)) {
            strlcat(cur, rest + ro, PATH_MAX);                          /* not there (or not reachable): the rest stays as it was written */
            break;
        }
        if (S_ISLNK(v->mode) && v->ops && v->ops->readlink && links < 20) {
            ssize_t r = v->ops->readlink(v, tmp, PATH_MAX);
            vnode_put(v);
            if (r > 0 && r < PATH_MAX) {                                /* (a target that fills the buffer may be cut: the link stays a name) */
                tmp[r] = 0;
                const char *remain = rest + ro;
                while (*remain == '/') remain++;                        /* where the link would lead: an absolute target from the top, a relative one from its directory */
                if (tmp[0] == '/') snprintf(trial, PATH_MAX, *remain ? "%s/%s" : "%s", tmp, remain);
                else snprintf(trial, PATH_MAX, *remain ? "%.*s/%s/%s" : "%.*s/%s", (int)before, cur, tmp, remain);
                VNode *there;
                if (vfs_lookup_root(root, trial, NULL, cred, 0, &there) == 0) {
                    vnode_put(there);
                    links++;
                    if (tmp[0] == '/') cur[0] = 0;                      /* an absolute target starts again at the top, a relative one at the directory the link was in */
                    else cur[before] = 0;
                    strlcat(tmp, "/", PATH_MAX);
                    strlcat(tmp, rest + ro, PATH_MAX);
                    strlcpy(rest, tmp, PATH_MAX);
                    ro = 0;
                }                                                       /* else: the link stays a name, as for a file that is not a link */
            }
            continue;
        }
        vnode_put(v);
    }
    strlcpy(out, cur[0] ? cur : "/", n);
    kfree(cur);
    kfree(rest);
    kfree(tmp);
    kfree(trial);
}

/* One word of the new user stack, read through the new page tables (the address space has not been switched to yet). */
static bool stack_word(const AddrSpace *as, u64 va, u64 *out) {
    paddr_t pa = vmm_translate(as->pml4, va, NULL);
    if (!pa) return false;
    memcpy(out, phys_to_virt(pa), sizeof *out);
    return true;
}

/* The personality and the root one execve starts the program with. root is the directory "/" will mean to the new program (a reference the process takes over when the
 * exec succeeds; NULL for a program in the real root); lookup_root is the directory the lookups of this exec start in (the program, a script's interpreter).
 * With a setabi request (the applets `linux` and `native`) abi and root are settled before anything is looked up. Without one (decide) they are settled by exec_file
 * from the file it ends up loading: the markers in the ELF file choose the personality, a file with none keeps the process's own (docs/COMPAT.md, "The personality
 * is chosen by the file"), and the lookups start in the world the calling process lives in. */
typedef struct ExecWorld {
    u8     abi;
    VNode *root;
    VNode *lookup_root;
    bool   decide;                              /* no setabi request: exec_file picks abi and root from the file */
    const char *comm_path;                      /* the path execve was given (a script's name, not its interpreter's): a Linux program's comm is its last component */
} ExecWorld;

static bool g_exec_inherit;                     /* "exec.abi=inherit" on the kernel command line: the file's markers are ignored, a process always keeps its personality */

/* Is the PATH entry E (N bytes) one of TouhouOS's own program directories (GAP_BIN, GAP_SBIN; a trailing '/' allowed)? */
static bool own_path_dir(const char *e, size_t n) {
    static const char *const own[] = { GAP_BIN, GAP_SBIN };
    if (n > 1 && e[n - 1] == '/') n--;
    for (int i = 0; i < 2; i++) if (n == strlen(own[i]) && !memcmp(e, own[i], n)) return true;
    return false;
}

/* The owner's rule of 2026-12-01 (docs/UNIFIED_ROOT.md, the one exception to rule 5; docs/COMPAT.md, "PATH across a change of personality"): when execve changes
 * the personality, the first PATH= of the new program's environment is reordered so that the program finds its own world's tools first. Native to Linux, TouhouOS's
 * own directories (GAP_BIN, GAP_SBIN) move to the end and every other entry keeps its order in front of them; Linux to native, they move to the front, the rest after
 * them in their order. The same entries in another order: the length does not change, nor does anything else in the environment. Returns a copy of ENVP (one
 * kmalloc'd block: the pointers, then the new PATH= string) with that one entry replaced, or NULL when nothing changes (no PATH, none of those directories in it, or
 * nothing to move past them). */
static char **path_for_personality(char *const envp[], bool to_linux) {
    int n = 0, at = -1;
    for (; envp && envp[n]; n++) if (at < 0 && !strncmp(envp[n], "PATH=", 5)) at = n;
    if (at < 0) return NULL;
    const char *val = envp[at] + 5;
    size_t len = strlen(val);
    char **out = kmalloc((size_t)(n + 1) * sizeof(char *) + 5 + len + 1);
    if (!out) return NULL;                                              /* (out of memory: the environment goes as it was) */
    char *s = (char *)(out + n + 1), *o = s + 5;
    memcpy(s, "PATH=", 5);
    int emitted = 0;
    for (int pass = 0; pass < 2; pass++) {                              /* the entries that go first, then the others, each group in its own order */
        bool want_own = to_linux ? pass == 1 : pass == 0;
        for (const char *e = val;;) {
            const char *c = strchr(e, ':');
            size_t el = c ? (size_t)(c - e) : strlen(e);
            if (own_path_dir(e, el) == want_own) {
                if (emitted++) *o++ = ':';
                memcpy(o, e, el);
                o += el;
            }
            if (!c) break;
            e = c + 1;
        }
    }
    *o = 0;
    if (!strcmp(s + 5, val)) { kfree(out); return NULL; }
    for (int i = 0; i < n; i++) out[i] = i == at ? s : envp[i];
    out[n] = NULL;
    return out;
}

static void exec_init(void) {
    char v[16];
    g_exec_inherit = cmdline_value("exec.abi", v, sizeof v) && !strcmp(v, "inherit");
    if (g_exec_inherit) klog("Outside World", "exec.abi=inherit: the personality is no longer chosen by the file, a process keeps the one it has");
}
INITCALL(exec_init);

static int exec_file(Process *p, const char *path, char *const argv[], char *const envp[], TrapFrame *tf, int depth, ExecWorld *w) {
    File *f;
    int rc = vfs_open_root(w->lookup_root, path, O_RDONLY, 0, &p->cred, p->cwd, &f);
    if (rc) return rc;
    if (!S_ISREG(f->vn->mode)) { file_put(f); return -EACCES; }
    if (vfs_access(f->vn, &p->cred, X_OK)) { file_put(f); return -EACCES; }
    if (vfs_deny_write_access(f->vn)) { file_put(f); return -ETXTBSY; }    /* execve(2): a file open for writing does not run (a script only for the exec, a program for its life) */
    char *abs = kmalloc(PATH_MAX);                                      /* (a heap page: exec_file recurses for #! scripts, and PATH_MAX is 4096) */
    if (abs && path_normalize(p->cwd_path, path, abs, PATH_MAX) == 0) file_set_path(f, abs);   /* the segments we map from it are named after it in /proc/<pid>/maps */
    kfree(abs);

    char head[160];
    memset(head, 0, sizeof head);
    ssize_t n = (f->off = 0, vfs_read(f, head, sizeof head - 1));
    bool windows = n >= 64 && head[0] == 'M' && head[1] == 'Z';       /* a Windows program: run as if it began with "#!/ScarletDevilMansion/bin/winrun" (docs/WINDOWS.md, W3) */
    if ((n >= 4 && head[0] == '#' && head[1] == '!') || windows) {
        /* Script: re-run with the interpreter. */
        vfs_allow_write_access(f->vn);
        if (depth >= EXEC_SCRIPT_DEPTH) { file_put(f); return -ELOOP; }
        file_put(f);
        static char winrun[] = GAP_WINRUN;
        char *line = windows ? winrun : head + 2, *arg = NULL;
        if (!windows) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = 0;
            while (*line == ' ') line++;
            arg = strchr(line, ' ');
            if (arg) { *arg++ = 0; while (*arg == ' ') arg++; if (!*arg) arg = NULL; }
        }
        int argc = 0;
        while (argv && argv[argc]) {
            if (++argc > EXEC_MAX_ARGS) return -E2BIG;
        }
        char **nargv = kmalloc((size_t)(argc + 4) * sizeof(char *));
        if (!nargv) return -ENOMEM;
        int k = 0;
        nargv[k++] = line;
        if (arg) nargv[k++] = arg;
        nargv[k++] = (char *)path;
        for (int i = 1; i < argc; i++) nargv[k++] = argv[i];
        nargv[k] = NULL;
        rc = exec_file(p, line, nargv, envp, tf, depth + 1, w);
        kfree(nargv);
        return rc;
    }

    if (w->decide) {                                                    /* the file picks the personality: markers in it say Linux or native, none keeps the process's own */
        unsigned mark = g_exec_inherit ? 0 : linux_elf_mark(f);
        if (mark == (ELF_MARK_LINUX | ELF_MARK_NATIVE)) { vfs_allow_write_access(f->vn); file_put(f); return -ENOEXEC; }      /* it claims to be both: no personality can run it */
        if (mark) w->abi = mark == ELF_MARK_LINUX ? ABI_LINUX : ABI_NATIVE;
        w->root = w->abi == ABI_LINUX ? linux_exec_root(p) : NULL;     /* a Linux process keeps its root; a native one enters the Linux root, if there is one */
        w->decide = false;
    }
    if (w->abi == ABI_LINUX && f->path) {                               /* Linux names a mapped file by its canonical path (links resolved): /usr/lib/... where the program said /lib/... */
        char *canon = kmalloc(PATH_MAX);
        if (canon) {
            path_canonical(w->lookup_root, f->path, canon, PATH_MAX);
            file_set_path(f, canon);
            kfree(canon);
        }
    }

    AddrSpace nas;
    rc = uvm_new(&nas);
    if (rc) { vfs_allow_write_access(f->vn); file_put(f); return rc; }
    vnode_get(f->vn);
    nas.exe_deny = f->vn;                                               /* the new address space keeps the file closed to writers while it runs it (uvm_destroy lets go) */
    u64 entry, sp, argv_u, envp_u;
    int argc;
    /* The set-id step (execve(2), credentials(7)), for both personalities since 2026-12-08: a set-user-ID file makes its owner the effective user, a set-group-ID
     * file its group the effective group, unless the process asked for no new privileges (prctl PR_SET_NO_NEW_PRIVS). The run is "secure" (AT_SECURE, which makes
     * the C library ignore LD_PRELOAD and the like) when the new effective ids are not the real ones; such a process is not dumpable (its /proc/<pid> is root's),
     * and neither is one whose program file its user may not read. The saved ids become the effective ones at every execve (below). Until 2026-12-08 a program of
     * the Linux personality never got the ids, while its credential calls had no saved ids: docs/UNIFIED_ROOT.md, "State: Linux privileges".
     * Where the bits count depends on the personality (F12 of docs/reviews/2026-12-08-phase4.md): TouhouOS's own set-id programs (eiki, su, passwd, pwcheck)
     * come from the initrd, which is unpacked into the root tmpfs, so a native program's bits count there only; one on the OUTSIDEWORLD volume, HUMANVILLAGE,
     * /BambooForest (/tmp) or a disk mounted by hand runs with the caller's ids, whatever its mode says. A Linux program follows Linux's rule wherever it lives:
     * its bits count unless the process asked for no new privileges or the mount is nosuid (the ext4 glue hides them then). */
    u32 fmode = f->vn->mode, fuid = f->vn->uid, fgid = f->vn->gid;
    u8 abi = w->abi;
    if (p->cred.no_new_privs) fmode &= ~(u32)(S_ISUID | S_ISGID);
    if (abi != ABI_LINUX && f->vn->mount != vfs_root()->mount) fmode &= ~(u32)(S_ISUID | S_ISGID);
    u32 neu = (fmode & S_ISUID) ? fuid : p->cred.uid, neg = (fmode & S_ISGID) ? fgid : p->cred.gid;
    bool secure = neu != p->ruid || neg != p->rgid;
    bool unreadable = vfs_access(f->vn, &p->cred, R_OK) != 0;
    LinuxImage img = { .secure = secure, .euid = neu, .egid = neg };
    char **reordered = abi != p->abi ? path_for_personality(envp, abi == ABI_LINUX) : NULL;    /* a change of personality: PATH puts the new world's tools first */
    char *const *env = reordered ? reordered : envp;
    if (abi == ABI_LINUX) {                                             /* position-independent programs and interpreters too (kernel/linux/loader.c) */
        rc = linux_load_elf(f, &nas, &img, &entry, w->root ? w->root : vfs_root(), p->cwd, &p->cred);       /* the interpreter is looked up in the root the program will run in */
        if (!rc) rc = linux_build_stack(&nas, &img, argv, env, path, &sp);
    } else {
        rc = load_elf(f, &nas, &entry, &img);
        if (!rc) rc = build_stack(&nas, argv, env, &sp, &argc, &argv_u, &envp_u);
    }
    file_put(f);
    if (rc) { kfree(reordered); uvm_destroy(&nas); return rc; }

    /* Where the argument strings and the environment strings are on the new stack (both loaders put them there, the arguments below the environment): /proc/<pid>/cmdline
     * and environ read them back from the process's memory, as Linux's do. They are found through the pointer tables the loader has just written. */
    u64 a_start = 0, a_end = 0, e_start = 0, e_end = 0, word;
    int ac = 0, ec = 0;
    while (argv && argv[ac]) ac++;
    while (env && env[ec]) ec++;
    u64 argv_at = sp + 8, envp_at = argv_at + (u64)(ac + 1) * 8;
    if (ac && stack_word(&nas, argv_at, &word)) a_start = word;
    if (ac && stack_word(&nas, argv_at + (u64)(ac - 1) * 8, &word)) a_end = word + strlen(argv[ac - 1]) + 1;
    if (ec && stack_word(&nas, envp_at, &word)) e_start = word;
    if (ec && stack_word(&nas, envp_at + (u64)(ec - 1) * 8, &word)) e_end = word + strlen(env[ec - 1]) + 1;
    if (!ec) e_start = e_end = a_end;
    kfree(reordered);                                                   /* the loaders copied the strings onto the new stack */

    /* The other threads of the process die first, and we wait until each has left the kernel: a thread asleep in read() holds
     * references and buffers that its syscall frees on the way out, and none may still touch the old address space. */
    if (!thread_kill_others(p)) { uvm_destroy(&nas); return EXEC_THREAD_LEAVES; }

    /* Point of no return: swap address spaces. */
    if (fmode & S_ISUID) p->cred.uid = fuid;                          /* the effective id becomes the file's owner; the real one stays */
    if (fmode & S_ISGID) p->cred.gid = fgid;
    p->cred.suid = p->cred.uid;                                       /* every execve: the saved ids are the effective ones */
    p->cred.sgid = p->cred.gid;
    p->cred.undumpable = secure || unreadable;
    if (secure && p->rlim.cur[RLIMIT_STACK] > 8u << 20) p->rlim.cur[RLIMIT_STACK] = 8u << 20;   /* a secure run starts with a sane stack limit, as Linux's (_STK_LIM) */
    AddrSpace old = p->as;
    p->as = nas;
    if (p->abi != abi) current->sig_blocked &= ~sigbit(SIGCANCEL);    /* signal 31 means "cancellation is off" to a native program and SIGSYS to a Linux one: a mask carries neither over */
    p->abi = abi;
    p->nocase = false;                                                /* a new program looks names up exactly until it asks otherwise (winrun does, SYS_namecase) */
    current->pml4 = nas.pml4;
    vmm_switch(nas.pml4);
    if (process_vfork_release(p, &old)) task_yield();                /* a vfork child ran on its parent's address space until here: it goes back and the parent wakes (docs/COW.md); the parent gets the (only) CPU first,
                                                                      * as it does on a machine with a second one, where it returns from vfork while the child's new program starts: glibc's posix_spawn caller prints
                                                                      * "posix_spawn returned 0" before the child's first line (dyn_spawn on the Dell, 2026-11-29) */
    else uvm_destroy(&old);

    for (int i = 0; i < fd_slots(p); i++) {
        int dfl = fd_getflags(p, i);                                  /* under the table lock; negative: not open */
        if (dfl >= 0 && (dfl & FD_CLOEXEC)) fd_close(p, i);
    }
    signal_exec_reset(p);                                             /* handlers back to default, nothing pending (kernel/sys/signal.c) */
    current->utid = p->pid;                                           /* the survivor of a threaded process becomes its first thread */
    current->clear_tid = 0;
    task_set_fs_base(current, 0);                                     /* the new program sets up its own TLS */
    task_set_gs_base(current, 0);                                     /* and no GS base (SYS_gsbase) */
    strlcpy(p->name, base_name(abi == ABI_LINUX ? w->comm_path : argv && argv[0] ? argv[0] : path), sizeof p->name);      /* a Linux program's comm is the last component of the path it was started by, as ps(1) shows it */
    char *full = kmalloc(PATH_MAX);                                   /* /proc/<pid>/exe: worked out at full length and kept whole in Process.exe */
    bool whole = full && path_normalize(p->cwd_path, path, full, PATH_MAX) == 0;
    linux_root_adopt(p, w->root);                                     /* "/" is the Linux tree's top for a Linux program started from a native one, the real root for a native program */
    if (whole && abi == ABI_LINUX) {                                  /* a Linux program's /proc/<pid>/exe is the canonical path, as on Linux (the dynamic linker takes $ORIGIN from it) */
        char *canon = kmalloc(PATH_MAX);
        if (canon) {
            path_canonical(NULL, full, canon, PATH_MAX);
            strcpy(full, canon);
            kfree(canon);
        }
    }
    process_set_exe(p, whole ? full : path);                          /* (whole: up to PATH_MAX, process.c) */
    kfree(full);
    p->arg_start = a_start;
    p->arg_end = a_end;
    p->env_start = e_start;
    p->env_end = e_end;
    p->start_stack = sp;
    p->cmdline[0] = 0;
    size_t cl = 0;
    for (int i = 0; argv && argv[i] && cl < sizeof p->cmdline - 1; i++) {      /* /proc shows the first 127 bytes; stop reading once they are there */
        if (i) cl = strlcat(p->cmdline, " ", sizeof p->cmdline);
        cl = strlcat(p->cmdline, argv[i], sizeof p->cmdline);
    }
    strlcpy(current->name, p->name, sizeof current->name);

    memset(tf, 0, sizeof *tf);
    tf->rip = entry;
    tf->rsp = sp;
    tf->cs = USER_CS;
    tf->ss = USER_DS;
    tf->rflags = RFLAGS_IF | 2;
    if (abi != ABI_LINUX) {                 /* native programs get argc, argv, envp in registers; a Linux program finds them on the stack, and rdx must be 0 (no atexit hook) */
        tf->rdi = (u64)argc;
        tf->rsi = argv_u;
        tf->rdx = envp_u;
    }
    return 0;
}

int process_exec(Process *p, const char *path, char *const argv[], char *const envp[], TrapFrame *tf) {
    ExecWorld w = { .comm_path = path };
    if (p->exec_abi) {                                                  /* SYS_setabi asked for a personality, for this exec only */
        w.abi = (u8)(p->exec_abi - 1);
        w.root = w.abi == ABI_LINUX ? linux_exec_root(p) : NULL;
        w.lookup_root = w.root ? w.root : vfs_root();                   /* explicit: a Linux program that runs a native one looks the native program up in the real root */
    } else {
        w.abi = p->abi;                                                 /* until the file says otherwise (exec_file) */
        w.decide = true;
        w.lookup_root = p->abi == ABI_LINUX && p->root ? p->root : vfs_root();      /* the lookups are made in the world of the caller: a Linux shell finds /tmp/tool in its root */
    }
    int rc = exec_file(p, path, argv, envp, tf, 0, &w);
    if (rc && w.root) vnode_put(w.root);                                /* the process did not take the reference over */
    return rc;
}
