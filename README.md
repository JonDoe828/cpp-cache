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
    CachedStore -->|local acceleration| Cache[LRU cache]
```

- `InMemoryKvStore` provides a thread-safe in-memory authoritative store.
- `CachedKvStore` adds a bounded local LRU cache in front of any `IKvStore`.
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
- Raft RPC uses a fixed-size blocking worker pool. Connections that stall while
  sending a frame can occupy workers until the socket timeout expires; the
  transport does not include slow-client protection or non-blocking I/O.
- Elections do not use PreVote. A node that was partitioned keeps starting
  elections and raising its term; when it reconnects, the higher term forces
  the current leader to step down and triggers an unnecessary election.
- Snapshots are sent as a single `InstallSnapshot` frame and stored as a single
  field in the Raft state file, both capped at 64 MiB. The encoded KV state must
  stay below that limit; chunked snapshot transfer is not implemented.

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
- **When it matters:** only for disk-backed throughput. The published benchmark
  uses `MemoryRaftStorage`, so a file-backed benchmark should come before this
  change.

### Serial RPC fan-out vs. per-peer replication

`RaftNode` contacts peers one after another during elections and replication.
Each call can block for up to the RPC timeout.

- **Current approach:** a single thread owns replication, so `nextIndex` and
  `matchIndex` updates for a peer are naturally ordered and easy to reason
  about. The cost is that one slow or unreachable peer delays heartbeats to
  healthy peers, which inflates failover time and can cause spurious elections.
- **Lightweight parallel fan-out:** issue the per-peer calls concurrently and
  wait for all of them. `RaftCore` is already internally synchronized, so this
  is a small change, but each round still waits for the slowest peer.
- **Per-peer replicators:** give each peer a dedicated replication loop that is
  woken by new entries or the heartbeat timer, with at most one in-flight RPC
  per peer. Clients wait on a commit-index condition variable instead of
  polling. This decouples peers completely and is the design used by
  production Raft libraries, at the cost of a substantially more complex
  threading model.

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

The cache-policy workload comparison is available separately as
`./build-release/cache_policy_benchmark`.

Example result measured on 2026-08-21 in a local WSL2 environment with GCC
13.3.0:

| Metric | Samples | p50 | p95 |
| --- | ---: | ---: | ---: |
| Sequential committed writes | 5 x 2000 operations | 8,491 ops/s | 8,556 ops/s |
| Leader isolation to replacement write commit | 7 failovers | 444.54 ms | 564.64 ms |

Results depend on the host and scheduler. The executable prints every sample so
the summary can be checked rather than inferred from a single run.

## Run a Three-Node Cluster

Start each command in a separate terminal:

```bash
./build/cpp_cache_node --id 1 --listen 127.0.0.1:7001 \
  --peer 2=127.0.0.1:7002 --peer 3=127.0.0.1:7003 --data data/node1.raft

./build/cpp_cache_node --id 2 --listen 127.0.0.1:7002 \
  --peer 1=127.0.0.1:7001 --peer 3=127.0.0.1:7003 --data data/node2.raft

./build/cpp_cache_node --id 3 --listen 127.0.0.1:7003 \
  --peer 1=127.0.0.1:7001 --peer 2=127.0.0.1:7002 --data data/node3.raft
```

Use any node address; the CLI retries until it finds the leader:

```bash
SERVERS=127.0.0.1:7001,127.0.0.1:7002,127.0.0.1:7003
./build/cpp_cache_cli "$SERVERS" put greeting hello
./build/cpp_cache_cli "$SERVERS" append greeting '-raft'
./build/cpp_cache_cli "$SERVERS" get greeting
./build/cpp_cache_cli "$SERVERS" erase greeting
```
