#pragma once

#include "storage/InMemoryKvStore.h"
#include "storage/KvStateMachine.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace raft_test {

using namespace std::chrono_literals;

template <typename Probe>
auto waitUntil(Probe probe, std::chrono::milliseconds timeout = 3s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (auto result = probe())
      return result;
    std::this_thread::sleep_for(10ms);
  }
  return probe();
}

inline std::unique_ptr<cppcache::storage::KvStateMachine>
makeInMemoryStateMachine() {
  return std::make_unique<cppcache::storage::KvStateMachine>(
      std::make_unique<cppcache::storage::InMemoryKvStore>());
}

inline cppcache::storage::KvCommand put(std::string value,
                                        std::uint64_t requestId) {
  return {cppcache::storage::KvOperation::Put, "key", std::move(value),
          "client", requestId};
}

} // namespace raft_test
