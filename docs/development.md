# Development

Build variants, sanitizer runs, and local verification notes for
[cpp-cache](../README.md).

## Build Variants

For an application-only build without tests or benchmarks:

```bash
cmake -S . -B build-app -DBUILD_TESTING=OFF \
  -DCPP_CACHE_BUILD_BENCHMARKS=OFF
cmake --build build-app
```

Sources follow the LLVM style selected by `.clang-format`; run
`clang-format -i` on changed files.

## ThreadSanitizer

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

## AddressSanitizer and UndefinedBehaviorSanitizer

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCPP_CACHE_ENABLE_ASAN=ON
cmake --build build-asan -j2
ctest --test-dir build-asan --output-on-failure
```

An undefined-behaviour report fails the test instead of only printing. This
option cannot be combined with `CPP_CACHE_ENABLE_TSAN`. CI runs the Release,
ThreadSanitizer, and AddressSanitizer builds as three separate jobs.

## Local Verification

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

On 2026-12-13, a clean Clang 18.1.3 Release build with `-Werror` passed
144/144 tests. A three-process loopback run with file-backed state verified
CLI reads and writes over split TCP listeners, election after stopping the
leader abruptly, and recovery after restarting the cluster from disk.
