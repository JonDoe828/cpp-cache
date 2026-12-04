# cpp-cache

A thread-safe cache library and replicated key-value service based on Raft.

## Implemented Policies

- **LRU (Least Recently Used)**  
  O(1) operations using hash map + doubly-linked list.

- **LFU (Least Frequently Used)**  
  Ordinary reads and inserts take O(1) average time using buckets for occupied
  frequencies. Aging sorts occupied frequencies and rebuilds the buckets with
  halved frequencies.

- **ARC (Adaptive Replacement Cache)**  
  T1 tracks recently seen entries and T2 tracks entries seen repeatedly. Both
  resident lists use LRU order. The key-only ghost lists B1 and B2 adjust the
  target split between T1 and T2.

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

`cache/ArcCache.h` and `cache/LfuCache.h` expose `ArcCache` and `LfuCache`.
Include `cache/KCachePolicies.h` for `LruKCache`, `LfuKCache`, and `ArcKCache`.
Include `cache/ShardedCache.h` for `ShardedLruCache`, `ShardedLfuCache`, and
the generic `ShardedCache` wrapper. For policies with extra settings, its
factory receives each shard's capacity.

Update older includes that referred to the LRU or LFU algorithm header for
these wrappers. `LruKCache` is now a type alias. Include its public header
instead of forward-declaring the former class. Update any class specializations
and rebuild binaries that expose the old type.

Public headers sit directly under `include/cache/`. The `internal/` directory
contains shared implementation headers used by the cache policies.
Projects that use this repository through `add_subdirectory` can link the
`cppcache::cache`, `cppcache::storage`, or `cppcache::raft` CMake target.

## Replicated KV Architecture

The cache policies are local acceleration components. Authoritative data is
owned by an `IKvStore` implementation and is never removed by cache eviction.

![cpp-cache cluster overview](docs/architecture-sketch-en-1-overview.drawio.png)

![cpp_cache_node module layers](docs/architecture-sketch-en-2-layers.drawio.png)

The architecture diagrams are available in [English](docs/architecture-sketch-en.drawio)
and [Chinese](docs/architecture.drawio). The [write sequence](docs/raft-write-sequence.drawio.png)
shows how the next batch's disk write can overlap the previous batch's apply
and reply. The PNGs include editable draw.io data.

The call path with separate client and Raft peer endpoints:

```mermaid
flowchart LR
    Client[cpp_cache_cli / TcpKvClient] -->|client RPC| ClientTransport[TcpTransport Client]
    Peer[Peer Raft nodes] <-->|RequestVote / AppendEntries / InstallSnapshot| PeerTransport[TcpTransport Raft]
    ClientTransport --> Node[RaftNode]
    PeerTransport <--> Node
    Node -->|grouped writes| Core[RaftCore]
    Core -->|ordered background save| RaftStorage[FileRaftStorage]
    Core -->|durable commits| Apply[RaftNode apply worker]
    Apply -->|apply in order| StateMachine[KvStateMachine]
    Node -->|GET after quorum and applied ReadIndex| StateMachine
    StateMachine --> CachedStore[CachedKvStore]
    CachedStore -->|cache miss or write| MemoryStore[Node-local full KV replica]
    CachedStore -->|hash key| Cache[Local cache shards]
```

- `InMemoryKvStore` provides a thread-safe in-memory authoritative store.
- `CachedKvStore` adds a bounded local cache in front of any `IKvStore`. Cache
  hits on different shards can run in parallel. The shard lock covers both
  a miss and its refill, as well as cache invalidation and a backing write for
  that shard. A snapshot restore clears all cache shards.
- `KvStateMachine` applies deterministic put, append, and erase commands,
  rejects duplicate client requests within a bounded client window, and
  snapshots both data and deduplication state. The node permits overlapping
  local GETs with a multi-shard cache and keeps writes and recovery exclusive.
- `RaftCore` implements elections, log consistency, majority commit, conflict
  repair, persistence, and snapshot compaction/installation.
- `RaftNode` requests votes and replicates logs independently to each peer,
  groups file-backed writes, applies durable commits on its apply worker, and
  serves quorum-confirmed reads.
- `TcpTransport` accepts bounded, length-prefixed RPCs. With `--peer-listen`,
  client and peer listeners have independent receive loops, connection limits,
  frame buffers, and worker queues. Each accepts only its own request types.
- `TcpKvClient` discovers the current leader and exposes the client-side KV API.
- `FileRaftStorage` atomically replaces and synchronizes durable Raft state.

Raft consensus, persistence, and transport interfaces are grouped in
`src/raft/` and `include/raft/`. The TCP adapter, client, and framing code
live in `src/tcp/`, with public headers in `include/tcp/`. The original
`raft/Tcp*.h` paths forward to the public TCP headers for existing consumers.

Cache metadata is intentionally excluded from snapshots and Raft logs.

## Known Boundaries

- Cluster membership is static; online membership changes are not supported.
  Each configured node ID must name a distinct Raft peer. Endpoint validation
  checks exact host and port pairs. Use one node ID per listener, including
  when several hostnames resolve to it.
- The TCP protocol has no authentication or encryption and should only be bound
  to trusted interfaces.
- All nodes replicate one complete key space; the service does not shard data
  across multiple Raft groups.
- Request deduplication tracks the highest applied request ID for each of the
  4096 most recently applied clients. Retry with the same client and request
  IDs. Keep one unresolved write per client ID when every write must execute,
  since a lower request ID is skipped after a higher one is applied. A
  duplicate response reports the key's current value. Evicting a client's
  record ends its deduplication guarantee.
- TCP client replies have a 64 MiB frame limit. Repeated appends can create a
  value too large to return. Such an append can commit before the reply fails,
  and subsequent TCP reads of the full value can time out.
- Each RPC opens a new TCP connection. Persistent peer connections and
  connection pooling are outside the current scope.
- Each listener has one receive thread using level-triggered `epoll` on Linux
  and `poll` on other POSIX systems. A worker pool dispatches complete frames and
  hands KV requests to 16 dedicated KV workers. Each KV worker waits until its
  write is applied, so 16 matches the group commit batch limit and lets a full
  batch form. Pending connections, buffered frame bytes, KV queue size, and the
  bytes of KV requests that are queued or being served are bounded. Queueing
  time counts against the request's timeout. The server closes the connection
  if a queue limit is reached or the request expires before execution. The
  client retries with the same request identity within its deadline. A write
  already appended to the Raft log can still commit after a client timeout.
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
  entries. In the 2026-11-14 run below, encoding one million small keys
  (24 MiB) took about 0.5 s, and compaction triggered elections.
- The Raft log stores `KvCommand` values directly instead of opaque bytes, and
  the leader's no-op entry is a `KvOperation`. This avoids one encoding layer,
  but `raft_lib` can only replicate this KV state machine.

## Design Trade-offs and Possible Extensions

These are deliberate simplifications. Each note records what the current design
costs and what a production-grade alternative would look like.

### Whole-state persistence vs. a write-ahead log

`FileRaftStorage` rewrites the complete state (term, vote, snapshot, and every
retained log entry) to a temporary file. It syncs the writing descriptor,
atomically renames the file, and syncs the containing directory.
New files use owner-only permissions. When the storage creates parent
directories, it syncs their directory entries as well. Existing directory
links are assumed to have been provisioned durably.

File-backed nodes use one ordered persistence worker per node. The Raft core
releases its state lock while the worker writes the file, so an established
leader can continue to send heartbeats from the durable prefix. The node
acknowledges replication after saving it and applies commits in the background.
Reads wait for the applied state to reach the commit index confirmed for the
read, so a later disk write need not delay access to already applied data.
`MemoryRaftStorage` keeps inline saves for in-process tests and benchmarks.

File-backed leaders also use group commit for concurrent client writes. A
bounded append queue lets the coordinator collect a batch, with a gather
window of at most 1 ms when only one request is waiting. One save persists
the batch's log entries. The coordinator registers each request by log index
and term before scheduling persistence. Application and result delivery can
continue while a later batch is being saved. Each request waits for its own
commit and apply result. Requests that expire in the queue or while awaiting
an earlier save are checked again before append.

- **Current approach:** recovery is trivial because the file is always a
  complete, consistent image, and there is no torn-write handling to get wrong.
  The cost of each append grows with log length plus snapshot size, so
  `snapshotThreshold` doubles as the bound on write cost.
- **WAL alternative:** keep term/vote in a small metadata file and append log
  entries to segmented files with a per-record CRC. Appends become O(entry
  size), conflicts become a tail truncation, and compaction deletes old
  segments. Recovery must scan segments and discard a partially written tail.
  The same group commit approach can amortize a WAL sync across a batch.
- **What it costs:** the leader saves both the new log entries and subsequent
  changes to the commit index. Followers persist their own changes to the log
  and commit index. The published benchmark uses `MemoryRaftStorage`. An
  earlier local run with `FileRaftStorage` measured about 26 writes per second.

### Parallel Voting and Replication

The candidate sends `RequestVote` to its peers in parallel. After a majority
votes for it, the node saves its current-term no-op locally before publishing
itself as leader. Vote requests use separate
workers so a replication RPC from an earlier term can finish independently.
A reply with a higher term invalidates the previous leader's read authority.
With asynchronous storage, a pending read can observe that change while disk
I/O is still in progress.

Each configured follower has one worker with at most one replication RPC in
flight. New writes, reads, and heartbeats wake the workers. Each follower can
advance its own `nextIndex` and `matchIndex` independently. Once a majority
has replicated a write and the leader applies it, the waiting client can
return while slower followers continue catching up.

Reads use a ReadIndex-style check on the leader. Each read needs fresh
acknowledgements from a majority in the current term. The leader also needs a
committed entry from that term and applies the committed log before reading the
state machine. Each AppendEntries RPC records the latest round at dispatch,
including during log catch-up. Its reply can count toward several concurrent
reads that had already requested confirmation by that point.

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
| Earlier serial replication, one unreachable follower whose calls either failed immediately or hit the 300 ms RPC timeout (simulated) | about 50,000 vs. 2 writes/s, p50 600 ms |
| Single-threaded reads, `CachedKvStore` vs. bare `InMemoryKvStore` | about 2 vs. 6 million/s with uniform keys; 10 vs. 15 million/s with 90% of reads on 512 hot keys |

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

### Local Verification

The local WSL2 run on 2026-12-04 passed the full CTest suite in each
configuration.

| Configuration | Compiler | Passed |
| --- | --- | ---: |
| Debug | Clang 18.1.3 | 144/144 |
| Debug with ASan/UBSan | GCC 13.3.0 | 144/144 |
| Debug with TSan | GCC 13.3.0 | 144/144 |

The TCP integration test pauses a read during a cache miss and verifies that
a hit on another shard of the same leader can return before the miss resumes.

The parallel replication regression holds one follower's AppendEntries
request open while the leader commits through the other follower. It checks
that a new read times out without a fresh quorum, retries when a reply is
lost, and returns when a fresh quorum becomes available. A separate test
checks that the leader ignores an older reply for a new read and accepts the
next fresh acknowledgement while the follower is still catching up.

The parallel voting regression holds one follower's RequestVote RPC open
while the candidate wins the election and commits a write through the other
follower. A delayed vote reply with a higher term then makes it step down.

A clean Clang 18.1.3 Release build also built the node, CLI, and both
benchmarks. Four single-node loopback smoke runs used the real node and CLI
with file-backed Raft state and a main cache capacity of 2. Across 24,562
successful batch reads, `auto` selected LFU-K and ARC-K on separate traces,
and both policies also worked when explicitly pinned. The runs checked
readback after overwrites and confirmed keys were absent after deletes.

## Reproducible Raft Benchmark

The benchmark sources live in `tests/benchmarks/` and use Catch2. Use
`--list-tests` to see available scenarios. Run the benchmarks on demand to
measure performance separately from the correctness suite in CTest.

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

These builds were measured on the same WSL2 host on
2026-11-29 with Clang 18.1.3 in Release mode. Each run used five rounds of
2,000 writes and seven failovers.

| RPC dispatch | Write throughput p50 | Write throughput p95 | Failover p50 | Failover p95 |
| --- | ---: | ---: | ---: | ---: |
| Serial voting and replication | 7,945.18 ops/s | 8,050.18 ops/s | 392.91 ms | 584.84 ms |
| Serial voting, parallel replication | 6,706.90 ops/s | 6,843.87 ops/s | 465.47 ms | 575.54 ms |
| Parallel voting and replication | 6,777.36 ops/s | 7,098.06 ops/s | 362.82 ms | 536.26 ms |

Results depend on the host and scheduler. The executable prints each sample.
The regressions in [Local Verification](#local-verification) check progress
with a slow peer during elections and replication.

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

### Read-through Cache Measurements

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

## Run a Three-Node Cluster

Each node defaults to `--cache-shards 4` and splits its total `--cache-capacity`
across the local shards. A key always routes to the same shard. With a positive
capacity, the effective shard count is capped at that capacity. Use
`--cache-shards 1` for a single-shard comparison. Capacity zero disables
caching. Every node still replicates the complete KV data set.

The default `--cache-policy auto` starts each shard with LRU-K. Each shard
collects 4,096 operations per sample, counting reads that find a value, writes,
and deletes. It replays LRU, LFU, ARC, LRU-K, LFU-K, and ARC-K on the read that
fills the sample or the next read that finds a value. A shard switches only
when another policy earns more read hits. Ties keep the active policy. The
node logs the effective shard count and each shard's active policy.

Use `--cache-policy lru`, `lfu`, `arc`, `lru-k`, `lfu-k`, or `arc-k` to pin
one policy across the node's shards. LFU uses the library's default aging
threshold. The three K variants keep a candidate history bounded by each
shard's capacity and admit a candidate on its second access.

Start each command in a separate terminal. `--listen` accepts client RPCs and
`--peer-listen` accepts Raft RPCs. Each `--peer` points to that member's Raft
endpoint. All three nodes select their cache policy automatically.

```bash
./build/cpp_cache_node --id 1 --listen 127.0.0.1:7001 \
  --peer-listen 127.0.0.1:7101 \
  --peer 2=127.0.0.1:7102 --peer 3=127.0.0.1:7103 --data data/node1.raft

./build/cpp_cache_node --id 2 --listen 127.0.0.1:7002 \
  --peer-listen 127.0.0.1:7102 \
  --peer 1=127.0.0.1:7101 --peer 3=127.0.0.1:7103 --data data/node2.raft

./build/cpp_cache_node --id 3 --listen 127.0.0.1:7003 \
  --peer-listen 127.0.0.1:7103 \
  --peer 1=127.0.0.1:7101 --peer 2=127.0.0.1:7102 --data data/node3.raft
```

Omit `--peer-listen` to serve both kinds of RPC on `--listen`, with `--peer`
pointing to the other nodes' shared endpoints.

Use the client addresses with the CLI. It shares a three-second budget across
socket I/O and retries, which is normally enough to ride out a leader election.
Hostname lookup uses the system's synchronous resolver.

```bash
SERVERS=127.0.0.1:7001,127.0.0.1:7002,127.0.0.1:7003
./build/cpp_cache_cli "$SERVERS" put greeting hello
./build/cpp_cache_cli "$SERVERS" append greeting '-raft'
./build/cpp_cache_cli "$SERVERS" get greeting
./build/cpp_cache_cli "$SERVERS" erase greeting
```
