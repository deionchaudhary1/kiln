# Storage engine lab

These exercises accompany an AI-assisted implementation. Predict the observable result before running each experiment.

## 1. Trace a record by hand — 45 minutes

```sh
make
./build/kiln --db ./data put a hello
hexdump -C ./data/data.log
```

Use the format table in `ARCHITECTURE.md` to find the header, operation byte, key length, key, and value. Predict the log size before running `stats`. Overwrite `a`, delete it, reopen, and explain why neither old record can simply be ignored during replay.

Checkpoint: explain which information is persisted, which information is rebuilt, and why empty values differ from missing keys.

## 2. Break the ordering in a disposable copy — 1 hour

Move the acknowledgement before synchronization in a separate experiment, then examine why a process-kill test can still pass: the operating system can retain dirty pages after a process dies. Explain what additional fault model is needed to evaluate power-loss durability. Restore the original order.

Checkpoint: explain why passing `SIGKILL` tests does not establish power-loss safety, and why an unacknowledged write may appear after recovery.

## 3. Own the recovery tests — 1–2 hours

Read `all_truncated_tails` and `corrupt_records_fail_closed` in `tests/store_test.cpp`. Add a three-record fixture, corrupt its middle record, and verify that open reports an error without discarding later bytes. Add a torn tombstone fixture and predict whether the key should survive.

Checkpoint: explain how the header checksum prevents a corrupted length field from masquerading as an ordinary incomplete append.

## 4. Build a measured benchmark — 2–3 hours

Extend `scripts/benchmark.cpp` with additional workloads and fixed seeds. Use one long-lived Store instance; invoking the CLI once per operation primarily measures process launch and recovery.

Measure new-key puts, repeated updates to a small key set, successful and missing gets, reopen time, and compaction time/bytes reclaimed. Report dataset size, key/value sizes, warm versus cold cache, compiler flags, OS, and whether synchronization is enabled. Start with 1,000 operations because per-write flushes can be slow. Do not silently disable synchronization to improve throughput.

Checkpoint: explain why p50 and p99 latency tell different stories, and why a fast buffered-write result cannot be compared directly with a synchronized-write result.

## 5. Implement one substantial extension — 1–2 weekends

Choose one, write its correctness contract first, then implement and verify it:

| Extension | Engineering question | Required evidence |
| --- | --- | --- |
| Deterministic I/O fault injection | What happens after a short write, disk-full error, failed sync, or failed rename? | Fail each boundary and compare recovered state with the documented allowed outcomes |
| Conditional writes | Where would you check a precondition before appending? | Race two writers and show that only one succeeds |
| Segmented logs | How do reads and recovery identify a value across multiple files? | Recovery and compaction tests across rotation boundaries and interrupted metadata updates |
| Compare-and-swap | How do you support an atomic read-modify-write operation? | Contending threads cannot overwrite a value after its expected version changed |

The crash harness kills the process at seven boundaries. Extend coverage to failed system calls by introducing a narrow file-I/O interface. Make the fake implementation choose exactly which call fails.

## What you should be able to explain

- Why an append-only file can act as both database and recovery log.
- Why a process lock and a thread mutex solve different problems.
- Why locking the log file itself is insufficient when compaction replaces it.
- Why a synchronized temporary file still needs rename and directory synchronization.
- What the last write can mean when synchronization returns an error.
- Which tradeoff changes if keys no longer fit in memory.
- Which guarantees you actually tested and which remain assumptions.

Keep an experiment journal with failing commands, fixes, and measured results. A precise account of a failure you investigated is stronger interview material than an unmeasured throughput claim.

## Lab: resume a prefix scan after compaction (20 minutes)

Predict the second page before you run the last command. Use a fresh temporary store.

```sh
work=$(mktemp -d)
./build/kiln --db "$work" put-many p1 one p2 two p4 four q1 other
./build/kiln --db "$work" scan-page 2 p
./build/kiln --db "$work" delete p2
./build/kiln --db "$work" put-many p0 zero p3 three
./build/kiln --db "$work" compact
./build/kiln --db "$work" scan-page 2 p p2
```

The first page ends with NEXT "p2". The second returns p3 and p4 with no cursor.
Trace `upper_bound` in `Store::scan_page`. Why does the deleted key still work?
Why is p0 absent? Draw the old and new offsets to see why a disk offset would fail here.

Change the page size to one. Compare against `scan p` on an unchanged store.
Then read `paged_scan` in the engine tests. Explain why two 8 MiB values need
two pages even with a limit of two. As an independent exercise, add a randomized
page-size test that compares the concatenated results with an ordered reference map.

## Move a key in one durable write

Predict the live keys and record count at each reopen. Use a new store after building the CLI.

```sh
work=$(mktemp -d)
./build/kiln --db "$work" put queued:1 pending
./build/kiln --db "$work" batch delete queued:1 put sent:1 ok delete missing put sent:1 ""
./build/kiln --db "$work" scan ""
./build/kiln --db "$work" stats
./build/kiln --db "$work" compact
./build/kiln --db "$work" stats
```

The scan returns only `"sent:1" ""`. All four operations were logged, including the absent delete. Compaction reduces five records to one. Trace `commit_batch` and `recover` in [store.cpp](src/store.cpp). Which lock prevents a reader from observing half a move? Which checksum covers all four members?

Find `check_batch_tears` in [the engine tests](tests/store_test.cpp). Predict the state if the last byte is missing, then if it is present but flipped. The first case recovers only the pending key. The second must reject the corrupt log. Explain why a caller that loses the acknowledgement cannot assume either outcome.
