# Benchmark Notes

Details behind the benchmark tables in the [README](../README.md#benchmarks).

## Raft Benchmark Scope

The benchmark sources live in `tests/benchmarks/` and use Catch2. Use
`--list-tests` to see available scenarios. Run the benchmarks on demand to
measure performance separately from the correctness suite in CTest.

The benchmark exercises a three-node cluster in one process. Sequential write
throughput includes Raft replication, majority commit, state-machine apply, and
snapshot compaction. It uses `InProcessTransport` and `MemoryRaftStorage`, so it
does not claim TCP or disk-fsync throughput. Failover time starts when the
leader is isolated and ends when a replacement leader commits its first write.

Results depend on the host and scheduler. The executable prints each sample.
The regressions in [Local Verification](development.md#local-verification) check progress
with a slow peer during elections and replication.

## Cache Policy Benchmark and the Service

The Raft service fills its local cache on read misses and limits K history to
the main capacity. Measure the service with your own workload to compare
end-to-end throughput and latency, including network and replication costs.

## Read-through Cache Measurements

A separate in-process check used the same fixed-seed workloads with
`CachedKvStore`, preloaded the backing store with all scenario keys, and
counted a hit when a read skipped the backing store. The K candidate histories
had the same capacity as the main cache.

| Workload | Main capacity | LRU | LFU | ARC | LRU-K | LFU-K | ARC-K | Auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Hot keys | 20 | 42.76% | 40.52% | 52.42% | 65.15% | 65.12% | 65.13% | 65.13% |
| Loop scan | 50 | 4.54% | 4.73% | 5.13% | 11.40% | 11.90% | 11.73% | 11.34% |
| Workload shift | 30 | 50.41% | 40.82% | 50.77% | 54.26% | 50.63% | 54.36% | 53.91% |

With a main capacity of 2 and an empty cache, reading `A A A B B C C B`
produced five hits with ARC and four with ARC-K. This trace is one reason
the selector keeps the original policies as candidates.

A single-threaded timing check on WSL2 with GCC 13.3.0 in Release mode used
8,192 preloaded one-byte values, uniform key selection, and a main capacity
of 1,024. Each mode ran 24 groups of 4,096 reads. Auto replays all six
policies while holding the cache shard's lock on the read that fills a sample.
This check used one shard.

| Mode | Other reads (median) | Every 4,096th read (median) | Every 4,096th read (max) |
| --- | ---: | ---: | ---: |
| Fixed LRU-K | 253 ns | 251 ns | 401 ns |
| Auto | 269 ns | 3.06 ms | 3.40 ms |


## Before and After Optimizations

Local checks measured request deadlines, serialization, frame sends, and
allocations in the KV and Raft paths.

| Scenario | Before | After |
| --- | ---: | ---: |
| Client read with a 200 ms budget and three nonresponding loopback endpoints | 954–962 ms | about 201 ms |
| Snapshot encoding, 400,000 synthetic keys and 100 client records, median of five runs with GCC `-O3` | 376.6 ms | 217.1 ms |
| `send` calls per frame with a 64-byte payload on a local socket pair | 3 | 2 |
| One million in-memory PUTs from the same warmed-up client, median of seven runs with GCC `-O3` | 71.3 ms | 45.5 ms |
| Result buffer allocations when handing off 16 committed Raft entries | 5 | 1 |
| Saving a Raft state file with 100,000 retained log entries | 45.25 ms | 30.00 ms |
| Loading the same Raft state file | 27.48 ms | 13.41 ms |
| Processing 300 follower acknowledgements with 100,000 uncommitted entries, median of seven local runs | 350.88 ms | 0.008 ms |
| Log entry array allocated before rejecting a truncated 100,000-entry append message | 12,000,000 bytes | 0 bytes |
| Result buffer allocations when building a 1,000-entry replication batch | 11 | 1 |
| Encoding 6,000 batches of 1,000 small log entries, median of seven runs | 166.0 ms | 76.4 ms |
| Finding the conflict hint in a run of 100,000 entries from one Raft term, median per call | 206.52 µs | 0.030 µs |
| One million LFU hits on one hot key, median of seven runs | 22.65 ms | 16.13 ms |
| Encoding a TCP PUT request with an 8 MiB value, median of seven runs | 1.676 ms | 0.738 ms |
| Encoding a snapshot with 400,000 entries and 32-byte values, median of seven runs | 151.8 ms | 155.9 ms |
| Encoding a snapshot with 10,000 entries and 4 KiB values, median of seven runs | 49.7 ms | 20.1 ms |
| `fcntl` calls when opening one outbound Linux TCP socket | 2 | 0 |

Both reads and writes timed out in about 201 ms after the deadline change.
The snapshot encoder produced identical bytes before and after the change.
The PUT measurement times the KV state machine. A separate allocation check
with the same 64-byte client ID counted two allocations per PUT before reusing
the deduplication index node and zero afterward.
The state-file timings are medians of 48 samples per build on the local WSL
filesystem using GCC `-O3` and 32-byte values. The serialized bytes matched
before and after. With 1,000 retained entries, save time was about 10 ms in
both builds.
The acknowledgement check isolates Raft Core with five voters. The leader and
one follower match the end of the log, leaving the entries without a quorum.
The replication microbenchmarks use GCC `-O3` and exclude network and disk
time. The encoded batches matched byte for byte. Conflict runs of two to eight
entries took about 13–14 ns more per call with binary search. The LFU check
sets the aging threshold above the workload and records one million bucket
allocations before reuse and zero afterward.
Preallocating the encoded PUT request reduced allocations from two to one.
The same codec-only check with a 4 KiB value measured 97.26 ns before and
53.10 ns after. Encoded requests matched byte for byte.
The snapshot benchmarks use GCC `-O3` and include deterministic key sorting.
Counting bytes while collecting keys reduced allocations from 23 to 3 for the
small-value snapshot and from 19 to 3 for the large-value snapshot. Encoded
snapshots matched byte for byte.
The ARC change removed about 499,000 hash calls per million accesses in the
uniform 1,024-key workload with capacity 512 and an 80-byte suffix on each key.
Hits and returned values matched.
