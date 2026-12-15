#!/usr/bin/env python3
"""The guest runs of the ext4 tests name paths as long as PATH_MAX lets them (follow-up 8 of the project's internal briefs): tests/host/ext4ops.py's limit for a guest run
was 1000 bytes while TouhouOS's PATH_MAX was 1024; since 2026-12-08 it is Linux's 4096, and the limit is that less the longer of the two prefixes a path gets (the
model's directory on the Linux side, the guest's mount point). A random walk seldom goes past 800 bytes, so a guest run ends with a chain of directories as deep as
the limit lets it be (Gen.deep), each answer Linux's.

    python tools/hosttest.py discover -s tests/host -p "test_followups_ext4ops.py" -v
"""
import errno
import os
import random
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ext4ops  # noqa: E402


class GuestPaths(unittest.TestCase):
    def test_the_limit_counts_both_prefixes(self):
        """PATH_MAX without its NUL, less the model's directory (longer than the guest's /mnt/w in the tests' own run) or the mount point."""
        self.assertEqual(ext4ops.guest_max_path("/tmp/touhou-ext4-guest/model"), 4095 - len("/tmp/touhou-ext4-guest/model"))
        self.assertEqual(ext4ops.guest_max_path("/m"), 4095 - len("/mnt/w"))
        self.assertGreater(ext4ops.guest_max_path("/tmp/touhou-ext4-guest/model"), 1024)

    def test_a_guest_sequence_names_paths_past_1024_bytes(self):
        """200 random steps and the deep chain, applied to a model on this Linux: paths of more than 3000 bytes, none longer than the limit (but the one name
        made 256 bytes long on purpose), Linux's answers as expected, and nothing of the chain left afterwards."""
        d = Path(tempfile.mkdtemp(prefix="fu-ext4ops-"))
        try:
            (d / "model").mkdir()
            model = ext4ops.GuestModel(d / "model")
            pool = random.Random(61 ^ 0x5EED).randbytes(ext4ops.POOL_SIZE)
            cap = ext4ops.guest_max_path(d / "model")
            gen = ext4ops.Gen(random.Random(61), model, max_path=cap)
            seq = gen.sequence(200, pool)
            deep = gen.deep(pool)
            paths = [a for _, args, _ in seq + deep for a in args if a.startswith("/")]
            longest = max(len(p.encode()) for p in paths)
            self.assertGreater(longest, 3000)
            self.assertTrue(all(len(p.encode()) <= cap for p in paths if not p.endswith("n" * 256)), cap)
            answers = {}
            for op, args, x in deep:
                answers.setdefault(op, []).append(x)
            self.assertTrue(all(x == 0 for x in answers["mkdir"]), answers["mkdir"])
            self.assertIn(-errno.ENOTEMPTY, answers["rmdir"])                       # the bottom directory while it still holds the files
            self.assertIn(-errno.ENAMETOOLONG, answers["create"])                   # a name of 256 bytes
            self.assertEqual(answers["write"], [70000])
            self.assertFalse([n for n in os.listdir(d / "model") if n.startswith("deep")])
            print(f"\n     {len(deep)} deep operations, the longest path {longest} bytes of {cap} allowed")
        finally:
            shutil.rmtree(d, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
