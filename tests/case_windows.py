"""Windows console programs under winrun (docs/WINDOWS.md): PE32+ images built on the development PC with clang and lld-link (tools/make-winprogs.py) are
downloaded into the guest and run with `winrun PROGRAM.EXE`. One boot runs them all (the QEMU slots are shared).

    python tools/qemu-slot.py -- python tests/run_all.py windows
"""
import functools
import hashlib
import http.server
import os
import shlex
import shutil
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
        assert rc == 126 and "GDI32.dll, which is not built in" in out and "must not" not in out, f"{rc} {out!r}"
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
        out, rc = run(vm, "/ScarletDevilMansion/lib/kernel-tests/gstest", timeout=180)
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
        # (GetModuleFileName gives the Windows path since phase 2 of docs/UNIFIED_ROOT.md: drive C: is /)
        assert rc == 0 and "FAILED" not in out and out.count(": ok\n") == 15 and out.endswith("module: C:\\tmp\\win\\teb.exe\n"), f"{rc}\n{out}"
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
        # the same lines as on Windows 11; windows-console: the kernel no longer logs the 15 hardware faults, the program handles them itself
        out, rc = run(vm, "winrun /tmp/win/seh.exe", timeout=120)
        out, faults = without_kernel_log(out)
        assert out == SEH and rc == 0, f"{rc}\n{out}"
        assert faults == 0, f"{faults} handled faults logged by the kernel"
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


@test
def windows_view_paths():
    """Phase 2 of docs/UNIFIED_ROOT.md, the part Windows 11 can be compared with: GetFullPathName's rules (relative, rooted and drive-relative paths, "." and
    "..", forward slashes, trailing dots and spaces, the bare reserved names as devices), NUL, CONOUT$ and the missing ports, the profile's environment, the
    known folders and CSIDLs, what C:\\ and C:\\Users list, the current directory; the expected text is what paths.exe prints on Windows 11 (run from a
    directory called pathsrun there and here, its output in a file: CONOUT$ writes to the terminal on both)"""
    with W4Guest("t-windows-view", ["paths.exe", "moves.exe"]) as vm:
        # C:\Program Files and C:\Program Files (x86) are /opt/program-files and /opt/program-files-x86 once they exist (the kernel's layout leaves /opt to a
        # distribution): root makes them here, through marisa, who may sudo
        out, rc = run(vm, "su marisa -c 'sudo mkdir -p /opt/program-files /opt/program-files-x86' && echo made")
        assert out.strip().endswith("made"), out
        out, rc = run(vm, "mkdir -p /tmp/pathsrun && cd /tmp/pathsrun && winrun /tmp/win/paths.exe > /tmp/paths.out; echo status $?", timeout=120)
        assert out.strip().endswith("status 0"), out
        out, rc = run(vm, "cat /tmp/paths.out; cd /")
        diff = [f"winrun:  {a}\nWindows: {b}" for a, b in zip(out.splitlines(), PATHS.splitlines()) if a != b]
        assert out == PATHS, "\n".join(diff) or f"{rc}\n{out}"
        # MoveFile and MoveFileEx, renames that change only the case, names in another case (moves.exe in an empty directory, as on Windows 11)
        out, rc = run(vm, "mkdir -p /tmp/movesrun && winrun /tmp/win/moves.exe 'C:\\tmp\\movesrun'", timeout=120)
        diff = [f"winrun:  {a}\nWindows: {b}" for a, b in zip(out.splitlines(), MOVES.splitlines()) if a != b]
        assert out == MOVES and rc == 0, "\n".join(diff) or f"{rc}\n{out}"


@test
def windows_view_one_tree():
    """Phase 2 of docs/UNIFIED_ROOT.md, the plan's "done when" and what only TouhouOS has: a Windows program writes C:\\Users\\NAME\\x.txt and the native cat
    reads ~/x.txt; CreateFile finds readme.TXT as README.TXT only where it is the one candidate (two are an error, never a guess; an exact name wins), and the
    other calls fold case the same way, while native programs keep exact names; names native programs made that Windows cannot write come in the private-use
    form and lead back to their files; dot names are hidden; C:\\Windows, C:\\ProgramData and native paths in Windows calls"""
    with W4Guest("t-windows-tree", ["view.exe"]) as vm:
        out, rc = run(vm, "winrun /tmp/win/view.exe write && cat ~/x.txt")
        assert out == ("USERPROFILE is under C:\\Users 1\nwrote [C:\\Users\\reimu\\x.txt]\n"
                       "written by a Windows program as C:\\Users\\NAME\\x.txt\n"), f"{rc}\n{out}"
        run(vm, "mkdir -p /tmp/names && cd /tmp/names && printf 'colon\\n' > 'a:b' && printf 'question\\n' > 'q?' && printf 'dot\\n' > 'trail.' && "
                "printf 'space\\n' > 'trail ' && printf 'hidden\\n' > .dot && printf 'plain\\n' > plain.txt && printf 'pipe\\n' > 'x|y'; cd /")
        out, rc = run(vm, "winrun /tmp/win/view.exe names 'C:\\tmp\\names'")
        assert out == ("[.dot] hidden 1, reads [hidden]\n[a\\xef\\x80\\xbab] hidden 0, reads [colon]\n[plain.txt] hidden 0, reads [plain]\n"
                       "[q\\xef\\x80\\xbf] hidden 0, reads [question]\n[trail\\xef\\x80\\xa0] hidden 0, reads [space]\n"
                       "[trail\\xef\\x80\\xae] hidden 0, reads [dot]\n[x\\xef\\x81\\xbcy] hidden 0, reads [pipe]\n"), f"{rc}\n{out}"
        run(vm, "mkdir -p /tmp/ci/one /tmp/ci/two /tmp/ci/three /tmp/ci/sub-dir && printf 'only one\\n' > /tmp/ci/one/readme.TXT && "
                "printf 'lower\\n' > /tmp/ci/two/readme.TXT && printf 'capital\\n' > /tmp/ci/two/Readme.txt && "
                "printf 'exact\\n' > /tmp/ci/three/README.TXT && printf 'other\\n' > /tmp/ci/three/readme.TXT")
        out, rc = run(vm, "winrun /tmp/win/view.exe case 'C:\\tmp\\ci'")
        assert out == ("one candidate: [only one]\ntwo candidates: [error 2]\nan exact one: [exact]\nfolded directory and name: [only one]\n"
                       "two candidates, one of them exact: [capital]\nattributes through another case: 20\n"
                       "mkdir over sub-dir in another case: 0 error 183\ndelete through another case: 1, then: [error 2]\n"), f"{rc}\n{out}"
        out, rc = run(vm, "ls -1A /tmp/ci/one /tmp/ci/three; cat /tmp/ci/three/readme.TXT; cat /tmp/ci/two/README.TXT 2>&1; echo end")
        assert out.startswith("/tmp/ci/one:\n\n/tmp/ci/three:\nREADME.TXT\nreadme.TXT\nother\n") and "No such file" in out, f"native names stay exact:\n{out}"
        out, rc = run(vm, "winrun /tmp/win/view.exe places; cat /ScarletDevilMansion/windows/ProgramData/view-test.txt")
        assert out == ("C:\\Windows 10, C:\\Windows\\system32 10, C:\\WINDOWS\\SYSTEM32 10, C:\\ProgramData 10\nwrote [C:\\ProgramData\\view-test.txt]\n"
                       "a native path as a full path: [C:\\HumanVillage\\reimu\\notes.txt] part [notes.txt]\n"
                       "cd to <profile>\\AppData: 1, current directory [\\AppData] is it 1\nAppData has Roaming 10 and Local\\Temp 10\n"
                       "the program: [C:\\tmp\\win\\view.exe]\na native path: [kept in C:\\ProgramData]\nkept in C:\\ProgramData\n"), f"{rc}\n{out}"


# ---------------------------------------------------------------------- windows-console: programs built by someone else (docs/WINDOWS.md)

@test
def windows_console_crt():
    """windows-console: the kernel32 calls of a Microsoft C runtime's start and end (FLS and its callbacks, code pages, character types, case mapping,
    CompareString, GetLocaleInfo, processor features, SLists, encoded pointers, GetVersionEx, GetModuleHandleEx, FormatMessage, the environment, FILETIME,
    temporary names), RtlUnwindEx with STATUS_UNWIND_CONSOLIDATE and STATUS_LONGJUMP, an exception raised in a filter and one in a termination handler (a
    collided unwind), the stack overflow on the main thread and in a thread; the expected text is what console.exe prints on Windows 11. Then a second
    overflow without a guard (Windows 11 ends the process with 0xC0000005) and a fast fail (0xC0000409). No kernel log line for any of it."""
    with W4Guest("t-windows-console", ["console.exe"]) as vm:
        out, rc = run(vm, "cd /tmp/win && winrun console.exe", timeout=180)
        assert out == CONSOLE and rc == 0, f"{rc}\n{out}"
        out, rc = run(vm, "cd /tmp/win && winrun console.exe twice", timeout=180)
        assert rc == 0x05 and out.endswith("  again, without a guard:\nwinrun: the stack is exhausted (a second stack overflow without a guard left) at "
                                           + out.rsplit(" at ", 1)[-1]) and "[Eiki]" not in out, f"{rc}\n{out}"
        out, rc = run(vm, "cd /tmp/win && winrun console.exe fastfail", timeout=60)
        assert rc == 0x09 and out.startswith("before\nwinrun: fast fail (code 7) at "), f"{rc}\n{out}"


# ---------------------------------------------------------------------- windows-proc: other processes, the environment in Windows form (docs/WINDOWS.md)

@test
def windows_create_process():
    """windows-proc: CreateProcessW over fork and exec: the command line reaches the child exactly as written, the program is found without a path and
    without ".exe", the 32-bit exit code comes back, standard handles through pipes (ERROR_BROKEN_PIPE at the end), an environment block and an inherited
    variable, a current directory, CREATE_SUSPENDED and ResumeThread, TerminateProcess, a job's TerminateJobObject, WaitForMultipleObjects, a program that
    is not there, PATH in Windows form, inherited handles (an inheritable one reaches the child at the same value, the others do not: a pipe whose other
    end stayed in the parent ends at once); the expected text is what spawn.exe prints on Windows 11. Then a native program that a Windows one starts sees
    its paths in native form again."""
    with W4Guest("t-windows-proc", ["spawn.exe"]) as vm:
        # (the kernel announces the two children killed by TerminateProcess and TerminateJobObject on the console: "[Eiki] ... exorcised by signal 9")
        out, rc = run(vm, "cd /tmp/win && winrun spawn.exe", timeout=180)
        out, killed = without_kernel_log(out)
        assert out == SPAWN and rc == 0 and killed == 2, f"{rc} {killed}\n{out}"
        out, rc = run(vm, "cd /tmp/win && winrun spawn.exe native", timeout=180)
        out, _ = without_kernel_log(out)
        head, _, native = out.partition("native:\n")
        assert head + "done\n" == SPAWN and rc == 0, f"{rc}\n{out}"
        lines = native.split("\n")
        assert lines[0] == "/HumanVillage" and "/ScarletDevilMansion/bin" in lines[1].split(":") and ";" not in lines[1], f"{native}"
        assert native.endswith("  exit code 0\ndone\n"), native


GIT_FILES = ["git.exe", "scalar.exe", "libiconv-2.dll", "libintl-8.dll", "libpcre2-8-0.dll", "zlib1.dll"]
# (the guest's standard output is its console, a terminal: no pager, colours or decorations there, as on Windows where the output goes to a pipe)
GIT_ENV = {"GIT_CONFIG_NOSYSTEM": "1", "GIT_AUTHOR_DATE": "1700000000 +0000", "GIT_COMMITTER_DATE": "1700000000 +0000", "GIT_AUTHOR_NAME": "Reimu",
           "GIT_AUTHOR_EMAIL": "reimu@shrine", "GIT_COMMITTER_NAME": "Reimu", "GIT_COMMITTER_EMAIL": "reimu@shrine", "GIT_PAGER": "cat",
           "GIT_CONFIG_COUNT": "2", "GIT_CONFIG_KEY_0": "color.ui", "GIT_CONFIG_VALUE_0": "never", "GIT_CONFIG_KEY_1": "log.decorate",
           "GIT_CONFIG_VALUE_1": "no"}
GIT_STEPS = [["--version"], ["hash-object", "f.txt"], ["init", "-q", "-b", "main", "repo"], ["-C", "repo", "add", "f.txt"],
             ["-C", "repo", "commit", "-q", "-m", "first"], ["-C", "repo", "rev-parse", "HEAD"], ["-C", "repo", "log", "--oneline"],
             ["-C", "repo", "cat-file", "-p", "HEAD"], ["-C", "repo", "status", "--porcelain"], ["-C", "repo", "gc", "--quiet"],
             ["-C", "repo", "count-objects", "-v"], ["-C", "repo", "fsck", "--no-progress"], ["-C", "repo", "log", "--oneline"],
             ["-C", "repo", "bundle", "create", "../b.bundle", "main"], ["config", "--global", "--add", "scalar.repo", "shrine"], ["scalar", "list"]]
TRACED = ("commit", "gc", "bundle", "scalar")       # the steps whose children are checked (GIT_TRACE)


def git_step(args):
    """The command of a step: commit for [-C, repo, commit, ...], --version for [--version], scalar for a step of scalar.exe ([scalar, list])"""
    return args[2] if args[:1] == ["-C"] else args[0]


def git_program(args):
    """The program and its arguments: scalar.exe for [scalar, ...], else git.exe"""
    return ("scalar", args[1:]) if args[0] == "scalar" else ("git", args)


def git_children(trace):
    """The commands a traced Git ran as built-ins, in order, with the temporary pack's process number taken out"""
    import re
    lines = [ln.split("trace: ", 1)[-1] for ln in trace.replace("\r", "").splitlines()]
    return [re.sub(r"\.tmp-\d+-pack", ".tmp-N-pack", ln[len("built-in: "):]) for ln in lines if ln.startswith("built-in: ")]


@test
def windows_git():
    """windows-proc: Git for Windows (a MinGW program: msvcrt.dll, user32 and ws2_32 imported, its own DLLs next to it) makes a repository, adds a file and
    commits it with a fixed author and date, packs it with git gc, checks it with fsck and writes a bundle: every step prints what it prints on Windows 11
    (run natively here as the oracle), the commit has the same hash and the bundle the same bytes; the commit starts a child the way it does on Windows (git
    maintenance run --auto, through CreateProcessW), git gc starts the same eight children with the same command lines (pack-refs, reflog, repack, which
    starts two pack-objects through pipes, prune, worktree prune, rerere), git bundle a pack-objects that writes the pack through a pipe, and Scalar (another
    program) runs git config to list its repositories. The programs are the owner's files: never committed, copied in at run time, skipped when they are not
    on this PC."""
    if sys.platform != "win32":
        print("SKIP: the oracle is the program run natively on the Windows development PC")
        return
    git = find_real("git.exe", GIT_BIN)
    if not git or not all((git.parent / n).is_file() for n in GIT_FILES):
        print(f"SKIP: Git for Windows is not in {GIT_BIN}")
        return
    build_programs()
    for n in GIT_FILES:
        shutil.copyfile(git.parent / n, PROGS / n)
    (PROGS / "wc-f.txt").write_bytes(b"hello gensokyo\n")
    # the oracle: a fresh directory, a home of its own (no global configuration), no system configuration
    work = PROGS / f"gitwork-{os.getpid()}"            # (a fresh one each time: the detached maintenance of an earlier run may still hold files)
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir()
    shutil.copyfile(PROGS / "wc-f.txt", work / "f.txt")
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    env.update(GIT_ENV, HOME=str(work))
    expected, children = [], {}
    for args in GIT_STEPS:
        if args[:3] == ["-C", "repo", "add"]:
            shutil.copyfile(work / "f.txt", work / "repo" / "f.txt")
        e = dict(env, GIT_TRACE="1") if git_step(args) in TRACED else env
        prog, argv = git_program(args)
        r = subprocess.run([prog, *argv], executable=str(git.parent / f"{prog}.exe"), cwd=work, env=e, capture_output=True, timeout=120)
        expected.append((args, r.stdout.decode("utf-8", "replace").replace("\r", ""), r.returncode & 0xFF))
        if git_step(args) in TRACED:
            children[git_step(args)] = git_children(r.stderr.decode("utf-8", "replace"))
    bundle_md5 = hashlib.md5((work / "b.bundle").read_bytes()).hexdigest()
    genv = "env HOME=/tmp/win/gw PATH=/tmp/win:$PATH " + " ".join(f"{k}={shlex.quote(v)}" for k, v in GIT_ENV.items()) + " "
    with W4Guest("t-windows-git", GIT_FILES + ["wc-f.txt"]) as vm:
        run(vm, "mkdir -p /tmp/win/gw && cp /tmp/win/wc-f.txt /tmp/win/gw/f.txt")
        failures = []
        for args, want, want_rc in expected:
            if args[:3] == ["-C", "repo", "add"]:
                run(vm, "cp /tmp/win/gw/f.txt /tmp/win/gw/repo/f.txt")
            traced = git_step(args) in TRACED
            prog, argv = git_program(args)
            cmd = "cd /tmp/win/gw && " + genv + ("GIT_TRACE=1 " if traced else "") + f"winrun /tmp/win/{prog}.exe " + " ".join(shlex.quote(a) for a in argv)
            out, rc = run(vm, cmd + (f" 2>/tmp/win/trace-{git_step(args)}.txt" if traced else " 2>/dev/null"), timeout=300)
            if out != want or rc != want_rc:
                failures.append(f"{prog} {' '.join(argv)}: status {rc} (Windows {want_rc})\n--- winrun:\n{out}\n--- Windows:\n{want}")
            else:
                print(f"  {prog} {' '.join(argv)}: the same as on Windows ({len(want.splitlines())} lines)")
        trace, _ = run(vm, "cat /tmp/win/trace-commit.txt")
        if ("start_command: git maintenance run --auto" not in trace or "built-in: git maintenance run --auto" not in trace or "cannot spawn" in trace
                or "error" in trace.lower()):
            failures.append(f"the commit's child process:\n{trace}")
        else:
            print("  git commit started git maintenance run --auto as on Windows")
        for step in TRACED[1:]:
            trace, _ = run(vm, f"cat /tmp/win/trace-{step}.txt")
            got = git_children(trace)
            if got != children[step] or "cannot spawn" in trace or "error" in trace.lower() or "fatal" in trace.lower():
                failures.append(f"{step}'s children:\n" + "\n".join(got) + "\n--- Windows:\n" + "\n".join(children[step]) + "\n--- the trace:\n" + trace)
            else:
                kids = [c for c in got if not c.startswith(f"git {step}")]
                print(f"  {step} ran the same {len(kids)} children as on Windows: " + ", ".join(" ".join(c.split()[1:2]) for c in kids))
        out, _ = run(vm, "md5sum /tmp/win/gw/b.bundle")
        if out.split()[:1] != [bundle_md5]:
            failures.append(f"the bundle: {out} (Windows {bundle_md5})")
        else:
            print(f"  the bundle has the same bytes as on Windows (MD5 {bundle_md5})")
        assert not failures, "\n\n".join(failures)


@test
def windows_msvcrt():
    """windows-proc: the built-in msvcrt.dll as a MinGW program calls it: printf's conversions with Microsoft's lengths and its floating point (three-digit
    exponents, half away from zero, 1.#INF00, %n refused), _snprintf, sscanf, strtol at its limits, strerror, text and binary mode through stdio and _open,
    qsort, ctype, the environment, gmtime and strftime, __getmainargs, atexit and exit's code; the expected text is what mscrt.exe prints on Windows 11
    with the system's msvcrt.dll"""
    with W4Guest("t-windows-msvcrt", ["mscrt.exe"]) as vm:
        out, rc = run(vm, "cd /tmp/win && winrun mscrt.exe first 2>/dev/null", timeout=120)
        assert out == MSCRT and rc == 3, f"{rc}\n{out}"
        out, rc = run(vm, "cd /tmp/win && winrun mscrt.exe first 2>&1 >/dev/null", timeout=120)
        assert out == "to stderr\n", f"standard error: {out!r}"


# Real programs already on the development PC, built by others with Microsoft's C runtime: linked in (KERNEL32 alone: JxrDecApp; with ADVAPI32 and ntdll:
# the LLVM tools, which also bring their own memory allocator), or as DLLs (Graphviz's dot and neato as the MATLAB Runtime ships them, HDF5's h5repack), which
# then come from the redistributable copies next to the MATLAB Runtime's programs (ucrtbase.dll, vcruntime140.dll, the api-ms-win-crt-* forwarders). They are
# the owner's files, like the Linux root: never committed. The test copies the ones it finds into build/winprogs and skips the others with a message; each
# runs here on Windows first (the oracle) and then under winrun, with the same arguments and input files: standard output and the exit status must be the
# same. windows-proc: MinGW programs of Git for Windows (msvcrt.dll, built into winrun now) with the DLLs they bring. (file, directory or glob on this PC,
# [arguments of each run], what comes along: None, the directory whose DLL C runtime does, or the names of DLLs next to the program)
LLVM_BIN = r"C:\Program Files\LLVM\bin"
MATLAB_BIN = r"C:\Program Files\MATLAB\MATLAB Runtime\v95\bin\win64"
GIT_BIN = r"C:\Program Files\Git\mingw64\bin"
UCRT_DLLS = ("ucrtbase.dll", "vcruntime140.dll", "api-ms-win-crt-*.dll")
OPENSSL_DLLS = ("libcrypto-3-x64.dll", "libssl-3-x64.dll")
BROTLI_DLLS = ("libbrotlicommon.dll", "libbrotlidec.dll", "libbrotlienc.dll")
OPENSSL_ENC = ["enc", "-aes-256-cbc", "-pbkdf2", "-pass", "pass:reimu", "-S", "0102030405060708"]     # (a fixed salt: the same bytes each time)
REAL_PROGRAMS = [
    ("lldb-argdumper.exe", LLVM_BIN, [["one", "two words", "3"]], None),
    ("llvm-cxxfilt.exe", LLVM_BIN, [["_ZN3foo3barEv", "_Z1fv", "_ZNSt6vectorIiSaIiEE9push_backERKi", "not_mangled"]], None),
    ("llvm-strings.exe", LLVM_BIN, [["-n", "6", "wc-strings.bin"]], None),
    ("llvm-size.exe", LLVM_BIN, [["wc-crt.obj"]], None),
    ("llvm-readobj.exe", LLVM_BIN, [["--coff-imports", "hello.exe"]], None),
    ("llvm-ar.exe", LLVM_BIN, [["t", "kernel32.lib"]], None),
    ("clang-format.exe", LLVM_BIN, [["--style=LLVM", "wc-fmt.c"]], None),
    ("JxrDecApp.exe", r"C:\Program Files\WindowsApps\OpenAI.CodexPrimaryRuntime*\dependencies\native\jxrlib\jxrlib\bin", [[]], None),
    ("mwdot.exe", MATLAB_BIN, [["-Tplain", "wc-graph.dot"], ["-Tplain", "wc-small.dot"]], MATLAB_BIN),
    ("mwneato.exe", MATLAB_BIN, [["-Tplain", "wc-graph.dot"]], MATLAB_BIN),
    ("h5repack.exe", r"C:\Program Files\Keithley Instruments\KickStart", [["--version"]], MATLAB_BIN),
    ("xz.exe", GIT_BIN, [["--version"]], ("liblzma-5.dll",)),
    ("xmlwf.exe", GIT_BIN, [["wc-ok.xml", "wc-bad.xml"]], ("libexpat-1.dll",)),
    ("envsubst.exe", GIT_BIN, [["--variables", "a $X b ${Y} c"]], ("libiconv-2.dll", "libintl-8.dll")),
    ("gettext.exe", GIT_BIN, [["-s", "hello"], ["--version"]], ("libiconv-2.dll", "libintl-8.dll")),
    ("openssl.exe", GIT_BIN, [["version"], ["dgst", "-sha256", "wc-ok.xml"], ["prime", "97"], ["base64", "-in", "wc-graph.dot"], ["list", "-digest-commands"],
                              ["enc", "-aes-256-cbc", "-pbkdf2", "-pass", "pass:reimu", "-S", "0102030405060708", "-a", "-in", "wc-ok.xml"]], OPENSSL_DLLS),
    ("brotli.exe", GIT_BIN, [["--version"]], BROTLI_DLLS),
    ("odt2txt.exe", GIT_BIN, [["wc-doc.odt"], ["--width=30", "wc-doc.odt"]], ("libiconv-2.dll", "libpcre2-8-0.dll", "libpcre2-posix-3.dll", "zlib1.dll")),
]
# (program, directory, arguments, the file it writes, what comes along, 1 when that file is its standard output)
REAL_WRITERS = [
    ("llvm-objcopy.exe", LLVM_BIN, ["--remove-section=.pdata", "wc-crt.obj", "wc-out.obj"], "wc-out.obj", None, 0),
    ("llvm-objcopy.exe", LLVM_BIN, ["-O", "binary", "hello.exe", "wc-out.bin"], "wc-out.bin", None, 0),
    ("xz.exe", GIT_BIN, ["-T1", "-0", "-c", "hello.exe"], "wc-out.xz", ("liblzma-5.dll",), 1),
    ("xz.exe", GIT_BIN, ["-d", "-c", "wc-out.xz"], "wc-back.bin", ("liblzma-5.dll",), 1),
    ("bzip2.exe", GIT_BIN, ["-c", "hello.exe"], "wc-out.bz2", ("libbz2-1.dll",), 1),
    ("bzip2.exe", GIT_BIN, ["-d", "-c", "wc-out.bz2"], "wc-back2.bin", ("libbz2-1.dll",), 1),
    ("brotli.exe", GIT_BIN, ["-c", "hello.exe"], "wc-out.br", BROTLI_DLLS, 1),
    ("brotli.exe", GIT_BIN, ["-d", "-c", "wc-out.br"], "wc-back3.bin", BROTLI_DLLS, 1),
    ("openssl.exe", GIT_BIN, OPENSSL_ENC + ["-in", "hello.exe", "-out", "wc-out.enc"], "wc-out.enc", OPENSSL_DLLS, 0),
    ("openssl.exe", GIT_BIN, OPENSSL_ENC + ["-d", "-in", "wc-out.enc", "-out", "wc-back4.bin"], "wc-back4.bin", OPENSSL_DLLS, 0),
]


def odt_document():
    """A small OpenDocument text (a zip: the mimetype stored first, then content.xml) for odt2txt"""
    import io
    import zipfile
    content = ('<?xml version="1.0" encoding="UTF-8"?>\n<office:document-content xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" '
               'xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0" office:version="1.2"><office:body><office:text>'
               '<text:h text:outline-level="1">Hakurei Shrine</text:h><text:p>The shrine stands at the border of Gensokyo.</text:p>'
               '<text:p>Visitors: few. Donations: fewer.</text:p><text:list><text:list-item><text:p>sweep the steps</text:p></text:list-item>'
               '<text:list-item><text:p>tea</text:p></text:list-item></text:list></office:text></office:body></office:document-content>\n').encode()
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w") as z:
        z.writestr(zipfile.ZipInfo("mimetype", (2020, 1, 1, 0, 0, 0)), b"application/vnd.oasis.opendocument.text", compress_type=zipfile.ZIP_STORED)
        z.writestr(zipfile.ZipInfo("content.xml", (2020, 1, 1, 0, 0, 0)), content, compress_type=zipfile.ZIP_DEFLATED)
    return b.getvalue()


REAL_INPUTS = {
    "wc-ok.xml": b"<a><b x='1'>text</b></a>\n",
    "wc-bad.xml": b"<a>\n<b></a>\n",
    "wc-strings.bin": b"\x00\x01Gensokyo strings\x00\xff\xfeshort\x00Hakurei Shrine, and more\x07\x08tail text here",
    "wc-fmt.c": b"int  main( void ){return 0 ;}\nstatic int x=1+2;\n",
    "wc-small.dot": b"digraph G { a -> b; b -> c; a -> c; }\n",
    "wc-graph.dot": b'digraph G { rankdir=LR; node [shape=box]; start -> parse -> check -> load -> resolve -> run; check -> fail [label="damaged"]; '
                    b'resolve -> stub [label="missing"]; run -> exit; stub -> exit; }\n',
    "wc-doc.odt": odt_document(),
}


def ucrt_dlls(where):
    """The DLL C runtime's files in that directory (ucrtbase, vcruntime140, the api-ms-win-crt forwarders), or [] when it lacks one"""
    import glob
    files = []
    for pat in UCRT_DLLS:
        got = sorted(glob.glob(str(Path(where) / pat)))
        if not got:
            return []
        files += [Path(g) for g in got]
    return files


def find_real(name, where):
    """The program's path on this PC, or None (a directory, or a glob for a versioned one)"""
    import glob
    for d in sorted(glob.glob(where), reverse=True):
        p = Path(d) / name
        if p.is_file():
            return p
    return None


def along(program, extra):
    """The files that come along with a program found at program: [] for None, the DLL C runtime of a directory, or DLLs next to it; None when one is
    missing"""
    if not extra:
        return []
    if isinstance(extra, str):
        return ucrt_dlls(extra) or None
    files = [program.parent / n for n in extra]
    return files if all(f.is_file() for f in files) else None


@test
def windows_real_programs():
    """windows-console: real Windows console programs built by someone else run under winrun and print what they print on Windows 11 (run natively here
    as the oracle): LLVM's lldb-argdumper, llvm-cxxfilt, llvm-strings, llvm-size, llvm-readobj, llvm-ar and clang-format, the JPEG XR decoder JxrDecApp
    (its usage text), and with the DLL C runtime Graphviz's dot and neato (layouts) and HDF5's h5repack; Intel's cpuinfo (CST STUDIO SUITE) runs as well,
    its output naming QEMU's processor instead. windows-proc: MinGW programs of Git for Windows on the built-in msvcrt.dll: xz, bzip2, xmlwf, envsubst,
    gettext, OpenSSL (a digest, a prime, Base64, AES encryption with a fixed salt and back), brotli (both ways) and odt2txt (a small OpenDocument file)"""
    if sys.platform != "win32":
        print("SKIP: the oracle is the programs run natively on the Windows development PC")
        return
    build_programs()
    found, dlls = [], set()
    for name, where, runs, crt in REAL_PROGRAMS:
        p = find_real(name, where)
        if not p:
            print(f"SKIP {name}: not on this PC ({where})")
            continue
        extra = along(p, crt)
        if extra is None:
            print(f"SKIP {name}: what it needs is not next to it ({crt})")
            continue
        shutil.copyfile(p, PROGS / name)
        for d in extra:
            if d.name not in dlls:
                shutil.copyfile(d, PROGS / d.name)
                dlls.add(d.name)
        found.append((name, p, runs))
    cpuinfo = find_real("cpuinfo.exe", r"C:\Program Files (x86)\CST STUDIO SUITE 2014\AMD64")
    if cpuinfo:
        shutil.copyfile(cpuinfo, PROGS / "cpuinfo.exe")
    if not found and not cpuinfo:
        print("SKIP: none of the programs is on this PC")
        return
    for n, data in REAL_INPUTS.items():
        (PROGS / n).write_bytes(data)
    shutil.copyfile(PROGS / "obj" / "crt.obj", PROGS / "wc-crt.obj")
    # the oracle: the same command lines on Windows, in the same directory (argv[0] is the bare name there and in the guest)
    expected = []
    for name, p, runs in found:
        for args in runs:
            r = subprocess.run([name, *args], executable=str(p), cwd=PROGS, capture_output=True, timeout=120)
            expected.append((name, args, r.stdout.decode("utf-8", "replace").replace("\r", ""), r.returncode & 0xFF))
    # programs that write a file (through a temporary file, a mapped view and a rename by handle): the file's MD5 must be the same
    writes, writers = [], set()
    for name, where, args, out_name, crt, redirect in REAL_WRITERS:
        p = find_real(name, where)
        extra = along(p, crt) if p else None
        if not p or extra is None:
            print(f"SKIP {name} {' '.join(args)}: not on this PC, or what it needs is not next to it ({where})")
            continue
        shutil.copyfile(p, PROGS / name)
        for d in extra:
            if d.name not in dlls:
                shutil.copyfile(d, PROGS / d.name)
                dlls.add(d.name)
        writers.add(name)
        made = PROGS / out_name
        made.unlink(missing_ok=True)
        if redirect:
            with open(made, "wb") as f:
                r = subprocess.run([name, *args], executable=str(p), cwd=PROGS, stdout=f, stderr=subprocess.DEVNULL, timeout=120)
        else:
            r = subprocess.run([name, *args], executable=str(p), cwd=PROGS, capture_output=True, timeout=120)
        writes.append((name, args, out_name, r.returncode & 0xFF, hashlib.md5(made.read_bytes()).hexdigest() if made.exists() else None, redirect))
    files = ([n for n, _, _ in found] + sorted(writers - {n for n, _, _ in found}) + sorted(dlls) + list(REAL_INPUTS) + ["wc-crt.obj", "hello.exe", "kernel32.lib"]
             + (["cpuinfo.exe"] if cpuinfo else []))
    with W4Guest("t-windows-real", files) as vm:
        failures = []
        for name, args, want, want_rc in expected:
            cmd = "cd /tmp/win && winrun " + " ".join([name] + [shlex.quote(a) for a in args]) + " 2>/dev/null"
            out, rc = run(vm, cmd, timeout=300)
            if out != want or rc != want_rc:
                failures.append(f"{name} {args}: status {rc} (Windows {want_rc})\n--- winrun:\n{out}\n--- Windows:\n{want}")
            else:
                print(f"  {name} {' '.join(args)}: the same as on Windows ({len(want.splitlines())} lines)")
        for name, args, out_name, want_rc, want_md5, redirect in writes:
            cmd = (f"cd /tmp/win && rm -f {out_name} && winrun " + " ".join([name] + [shlex.quote(a) for a in args]) + (f" > {out_name}" if redirect else "") +
                   f" 2>/dev/null; echo status $?; md5sum {out_name} 2>&1; ls /tmp/win | grep -c '\\.tmp'")
            out, rc = run(vm, cmd, timeout=300)
            lines = out.split("\n")
            got_rc = int(lines[0].split()[1]) if lines[0].startswith("status ") else None
            got_md5 = lines[1].split()[0] if len(lines) > 1 and lines[1] else None
            if got_rc != want_rc or got_md5 != want_md5 or (len(lines) > 2 and lines[2] != "0"):
                failures.append(f"{name} {args}: status {got_rc} (Windows {want_rc}), {out_name} {got_md5} (Windows {want_md5})\n{out}")
            else:
                print(f"  {name} {' '.join(args)}: wrote the same {out_name} as on Windows (MD5 {want_md5}), no temporary file left")
        if cpuinfo:
            out, rc = run(vm, "cd /tmp/win && winrun cpuinfo.exe 2>/dev/null", timeout=120)
            if rc != 0 or "=====  Processor composition  =====\nProcessors(CPUs)  : 1\n" not in out:
                failures.append(f"cpuinfo.exe: status {rc}\n{out}")
        assert not failures, "\n\n".join(failures)


PATHS = """cwd: a drive path 1, length ok 1
profile: under C:\\Users 1
full [a.txt]: [<cwd>\\a.txt] length ok 1, part [a.txt]
full [sub/x/../y.txt]: [<cwd>\\sub\\y.txt] length ok 1, part [y.txt]
full [.\\a\\.\\b]: [<cwd>\\a\\b] length ok 1, part [b]
full [\\top\\f.txt]: [C:\\top\\f.txt] length ok 1, part [f.txt]
full [C:x.txt]: [<cwd>\\x.txt] length ok 1, part [x.txt]
full [C:]: [<cwd>] length ok 1, part [pathsrun]
full [C:\\]: [C:\\] length ok 1, part [(none)]
full [/forward/slashes]: [C:\\forward\\slashes] length ok 1, part [slashes]
full [name. ]: [<cwd>\\name] length ok 1, part [name]
full [dir.\\file.]: [<cwd>\\dir\\file] length ok 1, part [file]
full [a..b]: [<cwd>\\a..b] length ok 1, part [a..b]
full [x \\]: [<cwd>\\x \\] length ok 1, part [(none)]
full [three...]: [<cwd>\\three] length ok 1, part [three]
full [..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..]: [C:\\] length ok 1, part [(none)]
full [nul]: [\\\\.\\nul] length ok 1, part [(none)]
full [NUL.txt]: [<cwd>\\NUL.txt] length ok 1, part [NUL.txt]
full [con]: [\\\\.\\con] length ok 1, part [(none)]
full [C:\\dir\\aux]: [C:\\dir\\aux] length ok 1, part [aux]
full [COM1]: [\\\\.\\COM1] length ok 1, part [(none)]
full [lpt9.log]: [<cwd>\\lpt9.log] length ok 1, part [lpt9.log]
full [CONIN$]: [\\\\.\\CONIN$] length ok 1, part [(none)]
full [CONOUT$]: [\\\\.\\CONOUT$] length ok 1, part [(none)]
full [dir\\]: [<cwd>\\dir\\] length ok 1, part [(none)]
full [C:\\Windows\\..\\Users\\.]: [C:\\Users] length ok 1, part [Users]
full [c:\\lower\\case]: [c:\\lower\\case] length ok 1, part [case]
full path too small: needs 1 more than its length
full path wide: [<cwd>\\f.txt] length ok 1, part [f.txt]
open [nul]: type 2, write 1 wrote 5
open [NUL]: type 2, read 1 got 0
open [C:\\no\\such\\dir\\nul]: fails, error 3
open [nul.txt]: fails, error 2
open [CONOUT$]: type 2, write 1 wrote 5
open [COM9]: fails, error 2
open [LPT8]: fails, error 2
attributes of nul: 20
APPDATA is <profile>\\AppData\\Roaming 1
LOCALAPPDATA is <profile>\\AppData\\Local 1
TEMP is <LOCALAPPDATA>\\Temp 1, TMP the same 1, temp (any case) the same 1
PROGRAMDATA C:\\ProgramData, ALLUSERSPROFILE C:\\ProgramData
SystemDrive C:, SystemRoot C:\\Windows, windir C:\\Windows
ProgramFiles C:\\Program Files, ProgramFiles(x86) C:\\Program Files (x86), ProgramW6432 C:\\Program Files
HOMEDRIVE C:, HOMEPATH is the profile's 1, USERNAME is the profile's 1
OS Windows_NT, PATHEXT has .EXE 1
GetEnvironmentVariableW(userprofile): same 1, length ok 1
GetTempPath: [<profile>\\AppData\\Local\\Temp\\] is TEMP with a backslash 1
GetWindowsDirectory: [C:\\Windows]
GetSystemDirectory: [C:\\Windows\\system32]
known folder Profile: same as %USERPROFILE 1
known folder RoamingAppData: same as %APPDATA 1
known folder LocalAppData: same as %LOCALAPPDATA 1
known folder ProgramData: same as %PROGRAMDATA 1
known folder Windows: same as %SystemRoot 1
known folder System: same as expected 1
known folder ProgramFiles: same as %ProgramFiles 1
known folder ProgramFilesX86: same as %ProgramFiles(x86) 1
known folder UserProfiles: same as expected 1
known folder Desktop: under the profile 1
known folder Documents: under the profile 1
known folder Downloads: under the profile 1
known folder not a folder: hr 80070002
csidl APPDATA: same as %APPDATA 1
csidl LOCAL_APPDATA: same as %LOCALAPPDATA 1
csidl PROFILE: same as %USERPROFILE 1
csidl COMMON_APPDATA: same as %PROGRAMDATA 1
csidl WINDOWS: same as %SystemRoot 1
csidl PROGRAM_FILES: same as %ProgramFiles 1
csidl SYSTEM: [C:\\Windows\\system32]
csidl not a folder: hr 80070057
C:\\ lists Users 1, Windows 1, ProgramData 1, Program Files 1, Program Files (x86) 1
C:\\Users lists the profile 1
the profile is a directory 1, C:\\Windows 1, C:\\Users 1
SetCurrentDirectory to the profile 1, then GetCurrentDirectory is it 1
SetCurrentDirectory to a missing one: 0 error 3
"""

MOVES = """start: a.txt b.txt sub/
MoveFile a.txt to c.txt: 1
MoveFile c.txt onto b.txt: 0 error 183
MoveFileEx c.txt onto b.txt, replacing: 1
b.txt holds: first
MoveFile b.txt to B.TXT (only the case): 1
after the case change: B.TXT sub/
MoveFile b.txt (another case) into sub as Inner.txt: 1
top: sub/
sub\\inner.txt holds: first
MoveFile a missing file: 0 error 2
MoveFile into a missing directory: 0 error 3
MoveFile the directory sub to Dir2: 1
MoveFile Dir2 to dir2 (only the case): 1
MoveFileW dir2\\inner.txt to wide.txt: 1
end: dir2/ wide.txt
"""

CONSOLE = """fls:
  index ok 1, empty 1
  thread sees 0
  fls callback: 7
  main still 5
  fls callback: 5
  free 1
  after free: 1, error 0
code pages:
  utf-8: 1, max 4, default 63
  valid 65001 1, 1252 1, 12345 0
character types:
  381 382 284 248 210 268 302 210 301
case mapping:
  upper 17: HELLO, WÖRLD ΑΩЖ
  lower 17: hello, wörld αωж
  size asked 17
compare:
  abc/ABC ignore case 2, abc/abd 1, abd/abc 3, abc/abc 2, abc/B 1
locale:
  5c: 6 en-US
  2: 24 English (United States)
  e: 2 .
  f: 2 ,
  10: 4 3;0
  1f: 9 M/d/yyyy
  1003: 11 h:mm:ss tt
  38: 8 January
  31: 4 Mon
  28: 3 AM
  1004: 5 1252
  b: 4 437
  14: 2 $
  59: 3 en
  5a: 3 US
  first day as a number: 2 6
  lcid 409, valid 1, name en-US (6)
  bad type: 0, error 1004
processor: sse2 1, fastfail 1, 3dnow 0
slist: depth 3 2 1 0, empty 1
pointers: round trip 1, null encoded 1
version: 1 6.2.9200 platform 2
GetModuleHandleEx: mscoree 0 (1, error 126), by address 1, the program 1
FormatMessage 44: The system cannot find the file specified.\\r\\n
  unknown 0, error 317
environment: set 1, lower case 3 yes, expanded 20 yes-%NO_SUCH_THING%, deleted 0 error 203
filetime: 1 125963012967890000, back 2000-2-29 day 2 12:34:56.789
temp name: 675 .\\wct2A3.tmp
consolidate through RtlUnwindEx:
  finally in the frame unwound (abnormal 1)
  callback: code 80000029, 2 parameters, data 4242, finally ran first 1, on the target's stack below its frame 1
  resumed with rax 77
longjmp through RtlUnwind:
  finally in the frame unwound (abnormal 1)
  resumed with rax 88, rbx 1111, r12 1212, xmm6 6666
exception in a filter:
  filter: e0000001 flags 80
  filter: e0000002 flags 90
  inner finally (abnormal 1)
  handler: e0000002
exception in a termination handler:
  level1 filter: e0000003
  level3 finally (abnormal 1), raising e0000004
  level1 filter: e0000004
  outer filter: e0000004
  level2 finally (abnormal 1)
  outer handler: e0000004
stack overflow:
  main: stack overflow caught, 2 parameters
  deep calls work again: 100
  thread: stack overflow caught, 2 parameters
done
"""




MSCRT = """args: 2 [first]
ints: [42] [   42] [42   |] [00042] [+42] [ 42] [ff] [FF] [0xff] [10] [010] [4294967295]
lengths: [591751049] [4294967295] [76543210] [-5] [1099511627776] [9029] [1] [8589934592] [511]
strings: [abc] [       abc] [abc       |] [abc] [x] [    y] [wide] [too] [(null)]
pointer: [0000000000001234] percent: [%]
floats: [3.141590] [1.234500e+003] [1.234000E-004] [100000] [1E-005] [0.667] [    3.1416] [1.23e+004 |] [+2.3] [ 2.50]
rounding: [1] [2] [3] [0.3] [3.] [1e+006] [1e+016] [0.1] [-0]
special: [1.#INF00] [-1.#INF00] [-1.#IND00e+000] [-1.#IND]
countsprintf: 3 [7-x]
_snprintf: -1 [abcd#]
_snprintf: 3 [abc], _scprintf 5
_snwprintf: 6 6
sscanf: 4 42 [hello] 31 3.50
strtol: 2147483647 34, strtoul 4294967295 0, _strtoi64 -9223372036854775808 34, strtod 125 [xyz], atoi -17
strerror: [No error] [No such file or directory] [Bad file descriptor] [Not enough space] [Permission denied] [File exists] [Invalid argument] [No space left on device] [Broken pipe] [Result too large] [Unknown error]
text mode wrote 6 bytes: 61 0d 0a 62 0d 0a
text read: [a\\n] len 2, ftell 3, next b again b
  at the end: -1 feof 1
_write text: 4, read binary 6
remove: 0, again -1 errno 2
fopen missing: 1 errno 2
_setmode: 4000 8000
qsort: 1 3 3 5 7 9, bsearch 4
ctype: 1 0 1 1 0 Q, _stricmp 0
environment: 1 [yes], PATH set 1
time: 2001-09-09 01:46:40 Sun Sunday Sep September 252 0 01 AM 01 % yday 251
locale: [C] [.]
  child: 5 arguments: [two] [words] [xy]
_spawnl: 45
  child: 2 arguments:
_spawnlp: a handle 1, _cwait 1, status 42
_spawnl of nothing: -1 errno 2
atexit ran
"""

SPAWN = """command lines:
  child: [spawn child 2a "two words" a\\\\\\"b "x""y" tail\\\\ "q\\\\"], 8 arguments: [2a] [two words] [a\\"b] [x"y] [tail\\\\] [q\\]
  exit code 2a
  child: [spawn.exe child 12345678], 3 arguments: [12345678]
  exit code 12345678
pipes:
  created 1 1; read until error 109:
out: 10 bytes [HELLO PIPE] end error 109
err: a line on standard error
  exit code 3
environment:
  env: SPAWNTEST from the block, PATH C:\\Windows
  this PATH in Windows form 1
  env: SPAWNTEST inherited, PATH C:\\Windows;C:\\Program Files
current directory:
  cwd: ends with \\sub 1
suspended:
  waited 258, resumed 1
  child: [spawn child 0 late], 4 arguments: [0] [late]
  exit code 0
terminate:
  running: 259
  terminated 1, exit code 77
job:
  assigned 1, terminated 1, exit code 5
two at once:
  child: [spawn child 11 first], 4 arguments: [11] [first]
  child: [spawn child 22 second], 4 arguments: [22] [second]
  wait all 0, exit codes 11 22
not there:
  CreateProcess failed, error 2
inherited handles:
  flags 1 0 0
  the pipe the child did not get: read 0, 0 bytes, error 109
  the pipe the child got: [written through the inherited handle (information 1, flags 1)]
  exit code 4
  a handle list: 0 1 1, created 1
  the pipe that was not listed: read 0, 0 bytes, error 109
  the listed pipe: [written through the inherited handle (information 1, flags 1)]
  exit code 4
done
"""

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
    """W3's first step: execve of a file that starts with MZ runs /ScarletDevilMansion/bin/winrun with its path, like a #! script, so ./hello.exe works from the shell and its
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
