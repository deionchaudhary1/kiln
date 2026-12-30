# Kiln

A small, inspectable C++17 storage engine. Persist key-value pairs, kill the process, reopen the database, and see how checksums, recovery, locking, and compaction work together.

Kiln keeps keys and offsets in an ordered in-memory index. Reads share a lock. Mutations and compaction take exclusive ownership, and the log itself is the recovery history. The file format fits on [one page](ARCHITECTURE.md).

**Recovery experiment** — All 2,100 injected process crashes preserved the acknowledged map across seven internal compaction boundaries. [Reproduce the experiment and latency benchmark](BENCHMARK.md).

**SQLite comparison** — [Four paired rounds](BENCHMARK.md#sqlite-comparison) measured write and read latency and verified every value after reopening. SQLite led on write and read-hit throughput. Kiln answered missing keys faster in this local workload.

## Run

Requires a C++17 compiler, Make, and macOS or Linux. Python 3 is used only for the demo and integration tests. The optional SQLite comparison also needs SQLite development headers and the library. The GitHub Actions workflow targets Linux and macOS.

```sh
git clone https://github.com/deionchaudhary1/kiln.git
cd kiln
make
make demo
make test
```

Use a persistent database:

```sh
./build/kiln --db ./data put user:demo "Learning storage systems"
./build/kiln --db ./data get user:demo
./build/kiln --db ./data scan user:
./build/kiln --db ./data stats
./build/kiln --db ./data compact
./build/kiln --db ./data shell
```

In the shell, use double quotes for spaces or empty values. `quit` or EOF exits. The database directory is created automatically; its parent directory must already exist. A missing key returns exit code 2, errors return 1, and successful commands return 0. Shell errors are printed and the shell continues.

## Atomic batches

```sh
./build/kiln --db ./data put-many user:1 Ada user:2 Lin user:3 Jo
./build/kiln --db ./data scan user:
```

The C++ API accepts `store.put_many({{"a", "first"}, {"b", "second"}})`. One acknowledgement covers the entire batch. An interrupted final batch rolls back as a unit if its frame is incomplete. A complete corrupt frame stops recovery. Later entries win on repeated keys. Use 1 to 4,096 pairs with up to 16 MiB of encoded members. Single-key operations retain the original format. **Older binaries cannot open logs containing batch frames.**

To move a key in one synchronized write, use `./build/kiln --db ./data batch delete queued:1 put sent:1 ok` or `store.write_batch({{"queued:1", std::nullopt}, {"sent:1", "ok"}})`. A delete of an absent key still appends a tombstone. An empty string stores a live value. This operation is unconditional, even if the source is missing. The same byte and operation limits apply. Put-only batches keep the KLB1 format. **Any batch containing a delete requires a KLB2-capable reader.**

[Batch measurements](BENCHMARK.md#atomic-batch-throughput) compare the same 512 keys at three group sizes.

## What is implemented

- Append-only binary log with independent CRC32 checksums for headers and payloads. Headers include a format version and bounded lengths.
- File synchronization before acknowledging each put or deletion. macOS additionally requests `F_FULLFSYNC`.
- Replay on open, truncation of incomplete final records, and explicit errors for complete corrupt records. Reads and compaction also validate checksums.
- A sorted in-memory index of keys and disk offsets. Values stay on disk and are read on demand; prefix scans return materialized results.
- Compaction writes only live values into a temporary file, synchronizes it, renames it over the old log, then synchronizes the directory.
- A separate process lock that survives log replacement, and a shared mutex allowing simultaneous readers within one instance.
- A store enters a failed state after uncertain mutation I/O and requires reopening. A failed write may have persisted; retry semantics matter.

This is a single-log, Bitcask-inspired design, with an ordered index rather than a hash table. It is not an LSM tree. Startup replays the log; all live keys must fit in memory. Compaction pauses other operations. Transactions spanning multiple calls, replication, snapshots and a network server are outside the current design.

## Verification

```sh
make test       # C++ engine suite plus subprocess CLI integration tests
make crash-test # 2,100 process terminations and reference-map checks
make benchmark  # 1,000 keys with synchronized writes
make batch-benchmark  # single puts and atomic batches of 8 and 64
make compare    # optional paired runs against SQLite
make sanitize   # same engine suite under AddressSanitizer + UndefinedBehaviorSanitizer
```

The tests check basic mutations, binary data, validation, sorted scans, process ownership, every possible truncation boundary in a record, byte flips across a complete record, corruption detected while open, compaction, stale temporary files, a seeded reference-model workload across reopen cycles, and concurrent threads. CLI tests kill the owning process with `SIGKILL` after acknowledgements, then verify the acknowledged values and deletion survive. They also verify lock ownership across compaction.

Process termination and synthetic torn records are tested. Sudden power loss and physical disk failures remain untested. Persistence ultimately depends on the filesystem and device honoring synchronization requests. Use this as an educational engine, not the sole copy of valuable data.

## Read the code

| File | What to study |
| --- | --- |
| `include/kiln/store.hpp` | Public contract and key-to-offset index |
| `src/store.cpp` | Record codec, recovery, synchronization, locking, compaction |
| `src/main.cpp` | CLI and quoted shell arguments |
| `tests/store_test.cpp` | Reference model, torn records, corruption, thread concurrency |
| `tests/cli_test.py` | Actual process death and ownership checks |
| [ARCHITECTURE.md](ARCHITECTURE.md) | Format, invariants, tradeoffs, failure boundaries |
| [LEARNING.md](LEARNING.md) | Guided experiments and extensions to implement yourself |

## Read a large prefix in pages

`scan-page LIMIT [PREFIX [AFTER]]` returns up to 4,096 rows and 16 MiB of key
and value bytes per call. Use the quoted key after `NEXT` as the exclusive
cursor on the next call with the same prefix. Use an empty prefix for all keys.
No NEXT line means the prefix is exhausted. The original scan command is unchanged.

The C++ API returns `ScanPage{rows, next}` from `store.scan_page(prefix, limit, after)`.
Each page holds a shared lock only while reading it. A cursor survives deletes,
reopen and compaction. Later inserts behind it are skipped and later keys can
change. Use a single scan when you need one consistent view. The byte limit
excludes container overhead and the cursor. Try the [hands-on lab](LEARNING.md#lab-resume-a-prefix-scan-after-compaction-20-minutes).
