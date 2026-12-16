#!/usr/bin/env python3
"""The SMP census (docs/SMP.md, "The census"): every place in the kernel that assumes one CPU, counted and named by file and line.

    python tools/smp-census.py                  the summary: one row per category (the numbers docs/SMP.md quotes)
    python tools/smp-census.py --list CAT       every place of one category: file:line and the line itself
    python tools/smp-census.py --files CAT      the places of one category counted per file
    python tools/smp-census.py --sections       every interrupts-off section that sleeps or touches hardware inside (file:line, length, why)
    python tools/smp-census.py --json           all of it, for a script that wants to watch the numbers fall phase by phase

It reads kernel/ (C sources, headers, NASM). Comments and the contents of string literals are blanked before the code patterns are matched, so a
word in a comment or a log message is not a place; the category `stated` is the exception: it looks for the comments that say "one CPU" in so many
words. The patterns are text patterns, not a compiler's view: the numbers are a good measure of the work and of its progress, not a proof. Each
category says what it counts (`--list` shows the hits, so a doubtful one can be read). No code from other projects; nothing outside kernel/ is read.
"""
import argparse
import collections
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KERNEL = ROOT / "kernel"
SOURCES = ("*.c", "*.h", "*.inc", "*.asm")


# ---------------------------------------------------------------- reading the sources

def blank_c(text):
    """C with comments and the insides of string and character literals turned into spaces; newlines stay, so line numbers do too."""
    out = []
    i, n = 0, len(text)
    state = "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "*":
                out.append("  "); i += 2; state = "block"; continue
            if c == "/" and nxt == "/":
                out.append("  "); i += 2; state = "line"; continue
            if c == '"':
                out.append(c); i += 1; state = "str"; continue
            if c == "'":
                out.append(c); i += 1; state = "chr"; continue
            out.append(c); i += 1; continue
        if state == "block":
            if c == "*" and nxt == "/":
                out.append("  "); i += 2; state = "code"; continue
            out.append("\n" if c == "\n" else " "); i += 1; continue
        if state == "line":
            if c == "\n":
                out.append(c); state = "code"
            else:
                out.append(" ")
            i += 1; continue
        # inside a literal
        quote = '"' if state == "str" else "'"
        if c == "\\" and i + 1 < n:
            out.append("  " if nxt != "\n" else " \n"); i += 2; continue
        if c == quote:
            out.append(c); i += 1; state = "code"; continue
        out.append("\n" if c == "\n" else " "); i += 1
    return "".join(out)


def blank_asm(text):
    lines = []
    for line in text.split("\n"):
        k = line.find(";")
        lines.append(line if k < 0 else line[:k] + " " * (len(line) - k))
    return "\n".join(lines)


class Source:
    def __init__(self, path):
        self.path = path
        self.rel = path.relative_to(ROOT).as_posix()
        self.raw = path.read_text(encoding="utf-8", errors="replace")
        self.asm = path.suffix == ".asm"
        self.code = blank_asm(self.raw) if self.asm else blank_c(self.raw)
        self.raw_lines = self.raw.split("\n")
        self.code_lines = self.code.split("\n")
        self.nopp_lines = self._without_preprocessor()
        self.depth = self._depths()

    def _without_preprocessor(self):
        """The code lines with every preprocessor directive (and its continuation lines) blanked: a multi-line macro is not code at file scope."""
        out, cont = [], False
        for line in self.code_lines:
            if self.asm:
                out.append(line)
                continue
            if cont or line.lstrip().startswith("#"):
                cont = line.rstrip().endswith("\\")
                out.append("")
            else:
                out.append(line)
        return out

    def _depths(self):
        """Brace depth at the start of every line (C only; NASM has none)."""
        d, out = 0, []
        for line in self.nopp_lines:
            out.append(d)
            if not self.asm:
                d += line.count("{") - line.count("}")
        return out


def load_sources():
    files = []
    for pat in SOURCES:
        files.extend(KERNEL.rglob(pat))
    return [Source(p) for p in sorted(set(files))]


# ---------------------------------------------------------------- the categories
#
# Each one: (name, group, what it counts, regex, where: "code" | "raw" | "c" (C code only) | "asm" (NASM code only), files: None or a predicate on the relative path).

GROUPS = [
    ("A", "Interrupts off as the lock"),
    ("B", "Global state that is per CPU on SMP"),
    ("C", "Page tables and the TLB"),
    ("D", "Sleeping locks, wait queues and the scheduler's interface"),
    ("E", "Polling and busy waiting"),
    ("F", "What the kernel tells programs about processors"),
    ("G", "Shared mutable state (the inventory)"),
    ("H", "Already SMP-shaped"),
    ("I", "Where the code says it"),
]

NOT_SCHED = lambda rel: rel != "kernel/sched/task.c"
NOT_VMM = lambda rel: rel != "kernel/mm/vmm.c"

CATEGORIES = [
    # A
    ("irq_save", "A", "irq_save() calls: each opens an interrupts-off section that is a lock only because nothing else runs",
     r"\birq_save\s*\(", "c", None),
    ("cli_sti", "A", "bare cli/sti (C helpers and NASM instructions) outside the irq_save pair",
     r"\b(?:cli|sti)\s*\(\s*\)|^\s*(?:cli|sti)\b", "code", lambda rel: rel != "kernel/include/cpu.h"),
    ("wait_event", "A", "wait_event(): the condition is read with interrupts off, then the task blocks",
     r"\bwait_event\s*\(", "c", lambda rel: rel != "kernel/include/task.h"),
    # B
    ("current", "B", "uses of current / g_current (a per-CPU read on SMP)",
     r"\b(?:current|g_current)\b", "c", lambda rel: rel != "kernel/include/task.h"),
    ("sched_globals", "B", "the scheduler's one-CPU variables: g_need_resched, g_tick_pending, g_tick_charge, g_idle, g_reap, g_fs_loaded, g_gs_loaded",
     r"\bg_(?:need_resched|tick_pending|tick_charge|idle|reap|fs_loaded|gs_loaded)\b", "c", None),
    ("cpu_tables", "B", "the one GDT, TSS, IST stacks, syscall stack slot and boot stack (one of each per CPU on SMP)",
     r"\b(?:g_tss|g_gdt|g_ist_stacks|tss_set_rsp0|g_syscall_kstack|user_rsp_tmp|boot_stack_top|boot_stack_bottom)\b", "code", None),
    ("cpu_setup", "B", "per-CPU register state set once on the boot processor (every AP must repeat it): CR0/CR4/CR8, EFER, PAT, STAR/LSTAR/SFMASK, lgdt/lidt/ltr, FPU init, MTRRs",
     r"\bwrite_cr[048]\s*\(|wrmsr\s*\(\s*(?:MSR_(?:EFER|PAT|STAR|LSTAR|SFMASK|CSTAR)|MSR_MTRR\w*|msr\b)|\blgdt\b|\blidt\b|\bltr\b|\bfninit\b|\bldmxcsr\b",
     "code", lambda rel: rel != "kernel/include/cpu.h"),
    ("msr_this_cpu", "B", "MSR reads that only see the CPU they run on (thermal status, MTRRs, the APIC base)",
     r"\b(?:rdmsr|msr_read_safe|read_msr)\s*\(", "c", lambda rel: rel not in ("kernel/include/cpu.h", "kernel/arch/x86_64/msrsafe.c")),
    ("fpu_switch", "B", "FXSAVE/FXRSTOR of the FPU/SSE state at the task switch",
     r"\bfx(?:save|rstor)\b|\bfpu_(?:save|restore)\s*\(", "code", None),
    # C
    ("pte_change", "C", "calls that change a live page-table entry outside vmm.c (vmm_map over an existing entry, vmm_unmap): each needs a shootdown on SMP",
     r"\bvmm_(?:map|unmap)\s*\(", "c", NOT_VMM),
    ("tlb_local", "C", "local TLB flushes: invlpg, CR3 reloads, vmm_switch (they reach one CPU's TLB)",
     r"\binvlpg\s*\(|\bwrite_cr3\s*\(|\bvmm_switch\s*\(|\bflush_one\s*\(", "c", lambda rel: rel != "kernel/include/cpu.h"),
    ("shootdown", "C", "TLB shootdowns (phase C): the calls that reach every other processor with the address space loaded, after a live entry changed",
     r"\btlb_shootdown(?:_kernel)?\s*\(", "c", lambda rel: rel not in ("kernel/arch/x86_64/ipi.c", "kernel/include/smp.h")),
    ("refcount", "C", "reference counts changed with plain ++/--/+=/-= (atomic only because nothing else runs)",
     r"\b(?:refcount|refcnt|refs|ref|nref|users|opens|nlink_open)\s*(?:\+\+|--|\+=|-=)|(?:\+\+|--)\s*[\w>.-]*\b(?:refcount|refcnt|refs|ref|nref|users|opens)\b",
     "c", None),
    # D
    ("mutex", "D", "mutex_lock/trylock calls (sleeping locks: right in meaning on SMP once the Mutex itself is SMP-safe)",
     r"\bmutex_(?:lock|trylock)\s*\(", "c", NOT_SCHED),
    ("semaphore", "D", "sem_wait/sem_wait_timeout/sem_post calls",
     r"\bsem_(?:wait|wait_timeout|post)\s*\(", "c", NOT_SCHED),
    ("waitqueue", "D", "wait-queue calls (wq_block, wq_block_timeout, wq_wake_one, wq_wake_all): the block side relies on interrupts being off",
     r"\bwq_(?:block|block_timeout|wake_one|wake_all)\s*\(", "c", NOT_SCHED),
    ("state_write", "D", "task state written outside the scheduler (->state = TASK_...) and schedule() called directly",
     r"(?:->|\.)state\s*=\s*TASK_\w+|\bschedule\s*\(\s*\)", "c", NOT_SCHED),
    ("task_list", "D", "walks of the one task list or the process table (task_for_each, process_for_each, task_by_tid)",
     r"\b(?:task_for_each|process_for_each|task_by_tid|process_by_pid|process_find)\s*\(", "c", None),
    # E
    ("sleep_poll", "E", "task_sleep_ms() calls: the polling loops and timed waits that interrupts (I/O APIC, MSI) would replace or shorten",
     r"\btask_sleep_ms\s*\(", "c", lambda rel: rel not in ("kernel/sched/task.c", "kernel/include/task.h")),
    ("busy_wait", "E", "busy waits: udelay(), BLK_POLL(), pause() loops",
     r"\budelay\s*\(|\bBLK_POLL\s*\(|\bpause\s*\(\s*\)", "c", lambda rel: rel not in ("kernel/include/cpu.h", "kernel/include/irq.h")),
    ("kthreads", "E", "kernel threads started (most poll a device or run a timer loop); since phase C each runs on CPU 0 only (task.c's cpu_mask) until phase D reviews it",
     r"\btask_create(?:_detached)?\s*\(", "c", lambda rel: rel not in ("kernel/sched/task.c", "kernel/include/task.h")),
    # F
    ("cpu_count", "F", "what programs and logs are told about processors: one processor, CPU 0, the MADT count",
     r"\bacpi_cpu_count\s*\(|\blnx_getcpu\b|\blnx_sched_getaffinity\b|devices/system/cpu|processor\\t: 0|siblings|cpu cores|cpu0 ",
     "raw", None),
    # G
    ("globals", "G", "file-scope mutable variables (not const): the state some lock has to own on SMP",
     None, "c", None),
    ("fn_statics", "G", "function-local static variables that are not const (hidden shared state)",
     None, "c", None),
    ("volatile", "G", "volatile objects (flags shared between a handler and a task)",
     r"\bvolatile\b", "c", None),
    # H
    ("atomics", "H", "atomic operations already in the kernel (__atomic_*, __sync_*, lock prefix, xchg)",
     r"\b__atomic_\w+|\b__sync_\w+|\block\s+(?:cmpxchg|xadd|inc|dec|add|sub|or|and|bts|btr)|\bxchg\b", "code", None),
    # I
    ("stated", "I", "comments and messages that state the one-CPU assumption in words",
     r"one CPU|single[- ]CPU|single CPU|one processor|uniprocessor|single-processor|only the boot processor|nothing else runs|"
     r"lock of a (?:one|single)-CPU|second CPU|other processors are parked|(?:one|single) CPU runs|kernel runs one", "raw", None),
]
CAT = {c[0]: c for c in CATEGORIES}


def scope_ok(src, where):
    if where == "c":
        return not src.asm
    if where == "asm":
        return src.asm
    return True


def find_pattern(sources, name):
    _, _, _, rx, where, pred = CAT[name]
    pat = re.compile(rx, re.I if where == "raw" and name == "stated" else 0)
    hits = []
    for s in sources:
        if not scope_ok(s, where) or (pred and not pred(s.rel)):
            continue
        lines = s.raw_lines if where == "raw" else s.code_lines
        for i, line in enumerate(lines):
            if where != "raw" and s.asm and name not in ("cli_sti", "cpu_tables", "cpu_setup", "fpu_switch", "atomics"):
                continue
            if pat.search(line):
                hits.append((s.rel, i + 1, s.raw_lines[i].strip()))
    return hits


# File-scope variables: the statements at brace depth 0, cut at ';', with any initializer or struct body inside braces kept in the statement.
DECL_SKIP = re.compile(r"^\s*(?:typedef|extern|static_assert|_Static_assert|__asm__|asm|#|INITCALL\b|struct\s+\w+\s*;|union\s+\w+\s*;|enum\b[^=]*\{)")


def file_scope_statements(src):
    """(line, statement) for every statement at depth 0 that is not a function definition."""
    out = []
    buf, start, depth, i = [], None, 0, 0
    text = "\n".join(src.nopp_lines)
    line = 1
    in_func = False
    while i < len(text):
        c = text[i]
        if c == "\n":
            line += 1
            if depth == 0 and not in_func:
                buf.append(" ")
            i += 1
            continue
        if c == "{":
            if depth == 0:
                head = "".join(buf).strip()
                is_func = bool(re.search(r"\)\s*(?:__attribute__\s*\(\(.*\)\)\s*)*$", head)) and "=" not in head
                if is_func:
                    in_func = True
                    buf, start = [], None
            depth += 1
            if not in_func:
                buf.append(c)
            i += 1
            continue
        if c == "}":
            depth -= 1
            if in_func and depth == 0:
                in_func = False
                i += 1
                continue
            if not in_func:
                buf.append(c)
            i += 1
            continue
        if in_func:
            i += 1
            continue
        if start is None and not c.isspace():
            start = line
        buf.append(c)
        if c == ";" and depth == 0:
            stmt = "".join(buf).strip()
            out.append((start, stmt))
            buf, start = [], None
        i += 1
    return out


ATTRS = re.compile(r"__attribute__\s*\(\((?:[^()]|\([^()]*\))*\)\)|\bALIGNED\s*\([^)]*\)|\b(?:PACKED|UNUSED|NORETURN)\b")


def is_mutable_variable(stmt):
    s = ATTRS.sub(" ", " ".join(stmt.split()))
    if DECL_SKIP.search(s):
        return False
    if re.match(r"^(?:static\s+)?(?:inline\s+)?(?:struct|union|enum)\s+\w+\s*\{", s) and not re.search(r"\}\s*\w", s):
        return False                                # a type definition without a variable
    eq = s.find("=")
    head = s if eq < 0 else s[:eq]
    first_paren = head.find("(")
    fnptr = first_paren >= 0 and re.match(r"\(\s*\*\s*\w+\s*(?:\[[^\]]*\]\s*)*\)\s*\(", head[first_paren:])
    if first_paren >= 0 and not fnptr:
        return False                                # a prototype "type name(args);" (its first parenthesis follows the name)
    if re.search(r"\bconst\b", head):
        if "*" not in head or re.search(r"\*\s*const\b", head):
            return False                            # a constant (a const object or a const pointer)
    if fnptr:
        return True
    if not re.search(r"[A-Za-z_]\w*\s*(?:\[[^\]]*\]\s*)*(?:=|;|$)", head + ";"):
        return False
    return True


def find_globals(sources):
    hits = []
    for s in sources:
        if s.asm:
            continue
        for line, stmt in file_scope_statements(s):
            if is_mutable_variable(stmt):
                hits.append((s.rel, line, s.raw_lines[line - 1].strip()))
    return hits


FN_STATIC = re.compile(r"^\s*static\s+(?!inline\b)(?!const\b)(?!.*\bconst\s+\w+\s*\[)[^;(]*?(?:\(\s*\*\s*\w+\s*\)\s*\([^)]*\))?[^;(]*(?:=|;)")


def find_fn_statics(sources):
    hits = []
    for s in sources:
        if s.asm:
            continue
        for i, line in enumerate(s.nopp_lines):
            if s.depth[i] >= 1 and FN_STATIC.match(line) and not re.search(r"\bconst\b", line.split("=")[0]):
                hits.append((s.rel, i + 1, s.raw_lines[i].strip()))
    return hits


def find(sources, name):
    if name == "globals":
        return find_globals(sources)
    if name == "fn_statics":
        return find_fn_statics(sources)
    return find_pattern(sources, name)


# ---------------------------------------------------------------- the interrupts-off sections

SLEEP_PRIMITIVES = {"wq_block", "wq_block_timeout", "schedule", "sem_wait", "sem_wait_timeout", "mutex_lock", "task_sleep_ms", "task_yield", "net_wait",
                    "wait_event", "futex_wait_key"}
HARDWARE = re.compile(r"\b(?:udelay|inb|inw|inl|outb|outw|outl|io_wait|pause|REG32|WREG32|REG64|WREG64|rd32|wr32|mmio_\w+|serial_write|serial_putc|fbcon_write|"
                      r"pci_read\w*|pci_write\w*|lapic_wr|lapic_rd|BLK_POLL|wbinvd)\s*\(")
SAVE = re.compile(r"\b(\w+)\s*=\s*irq_save\s*\(\s*\)")
CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
DEFINED_IN = {}                                     # (file or "", name) -> the file that defines it (filled by functions())
NOT_CALLS = {"if", "for", "while", "switch", "return", "sizeof", "defined", "__typeof__", "typeof", "__builtin_expect", "__asm__", "asm"}


def functions(sources):
    """{(file or "", name): set of called names} for every C function definition. A static function of a .c file is keyed by its file, everything else
    (extern functions, static inline functions of headers) by its name alone."""
    defs = {}
    for s in sources:
        if s.asm:
            continue
        lines = s.nopp_lines
        i = 0
        while i < len(lines):
            if s.depth[i] == 0 and "{" in lines[i]:
                head = " ".join(x.strip() for x in lines[max(0, i - 3):i]) + " " + lines[i].split("{")[0]
                head = re.split(r"[;{}]", head)[-1]
                m = re.search(r"\b([A-Za-z_]\w*)\s*\([^;{}]*\)\s*(?:__attribute__\s*\(\(.*\)\)\s*)*$", head)
                j = i
                depth = 0
                body = []
                while j < len(lines):
                    body.append(lines[j])
                    depth += lines[j].count("{") - lines[j].count("}")
                    if depth <= 0 and "}" in lines[j]:
                        break
                    j += 1
                if m and "=" not in head.split("(")[0] and m.group(1) not in NOT_CALLS:
                    name = m.group(1)
                    static = bool(re.search(r"\bstatic\b", head[:m.start()])) and s.path.suffix == ".c"
                    key = (s.rel if static else "", name)
                    text = "\n".join(body)
                    defs.setdefault(key, set()).update(c for c in CALL.findall(text) if c not in NOT_CALLS and c != name)
                    DEFINED_IN.setdefault(key, s.rel)
                i = j + 1
                continue
            i += 1
    return defs


def resolve(defs, file, name):
    """The definition a call of `name` from `file` reaches: the file's own static function first, then the global one."""
    if (file, name) in defs:
        return (file, name)
    return ("", name)


def may_sleep(sources):
    """{(file, name)} of the functions that can sleep: the primitives, and everything that calls one of them, to a fixed point."""
    defs = functions(sources)
    sleepy = {("", n) for n in SLEEP_PRIMITIVES}
    changed = True
    while changed:
        changed = False
        for key, cs in defs.items():
            if key in sleepy:
                continue
            if any(resolve(defs, DEFINED_IN.get(key, key[0]), c) in sleepy for c in cs):
                sleepy.add(key)
                changed = True
    return sleepy, defs


IRQ_ROOTS = ("timer_irq", "lapic_timer_irq", "i8042_irq", "serial_irq")


def irq_context(sources):
    """The functions an interrupt handler can reach today (the four handlers of IRQ_ROOTS; the exceptions and the system call are not counted): the data
    they touch is shared with interrupt context and needs a lock that also keeps interrupts off on SMP. Returns {(file, name)}."""
    defs = functions(sources)
    roots = [k for k in defs if k[1] in IRQ_ROOTS]
    seen, todo = set(), list(roots)
    while todo:
        k = todo.pop()
        if k in seen:
            continue
        seen.add(k)
        for c in defs.get(k, ()):
            r = resolve(defs, DEFINED_IN.get(k, k[0]), c)
            if r in defs and r not in seen:
                todo.append(r)
    return seen, defs


def irq_sections(sources):
    """Every interrupts-off section: from `v = irq_save()` to the last irq_restore(v) before the block closes or v is saved again. A section 'sleeps' when it calls a
    sleeping primitive or a function that can reach one (may_sleep)."""
    sleepy, defs = may_sleep(sources)
    out = []
    for s in sources:
        if s.asm:
            continue
        lines = s.code_lines
        for i, line in enumerate(lines):
            for m in SAVE.finditer(line):
                var = m.group(1)
                restore = re.compile(r"\birq_restore\s*\(\s*" + re.escape(var) + r"\s*\)")
                resave = re.compile(r"\b" + re.escape(var) + r"\s*=\s*irq_save\s*\(")
                d = s.depth[i] + lines[i][:m.start()].count("{") - lines[i][:m.start()].count("}")
                end = None
                depth = d
                j = i
                col = m.end()
                while j < len(lines):
                    seg = lines[j][col:] if j == i else lines[j]
                    if j > i and resave.search(seg):
                        break
                    if restore.search(seg):
                        end = j
                    depth += seg.count("{") - seg.count("}")
                    if depth < d:
                        break
                    j += 1
                    col = 0
                if end is None:
                    end = i
                body = list(lines[i:end + 1])
                body[0] = body[0][m.end():]
                sl = sorted({c for b in body for c in CALL.findall(b) if c not in NOT_CALLS and resolve(defs, s.rel, c) in sleepy})
                hw = sorted({x.group(0).rstrip("( ") for b in body for x in HARDWARE.finditer(b)})
                out.append({"file": s.rel, "line": i + 1, "end": end + 1, "length": end - i + 1, "sleeps": sl, "hardware": hw,
                            "text": s.raw_lines[i].strip()})
    return out


# ---------------------------------------------------------------- reports

def area(rel):
    parts = rel.split("/")
    if len(parts) >= 3 and parts[1] in ("drivers",) and len(parts) >= 4:
        return "/".join(parts[:3])
    return "/".join(parts[:2]) if len(parts) > 2 else parts[0]


def summary(sources):
    rows = []
    for name, group, what, *_ in CATEGORIES:
        hits = find(sources, name)
        per_file = collections.Counter(h[0] for h in hits)
        top = ", ".join(f"{Path(f).name} {n}" for f, n in per_file.most_common(4))
        rows.append((group, name, len(hits), len(per_file), top, what))
    return rows


def print_summary(sources):
    total_lines = sum(len(s.raw_lines) for s in sources)
    print(f"# SMP census of kernel/ ({len(sources)} files, {total_lines} lines)\n")
    rows = summary(sources)
    for gid, gname in GROUPS:
        print(f"## {gid}. {gname}\n")
        print("| category | places | files | most in | what it counts |")
        print("|---|---:|---:|---|---|")
        for group, name, n, nf, top, what in rows:
            if group == gid:
                print(f"| `{name}` | {n} | {nf} | {top} | {what} |")
        print()
    secs = irq_sections(sources)
    sleeping = [x for x in secs if x["sleeps"]]
    hardware = [x for x in secs if x["hardware"]]
    long_ = [x for x in secs if x["length"] > 15]
    print("## The interrupts-off sections\n")
    print(f"{len(secs)} sections opened by `v = irq_save()`; {len(sleeping)} sleep inside (the check-then-block pattern), "
          f"{len(hardware)} touch hardware or busy-wait inside, {len(long_)} span more than 15 lines.\n")
    by_area = collections.Counter(area(x["file"]) for x in secs)
    print("| area | sections |")
    print("|---|---:|")
    for a, n in by_area.most_common():
        print(f"| {a} | {n} |")
    print()


def main():
    ap = argparse.ArgumentParser(description="Counts the single-CPU assumptions of the kernel (docs/SMP.md).")
    ap.add_argument("--list", metavar="CAT", help="every place of one category")
    ap.add_argument("--files", metavar="CAT", help="the places of one category counted per file")
    ap.add_argument("--sections", action="store_true", help="the interrupts-off sections that sleep or touch hardware")
    ap.add_argument("--all-sections", action="store_true", help="every interrupts-off section")
    ap.add_argument("--irq-context", action="store_true", help="the functions the four interrupt handlers can reach, by file")
    ap.add_argument("--json", action="store_true", help="everything, machine-readable")
    ap.add_argument("--categories", action="store_true", help="the categories and what each counts")
    args = ap.parse_args()
    sources = load_sources()

    if args.categories:
        for name, group, what, *_ in CATEGORIES:
            print(f"{group} {name:14} {what}")
        return 0
    for opt in (args.list, args.files):
        if opt and opt not in CAT:
            print(f"unknown category {opt!r}; --categories lists them", file=sys.stderr)
            return 2
    if args.list:
        for f, line, text in find(sources, args.list):
            print(f"{f}:{line}: {text[:160]}")
        return 0
    if args.files:
        for f, n in collections.Counter(h[0] for h in find(sources, args.files)).most_common():
            print(f"{n:5}  {f}")
        return 0
    if args.irq_context:
        seen, defs = irq_context(sources)
        files = collections.defaultdict(list)
        for key in seen:
            files[DEFINED_IN.get(key, "?")].append(key[1])
        print(f"{len(seen)} functions in {len(files)} files are reachable from {', '.join(IRQ_ROOTS)}:")
        for f in sorted(files):
            print(f"  {f}: {', '.join(sorted(files[f]))}")
        return 0
    if args.sections or args.all_sections:
        for x in irq_sections(sources):
            if args.all_sections or x["sleeps"] or x["hardware"]:
                why = "; ".join(filter(None, ["sleeps: " + ", ".join(x["sleeps"]) if x["sleeps"] else "",
                                              "hardware/busy: " + ", ".join(x["hardware"]) if x["hardware"] else ""]))
                print(f"{x['file']}:{x['line']}-{x['end']} ({x['length']} lines){': ' + why if why else ''}")
        return 0
    if args.json:
        data = {"files": len(sources), "lines": sum(len(s.raw_lines) for s in sources), "categories": {}}
        for name, group, what, *_ in CATEGORIES:
            hits = find(sources, name)
            data["categories"][name] = {"group": group, "what": what, "count": len(hits),
                                        "places": [{"file": f, "line": l, "text": t} for f, l, t in hits]}
        data["sections"] = irq_sections(sources)
        json.dump(data, sys.stdout, indent=1)
        print()
        return 0
    print_summary(sources)
    return 0


if __name__ == "__main__":
    sys.exit(main())
