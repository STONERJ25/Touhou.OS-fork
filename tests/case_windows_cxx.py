"""C++ exceptions and RTTI of Windows programs under winrun (docs/WINDOWS.md, "C++ exceptions and RTTI"): the C++ test programs of tests/win/cxxsrc, built
on the development PC with clang for x86_64-pc-windows-msvc (tools/make-wincxx.py), run in the guest with the built-in vcruntime140.dll, vcruntime140_1.dll
and ucrtbase.dll, and their output compared line by line with what the same files printed on this PC's Windows 11 (tests/win/cxxsrc/expected.json,
recorded with `python tools/make-wincxx.py --record`).

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py windows_cxx
"""
import functools
import http.server
import json
import shlex
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_shell
from harness import test, Qemu, BUILD, scaled

ROOT = Path(__file__).resolve().parent.parent
PROGS = BUILD / "wincxx"
EXPECTED = ROOT / "tests" / "win" / "cxxsrc" / "expected.json"


def build():
    r = subprocess.run([sys.executable, str(ROOT / "tools" / "make-wincxx.py")], capture_output=True, text=True)
    assert r.returncode == 0, f"building the C++ test programs failed:\n{r.stdout}\n{r.stderr}"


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


def run(vm, cmd, timeout=120):
    out, rc = test_shell.run(vm, cmd, timeout=timeout)
    return out.replace("\r", ""), rc


def fetch(vm, port, names, into="/tmp/wcx"):
    """Downloads the files into the guest (the network comes up a little after the prompt, so the first one retries)."""
    run(vm, f"mkdir -p {into}")
    deadline = time.time() + scaled(180)
    for n in names:
        while True:
            out, rc = run(vm, f"fetch -q -O {into}/{Path(n).name} http://10.0.2.2:{port}/{n}", timeout=120)
            if rc == 0:
                break
            assert time.time() < deadline, f"could not download {n}: {out!r}"
            time.sleep(3)


def compare(vm, expected, suffix=""):
    """Runs every recorded case (with the program NAME + suffix: "4" is the copy with version 4 tables); the differences, as text"""
    failures = []
    for name, case in expected.items():
        want, want_rc = "\n".join(case["stdout"]), case["status"] & 0xFF
        name = case["program"] + suffix + name[len(case["program"]):]
        out, rc = run(vm, f"cd /tmp/wcx && winrun {case['program']}{suffix}.exe " + " ".join(shlex.quote(a) for a in case["args"]) + " 2>/dev/null",
                      timeout=300)
        if out != want or rc != want_rc:
            got, exp = out.split("\n"), case["stdout"]
            first = next((i for i in range(max(len(got), len(exp))) if i >= len(got) or i >= len(exp) or got[i] != exp[i]), None)
            where = f" (first difference at line {first + 1}: winrun {got[first] if first is not None and first < len(got) else '<end>'!r}, " \
                    f"Windows {exp[first] if first is not None and first < len(exp) else '<end>'!r})" if first is not None else ""
            failures.append(f"{name}: status {rc} (Windows {want_rc}){where}\n--- winrun:\n{out}")
        else:
            print(f"  {name}: the same as on Windows 11 ({len(want.splitlines())} lines, status {rc})")
    return failures


@test
def windows_cxx_exceptions():
    """C++ exceptions (tests/win/cxxsrc/eh.cpp) and RTTI (rtti.cpp) under winrun print what Windows 11 prints: catch by value (the copy made before the
    frames in between are unwound), by reference, as a base, as a pointer adjusted to a second or virtual base, as void*, catch (...), the first matching
    handler, nested try blocks, rethrow, a new exception from a catch block (the old one destroyed as it leaves), a try block and a rethrow inside a catch
    block, 1000 frames of destructors, temporaries and by-value arguments, std::exception's what, constructors that throw (members, operator delete, arrays),
    a thread, 10000 throws, an exception that stays inside a destructor during unwinding; std::terminate from a destructor during unwinding, from a noexcept
    function, called directly, a terminate handler that returns (abort: 0xC0000409), an exception nobody catches and a rethrow with nothing to rethrow
    (0xE06D7363, after the destructors ran); type_info's names, raw names, comparison and hash, typeid of polymorphic objects and of a null pointer
    (bad_typeid), dynamic_cast in every direction and a failed reference cast (bad_cast, caught as std::exception). Every case twice: with clang's
    version 3 tables (__CxxFrameHandler3) and with the same tables in MSVC's version 4 form (__CxxFrameHandler4, tools/fh4conv.py: NAME4.exe, which
    prints the same on Windows 11), and in that form with catch funclets that return the index of a continuation address the handler entry holds, as
    MSVC's do (NAME4c.exe, also the same on Windows 11)"""
    build()
    expected = json.loads(EXPECTED.read_text(encoding="utf-8"))
    names = sorted({c["program"] for c in expected.values()})
    with Serve() as srv, Qemu(cmdline="text", name="t-windows-cxx", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, [f"{n}{v}.exe" for n in names for v in ("", "4", "4c")])
        failures = compare(vm, expected) + compare(vm, expected, "4") + compare(vm, expected, "4c")
        assert not failures, "\n\n".join(failures)


# A C++ program built by someone else with MSVC 2017 (version 3 tables): CppMicroServices' resource compiler as the MATLAB Runtime ships it, with Microsoft's
# msvcp140.dll and the DLL C runtime from the same directory. Its errors are exceptions caught in main (a JSON error is a type of its own, exit status 2;
# the others std::exception, 1). The files are the owner's, like the other real programs: copied in at run time into build/wincxx/real, never committed.
MATLAB_BIN = r"C:\Program Files\MATLAB\MATLAB Runtime\v95\bin\win64"
REAL = "usResourceCompiler3.exe"
REAL_DLLS = ["msvcp140.dll", "ucrtbase.dll"]           # and the api-ms-win-crt-* forwarders; vcruntime140.dll only in the second directory
REAL_INPUTS = {"bad.json": b'{ "bundle.symbolic_name" : "x", oops }', "good.json": b'{ "bundle.symbolic_name" : "shrine" }'}
REAL_CASES = [[], ["--bogus"], ["-n", "b", "-o", "out.zip", "-m", "bad.json"], ["-n", "b", "-o", "out.zip", "-m", "missing.json"],
              ["-b", "nosuch", "-z", "nosuch.zip"], ["-n", "b", "-o", "out.zip", "-r", "nosuch.txt"], ["-n", "b", "-o", "out.zip", "-m", "good.json"]]


@test
def windows_cxx_real_program():
    """A real MSVC-built C++ program (the MATLAB Runtime's usResourceCompiler3, with Microsoft's msvcp140.dll) throws and catches its errors under winrun
    as on Windows 11 (run natively here as the oracle: standard output, standard error and the exit status): with winrun's built-in vcruntime140.dll (which
    winrun -v shows handling the throws) and with Microsoft's own vcruntime140.dll next to the program"""
    if sys.platform != "win32":
        print("SKIP: the oracle is the program run natively on the Windows development PC")
        return
    import glob
    import shutil
    src = Path(MATLAB_BIN)
    files = [src / REAL] + [src / n for n in REAL_DLLS + ["vcruntime140.dll"]] + [Path(p) for p in sorted(glob.glob(str(src / "api-ms-win-crt-*.dll")))]
    if not all(f.is_file() for f in files) or len(files) < 6:
        print(f"SKIP: {REAL} and its DLLs are not in {MATLAB_BIN}")
        return
    build()
    real = PROGS / "real"
    shutil.rmtree(real, ignore_errors=True)
    real.mkdir(parents=True)
    for f in files:
        shutil.copyfile(f, real / f.name)
    for n, data in REAL_INPUTS.items():
        (real / n).write_bytes(data)
    expected = []
    for args in REAL_CASES:
        (real / "out.zip").unlink(missing_ok=True)
        r = subprocess.run([REAL, *args], executable=str(real / REAL), cwd=real, capture_output=True, timeout=120)
        expected.append((args, r.stdout.decode("utf-8", "replace").replace("\r", ""), r.stderr.decode("utf-8", "replace").replace("\r", ""),
                         r.returncode & 0xFF))
    names = [f.name for f in files] + list(REAL_INPUTS)
    with Serve() as srv, Qemu(cmdline="text", name="t-windows-cxx-real", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, [f"real/{n}" for n in names], into="/tmp/realo")
        run(vm, "mkdir -p /tmp/realb && cd /tmp/realo && cp " + " ".join(n for n in names if n != "vcruntime140.dll") + " /tmp/realb/")
        failures = []
        for where, what in (("/tmp/realb", "winrun's vcruntime140.dll"), ("/tmp/realo", "Microsoft's vcruntime140.dll")):
            for args, out, err, rc in expected:
                cmd = f"cd {where} && rm -f out.zip && winrun {REAL} " + " ".join(shlex.quote(a) for a in args)
                got, _ = run(vm, cmd + " 2>/tmp/err.txt; echo status $?", timeout=300)
                got_err, _ = run(vm, "cat /tmp/err.txt")
                got_out, _, got_rc = got.rpartition("status ")
                if got_out != out or got_err != err or got_rc.strip() != str(rc):
                    failures.append(f"{what}, {' '.join(args) or '(no arguments)'}: status {got_rc.strip()} (Windows {rc})\n--- winrun stdout:\n{got_out}"
                                    f"--- winrun stderr:\n{got_err}\n--- Windows stderr:\n{err}")
                else:
                    print(f"  {what}, {' '.join(args) or '(no arguments)'}: the same as on Windows 11 (status {rc})")
        out, _ = run(vm, f"cd /tmp/realb && winrun -v {REAL} -n b -o out.zip -m bad.json 2>&1 | grep -E 'vcruntime140.dll|C\\+\\+ throw' | head -5")
        if "vcruntime140.dll: built in" not in out or "winrun: C++ throw" not in out:
            failures.append(f"winrun -v does not show the built-in vcruntime140.dll handling a throw:\n{out}")
        out, _ = run(vm, f"cd /tmp/realo && winrun -v {REAL} -n b -o out.zip -m bad.json 2>&1 | grep -E 'vcruntime140.dll' | head -3")
        if "vcruntime140.dll: the program's own copy" not in out:
            failures.append(f"winrun -v does not show the program's own vcruntime140.dll:\n{out}")
        assert not failures, "\n\n".join(failures)


def _wsl_path(p):
    """The WSL name of a Windows path (C:\\x\\y is /mnt/c/x/y)"""
    p = Path(p).resolve()
    return "/mnt/" + p.drive[0].lower() + p.as_posix()[2:] if p.drive else p.as_posix()


@test
def wincxx_tables():
    """No guest (so not in the windows_ group, which runs under the QEMU slots: python tests/run_all.py wincxx_): winrun's own version 4 reader
    (user/bin/winrun/cxx.c) on the copies tools/fh4conv.py rewrote gives, at every address of every function, the state its version 3 reader gives for the
    originals (a catch funclet's renumbered into its own state space), every unwind chain ends at -1, and the funclets are catch funclets in both
    (tests/win/cxxcheck.c, built with gcc in WSL through tools/wslcap.py)"""
    build()
    out = BUILD / "host-x86-wsl"
    out.mkdir(parents=True, exist_ok=True)
    on_windows = sys.platform == "win32"
    path = _wsl_path if on_windows else (lambda p: Path(p).resolve().as_posix())
    exe = path(out / "cxxcheck")
    cmd = (f"gcc -O1 -w -I {path(ROOT / 'user' / 'bin' / 'winrun')} -o {exe} {path(ROOT / 'tests' / 'win' / 'cxxcheck.c')} -lpthread && " +
           " && ".join(f"{exe} {path(PROGS / n)}.exe {path(PROGS / n)}{v}.exe" for n in ("eh", "rtti") for v in ("4", "4c")))
    argv = [sys.executable, str(ROOT / "tools" / "wslcap.py"), "--", "sh", "-c", cmd] if on_windows else ["sh", "-c", cmd]
    r = subprocess.run(argv, capture_output=True, text=True, timeout=3600)
    lines = [l for l in r.stdout.splitlines() if "differences" in l]
    assert r.returncode == 0 and len(lines) == 4 and all(l.endswith(": 0 differences") for l in lines), f"{r.returncode}\n{r.stdout}\n{r.stderr}"
    for l in lines:
        print("  " + l)
