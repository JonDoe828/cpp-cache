# cpp-cache

A C++20 cache library (LRU, LFU, ARC, and their K variants) and a replicated
key-value service built on Raft over TCP. This portfolio project targets local
demonstrations. See [known limits](#design-trade-offs-and-known-limits).

[Quick start](#quick-start) · [Architecture](#architecture) ·
[Benchmarks](#benchmarks) · [Design notes](docs/design.md) ·
[Bugs found and fixed](docs/bugs-found.md)

## Features

- Cache policies LRU, LFU with frequency aging, and ARC, plus the K variants
  LRU-K, LFU-K, and ARC-K.
- A sharded cache wrapper. By default, each shard uses 4,096-operation
  samples to compare read hits across all six policies. Samples without
  reads skip the comparison.
- A Raft-replicated KV service with leader election, log replication,
  snapshots, file-backed storage with group commit, ReadIndex-style reads, and
  client request deduplication.
- Separate TCP listeners for client and Raft peer traffic.

## Quick start

Use a C++20 compiler and CMake 3.20 or newer for the commands below on a POSIX
system. The default build uses Git to fetch Catch2. On Windows, use a Linux
distribution under WSL2.

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Sanitizer builds, an application-only build, and formatting are described in
[docs/development.md](docs/development.md).

### Run a three-node cluster

The `--cache-capacity`, `--cache-shards`, and `--cache-policy` options are
explained in [docs/design.md](docs/design.md#node-cache-shards-and-policy-selection).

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

The GET prints `hello-raft`.

## Cache API

Cache policies are exposed from the `cppcache::cache` namespace:

```cpp
#include "cache/LruCache.h"

#include <string>

int main() {
  cppcache::cache::LruCache<std::string, std::string> cache(128);
  cache.put("key", "value");
}
```

`cache/ArcCache.h` and `cache/LfuCache.h` expose `ArcCache` and `LfuCache`.
Include `cache/KCachePolicies.h` for `LruKCache`, `LfuKCache`, and `ArcKCache`.
Include `cache/ShardedCache.h` for `ShardedLruCache`, `ShardedLfuCache`, and
the generic `ShardedCache` wrapper. For policies with extra settings, its
factory receives each shard's capacity.

Public headers sit directly under `include/cache/`. The `internal/` directory
contains shared implementation headers used by the cache policies.
Projects that use this repository through `add_subdirectory` can link the
`cppcache::cache`, `cppcache::storage`, or `cppcache::raft` CMake target.

## Architecture

The cache policies are local acceleration components. Authoritative data is
owned by an `IKvStore` implementation and is never removed by cache eviction.

![cpp-cache cluster overview](docs/architecture-sketch-en-1-overview.drawio.png)

![cpp_cache_node module layers](docs/architecture-sketch-en-2-layers.drawio.png)

Clients send RPCs to the client listener, and peers exchange RequestVote,
AppendEntries, and InstallSnapshot on the Raft listener. `RaftNode` groups
writes for `RaftCore`, which saves them through `FileRaftStorage`. The apply
worker applies durable commits in order to `KvStateMachine`, whose
`CachedKvStore` keeps sharded local cache in front of the node's full KV
replica. Reads are served after a quorum check and an applied ReadIndex.

Cache metadata is intentionally excluded from snapshots and Raft logs.

The components, the call-path diagram, and the source layout are described
in [docs/design.md](docs/design.md#replicated-kv-components).

## Benchmarks

### Raft

The benchmark runs a three-node cluster in one process with
`InProcessTransport` and `MemoryRaftStorage`, so it measures replication,
commit, apply, and failover, not TCP or disk-fsync throughput.

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release \
  -DCPP_CACHE_BUILD_BENCHMARKS=ON
cmake --build build-release --target raft_benchmark -j2
./build-release/raft_benchmark --operations 2000 --rounds 5 --failovers 7
```

These builds were measured on the same WSL2 host on
2026-11-29 with Clang 18.1.3 in Release mode. Each run used five rounds of
2,000 writes and seven failovers.

| RPC dispatch | Write throughput p50 | Write throughput p95 | Failover p50 | Failover p95 |
| --- | ---: | ---: | ---: | ---: |
| Serial voting and replication | 7,945.18 ops/s | 8,050.18 ops/s | 392.91 ms | 584.84 ms |
| Serial voting, parallel replication | 6,706.90 ops/s | 6,843.87 ops/s | 465.47 ms | 575.54 ms |
| Parallel voting and replication | 6,777.36 ops/s | 7,098.06 ops/s | 362.82 ms | 536.26 ms |

### Cache policies

`cache_policy_benchmark` replays three workloads with fixed seeds against the
seven configurations below and prints the hit rate of `get`. Use the
`build-release` directory configured above.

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

The benchmark scope, the read-through cache measurements, and the
before-and-after optimization numbers are in
[docs/benchmarks.md](docs/benchmarks.md).

## Design trade-offs and known limits

These are deliberate simplifications. [docs/design.md](docs/design.md#known-boundaries)
gives the full list, the production-grade alternatives, and the measurements.

- Raft state is persisted by rewriting one complete state file instead of
  appending to a write-ahead log. A file-backed run measured about 26
  sequential writes per second.
- Cluster membership is static.
- The TCP protocol has no authentication or encryption and should only be
  bound to trusted interfaces.
- All nodes replicate one complete key space; the service does not shard data
  across multiple Raft groups.
- Elections do not use PreVote, so a partitioned node that reconnects can
  force an unnecessary election.
- Each RPC opens a new TCP connection.
- Snapshot compaction runs synchronously on the apply path. With one million
  small keys it triggered elections.
- Request deduplication covers the 4,096 most recently applied clients.

## Bugs Found and Fixed

Found by code review and fault injection; each was reproduced before it was
fixed. The full write-ups are in [docs/bugs-found.md](docs/bugs-found.md).

1. A deposed leader reported a lost write as committed (3 of 40
   partition-and-heal trials).
2. An old snapshot rolled a follower's state machine back, losing three
   committed keys on that node.
3. Entries were acknowledged after a failed disk write.
4. The client gave up while the cluster was electing a leader (5 of 5 trials).
5. `TcpTransport::stop()` could hang forever (3 in about 49,500 cycles).
6. Destroying an `LruCache` holding 1,000,000 entries overflowed the stack.
7. A new leader could serve a stale read.

## Testing

CI runs the Release, ThreadSanitizer, and AddressSanitizer builds as three
separate jobs. The sanitizer commands and what the cluster regressions check
are in [docs/development.md](docs/development.md).
