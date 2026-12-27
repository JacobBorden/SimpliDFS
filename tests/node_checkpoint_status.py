"""Exercise the node daemon inside a private Linux PID and network namespace."""

import os
from pathlib import Path
import secrets
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest


class NodeProcess(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        shutil.copy(Path(__file__).resolve().parents[1] / "rbac_policy.yaml", root)
        self.state = root / "probe_state.yaml"

        self.log = root / "logs/probe.log"
        self.console = root / "console"
        env = dict(PATH="/usr/bin:/bin", HOME=str(root),
                   SIMPLIDFS_VAR_DIR=str(root), SIMPLIDFS_CLUSTER_KEY=secrets.token_hex(32))
        self.root = root
        self.env = env

    def start_node(self):
        with self.console.open("wb") as output:
            self.node = subprocess.Popen(
                [NODE, "probe", "50101", "127.0.0.1", "50505"],
                cwd=self.root, env=self.env, stdout=output, stderr=subprocess.STDOUT)
        self.addCleanup(self.stop_node)

    def stop_node(self):
        if self.node.poll() is None:
            self.node.kill()
            self.node.wait()

    def wait_for(self, ready, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.assertIsNone(self.node.poll(), "node exited early")
            if ready():
                return
            time.sleep(0.05)
        self.fail("timed out waiting for checkpoint status")


class CheckpointStartup(NodeProcess):
    def expect_rejection(self):
        self.start_node()
        self.assertEqual(self.node.wait(timeout=5), 1)
        self.assertIn("checkpoint restore failed", self.console.read_text())
        self.assertNotIn("server started", self.log.read_text())

    def test_incomplete_snapshot(self):
        self.state.write_text("files: {data: AQ==}")
        self.expect_rejection()
        self.assertEqual(self.state.read_text(), "files: {data: AQ==}")

    def test_dangling_link_is_not_first_boot(self):
        self.state.symlink_to(self.root / "absent")
        self.expect_rejection()
        self.assertTrue(self.state.is_symlink())

    def test_bad_encoding(self):
        self.state.write_text("files: {data: '!!!'}")
        self.expect_rejection()
        self.assertEqual(self.state.read_text(), "files: {data: '!!!'}")

    def test_first_boot_and_empty_restart(self):
        for _ in range(2):
            self.start_node()
            self.wait_for(lambda: self.log.exists() and
                          "registration attempt completed" in self.log.read_text(), 10)
            self.node.send_signal(signal.SIGTERM)
            self.assertEqual(self.node.wait(timeout=5), 0)
            self.assertTrue(self.state.is_file())
            self.log.unlink()


class CheckpointStatus(NodeProcess):
    def setUp(self):
        super().setUp()
        self.state.write_text('files:\n  empty: ""\n')
        self.start_node()
        self.wait_for(lambda: self.log.exists() and
                      "registration attempt completed" in self.log.read_text(), 10)
        # Block replacement only after startup, leaving the original intact.
        self.original = self.state.rename(self.root / "original")
        self.state.symlink_to(self.original)

    def check_failure(self, phase):
        message = f"{phase} checkpoint failed"
        self.assertIn(message, self.log.read_text())
        self.assertIn(message, self.console.read_text())
        self.assertTrue(self.state.is_symlink())
        self.assertEqual(self.original.read_text(), 'files:\n  empty: ""\n')

    def test_failed_final_save(self):
        self.node.send_signal(signal.SIGTERM)
        self.assertEqual(self.node.wait(timeout=5), 1)
        self.check_failure("final")

    def test_periodic_failure_retries_and_final_save_succeeds(self):
        self.wait_for(lambda: "periodic checkpoint failed" in self.log.read_text(), 40)
        self.check_failure("periodic")
        self.state.unlink()
        self.wait_for(self.state.is_file, 40)
        checkpoint = self.state.read_bytes()
        self.assertIn(b"empty", checkpoint)
        self.state.unlink()
        self.node.send_signal(signal.SIGINT)
        self.assertEqual(self.node.wait(timeout=5), 0)
        self.assertEqual(self.state.read_bytes(), checkpoint)
        self.assertNotIn("final checkpoint failed", self.log.read_text())


if __name__ == "__main__":
    if os.getpid() != 1 or socket.if_nameindex() != [(1, "lo")]:
        sys.exit("Use the isolated unshare command in TESTING_GUIDE.md")
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    NODE = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main(verbosity=2)
