# cpp-cache

A thread-safe cache library and replicated key-value service based on Raft.

## Implemented Policies

- **LRU (Least Recently Used)**  
  O(1) operations using hash map + doubly-linked list.

- **LFU (Least Frequently Used)**  
  O(1) average complexity via frequency buckets and constant-time promotion.

- **ARC (Adaptive Replacement Cache)**  
  Adaptive recency/frequency balancing with bounded resident and ghost lists.

## Highlights

- Policy abstraction with interchangeable eviction strategies
- Thread-safe design with controlled synchronization scope
- Deterministic eviction behavior
- RAII-compliant memory management
- Clean separation between cache interface and replacement policy

## Cache API

Cache policies are exposed from the `cppcache::cache` namespace:

```cpp
#include "cache/LruCache.h"

#include <string>

cppcache::cache::LruCache<std::string, std::string> cache(128);
cache.put("key", "value");
```

`ArcCache`, `LfuCache`, `LruKCache`, `ShardedLruCache`, and
`ShardedLfuCache` follow the same naming and include layout.
Projects that use this repository through `add_subdirectory` can link the
`cppcache::cache`, `cppcache::storage`, or `cppcache::raft` CMake target.

## Replicated KV Architecture

The cache policies are local acceleration components. Authoritative data is
owned by an `IKvStore` implementation and is never removed by cache eviction.

![cpp-cache cluster overview](docs/architecture-sketch-en-1-overview.drawio.png)

![cpp_cache_node module layers](docs/architecture-sketch-en-2-layers.drawio.png)

The diagrams are draw.io files: [English](docs/architecture-sketch-en.drawio)
and [Chinese](docs/architecture.drawio). The PNG files embed the diagram, so
draw.io can also open them for editing.

The call path between the main classes:

```mermaid
flowchart LR
    Client[cpp_cache_cli / TcpKvClient] -->|client RPC| Transport[TcpTransport]
    Peer[Peer Raft nodes] <-->|RequestVote / AppendEntries / InstallSnapshot| Transport
    Transport <--> Node[RaftNode]
    Node -->|consensus state| Core[RaftCore]
    Core -->|term, vote, log, snapshot| RaftStorage[FileRaftStorage]
    Node -->|committed commands| StateMachine[KvStateMachine]
    StateMachine --> CachedStore[CachedKvStore]
    CachedStore -->|authoritative data| MemoryStore[InMemoryKvStore]
    CachedStore -->|local acceleration| Cache[Selected cache policy]
```

- `InMemoryKvStore` provides a thread-safe in-memory authoritative store.
- `CachedKvStore` adds a bounded local cache in front of any `IKvStore`. Cache
  misses read from the backing store. Writes, deletes, and restores invalidate
  cached values. Nodes select a cache policy from their own workload by
  default. The measurements below use LRU with an in-memory backing store.
- `KvStateMachine` applies deterministic put, append, and erase commands,
  rejects duplicate client requests within a bounded client window, and
  snapshots both data and deduplication state.
- `RaftCore` implements elections, log consistency, majority commit, conflict
  repair, persistence, and snapshot compaction/installation.
- `RaftNode` runs election and heartbeat timers, applies committed commands, and
  serves quorum-confirmed reads.
- `TcpTransport` accepts bounded, length-prefixed Raft and client RPC over TCP.
- `TcpKvClient` discovers the current leader and exposes the client-side KV API.
- `FileRaftStorage` atomically replaces and synchronizes durable Raft state.

Cache metadata is intentionally excluded from snapshots and Raft logs.

## Known Boundaries

- Cluster membership is static; online membership changes are not supported.
- The TCP protocol has no authentication or encryption and should only be bound
  to trusted interfaces.
- All nodes replicate one complete key space; the service does not shard data
  across multiple Raft groups.
- Request deduplication tracks the 4096 most recently applied clients. Requests
  from an evicted client are no longer guaranteed to be recognized as retries.
- Each RPC opens a new TCP connection. Persistent peer connections and
  connection pooling are outside the current scope.
- A fixed-size worker pool receives frames with a deadline. Two more workers
  serve client requests. The queues have limits on connections, client request
  count, and total queued client bytes. Queueing time counts against the
  request's timeout, and workers drop expired requests before submitting them.
- Elections do not use PreVote. A node that was partitioned keeps starting
  elections and raising its term; when it reconnects, the higher term forces
  the current leader to step down and triggers an unnecessary election.
- The encoded snapshot payload is capped at 64 MiB on disk and over TCP. The
  `InstallSnapshot` frame has room for the payload plus its protocol fields.
  If the state exceeds the payload limit, the node skips compaction and retains
  the committed log for restart and follower catch-up. It tries again after
  another `snapshotThreshold` entries. The file store still has a retained-log
  limit of one million entries.
- Snapshots are taken synchronously on the apply path every `snapshotThreshold`
  entries. Encoding 1M small keys (24 MiB) takes about 0.5 s, longer than the
  default election timeout, so compaction at that size triggers elections (see
  the measurements below).
- The Raft log stores `KvCommand` values directly instead of opaque bytes, and
  the leader's no-op entry is a `KvOperation`. This avoids one encoding layer,
  but `raft_lib` can only replicate this KV state machine.

## Design Trade-offs and Possible Extensions

These are deliberate simplifications. Each note records what the current design
costs and what a production-grade alternative would look like.

### Whole-state persistence vs. a write-ahead log

`FileRaftStorage` rewrites the complete state (term, vote, snapshot, and every
retained log entry) to a temporary file, fsyncs it, and atomically renames it
on every change.

- **Current approach:** recovery is trivial because the file is always a
  complete, consistent image, and there is no torn-write handling to get wrong.
  The cost of each append grows with log length plus snapshot size, so
  `snapshotThreshold` doubles as the bound on write cost.
- **WAL alternative:** keep term/vote in a small metadata file and append log
  entries to segmented files with a per-record CRC. Appends become O(entry
  size), conflicts become a tail truncation, and compaction deletes old
  segments. Recovery must scan segments and discard a partially written tail.
  Group commit, which fsyncs a batch of client writes at once, is the next step
  after that.
- **What it costs:** every committed write triggers four full-state saves
  across a three-node cluster: two on the leader, which also persists the
  commit index, and one on each follower. The published benchmark uses
  `MemoryRaftStorage`; with `FileRaftStorage` the same cluster commits about 26
  writes per second, and even in memory the cost grows with the stored data
  (see the measurements below).

### Serial RPC fan-out vs. per-peer replication

`RaftNode` contacts peers one after another during elections and replication.
Each call can block for up to the RPC timeout.

- **Current approach:** a single thread owns replication, so `nextIndex` and
  `matchIndex` updates for a peer are naturally ordered and easy to reason
  about. The cost is that one slow or unreachable peer delays heartbeats to
  healthy peers, which inflates failover time and can cause spurious elections.
  It also delays every write: with one follower timing out on each call
  instead of failing fast, writes drop to about 2 per second (see the
  measurements below).
- **Lightweight parallel fan-out:** issue the per-peer calls concurrently and
  wait for all of them. `RaftCore` is already internally synchronized, so this
  is a small change, but each round still waits for the slowest peer.
- **Per-peer replicators:** give each peer a dedicated replication loop that is
  woken by new entries or the heartbeat timer, with at most one in-flight RPC
  per peer. Clients wait on a commit-index condition variable instead of
  polling. This decouples peers completely and is the design used by
  production Raft libraries, at the cost of a substantially more complex
  threading model.

### Measured cost of these simplifications

One-off measurements taken on 2026-11-14 in a local WSL2 environment with GCC
13.3.0: Release build, three nodes in one process over `InProcessTransport`,
library default timeouts. They come from a throwaway harness rather than the
repository's benchmarks, and are here to size the trade-offs above, not to be
compared across hosts.

| Scenario | Result |
| --- | --- |
| Sequential writes with `FileRaftStorage` | about 26 writes/s, p50 38 ms |
| One `FileRaftStorage::save` | about 9 ms with an empty snapshot, about 60 ms with a 60 MiB snapshot |
| Sequential writes with `MemoryRaftStorage` and 100k / 400k / 1M small keys stored (`snapshotThreshold` 100) | about 590 / 90 / 40 writes/s |
| 300 writes with 1M keys stored | 8 to 11 elections; none, and about 80 writes/s, with compaction disabled |
| One follower unreachable: calls fail at once vs. block for the 300 ms RPC timeout (simulated) | about 50,000 vs. 2 writes/s, p50 600 ms |
| Single-threaded reads, `CachedKvStore` vs. bare `InMemoryKvStore` | about 2 vs. 6 million/s with uniform keys; 10 vs. 15 million/s with 90% of reads on 512 hot keys |

## Bugs Found and Fixed

Defects found by code review and by fault injection on the in-process cluster:
partitions through `InProcessTransport`, and a storage double that fails on
demand. Each was reproduced first and then fixed with a local change; the
before and after numbers come from those reproductions.

### 1. A deposed leader reported a lost write as committed

- **Symptom:** a leader that had been partitioned away answered `Committed` for
  a write that the new leader had overwritten. It happened in 3 of 40
  partition-and-heal trials, and the key was missing on a linearizable read.
- **Cause:** `RaftNode::submit` only waited for `commitIndex >= index`. An index
  does not identify an entry: after a leader change the same slot can hold
  another leader's entry.
- **Fix:** `RaftCore::append` returns the index and the term, and `submit` waits
  until the entry with exactly that term is applied. If the slot is applied
  with another term it returns `NotLeader`; the client's retry is deduplicated
  by request id. Waiters are keyed by index and term, because the same index
  can be handed out again after the node loses and regains leadership.
- **Check:** 0 of 60 trials. Tests: "Raft submit reports NotLeader when its
  entry was overwritten" and "Raft submit does not return another request's
  result at a reused log index".

### 2. An old snapshot rolled a follower's state machine back

- **Symptom:** after a former leader rejoined, three committed keys were
  missing on that node only.
- **Cause:** the node had applied index 16 when the new leader sent it a
  snapshot taken at index 13, because the conflict hint pointed below the
  leader's own snapshot. `RaftCore` kept `lastApplied` at 16, but `RaftNode`
  restored the state machine from the snapshot anyway, so entries 14 to 16
  were never applied again.
- **Fix:** restore only when the snapshot is ahead of what the state machine
  has applied.
- **Check:** the same scenario leaves all three nodes identical. Test: "Raft
  ignores a snapshot older than the applied index".

### 3. Entries were acknowledged after a failed disk write

- **Symptom:** with a failing disk, a follower answered success for entries
  that were not on disk, and after a restart it could vote twice in one term.
- **Cause:** `RaftCore` changes memory first and saves second. When `save`
  threw, memory stayed ahead of disk; the leader's retry found nothing left to
  change, skipped the save and was acknowledged.
- **Fix:** fail-stop. After a failed save the core refuses every protocol call,
  the worker reports the failure and the node exits. A restart reloads the
  last durable state. The node halts the same way when applying a committed
  entry throws, so a failed apply cannot leave entries marked as applied.
- **Check:** tests "Raft follower does not acknowledge entries after a failed
  save", "Raft voter does not grant a vote after a failed save" and "Raft does
  not skip committed entries after an apply failure".

### 4. The client gave up while the cluster was electing a leader

- **Symptom:** a `put` issued right after the leader was killed failed within
  5 ms in 5 of 5 trials, although a new leader was elected about half a second
  later.
- **Cause:** `TcpKvClient` tried each server once and returned `Timeout` when
  none of them was the leader.
- **Fix:** retry every 50 ms until the client timeout, always with the same
  client id and request id, so a write whose first attempt did take effect is
  recognised as a duplicate instead of being applied twice.
- **Check:** 12 of 12 trials succeed and read back. Test: "TCP client retries
  until a replacement leader is elected".

### 5. `TcpTransport::stop()` could hang forever

- **Symptom:** shutdown hung in 3 of about 49,500 start/stop cycles. A debugger
  showed `stop()` blocked in `join` and one worker blocked in
  `pthread_cond_wait`.
- **Cause:** a lost wakeup. `stop()` cleared `running_` and called `notify_all`
  without holding the mutex under which the workers' wait predicate reads
  `running_`, so a worker between its predicate check and its wait missed the
  notification.
- **Fix:** clear the flag while holding that mutex.
- **Check:** no hang in about 224,000 cycles.

### 6. Destroying a large `LruCache` overflowed the stack

- **Symptom:** destroying a cache holding 1,000,000 entries crashed with a
  segmentation fault.
- **Cause:** entries were chained through `std::shared_ptr`, so releasing the
  head released the next node recursively, one stack frame per entry.
- **Fix:** keep the entries in a `std::list` and move them with `splice`; the
  list frees its nodes in a loop.
- **Check:** test "LRU: destroying and purging a large cache does not overflow
  the stack".

### 7. A new leader could serve a stale read

- **Symptom:** a read on a freshly elected leader returned `Committed` with no
  value for a key whose write the previous leader had already acknowledged.
- **Cause:** `RaftNode::read` only checked that a majority answered in the
  current round. A new leader does not yet know how far its predecessor
  committed; it learns that when an entry of its own term, the no-op it
  appends on election, is committed. With the write and the no-op in separate
  AppendEntries batches, losing the second RPC left the write uncommitted on
  the new leader while the round still counted a majority.
- **Fix:** serve a read only after a majority round and once an entry of the
  leader's own term is committed.
- **Check:** test "Raft leader does not serve a read before its own entry
  commits".

## Build and Test

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

For an application-only build without tests or benchmarks:

```bash
cmake -S . -B build-app -DBUILD_TESTING=OFF \
  -DCPP_CACHE_BUILD_BENCHMARKS=OFF
cmake --build build-app
```

Sources follow the LLVM style selected by `.clang-format`; run
`clang-format -i` on changed files.

### ThreadSanitizer

Build and run the full suite with ThreadSanitizer separately from ASan/UBSan:

```bash
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCPP_CACHE_ENABLE_TSAN=ON
cmake --build build-tsan -j2
setarch "$(uname -m)" -R \
  ctest --test-dir build-tsan --output-on-failure
```

The `setarch ... -R` wrapper disables ASLR only for the test process tree. It
avoids the `ThreadSanitizer: unexpected memory mapping` startup failure seen on
some WSL2 and Linux hosts; it does not suppress ThreadSanitizer findings.

### AddressSanitizer and UndefinedBehaviorSanitizer

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCPP_CACHE_ENABLE_ASAN=ON
cmake --build build-asan -j2
ctest --test-dir build-asan --output-on-failure
```

An undefined-behaviour report fails the test instead of only printing. This
option cannot be combined with `CPP_CACHE_ENABLE_TSAN`. CI runs the Release,
ThreadSanitizer, and AddressSanitizer builds as three separate jobs.

## Reproducible Raft Benchmark

The benchmark exercises a three-node cluster in one process. Sequential write
throughput includes Raft replication, majority commit, state-machine apply, and
snapshot compaction. It uses `InProcessTransport` and `MemoryRaftStorage`, so it
does not claim TCP or disk-fsync throughput. Failover time starts when the
leader is isolated and ends when a replacement leader commits its first write.

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release \
  -DCPP_CACHE_BUILD_BENCHMARKS=ON
cmake --build build-release --target raft_benchmark -j2
./build-release/raft_benchmark --operations 2000 --rounds 5 --failovers 7
```

The cache-policy workload comparison is a separate executable; see
[Cache Policy Benchmark](#cache-policy-benchmark).

Example result measured on 2026-08-21 in a local WSL2 environment with GCC
13.3.0:

| Metric | Samples | p50 | p95 |
| --- | ---: | ---: | ---: |
| Sequential committed writes | 5 x 2000 operations | 8,491 ops/s | 8,556 ops/s |
| Leader isolation to replacement write commit | 7 failovers | 444.54 ms | 564.64 ms |

Results depend on the host and scheduler. The executable prints every sample so
the summary can be checked rather than inferred from a single run.

## Cache Policy Benchmark

`cache_policy_benchmark` replays three workloads with fixed seeds against the
seven configurations below and prints the hit rate of `get`.

```bash
cmake --build build-release --target cache_policy_benchmark -j2
./build-release/cache_policy_benchmark
```

| Workload | Main capacity | LRU | LFU | ARC | LRU-K | LFU-K | ARC-K | LFU-Aging |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Hot keys: 70% of accesses on 20 keys, the rest on 5,000 | 20 | 49.71% | 66.91% | 66.59% | 62.85% | 74.42% | 74.33% | 66.96% |
| Loop scan over 500 keys with random jumps | 50 | 4.56% | 8.85% | 7.40% | 20.62% | 24.14% | 23.81% | 8.85% |
| Workload shift: five phases with different patterns | 30 | 54.60% | 38.48% | 55.34% | 61.93% | 49.43% | 62.50% | 55.69% |

LFU-K leads on hot keys and loop scans. ARC-K leads when the workload shifts,
just ahead of LRU-K.

All seven configurations have the same main capacity. The three K variants
use `k = 2` and can store candidate values for the scenario's entire key space.
Between 10% and 30% of operations are `put`. Only writes supply new values,
and reads can promote values already held in candidate history. LFU-Aging
uses `maxAverageNum = 10` in every workload; the library default is an average
of 1,000,000 accesses per entry, which none of these workloads reaches.

The Raft service fills its local cache on read misses and limits K history to
the main capacity. Measure the service with your own workload to compare
end-to-end throughput and latency, including network and replication costs.

## Run a Three-Node Cluster

Each node defaults to `--cache-policy auto` and starts with LRU-K. It collects
4,096 local operations per sample and evaluates LRU, LFU, ARC, LRU-K, LFU-K,
and ARC-K on the read that fills the sample or the next successful read.
A node switches only when another policy earns more read hits in the replay.
Ties keep the active policy. A newly selected cache warms up as requests arrive.
Each node logs its active policy and replicates the same KV data.

Use `--cache-policy lru`, `lfu`, `arc`, `lru-k`, `lfu-k`, or `arc-k` to pin
one policy for the life of the node process. LFU uses the library's default
aging threshold. The three K variants share an admission rule. They hold
candidate keys and values in a history bounded by `--cache-capacity` and
move a candidate into the main cache on its second access.

Start each command in a separate terminal. All three nodes select their policy
automatically.

```bash
./build/cpp_cache_node --id 1 --listen 127.0.0.1:7001 \
  --peer 2=127.0.0.1:7002 --peer 3=127.0.0.1:7003 --data data/node1.raft

./build/cpp_cache_node --id 2 --listen 127.0.0.1:7002 \
  --peer 1=127.0.0.1:7001 --peer 3=127.0.0.1:7003 --data data/node2.raft

./build/cpp_cache_node --id 3 --listen 127.0.0.1:7003 \
  --peer 1=127.0.0.1:7001 --peer 2=127.0.0.1:7002 --data data/node3.raft
```

Use any node address. The CLI shares a three-second budget across socket I/O
and retries, which is normally enough to ride out a leader election. Hostname
lookup uses the system's synchronous resolver.

```bash
SERVERS=127.0.0.1:7001,127.0.0.1:7002,127.0.0.1:7003
./build/cpp_cache_cli "$SERVERS" put greeting hello
./build/cpp_cache_cli "$SERVERS" append greeting '-raft'
./build/cpp_cache_cli "$SERVERS" get greeting
./build/cpp_cache_cli "$SERVERS" erase greeting
```
