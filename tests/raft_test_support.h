#pragma once

#include "raft/MemoryRaftStorage.h"
#include "storage/InMemoryKvStore.h"
#include "storage/KvStateMachine.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace raft_test {

using namespace std::chrono_literals;

template <typename Probe>
auto waitUntil(Probe probe, std::chrono::milliseconds timeout = 3s,
               std::chrono::milliseconds pollInterval = 10ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (auto result = probe())
      return result;
    std::this_thread::sleep_for(pollInterval);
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

// Storage whose save() can be switched to fail, simulating a dying disk.
class SwitchableStorage final : public cppcache::raft::IRaftStorage {
public:
  cppcache::raft::PersistedRaftState load() const override {
    return inner_.load();
  }
  void save(const cppcache::raft::PersistedRaftState &state) override {
    if (fail) {
      failureObserved.store(true);
      throw std::runtime_error("injected disk failure");
    }
    inner_.save(state);
  }
  std::atomic<bool> fail{false};
  std::atomic<bool> failureObserved{false};

private:
  cppcache::raft::MemoryRaftStorage inner_;
};

class TemporaryRaftStateFile {
public:
  explicit TemporaryRaftStateFile(std::string_view prefix)
      : path(std::filesystem::temp_directory_path() /
             (std::string(prefix) +
              std::to_string(
                  std::chrono::steady_clock::now().time_since_epoch().count()) +
              ".bin")),
        stagingPath_(path.string() + ".tmp") {}

  ~TemporaryRaftStateFile() {
    std::error_code error;
    std::filesystem::remove(stagingPath_, error);
    std::filesystem::remove(path, error);
  }

  TemporaryRaftStateFile(const TemporaryRaftStateFile &) = delete;
  TemporaryRaftStateFile &operator=(const TemporaryRaftStateFile &) = delete;

  const std::filesystem::path path;

private:
  const std::filesystem::path stagingPath_;
};

} // namespace raft_test
