"""A disposable walkthrough; never modifies an existing database."""

from pathlib import Path
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix="kiln-demo-") as root:
    db = str(Path(root) / "db")

    def run(*args):
        print("\n$ kiln", " ".join(args), flush=True)
        subprocess.run([binary, "--db", db, *args], check=True)

    print("KILN / every command reopens the database", flush=True)
    run("put", "user:sample", "First version")
    run("put", "user:sample", "Updated version")
    run("put", "user:demo", "temporary")
    run("delete", "user:demo")
    run("get", "user:sample")
    run("scan", "user:")
    print("\nOld values and tombstones consume space:", flush=True)
    run("stats")
    run("compact")
    print("\nCompaction reclaims those bytes:", flush=True)
    run("stats")
    run("get", "user:sample")
    print("\nTemporary demo database removed on exit.", flush=True)
