"""Windows console programs under winrun (docs/WINDOWS.md): PE32+ images built on the development PC with clang and lld-link (tools/make-winprogs.py) are
downloaded into the guest and run with `winrun PROGRAM.EXE`. One boot runs them all (the QEMU slots are shared).

    python tools/qemu-slot.py -- python tests/run_all.py windows
"""
import functools
import http.server
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_shell
from harness import test, Qemu, BUILD, scaled

ROOT = Path(__file__).resolve().parent.parent
PROGS = BUILD / "winprogs"
NAMES = ["hello", "exitcode", "args", "heap", "unused_import", "called_import", "reloc", "reloc_low", "otherdll", "files", "damaged",
         "fizzbuzz", "sort", "strings", "deep", "checksum", "teb", "fsops", "threads", "sysfiles"]


def build_programs():
    r = subprocess.run([sys.executable, str(ROOT / "tools" / "make-winprogs.py")], capture_output=True, text=True)
    assert r.returncode == 0, f"building the Windows test programs failed:\n{r.stdout}\n{r.stderr}"
    # a damaged copy: hello.exe cut off in the middle of its code section (the loader must refuse it, not crash)
    data = (PROGS / "hello.exe").read_bytes()
    (PROGS / "damaged.exe").write_bytes(data[:len(data) - 300])


class _Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


class Serve:
    def __enter__(self):
        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(_Quiet, directory=str(PROGS)))
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        return self

    def __exit__(self, *exc):
        self.srv.shutdown()
        self.srv.server_close()


def run(vm, cmd, timeout=90):
    out, rc = test_shell.run(vm, cmd, timeout=timeout)
    return out.replace("\r", ""), rc


def fetch_all(vm, port):
    """Downloads every program into /tmp/win (the network comes up a little after the prompt, so the first one retries)."""
    run(vm, "mkdir -p /tmp/win")
    deadline = time.time() + scaled(180)
    for n in NAMES:
        while True:
            out, rc = run(vm, f"fetch -q -O /tmp/win/{n}.exe http://10.0.2.2:{port}/{n}.exe", timeout=120)
            if rc == 0:
                break
            assert time.time() < deadline, f"could not download {n}.exe: {out!r}"
            time.sleep(3)


@test
def windows_console_programs_run():
    """winrun: hello prints its line (status 0), ExitProcess(42) is 42, the command line is built the Windows way, the heap and VirtualAlloc work, an
    import that is never called is harmless and one that is called stops with its name and 127, a moved image is relocated, a DLL that is not built in and
    a damaged file are refused with 126"""
    build_programs()
    with Serve() as srv, Qemu(cmdline="text", name="t-windows", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch_all(vm, srv.port)
        out, rc = run(vm, "winrun /tmp/win/hello.exe")
        assert out.strip() == "Hello from a Windows program on TouhouOS!" and rc == 0, f"{rc} {out!r}"
        out, rc = run(vm, "winrun /tmp/win/exitcode.exe")
        assert rc == 42 and out.strip() == "", f"{rc} {out!r}"
        out, rc = run(vm, 'WINTEST=marisa winrun /tmp/win/args.exe one "two words" \'say "hi"\'')
        want = ('cmdline: [/tmp/win/args.exe one "two words" "say \\"hi\\""]\nwide: same\nmodule: ok\nWINTEST=marisa\nunset: 0 error 203\n')
        assert out == want and rc == 3, f"{rc}\n{out}"
        out, rc = run(vm, "winrun /tmp/win/heap.exe", timeout=180)
        assert out.startswith("heap ok: 4096 operations") and rc == 0, f"{rc} {out!r}"
        out, rc = run(vm, "winrun /tmp/win/unused_import.exe")
        assert out.strip() == "unused import: fine" and rc == 0, f"{rc} {out!r}"
        out, rc = run(vm, "winrun /tmp/win/called_import.exe")
        assert out.splitlines() == ["before the call", "winrun: unimplemented KERNEL32.dll!WinrunNeverHasThis"] and rc == 127, f"{rc} {out!r}"
        out, rc = run(vm, "winrun -v /tmp/win/reloc.exe")
        assert "image at 0x140000000 (ImageBase 0x140000000" in out and "reloc table ok" in out and "consistent" in out and rc == 0, f"{rc}\n{out}"
        out, rc = run(vm, "winrun -v /tmp/win/reloc_low.exe")
        assert "ImageBase 0x400000 not used" in out and "relocations applied" in out and "reloc table ok" in out and "consistent\n" in out and rc == 0, f"{rc}\n{out}"
        assert "image at 0x400000 " not in out, out
        out, rc = run(vm, "winrun /tmp/win/otherdll.exe")
        assert rc == 126 and "USER32.dll, which is not built in" in out and "must not" not in out, f"{rc} {out!r}"
        out, rc = run(vm, "winrun /tmp/win/damaged.exe")
        assert rc == 126 and "winrun: /tmp/win/damaged.exe:" in out, f"{rc} {out!r}"
        out, rc = run(vm, "winrun /tmp/win/files.exe /tmp/win/out.txt")
        want = ("create 1 error 0\nwrite 1 error 0\ntype 1 error 0\ncreate_new on an existing file 0 error 80\nopen_always 1 error 183\nsize 29 error 0\n"
                "read back 1 error 0\nread at the end 1 error 0\nclose 1 error 0\nclose again 0 error 6\nmissing 0 error 2\n")
        assert out == want and rc == 0, f"{rc}\n{out}"
        out, rc = run(vm, "cat /tmp/win/out.txt")
        assert out.strip() == "written by a Windows program", out
        out, rc = run(vm, "winrun")
        assert rc == 2 and "usage" in out, f"{rc} {out!r}"
        out, rc = run(vm, "echo alive")
        assert out.strip() == "alive", out


@test
def windows_gs_base_per_thread():
    """SYS_gsbase (gap_set_gsbase): two threads keep their own gs: bases across context switches, a signal handler and a new thread see the base, fork
    inherits it, execve clears it (user/test/gstest.c)"""
    with Qemu(cmdline="text", name="t-windows-gs") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        out, rc = run(vm, "/usr/lib/kernel-tests/gstest", timeout=180)
        assert rc == 0 and out.rstrip().endswith("gstest: ok") and "FAILED" not in out, f"{rc}\n{out}"
        assert "execve clears the base: ok" in out, out


def fnv1a64(data):
    h = 0xcbf29ce484222325
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


@test
def windows_c_runtime_programs():
    """W2: programs with main(argc, argv) on the mini C runtime (tests/win/crt) run under winrun with a TEB and a PEB behind gs: FizzBuzz and printf's
    formats, qsort over 20000 numbers, string functions and the argv quoting rules and atexit, a 5000-deep recursion and a 64 KiB frame through __chkstk,
    a file checksum, and the TEB/PEB fields a C runtime reads (the same programs were checked on a real Windows 11 first)"""
    build_programs()
    with Serve() as srv, Qemu(cmdline="text", name="t-windows-crt", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch_all(vm, srv.port)
        out, rc = run(vm, "winrun /tmp/win/fizzbuzz.exe")
        fizz = ["FizzBuzz" if i % 15 == 0 else "Fizz" if i % 3 == 0 else "Buzz" if i % 5 == 0 else str(i) for i in range(1, 16)]
        want = "\n".join(fizz) + ("\n[   42][42   ][00042][ff][FF][10][k][str][abc][   right][left    |]\n"
                                  "[-7][-123456789012345][99][4000000000][-5][+3][%][0xbeef][  z]\n[     007][+9    ][][0x1234]\n")
        assert out == want and rc == 0, f"{rc}\n{out}"
        out, rc = run(vm, "winrun /tmp/win/sort.exe zeta alpha mid")
        assert out == "sorted 20000 numbers: min 172 max 16776842 checksum 86319cc60f012e96\nalpha mid zeta\n" and rc == 0, f"{rc}\n{out}"
        out, rc = run(vm, "winrun /tmp/win/strings.exe one 'two words' 'say \"hi\"' 'back\\slash'")
        want = ("Reimu and Marisa (16)\nstrchr: Marisa, missing: NULL\nstrcmp: 1 1 0, strncmp: 0\nmemmove up: 0101234589\nmemmove down: 1234534589\n"
                "memcmp: 1\nsnprintf: [truncat] wanted 15\nargv[0] = [/tmp/win/strings.exe]\nargv[1] = [one]\nargv[2] = [two words]\nargv[3] = [say \"hi\"]\n"
                "argv[4] = [back\\slash]\natexit: second registered, first run\natexit: first registered, last run\n")
        assert out == want and rc == 7, f"{rc}\n{out}"
        out, rc = run(vm, "winrun /tmp/win/deep.exe")
        assert out == "recursion: 5000\n64 KiB frame: 384\n" and rc == 0, f"{rc}\n{out}"
        out, rc = run(vm, "winrun /tmp/win/checksum.exe /tmp/win/hello.exe")
        want = f"/tmp/win/hello.exe: {len((PROGS / 'hello.exe').read_bytes())} bytes, fnv1a64 {fnv1a64((PROGS / 'hello.exe').read_bytes()):016x}\n"
        assert out == want and rc == 0, f"{rc}\n{out}"
        out, rc = run(vm, "winrun /tmp/win/teb.exe")
        assert rc == 0 and "FAILED" not in out and out.count(": ok\n") == 15 and out.endswith("module: /tmp/win/teb.exe\n"), f"{rc}\n{out}"
        # W2 kernel32 by name: directories, attributes, file positions, the UTF-8 conversions; the expected text is what fsops.exe prints on Windows 11
        out, rc = run(vm, "cd /tmp/win && winrun fsops.exe fsdir")
        assert out == FSOPS and rc == 0, f"{rc}\n{out}"
        # W3: threads, each with its own TEB, and the synchronization objects; the expected text is what threads.exe prints on Windows 11
        out, rc = run(vm, "winrun /tmp/win/threads.exe", timeout=300)
        assert out == THREADS and rc == 0, f"{rc}\n{out}"
        out, rc = run(vm, "winrun /tmp/win/threads.exe exit", timeout=120)
        assert out == "" and rc == 7, f"ExitProcess from a thread while another sleeps: {rc}\n{out}"
        # W3: wide-name calls, FindFirstFile over a directory the program makes, a private heap, start-up and system queries (expected: Windows 11)
        out, rc = run(vm, "cd /tmp/win && winrun sysfiles.exe sysdir")
        assert out == SYSFILES and rc == 0, f"{rc}\n{out}"


def fetch(vm, port, names):
    """Downloads the given programs (and files) into /tmp/win, retrying while the network comes up."""
    run(vm, "mkdir -p /tmp/win")
    deadline = time.time() + scaled(180)
    for n in names:
        while True:
            out, rc = run(vm, f"fetch -q -O /tmp/win/{n} http://10.0.2.2:{port}/{n}", timeout=120)
            if rc == 0:
                break
            assert time.time() < deadline, f"could not download {n}: {out!r}"
            time.sleep(3)


def without_kernel_log(out):
    """The program's own lines, and the number of kernel log lines ("[Eiki]" names every fault of a user program) that shared the console with them."""
    lines = out.splitlines(keepends=True)
    mine = [l for l in lines if not l.startswith("[Eiki]")]
    return "".join(mine), len(lines) - len(mine)


class W4Guest:
    """One boot with the W4 files downloaded into /tmp/win."""
    def __init__(self, name, files):
        self.name, self.files = name, files

    def __enter__(self):
        build_programs()
        self.srv = Serve().__enter__()
        try:
            self.qemu = Qemu(cmdline="text", name=self.name, net="virtio-net-pci")
            vm = self.qemu.__enter__()
        except BaseException:
            self.srv.__exit__(None, None, None)
            raise
        try:
            vm.expect(test_shell.PROMPT, timeout=300)
            fetch(vm, self.srv.port, self.files)
        except BaseException as e:
            self.__exit__(type(e), e, e.__traceback__)       # no guest and no server left behind when the boot or a download fails
            raise
        return vm

    def __exit__(self, *exc):
        self.qemu.__exit__(*exc)
        self.srv.__exit__(*exc)


@test
def windows_tls_static():
    """W4: static TLS: a copy of the template per thread, gs:[0x58][_tls_index], the TLS callbacks with their four reasons (DLL_PROCESS_ATTACH before
    main, DLL_THREAD_ATTACH and DETACH in each thread, DLL_PROCESS_DETACH at ExitProcess); the expected text is what tls.exe prints on Windows 11"""
    with W4Guest("t-windows-tls", ["tls.exe"]) as vm:
        out, rc = run(vm, "winrun /tmp/win/tls.exe", timeout=120)
        assert out == TLS and rc == 0, f"{rc}\n{out}"


@test
def windows_seh_dispatch():
    """W4: structured exception handling: hardware exceptions (access violation, division by zero, ud2, int3) and RaiseException dispatched through
    .pdata/.xdata to __C_specific_handler (filters, __finally on the way, RtlUnwindEx), vectored handlers, a repaired context continued, xmm6 unwound, a
    stack walk; unhandled ones end with the exception code; the expected text is what seh.exe prints on Windows 11"""
    with W4Guest("t-windows-seh", ["seh.exe"]) as vm:
        # the same lines as on Windows 11 (the kernel logs each of the 15 hardware faults on the console as well)
        out, rc = run(vm, "winrun /tmp/win/seh.exe", timeout=120)
        out, faults = without_kernel_log(out)
        assert out == SEH and rc == 0, f"{rc}\n{out}"
        assert faults == 15, f"{faults} faults logged"
        # unhandled: Windows 11 ends the process with the exception code (0xC0000005, 0xC0000005, 0xE0000042, 0); a native parent sees its low 8 bits,
        # and winrun says on standard error what happened
        for arg, text, code in (("unhandled", "before\nunhandled filter: code c0000005\n", 0xC0000005), ("crash", "before\n", 0xC0000005),
                                ("raise", "before\n", 0xE0000042), ("continue", "unhandled filter: repairing rcx\nloaded 77\n", 0)):
            out, rc = run(vm, f"winrun /tmp/win/seh.exe {arg}", timeout=120)
            out, _ = without_kernel_log(out)
            assert rc == code & 0xFF and out.startswith(text), f"{arg}: {rc}\n{out}"
            if code:
                assert out[len(text):].startswith(f"winrun: unhandled exception 0x{code:08x} ("), f"{arg}: {out}"
            else:
                assert out == text, f"{arg}: {out}"


@test
def windows_dll_loading():
    """W4: the program's own DLLs: load-time imports (functions, data, an ordinal), LoadLibrary/FreeLibrary counted, GetProcAddress by name and ordinal,
    DllMain's four reasons in Windows' order, a refusing DllMain, TLS in DLLs, a DLL moved and relocated; the expected text is what dlltest.exe prints on
    Windows 11"""
    with W4Guest("t-windows-dll", ["dlltest.exe", "helper.dll", "dynamic.dll", "fail.dll"]) as vm:
        out, rc = run(vm, "cd /tmp/win && winrun dlltest.exe", timeout=120)
        assert out == DLLTEST and rc == 0, f"{rc}\n{out}"
        # with -v: the program and helper.dll sit at their bases; dynamic.dll (twice) and fail.dll, linked at helper.dll's base, are moved and relocated
        out, rc = run(vm, "cd / && winrun -v /tmp/win/dlltest.exe 2>&1 | grep -c 'not used (taken by another image)'", timeout=120)
        assert out.strip() == "3", f"dynamic.dll (loaded twice) and fail.dll relocated: {out!r}"


TLS = """callback: process attach, module is the image 1, counter 7, name template
main: counter 7, name template, zero fill 1, index 0
main: the block is gs:[0x58][index]: 1
callback: thread attach, counter 7, name template
callback: thread detach, counter 8, name changed
thread 0: returned 8, main still has 100 main
callback: thread attach, counter 7, name template
callback: thread detach, counter 8, name changed
thread 1: returned 8, main still has 100 main
worker 0: 9001
worker 1: 9011
worker 2: 9021
callbacks for the workers: 5 attach, 5 detach
main: counter 100, name main
callback: process detach, counter 100
"""

DLLTEST = """helper: process attach (load time), tls 5
program tls callback: process attach
main: helper_add(1, 2) = 43, data 40, name helper, tls 5
GetModuleHandle: helper 1, HELPER without extension 1, wide 1, program 1
not loaded yet: 0 error 126
GetProcAddress: by name 1, by ordinal 7 -> 4242
missing name: 0 error 127
missing ordinal: 0 error 182
kernel32: handle 1, GetCurrentThreadId through it 1
dynamic: process attach (LoadLibrary), tls 77
LoadLibrary: 1, a different base 1
dynamic: sum 60, relocated pointers work, through the exported pointer 60, ordinal 3 -> 333
dynamic tls 77
again: same handle 1, GetModuleHandle 1
file name: dynamic.dll (length matches 1)
helper: thread attach 5
dynamic: thread attach 77
program tls callback: thread attach
thread: helper tls 5, dynamic tls 77
dynamic: thread detach 77
helper: thread detach 5
program tls callback: thread detach
thread exit code 9; main: helper tls 6, dynamic tls 78
FreeLibrary: 1 (still loaded 1)
dynamic: process detach (FreeLibrary)
FreeLibrary: 1
after: loaded 0
missing.dll: 0 error 126
fail: process attach
fail: process detach
fail.dll: 0 error 1114, loaded 0
dynamic: process attach (LoadLibrary), tls 77
LoadLibraryW: 1, sum 60, tls 77
dynamic: process detach (FreeLibrary)
LoadLibraryExA: same 1; free 1 1
main ends
helper: process detach (process exit)
program tls callback: process detach
"""

SEH = """read of address 0:
  filter: code c0000005 flags 0 params 2 [0] [0]
  handler: code c0000005
write to a read-only page:
  filter: code c0000005 flags 0 params 2 [1] [image+4000]
  handler: still 3
  the address is the variable's
division by zero:
  filter: code c0000094 flags 0 params 0
  handler
illegal instruction:
  handler: code c000001d
  at the ud2
breakpoint:
  filter: code 80000003 flags 0 params 1 [0]
  at the int3 1, context rip at the int3 1
  continued: 9
search, then an outer handler:
  inner filter: continue search
  outer filter: execute
  outer handler
finally blocks on the way:
  filter level3 finally (abnormal) level2 finally (abnormal) handler
  no exception: 78, level3 finally (abnormal) level2 finally (normal) 
RaiseException:
  filter: code e0000001 flags 128 params 3 [1] [beef] [3]
  handler: code e0000001
  filter: code e0000002 flags 129 params 0
  handler: code e0000002
  continued after RaiseException: 1
a filter repairs the register:
  loaded 77
vectored handlers:
  vectored handler: code c0000005
  frame filter
  frame handler
  removed 1
  frame handler, vectored calls 1
  past the ud2: 7
  removed twice 0
in a thread:
  exit code 1234
xmm6 after the unwind: 3ff8000000000000
stack walk: 5 frames: walk3 walk2 walk1 main
RtlPcToFileHeader: the program's 1, a heap address 1
done
"""


@test
def windows_exec_runs_mz_files():
    """W3's first step: execve of a file that starts with MZ runs /bin/winrun with its path, like a #! script, so ./hello.exe works from the shell and its
    status and arguments arrive"""
    build_programs()
    with Serve() as srv, Qemu(cmdline="text", name="t-windows-exec", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        run(vm, "mkdir -p /tmp/win")
        deadline = time.time() + scaled(180)
        for n in ("hello", "exitcode", "strings"):
            while True:
                out, rc = run(vm, f"fetch -q -O /tmp/win/{n}.exe http://10.0.2.2:{srv.port}/{n}.exe", timeout=120)
                if rc == 0:
                    break
                assert time.time() < deadline, out
                time.sleep(3)
        run(vm, "chmod +x /tmp/win/hello.exe /tmp/win/exitcode.exe /tmp/win/strings.exe")
        out, rc = run(vm, "/tmp/win/hello.exe")
        assert out.strip() == "Hello from a Windows program on TouhouOS!" and rc == 0, f"{rc} {out!r}"
        out, rc = run(vm, "/tmp/win/exitcode.exe")
        assert rc == 42, f"{rc} {out!r}"
        out, rc = run(vm, "cd /tmp/win && ./strings.exe a 'b c'")
        assert "argv[0] = [./strings.exe]\nargv[1] = [a]\nargv[2] = [b c]\n" in out and rc == 7, f"{rc}\n{out}"


FSOPS = """mkdir: 1
mkdir again: 0 error 183
dir attributes: directory 1
seek 3 from the start: 3, read [34]
seek -2 from the end: 1 8, read [89]
seek -4 from here: 6, read [67]
seek before the start: ffffffff error 131
file attributes: directory 0
missing: ffffffff error 2
delete: 1
delete again: 0 error 2
rmdir: 1
cwd: needs 1 more than its length: 1
to UTF-16: 16 units (16), [6771 65b9 d83c df38]
too small: 0 error 122
back to UTF-8: 22 bytes, same 1
"""

THREADS = """critical section: wait 0, counter 400000
SRW lock: wait 0, counter 400000
ping-pong: 1000 and 1000 volleys, exit code 1000
semaphore: produced 125250 consumed 125250, release over the maximum 0 error 298
bad semaphore: 0 error 87
TLS: main 5, threads 101 102 103
wait any, none set: 258
wait any, second set: 1
wait all, one set: 258
wait all, both set: 0
after ResetEvent: 258
zero handles: ffffffff error 87
closed handle: ffffffff error 6
thread running: wait 258, code 259; then 0, code 3
ExitThread: 55
suspended: wait 258, resume 1, thread from a thread: 42, id differs 1
duplicate: 1, code through it 42, close 1
mutex: recursive wait 0, other thread 2881, release 1 1, third release 0 error 288
condition variable: ready 1, woken 1, try-enter while owning 1
condition variable timeout: 0 error 1460
init once: 1 1, ran 1 time(s)
SRW shared twice, then exclusive: ok
"""

SYSFILES = """mkdir: 1
*.txt: Beta.TXT:6 alpha.txt:3 (end: error 18)
*: 3 files (dot entries skipped: 1)
no match: 1 error 2
missing directory: 1 error 3
attributes: 20, of the directory 10
deleted 3, again 0 error 2
rmdir: 1
private heap: 1, destroy 1
full path: length matches 1, file part [some-file.txt]
temp path: ends with a separator 1
startup info: cb 104
environment: some entries 1, each with = 1, free 1
system: architecture 9, page 4096, granularity 65536, processors 1
memory: without dwLength 0 error 87, with 1, total > 0 1, available <= total 1
time: plausible 1 1
"""
