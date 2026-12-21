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
