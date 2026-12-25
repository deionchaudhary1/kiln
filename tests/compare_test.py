"""Check the comparison contract without depending on machine speed."""
import csv
import io
import subprocess
import unittest


def compare(*args):
    return subprocess.run(["./build/compare", *args], capture_output=True, text=True)


class BenchmarkTests(unittest.TestCase):
    def test_limits(self):
        for args in [(), ("99", "1"), ("100", "0"), ("100001", "2"),
                     ("100", "21"), ("+100", "1"), ("100", "1", "extra")]:
            with self.subTest(args=args):
                run = compare(*args)
                self.assertEqual(run.returncode, 1)
                self.assertFalse(run.stdout)
                self.assertTrue(run.stderr)

    def test_alternating_pairs(self):
        # 101 updates leave key 0 overwritten twice and key 100 untouched.
        run = compare("101", "2")
        self.assertEqual(run.returncode, 0, run.stderr)
        rows = list(csv.DictReader(io.StringIO(run.stdout)))
        order = [("1", "kiln"), ("1", "sqlite"), ("2", "sqlite"), ("2", "kiln")]
        expected = [(r, db, op) for r, db in order
                    for op in ("insert", "overwrite", "get_hit", "get_miss")]
        self.assertEqual([(row["round"], row["engine"], row["operation"]) for row in rows],
                         expected)
        for row in rows:
            self.assertEqual(row["count"], "101")
            self.assertGreater(float(row["ops_per_second"]), 0)
            self.assertGreaterEqual(float(row["p99_us"]), float(row["p50_us"]))
        for r, db in order:
            self.assertRegex(run.stderr, f"round={r} engine={db} verified=101 closed_bytes=[1-9]")


if __name__ == "__main__":
    unittest.main()
