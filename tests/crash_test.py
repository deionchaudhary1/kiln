"""Kill only disposable test processes and check every recovered key."""
import argparse
import collections
import os
from pathlib import Path
import random
import signal
import subprocess
import tempfile

BEFORE = ("open", "first-record", "before-file-sync", "before-rename")
AFTER = ("after-rename", "before-directory-sync", "after-directory-sync")


def run(rounds, seed):
    randomizer = random.Random(seed)
    phases = list(BEFORE + AFTER)
    counts = collections.Counter()
    model = {"anchor": "stable", "empty": ""}
    with tempfile.TemporaryDirectory(prefix="kiln-crash-") as root:
        directory = Path(root) / "db"

        def shell(binary, commands, phase=""):
            return subprocess.run(
                [binary, "--db", str(directory), "shell"],
                input="\n".join(commands) + "\n", capture_output=True,
                text=True, timeout=15, env={**os.environ, "KILN_TEST_CRASH": phase},
            )

        for i in range(rounds):
            if i % len(phases) == 0:
                randomizer.shuffle(phases)
            phase = phases[i % len(phases)]
            commands = ['put anchor stable', 'put empty ""'] if not i else []
            key = f"k{randomizer.randrange(32)}"
            if key in model and randomizer.randrange(3) == 0:
                commands.append(f"delete {key}")
                del model[key]
            else:
                value = f"v{i}-{randomizer.getrandbits(32)}"
                commands.append(f"put {key} {value}")
                model[key] = value
            # Make old and compacted logs physically distinguishable every round.
            commands.append("put anchor stable")
            result = shell("./build/crash_cli", commands + ["compact"], phase)
            if (result.returncode != -signal.SIGKILL or result.stderr or
                    result.stdout != "OK\n" * len(commands)):
                raise RuntimeError(f"phase {phase}, round {i}: {result}")
            if (directory / "compact.tmp").exists() != (phase in BEFORE):
                raise RuntimeError(f"wrong rename state at {phase}, round {i}")
            check = shell("./build/kiln", ["scan", "stats"], phase)
            expected = [f'"{k}" "{v}"' for k, v in sorted(model.items())]
            lines = check.stdout.splitlines()
            if (check.returncode or check.stderr or lines[:len(model)] != expected):
                raise RuntimeError(f"bad recovery at {phase}, round {i}: {check}")
            stats = dict(line.split(": ") for line in lines[len(model):])
            if (int(stats["keys"]) != len(model) or int(stats["recovered_tail_bytes"])
                    or (int(stats["records"]) == len(model)) != (phase in AFTER)):
                raise RuntimeError(f"unexpected log at {phase}, round {i}: {stats}")
            counts[phase] += 1
        # A normal binary must never react to the crash test environment variable.
        final = shell("./build/kiln", ["compact", "scan"], "before-rename")
        if final.returncode or final.stderr or final.stdout.splitlines() != ["OK", *expected]:
            raise RuntimeError("final compaction failed")
    print(f"PASS {rounds} process crashes, seed {seed}, {dict(counts)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=14)
    parser.add_argument("--seed", type=int, default=4123)
    options = parser.parse_args()
    if options.rounds < 7:
        parser.error("Use at least seven rounds to cover every phase")
    run(options.rounds, options.seed)
