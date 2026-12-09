#!/usr/bin/env python3
"""Host tests of libgap's password hashes (user/libc/src/crypto.c): SHA-512 (FIPS 180-4) and SHA-crypt, "$6$" and "$5$", against the crypt(3) of the Linux
this runs on (glibc's libcrypt / libxcrypt, through Python's crypt module, or openssl passwd when that module is gone), which reads and writes the same strings
as the Linux distribution's pam_unix. TouhouOS's older "$gap$" hashes must still verify. The file uses only the C library's string functions, so it is built here
against the host's C library, with a stub for the one libgap call it makes (gap_getrandom), and driven through ctypes.

    python tools/hosttest.py discover -s tests/host -p "test_shacrypt.py" -v
"""
import ctypes
import hashlib
import shutil
import subprocess
import unittest
import warnings
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
OUT = REPO / "build" / "host-shacrypt"

STUB = r'''
#include <stddef.h>
int gap_getrandom(void *buf, unsigned long n);
'''

HARNESS = r'''
#include <crypto.h>
#include <string.h>
#include <sys/random.h>
int gap_getrandom(void *buf, unsigned long n) { return (int)getrandom(buf, n, 0); }
void t_sha512(const void *p, size_t n, unsigned char *out) { gap_sha512_ctx c; gap_sha512_init(&c); gap_sha512_update(&c, p, n); gap_sha512_final(&c, out); }
void t_hash(const char *pw, const char *salt, char *out) { gap_hash_password(pw, salt, out, 160); }
int t_check(const char *pw, const char *stored) { return gap_check_password(pw, stored); }
'''


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    inc = OUT / "inc"
    inc.mkdir(exist_ok=True)
    (inc / "crypto.h").write_bytes((REPO / "user/libc/include/crypto.h").read_bytes())
    (inc / "gensokyo.h").write_text(STUB)
    harness = OUT / "harness.c"
    harness.write_text(HARNESS)
    so = OUT / "shacrypt.so"
    cc = shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise unittest.SkipTest("no C compiler")
    cmd = [cc, "-shared", "-fPIC", "-O1", "-g", "-std=gnu17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-sign-compare",
           "-fsanitize=undefined", "-fno-sanitize-recover=undefined", "-I", str(inc), str(REPO / "user/libc/src/crypto.c"), str(harness), "-o", str(so)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("build failed:\n" + r.stdout + r.stderr)
    return ctypes.CDLL(str(so))


def host_crypt(pw, setting):
    """The host's crypt(3) for a "$6$..." or "$5$..." setting."""
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)
            import crypt                                    # (Python 3.12 still has it; it calls the C library's crypt)
        return crypt.crypt(pw, setting)
    except ImportError:
        kind = setting[1]
        salt = setting[3:].split("$")[0]
        if setting[3:].startswith("rounds="):
            raise unittest.SkipTest("openssl passwd takes no rounds")
        r = subprocess.run(["openssl", "passwd", f"-{kind}", "-salt", salt, pw], capture_output=True, text=True, check=True)
        return r.stdout.strip()


class ShaCrypt(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = build()
        cls.lib.t_check.restype = ctypes.c_int

    def ours(self, pw, salt):
        out = ctypes.create_string_buffer(160)
        self.lib.t_hash(pw.encode(), salt.encode(), out)
        return out.value.decode()

    def test_sha512_digests(self):
        """SHA-512 of the FIPS 180-4 examples and of every length around the block edges, against hashlib."""
        for msg in [b"", b"abc", b"abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"] + \
                   [bytes(range(256))[:n] for n in (55, 56, 63, 64, 111, 112, 113, 127, 128, 129, 200)]:
            out = ctypes.create_string_buffer(64)
            self.lib.t_sha512(msg, len(msg), out)
            self.assertEqual(out.raw, hashlib.sha512(msg).digest(), msg[:20])

    def test_sha512_crypt_matches_the_host(self):
        """$6$ with short and long passwords and salts (the salt is cut at 16 characters), the default rounds and given ones (clamped to 1000), against crypt(3)."""
        cases = [("password", "$6$saltstring"), ("", "$6$saltsalt"), ("a", "$6$a"), ("Reimu Hakurei", "$6$GensokyoShrine1"),
                 ("x" * 63, "$6$abcdefgh"), ("x" * 64, "$6$abcdefgh"), ("y" * 65, "$6$abcdefgh"), ("z" * 200, "$6$0123456789abcdef"),
                 ("toolongsaltpassword", "$6$saltstringsaltstring"), ("rounds", "$6$rounds=10000$saltstring"),
                 ("tokyo", "$6$rounds=5000$tokyo"), ("ünïcödé", "$6$utf8salt")]
        for pw, setting in cases:
            want = host_crypt(pw, setting)
            self.assertEqual(self.ours(pw, setting), want, (pw, setting))
            self.assertEqual(self.lib.t_check(pw.encode(), want.encode()), 1, (pw, setting))
            self.assertEqual(self.lib.t_check((pw + "!").encode(), want.encode()), 0, (pw, setting))
        # fewer than 1000 rounds: the specification says use 1000, which glibc did; libxcrypt refuses such a setting ("*0") and never writes one
        self.assertEqual(self.ours("low", "$6$rounds=10$saltstring"), host_crypt("low", "$6$rounds=1000$saltstring"))

    def test_sha256_crypt_matches_the_host(self):
        for pw, setting in [("password", "$5$saltstring"), ("Hello world!", "$5$rounds=10000$saltstringsaltstring"), ("q" * 40, "$5$x")]:
            want = host_crypt(pw, setting)
            self.assertEqual(self.ours(pw, setting), want, (pw, setting))

    def test_a_plain_salt_makes_sha512_crypt(self):
        """What passwd and adduser write: a plain salt becomes "$6$SALT$...", the hash the host's crypt makes for that setting."""
        h = self.ours("marisa", "Kirisame1")
        self.assertTrue(h.startswith("$6$Kirisame1$") and len(h) == len("$6$Kirisame1$") + 86, h)
        self.assertEqual(h, host_crypt("marisa", "$6$Kirisame1"))

    def test_the_older_gap_hashes_still_verify(self):
        old = self.ours("sakuya", "$gap$Izayoi")
        self.assertTrue(old.startswith("$gap$Izayoi$") and len(old.split("$")[3]) == 64, old)
        self.assertEqual(self.lib.t_check(b"sakuya", old.encode()), 1)
        self.assertEqual(self.lib.t_check(b"sakuyb", old.encode()), 0)

    def test_other_schemes_never_match(self):
        """yescrypt ("$y$") and the like are not checked here: the shared /etc/shadow keeps "$6$" (docs/UNIFIED_ROOT.md)."""
        for stored in ("$y$j9T$abc$def", "$1$salt$hash", "!", "*", "", "x"):
            self.assertEqual(self.lib.t_check(b"anything", stored.encode()), 0, stored)


if __name__ == "__main__":
    unittest.main()
