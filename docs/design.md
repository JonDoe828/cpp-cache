# Design Notes

Longer design notes for [cpp-cache](../README.md): the cache policies, the
replicated KV components, known boundaries, and design trade-offs.

## Implemented Policies

- **LRU (Least Recently Used)**
  O(1) average operations using a hash map and a doubly linked list.

- **LFU (Least Frequently Used)**
  Ordinary reads and inserts take O(1) average time using buckets for occupied
  frequencies. Aging sorts occupied frequencies and rebuilds the buckets with
  halved frequencies.

- **ARC (Adaptive Replacement Cache)**
  T1 tracks recently seen entries and T2 tracks entries seen repeatedly. Both
  resident lists use LRU order. The key-only ghost lists B1 and B2 adjust the
  target split between T1 and T2.

### Node Cache Shards and Policy Selection

Each node defaults to `--cache-shards 4` and splits its total `--cache-capacity`
across the local shards. A key always routes to the same shard. With a positive
capacity, the effective shard count is capped at that capacity. Use
`--cache-shards 1` for a single-shard comparison. Capacity zero disables
caching. Every node still replicates the complete KV data set.

The default `--cache-policy auto` starts each shard with LRU-K. Each shard
collects 4,096 operations per sample, counting reads that find a value, writes,
and deletes. The read that fills the sample or the next successful read
triggers evaluation. Each of the six policies replays the sample through its
last read. Later writes and deletes cannot affect the hit count. A sample
without reads skips replay entirely. A shard switches only when another
policy earns more read hits. Ties keep the active policy. The node logs the
effective shard count and each shard's active policy.

Use `--cache-policy lru`, `lfu`, `arc`, `lru-k`, `lfu-k`, or `arc-k` to pin
one policy across the node's shards. LFU uses the library's default aging
threshold. The three K variants keep a candidate history bounded by each
shard's capacity and admit a candidate on its second access.

## Replicated KV Components

The architecture diagrams are available in [English](architecture-sketch-en.drawio)
and [Chinese](architecture.drawio). The [write sequence](raft-write-sequence.drawio.png)
shows how the next batch's disk write can overlap the previous batch's apply
and reply. The PNGs include editable draw.io data, and the
[write sequence source](raft-write-sequence.drawio) is also available.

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
live in `src/tcp/`. Include the public TCP headers as `tcp/TcpEndpoint.h`,
`tcp/TcpKvClient.h`, and `tcp/TcpTransport.h`.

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
- File-backed Raft limits each command's key, value and client ID to 64 MiB
  apiece. The native `RaftNode::submit` API throws `std::invalid_argument`
  before queuing a command that exceeds any of these limits. This leaves
  the rest of the write group eligible for persistence. The in-memory store
  imposes no such field limit. TCP has its own limit on the entire frame.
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
- When enabled, the apply path attempts snapshot compaction synchronously
  after at least `snapshotThreshold` entries have been applied since the last
  attempt. In the 2026-11-14 run below, encoding one million small keys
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

- **Current approach:** recovery reads a complete state file. Each save
  rewrites the retained log and snapshot, so its cost grows with their size.
  `snapshotThreshold` controls how often the node attempts compaction.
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
