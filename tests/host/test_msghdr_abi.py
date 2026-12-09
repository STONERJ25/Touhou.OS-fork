#!/usr/bin/env python3
"""The native personality's sendmsg and recvmsg are the Linux personality's handlers (docs/WAYLAND.md, phase W0; shared/syscall.h): that is right only while the
native struct msghdr, struct cmsghdr, struct iovec and struct ucred, the CMSG_* macros and the SOL_/SCM_/SO_PASSCRED/MSG_ constants of the project's C library are
Linux's. tests/host/msghdr_abi.c prints those facts (sizes, offsets, CMSG_LEN and CMSG_SPACE of 0 to 17 bytes, the constants, how CMSG_NXTHDR walks a buffer);
this test builds it once against glibc's headers and once against the project's own (user/libc/include and shared, freestanding) and wants the same lines.

    python tools/hosttest.py discover -s tests/host -p "test_msghdr_abi.py" -v        (on Windows: runs in WSL's Ubuntu)
"""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SRC = REPO / "tests" / "host" / "msghdr_abi.c"


def build_and_run(gcc, args, tmp, name):
    exe = Path(tmp) / name
    subprocess.run([gcc, "-O0", *args, "-c", "-o", str(exe) + ".o", str(SRC)], check=True)
    subprocess.run([gcc, "-o", str(exe), str(exe) + ".o"], check=True)
    return subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout


class MsghdrAbi(unittest.TestCase):
    def test_native_headers_say_what_glibc_says(self):
        gcc = shutil.which("gcc")
        if not gcc:
            raise unittest.SkipTest("gcc is not available")
        builtin = subprocess.run([gcc, "-print-file-name=include"], capture_output=True, text=True, check=True).stdout.strip()
        with tempfile.TemporaryDirectory(prefix="msghdr-") as tmp:
            linux = build_and_run(gcc, [], tmp, "glibc")
            native = build_and_run(gcc, ["-ffreestanding", "-U__linux__", "-nostdinc", "-isystem", builtin, "-I", str(REPO / "user" / "libc" / "include"),
                                         "-I", str(REPO / "shared"), "-fno-builtin"], tmp, "native")
        self.assertGreater(len(linux.splitlines()), 30, linux)
        self.assertEqual(native.splitlines(), linux.splitlines())


if __name__ == "__main__":
    unittest.main()
