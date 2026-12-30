# SPDX-License-Identifier: MIT
"""Exercise the command contract across isolated, disposable processes."""

import concurrent.futures
import hashlib
import os
from pathlib import Path
import signal
import stat
import subprocess
import sys
import tempfile
import unittest

CLI, FAULTS = sys.argv[1:3]
LIMIT = 16 * 1024 * 1024


def digest(data):
    return hashlib.sha256(data).hexdigest()


def invoke(root, op, key, data=b"", fault=None):
    env = os.environ.copy()
    if fault:
        env["SIMPLIDFS_TEST_FAULT"] = fault
    return subprocess.run(
        [FAULTS if fault else CLI, op, str(root), key],
        input=data, capture_output=True, env=env, timeout=20,
    )


class ImmutableObject(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.data = b"x\0z"
        self.key = digest(self.data)

    def put(self, data, fault=None):
        result = invoke(self.root, "put", digest(data), data, fault)
        self.assertEqual(result.stdout, b"")
        self.assertEqual(result.returncode, 0, result.stderr)

    def get(self, data):
        result = invoke(self.root, "get", digest(data))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, data)

    def rejected(self, op, key, data=b"", fault=None):
        result = invoke(self.root, op, key, data, fault)
        self.assertEqual(result.stdout, b"")
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_process_restart_empty_binary_and_duplicate(self):
        for data in (b"", self.data, bytes(range(256)) * 512):
            with self.subTest(size=len(data)):
                self.rejected("get", digest(data))
                self.put(data)
                self.get(data)
                before = (self.root / digest(data)).stat()
                self.assertEqual(stat.S_IMODE(before.st_mode), 0o400)
                self.put(data)
                self.assertEqual((self.root / digest(data)).stat().st_ino,
                                 before.st_ino)
                self.get(data)
        self.assertEqual(len(list(self.root.iterdir())), 3)

    def test_name_and_digest_validation(self):
        for key in ("", self.key.upper(), self.key[1:], "../" + self.key[3:],
                    "g" * 64, self.key + "0"):
            with self.subTest(key=key):
                self.rejected("put", key, self.data)
                self.rejected("get", key)
        self.rejected("put", self.key, b"different")
        self.assertEqual(list(self.root.iterdir()), [])
        self.put(self.data)
        self.rejected("put", self.key, b"different")
        self.get(self.data)

    def test_size_limit(self):
        data = b"a" * LIMIT
        self.put(data)
        self.get(data)
        too_large = data + b"!"
        self.rejected("put", digest(too_large), too_large)
        path = self.root / digest(too_large)
        self.assertFalse(path.exists())
        path.write_bytes(too_large)
        self.rejected("get", digest(too_large))

    def test_corrupt_or_indirect_objects_are_never_used_or_replaced(self):
        target = self.root / self.key
        other = self.root / "other"
        other.write_bytes(self.data)
        for mode in ("corrupt", "symlink", "pipe", "directory"):
            with self.subTest(mode=mode):
                if mode == "corrupt":
                    target.write_bytes(b"y\0z")
                elif mode == "symlink":
                    target.symlink_to(other)
                elif mode == "pipe":
                    os.mkfifo(target)
                else:
                    target.mkdir()
                before = target.lstat()
                self.rejected("get", self.key)
                self.rejected("put", self.key, self.data)
                self.assertEqual(target.lstat().st_ino, before.st_ino)
                if mode == "corrupt":
                    self.assertEqual(target.read_bytes(), b"y\0z")
                if mode == "directory":
                    target.rmdir()
                else:
                    target.unlink()
        self.assertEqual(other.read_bytes(), self.data)
        self.assertEqual(list(self.root.iterdir()), [other])

    def test_rejects_untrusted_or_missing_directory(self):
        original = self.root
        for mode in ("missing", "symlink", "writable"):
            with self.subTest(mode=mode):
                self.root = original / mode
                if mode == "symlink":
                    self.root.symlink_to(original)
                    result = invoke(str(self.root) + "/", "put", self.key, self.data)
                    self.assertEqual(result.returncode, 1, result.stderr)
                elif mode == "writable":
                    self.root.mkdir()
                    self.root.chmod(0o777)
                self.rejected("put", self.key, self.data)
                self.rejected("get", self.key)
                self.assertFalse((self.root / self.key).exists())

    def test_simultaneous_writers(self):
        data = bytes(range(256)) * 2048
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as workers:
            futures = [workers.submit(self.put, data) for _ in range(24)]
            for future in futures:
                future.result()
        self.assertEqual(list(self.root.iterdir()), [self.root / digest(data)])
        self.get(data)

    def test_duplicate_does_not_write_another_copy(self):
        self.put(self.data)
        self.put(self.data, "full")
        self.get(self.data)

    def test_read_errors_never_output_partial_data(self):
        self.rejected("put", self.key, self.data, "stdin")
        self.rejected("get", self.key)
        self.put(self.data)
        for fault in ("read-error", "eof", "growth"):
            with self.subTest(fault=fault):
                self.rejected("get", self.key, fault=fault)
        result = invoke(self.root, "get", self.key, fault="read-retry")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, self.data)

    def test_usage_and_output_failure(self):
        result = invoke(self.root, "delete", self.key)
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, b"")
        self.put(self.data)
        with open("/dev/full", "wb") as sink:
            result = subprocess.run([CLI, "get", str(self.root), self.key],
                                    stdout=sink, stderr=subprocess.PIPE, timeout=5)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.get(self.data)

    def test_partial_write_and_interruption_are_retried(self):
        self.put(self.data, "short")
        self.get(self.data)
        self.put(b"interrupted", "interrupted")
        self.get(b"interrupted")

    def test_failed_write_or_sync_cannot_expose_an_object(self):
        self.put(b"previous")
        for fault in ("full", "zero", "wrong-bytes", "file-sync", "close", "link"):
            with self.subTest(fault=fault):
                self.rejected("put", self.key, self.data, fault)
                self.rejected("get", self.key)
                self.get(b"previous")
                self.assertEqual(len(list(self.root.iterdir())), 1)
        self.put(self.data)
        self.get(self.data)

    def test_directory_sync_failure_is_uncertain_and_retryable(self):
        self.rejected("put", self.key, self.data, "directory-sync")
        self.get(self.data)
        self.rejected("put", self.key, self.data, "directory-sync")
        self.put(self.data)
        self.get(self.data)
        self.assertEqual(len(list(self.root.iterdir())), 1)

    def test_kill_before_and_after_atomic_publication(self):
        self.put(b"previous")
        for phase in ("before", "after"):
            with self.subTest(phase=phase):
                result = invoke(self.root, "put", self.key, self.data, phase)
                self.assertEqual(result.returncode, -signal.SIGKILL, result.stderr)
                self.assertEqual(result.stdout, b"")
                self.get(b"previous")
                if phase == "before":
                    self.rejected("get", self.key)
                else:
                    self.get(self.data)
        self.put(self.data)
        self.get(self.data)
        self.get(b"previous")

    def test_verify_command(self):
        for data in (b"", self.data, bytes(range(256)) * 64):
            with self.subTest(size=len(data)):
                key = digest(data)
                self.rejected("verify", key)
                self.put(data)
                result = invoke(self.root, "verify", key)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, b"")
        corrupt = self.root / digest(b"corrupt-me")
        corrupt.write_bytes(b"wrong-bytes")
        self.rejected("verify", corrupt.name)
        link = self.root / digest(b"symlink-me")
        link.symlink_to(self.root / self.key)
        self.rejected("verify", link.name)

    def test_prune_pending_removes_only_stale_regular_pending_files(self):
        import time
        self.put(self.data)
        stale = self.root / ".pending-stale-1"
        fresh = self.root / ".pending-fresh-2"
        future = self.root / ".pending-future-3"
        pending_link = self.root / ".pending-link-4"
        pending_dir = self.root / ".pending-dir-5"
        for path in (stale, fresh, future):
            path.write_bytes(b"partial")
        now = time.time()
        os.utime(stale, (now - 120, now - 120))
        os.utime(fresh, (now, now))
        os.utime(future, (now + 600, now + 600))
        pending_link.symlink_to(self.root / self.key)
        pending_dir.mkdir()
        # Reject invalid minAge values
        for bad in ("", "-1", "+1", "01", "abc"):
            res = invoke(self.root, "prune-pending", bad)
            self.assertEqual(res.returncode, 2, bad)
        res = invoke(self.root, "prune-pending", "60")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stdout, b"1\n")
        self.assertFalse(stale.exists())
        self.assertTrue(fresh.exists())
        self.assertTrue(future.exists())
        self.assertTrue(pending_link.is_symlink())
        self.assertTrue(pending_dir.is_dir())
        self.get(self.data)
        # Age 0 cleans fresh but still preserves future, symlink, dir, and committed digest.
        res2 = invoke(self.root, "prune-pending", "0")
        self.assertEqual(res2.returncode, 0, res2.stderr)
        self.assertEqual(res2.stdout, b"1\n")
        self.assertFalse(fresh.exists())
        self.assertTrue(future.exists())
        self.assertTrue(pending_link.is_symlink())
        self.assertTrue(pending_dir.is_dir())
        self.get(self.data)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]], verbosity=2)
