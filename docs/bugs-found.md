# Bugs Found and Fixed

Defects found by code review and by fault injection on the in-process cluster:
partitions through `InProcessTransport`, and a storage double that fails on
demand. Each was reproduced first and then fixed with a local change; the
before and after numbers come from those reproductions.

## 1. A deposed leader reported a lost write as committed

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

## 2. An old snapshot rolled a follower's state machine back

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

## 3. Entries were acknowledged after a failed disk write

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

## 4. The client gave up while the cluster was electing a leader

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

## 5. `TcpTransport::stop()` could hang forever

- **Symptom:** shutdown hung in 3 of about 49,500 start/stop cycles. A debugger
  showed `stop()` blocked in `join` and one worker blocked in
  `pthread_cond_wait`.
- **Cause:** a lost wakeup. `stop()` cleared `running_` and called `notify_all`
  without holding the mutex under which the workers' wait predicate reads
  `running_`, so a worker between its predicate check and its wait missed the
  notification.
- **Fix:** clear the flag while holding that mutex.
- **Check:** no hang in about 224,000 cycles.

## 6. Destroying a large `LruCache` overflowed the stack

- **Symptom:** destroying a cache holding 1,000,000 entries crashed with a
  segmentation fault.
- **Cause:** entries were chained through `std::shared_ptr`, so releasing the
  head released the next node recursively, one stack frame per entry.
- **Fix:** keep the entries in a `std::list` and move them with `splice`; the
  list frees its nodes in a loop.
- **Check:** test "LRU: destroying and purging a large cache does not overflow
  the stack".

## 7. A new leader could serve a stale read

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
