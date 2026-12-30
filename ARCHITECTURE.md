# Architecture

## The write path

```text
put(key, value)
  -> acquire exclusive lock
  -> validate and encode record
  -> pwrite until the complete record is appended
  -> fsync (+ F_FULLFSYNC on macOS)
  -> update key-to-offset index
  -> return success
```

The exclusive lock covers synchronization and index publication. Gets, prefix scans and statistics use a shared lock for the entire operation. Concurrent readers use positional reads, so they share no seek position. A long scan can delay a writer. The standard shared mutex gives no portable fairness guarantee. Other operations see the complete preceding state or the complete following state. A get followed by a put is still two separate operations: read-modify-write is not atomic.

Keys and offsets live in a `std::map`; values live only in the log. Lookup is O(log K) index work plus reading and checking the selected record. Append is O(record bytes), excluding device synchronization; updating the index is O(log K). Startup is O(log bytes) scanning plus O(log K) per replayed mutation. Compaction reads live records and writes a replacement while blocking all other operations. A prefix scan takes O(log K) to locate the first key, then reads all matching records and materializes them in memory.

## Version 1 record format

All integers are unsigned little endian. All sizes are bytes. CRC32 uses the reflected IEEE polynomial `0xedb88320`, initial value `0xffffffff`, and final XOR `0xffffffff`.

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | ASCII `KLN1` (magic and format version) |
| 4 | 4 | Payload length, at most 16 MiB |
| 8 | 4 | CRC32 of the entire payload |
| 12 | 4 | CRC32 of header bytes 0–11 |
| 16 | 1 | Operation: 1 = put, 2 = delete |
| 17 | 4 | Key length, at least 1 |
| 21 | key length | Key bytes |
| following | remaining payload | Value bytes; empty for delete |

The header checksum matters: without it, a corrupted length could look like an incomplete trailing record, causing recovery to discard complete data. Header validation happens before trusting that length. CRC32 detects accidental corruption; it provides no authentication against intentional modification.

There is no separate WAL. The append-only log is the authoritative database and supplies the recovery history. A delete appends a tombstone so replay does not resurrect an older value.

## Atomic batch format

`put_many` holds the exclusive lock through encoding, synchronization and index publication. The outer frame uses the same 16-byte checksummed header with magic `KLB1`. Its payload concatenates 1–4,096 complete `KLN1` put records, including their headers, up to 16 MiB total. No count field is needed. Each indexed value points inside a member, so a lookup still reads and validates just one record. A scan under its shared lock sees the entire batch or the preceding state.

The same writer accepts ordered mutations through `write_batch`. It chooses KLB1 for all puts and KLB2 when any delete is present. KLB2 permits both ordinary puts and value-free tombstones with the same size and count limits. Even a delete of an absent key is logged. Pre-KLB2 readers reject this new marker.

Replay verifies the whole frame before decoding members. A partial outer frame at the tail is discarded in full. A malformed member inside a complete frame, nested batch, KLB1 tombstone or excess member count fails the open. No partially built index becomes visible. Repeated keys resolve in input order. Invalid API requests fail before appending. A failed sync can leave the outcome uncertain and requires a reopen.

Statistics count each member as one record. Live bytes count the latest standalone records and exclude outer headers. Compaction emits ordinary `KLN1` puts and removes obsolete values and batch framing. The new reader accepts existing logs. Earlier readers reject `KLB1` as an unknown record.

## Recovery

1. Hold the database's exclusive process lock before inspecting the log.
2. Read each complete header and validate magic, checksum, and length bound.
3. Read and validate the payload; apply the put or tombstone to the index.
4. Fewer than 16 bytes remaining, or a valid header with an incomplete payload, means an incomplete final record. Truncate to the preceding complete record and synchronize the truncation.
5. A complete record with an invalid checksum, operation, or key length is an error. Opening stops without silently truncating the file.

A complete append that persisted before its acknowledgement was observed can appear after recovery. This is an uncertain outcome, not evidence that only acknowledged operations can persist. A complete but unacknowledged batch can also be present in full.

## Compaction

The engine holds the exclusive lock and existing process lock throughout:

1. Open `compact.tmp` in the database directory, overwriting any stale temporary file.
2. Read and verify each live record, then write one put per live key into the new file while building a replacement index.
3. Synchronize the new file.
4. Atomically rename `compact.tmp` to `data.log` within the same directory.
5. Switch the open file descriptor and index to the new log before any further mutation.
6. Synchronize the directory before returning success.

Before rename, `data.log` remains authoritative. After rename, the pathname refers to the replacement. A process death before rename leaves a harmless stale temporary file; opening reads only `data.log`. The rename does not change the logical key-value state. Power-loss behavior also depends on the filesystem and device honoring flushes and rename semantics.

The process lock uses a separate `LOCK` inode because compaction replaces the data inode. Locking only the old data file would let another opener lock the new inode concurrently. `flock` is advisory: all writers must cooperate, and external file edits are unsupported.

## I/O and resource ownership

`pread` and `pwrite` loops handle short I/O and interrupted system calls. The file offset belongs to the engine's log metadata rather than the shared descriptor cursor. A failed append or synchronization leaves the mutation's outcome uncertain and poisons the instance. If index publication fails after the append, the instance is likewise poisoned. Reopen replays the authoritative bytes. If compaction fails before rename, the old log stays in use; if directory synchronization fails after rename, the instance is poisoned.

Destruction closes file descriptors and releases the process lock. Successful mutations have already requested synchronization; correctness does not rely on a destructor running. The object must outlive all threads using it. Creating nested directory trees, using network filesystems, or mixing independent programs that ignore the lock is outside the contract.

## Further reading

- [Linux fsync manual](https://man7.org/linux/man-pages/man2/fsync.2.html): file synchronization and the separate need to synchronize directory entries.
- [Linux rename manual](https://man7.org/linux/man-pages/man2/rename.2.html): replacement semantics and same-filesystem rename.
- On macOS, `man 2 fsync` and `man 2 fcntl` document `F_FULLFSYNC` and drive-cache behavior.

The tests provide evidence for process crashes and synthetic file damage. They do not certify recovery under hardware power loss.
