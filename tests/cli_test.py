"""Exercise the compiled CLI, including process death without a destructor."""

import os
from pathlib import Path
import select
import signal
import struct
import subprocess
import zlib
import sys
import tempfile
import unittest

BINARY = str(Path(sys.argv.pop(1)).resolve())


class CliTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="kiln-cli-")
        self.addCleanup(self.temp.cleanup)
        self.db = str(Path(self.temp.name) / "db")

    def run_cli(self, *args):
        return subprocess.run(
            [BINARY, "--db", self.db, *args], capture_output=True, text=True, timeout=10
        )

    def start_shell(self):
        child = subprocess.Popen(
            [BINARY, "--db", self.db, "shell"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, bufsize=1,
        )
        self.addCleanup(self.close_child, child)
        return child

    @staticmethod
    def close_child(child):
        if child.poll() is None:
            child.kill()
        child.wait(timeout=5)
        for stream in (child.stdin, child.stdout, child.stderr):
            stream.close()

    def exchange(self, child, command):
        child.stdin.write(command + "\n")
        child.stdin.flush()
        ready, _, _ = select.select([child.stdout], [], [], 10)
        self.assertTrue(ready, "shell did not acknowledge within 10 seconds")
        return child.stdout.readline()

    def test_round_trip_exit_codes_and_quoting(self):
        self.assertEqual(self.run_cli("get", "missing").returncode, 2)
        self.assertEqual(self.run_cli("put", "a key", 'a "quoted" value').stdout, "OK\n")
        self.assertEqual(self.run_cli("get", "a key").stdout, 'a "quoted" value\n')
        self.assertEqual(self.run_cli("delete", "a key").returncode, 0)
        self.assertEqual(self.run_cli("delete", "a key").returncode, 2)
        self.assertEqual(self.run_cli("put", "", "bad").returncode, 1)
        self.assertEqual(self.run_cli("unknown").returncode, 1)

    def test_page_resume_and_limits(self):
        self.assertEqual(self.run_cli("put-many", "a 1", "", "a 2", "b", "x", "y").returncode, 0)
        self.assertEqual(self.run_cli("scan-page", "1", "a").stdout, '"a 1" ""\nNEXT "a 1"\n')
        self.assertEqual(self.run_cli("scan-page", "1", "a", "a 1").stdout, '"a 2" "b"\n')
        for bad in ["0", "-1", "4097", "1x", "18446744073709551616"]:
            self.assertEqual(self.run_cli("scan-page", bad).returncode, 1)
        self.assertEqual(self.run_cli("scan-page", "1", "a", "x").returncode, 1)

    def test_shell_quotes_errors_and_empty_values(self):
        result = subprocess.run(
            [BINARY, "--db", self.db, "shell"],
            input='put "a key" "a value"\nget "a key"\nput empty ""\n'
                  'put bad "unterminated\nget empty\nscan "a "\nquit\n',
            capture_output=True, text=True, timeout=10,
        )
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, 'OK\na value\nOK\n\n"a key" "a value"\n')
        self.assertIn("unterminated", result.stderr)

    def test_acknowledged_writes_survive_sigkill(self):
        # Keep one process open; kill it immediately after an observed acknowledgement.
        for epoch in range(3):
            child = self.start_shell()
            for i in range(8):
                self.assertEqual(self.exchange(child, f"put epoch:{epoch}:{i} persisted"), "OK\n")
            if epoch == 1:
                self.assertEqual(self.exchange(child, "delete epoch:0:0"), "OK\n")
                self.assertEqual(self.exchange(child, "compact"), "OK\n")
            os.kill(child.pid, signal.SIGKILL)
            self.assertEqual(child.wait(timeout=5), -signal.SIGKILL)
            self.assertEqual(self.run_cli("get", f"epoch:{epoch}:7").stdout, "persisted\n")
        self.assertEqual(self.run_cli("get", "epoch:0:0").returncode, 2)
        self.assertIn("keys: 23\n", self.run_cli("stats").stdout)

    def test_corrupt_member_in_complete_batch_is_never_repaired(self):
        def frame(magic, body):
            prefix = struct.pack("<4sII", magic, len(body), zlib.crc32(body))
            return prefix + struct.pack("<I", zlib.crc32(prefix)) + body

        self.assertEqual(self.run_cli("put", "anchor", "safe").returncode, 0)
        log = Path(self.db) / "data.log"
        anchor = log.read_bytes()
        member = frame(b"KLN1", struct.pack("<BI", 1, 1) + b"kv")
        tombstone = frame(b"KLN1", struct.pack("<BI", 2, 1) + b"k")
        # A valid outer checksum cannot legitimize a delete carrying a value.
        bad_delete = frame(b"KLN1", struct.pack("<BI", 2, 1) + b"kv")
        damaged = anchor + frame(b"KLB2", member + bad_delete)
        log.write_bytes(damaged)
        self.assertIn("invalid operation", self.run_cli("scan").stderr)
        self.assertEqual(log.read_bytes(), damaged)
        for bad in (b"?", member[:-1], member[:-1]+b"x", tombstone,
                    frame(b"KLB1", member), member * 4096):
            with self.subTest(size=len(bad)):
                damaged = anchor + frame(b"KLB1", member + bad)
                log.write_bytes(damaged)
                result = self.run_cli("scan")
                self.assertEqual(result.returncode, 1)
                self.assertIn("corrupt log", result.stderr)
                self.assertEqual(log.read_bytes(), damaged)

    def test_mixed_batch_after_kill_and_compaction(self):
        self.assertEqual(self.run_cli("put-many", "old", "v", "live", "x").returncode, 0)
        for tail in [("put", "a"), ("delete",), ("bad", "arg"), ("delete", "")]:
            self.assertEqual(self.run_cli("batch", "delete", "old", *tail).returncode, 1)
        self.assertEqual(self.run_cli("get", "old").stdout, "v\n")
        child = self.start_shell()
        command = 'batch delete old put old "" delete absent put live new delete live put "new key" delete'
        self.assertEqual(self.exchange(child, command), "OK\n")
        child.kill()
        child.wait(timeout=5)
        expected = '"new key" "delete"\n"old" ""\n'
        self.assertEqual(self.run_cli("scan").stdout, expected)
        self.assertIn("records: 8\n", self.run_cli("stats").stdout)
        self.assertEqual(self.run_cli("compact").returncode, 0)
        self.assertEqual(self.run_cli("scan").stdout, expected)
        self.assertIn("records: 2\n", self.run_cli("stats").stdout)

    def test_batch_survives_kill_after_one_acknowledgement(self):
        self.assertEqual(self.run_cli("put-many", "a", "wrong", "orphan").returncode, 1)
        self.assertEqual(self.run_cli("put-many", "a", "wrong", "", "bad").returncode, 1)
        self.assertEqual(self.run_cli("get", "a").returncode, 2)
        child = self.start_shell()
        self.assertEqual(self.exchange(child, 'put-many a first "b key" "" a last'), "OK\n")
        child.kill()
        self.assertEqual(child.wait(timeout=5), -signal.SIGKILL)
        self.assertEqual(self.run_cli("scan").stdout, '"a" "last"\n"b key" ""\n')
        self.assertIn("records: 3\n", self.run_cli("stats").stdout)

    def test_process_lock_survives_compaction(self):
        child = self.start_shell()
        self.assertEqual(self.exchange(child, "put held value"), "OK\n")
        for command in ("get", "compact"):
            args = (command, "held") if command == "get" else (command,)
            result = self.run_cli(*args)
            self.assertEqual(result.returncode, 1)
            self.assertIn("lock", result.stderr)
        self.assertEqual(self.exchange(child, "compact"), "OK\n")
        self.assertEqual(self.run_cli("get", "held").returncode, 1)
        self.close_child(child)
        self.assertEqual(self.run_cli("get", "held").stdout, "value\n")


if __name__ == "__main__":
    unittest.main(verbosity=2)
