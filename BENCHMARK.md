# Recovery and latency measurements

## Compaction interrupted by process death

Run `make crash-test`. The long run passed 2,100 consecutive crash-and-reopen rounds with seed 4123 on macOS. Each group of seven rounds shuffles these points once.

| Interrupted immediately after | Expected authoritative log | Checks passed |
|---|---|---:|
| Opening the temporary file | Original | 300 |
| Writing its first record | Original | 300 |
| Writing its last record, before file sync | Original | 300 |
| File sync, before rename | Original | 300 |
| Rename, before switching descriptors | Replacement | 300 |
| Switching the index, before directory sync | Replacement | 300 |
| Directory sync | Replacement | 300 |

The [harness](tests/crash_test.py) updates or deletes a seeded random key in a disposable database, writes a repeated anchor value, and checks that every mutation received an acknowledgment before SIGKILL. A separate process reopens the same directory using the normal CLI. It checks a sorted scan against the complete reference map, checks the expected temporary file and record count, and rejects any unexpected tail repair. The anchor overwrite ensures that old and new log sizes differ. An empty value stays live throughout the workload.

Only the test build links the [kill hook](tests/crash_hook.cpp). The normal binary runs a final compaction with the trigger set to confirm that its behavior is unaffected. The OS and disk cache survive a process kill. This experiment cannot establish power-loss durability or handling of arbitrary failed system calls.

## Point operations on one local machine

Run `make benchmark` or choose a size from 100 to 1,000,000 with `make benchmark KEYS=10000`. Each invocation uses an isolated temporary directory. One local run used Apple Clang 17, C++17, -O2, arm64 macOS 15.6.1. Storage synchronization remained enabled throughout, including F_FULLFSYNC after fsync on every put.

| Operation | Count | Operations/s | Median (µs) | p99 (µs) |
|---|---:|---:|---:|---:|
| Insert | 1,000 | 275.86 | 3,940.29 | 4,281.21 |
| Overwrite | 1,000 | 285.32 | 3,149.21 | 4,648.50 |
| Random read hit | 1,000 | 363,923 | 1.83 | 3.33 |
| Read miss | 1,000 | 5,063,291 | 0.17 | 0.21 |

The [benchmark](scripts/benchmark.cpp) uses a single thread and one long-lived store for all four phases. Keys are 12 bytes and values are 128 bytes. Inserts use sequential keys, overwrites cycle over 100 keys, and random reads use seed 2026. Successful reads verify the expected value. Misses stop at the in-memory index. The OS cache stays warm. Timings include API overhead and read validation. The throughput loop also includes two clock reads and sample collection per operation, which matters for fast misses.

Reopening the 2,000-record log took 3.91 ms. Compaction took 5.16 ms and reduced 322,000 bytes to 161,000 bytes. Every value was checked after compaction. These are single-run observations on a small dataset. Device timing, larger datasets and concurrent workloads may give very different results.

## SQLite comparison

SQLite had higher throughput for writes and successful reads on this machine. Kiln answered misses faster because it can stop at its in-memory key index. A successful Kiln read fetches the record and checks its checksum. The write gap warrants a separate investigation of time spent waiting for synchronization.

| Operation | Engine | Ops/s | p50 (µs) | p99 (µs) |
|---|---|---:|---:|---:|
| Insert | Kiln | 259 | 3,973.13 | 6,035.46 |
| Insert | SQLite | 3,571 | 242.15 | 800.94 |
| Overwrite | Kiln | 268 | 3,819.15 | 6,005.62 |
| Overwrite | SQLite | 3,138 | 249.56 | 712.13 |
| Read hit | Kiln | 236,528 | 1.813 | 10.917 |
| Read hit | SQLite | 548,311 | 1.438 | 16.896 |
| Read miss | Kiln | 6,321,809 | 0.105 | 0.167 |
| Read miss | SQLite | 706,656 | 1.292 | 2.083 |

Each column reports the median of four per-round measurements on arm64 macOS 15.6.1, Apple Clang 17 with -O2 and SQLite 3.43.2. [Raw CSV](benchmarks/macos.csv) · [Reopen checks and file sizes](benchmarks/macos.log) · [Comparison driver](scripts/compare.cpp)

### Run it

The optional comparison needs the SQLite 3 development headers and library. Run from the project root.

```sh
make compare-test
make -s compare KEYS=1000 ROUNDS=4 > build/results.csv 2> build/checks.log
```

The driver accepts 100 to 100,000 keys and 1 to 20 rounds. Each pair uses fresh directories, and the first engine alternates. One thread runs four phases of 1,000 operations each in the recorded run. Sequential inserts use 12-byte keys and 128-byte values. Overwrites cycle over 100 keys, changing the payload every time. Both engines receive the same precomputed random hit sequence (seed 2026) and sequential absent keys. Reads use warm caches and include value checks. The same clock and sample collection overhead applies to both, which matters for short operations.

Kiln uses its normal fsync and macOS F_FULLFSYNC path. SQLite uses a WITHOUT ROWID table, prepared statements, WAL, synchronous=FULL, fullfsync=ON and one autocommit upsert per write. The harness checks the SQLite settings. These settings align transaction boundaries but cannot establish equivalent hardware flush behavior or power-loss guarantees.

Opening, closing and verification are outside the timers. All eight reopens returned exactly the expected key count and values. After close the files totaled 322,000 bytes for Kiln and 212,992 for SQLite in each round. Kiln retains old versions until compaction. SQLite can checkpoint on close. These file lengths exclude transient space and filesystem allocation overhead. A small single-threaded run cannot predict performance on different hardware or under concurrent load.

## Atomic batch throughput

Run `make batch-benchmark`. The [driver](scripts/batch_benchmark.cpp) inserts the same 512 distinct 12-byte keys with 128-byte values for each configuration. It rotates the order across three rounds, starts each measurement with an empty store, and checks all keys, values, counts and file lengths after reopening. The timer includes encoding, writes, synchronization and index updates. Group preparation, startup, closing and verification are outside the timer.

| Keys per call | Acknowledgements | Median keys/s | Median of mean call times | Log bytes |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 512 | 266 | 3.76 ms | 82,432 |
| 8 | 64 | 2,041 | 3.92 ms | 83,456 |
| 64 | 8 | 17,090 | 3.74 ms | 82,560 |

[Raw results](benchmarks/batch-macos.csv) from one arm64 macOS machine with synchronization enabled. Single puts use the ordinary API. Each batch pays for one synchronization sequence and a 16-byte outer header. The 64-key case ranged from 11,945 to 17,202 keys/s with just eight calls per round. Callers must have enough writes ready to group together. The benchmark omits any wait to fill batches, so the throughput gain does not establish lower request latency. These measurements use different transaction boundaries from the SQLite comparison.
