#pragma once

#include "storage/IKvStore.h"
#include "storage/KvCommand.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>

namespace cppcache::storage {

struct ClientRequestRecord {
  std::uint64_t requestId{0};
  std::uint64_t applySequence{0};

  bool operator==(const ClientRequestRecord &) const = default;
};

struct KvSnapshot {
  IKvStore::Entries entries;
  std::unordered_map<std::string, ClientRequestRecord> clients;
  std::uint64_t lastApplySequence{0};
};

// Replicated state machine applying KvCommands to an IKvStore. It remembers
// the latest request id per client (up to kMaxTrackedClients) so a repeated
// request is not applied twice.
class KvStateMachine {
public:
  static constexpr std::size_t kMaxTrackedClients = 4096;

  // Concurrent mode requires a store that supports overlapping get() calls.
  enum class ReadMode { Serialized, Concurrent };

  explicit KvStateMachine(std::unique_ptr<IKvStore> store,
                          ReadMode readMode = ReadMode::Serialized);

  ApplyResult apply(const KvCommand &command);
  std::optional<std::string> get(const std::string &key);
  std::size_t size() const;

  KvSnapshot snapshot() const;
  static void validateSnapshot(const KvSnapshot &snapshot);
  void restore(const KvSnapshot &snapshot);

private:
  using ClientRecords = std::unordered_map<std::string, ClientRequestRecord>;

  void recordAppliedRequestLocked(const KvCommand &command,
                                  ClientRecords::iterator requestIt);

  mutable std::shared_mutex mutex_;
  std::unique_ptr<IKvStore> store_;
  const ReadMode readMode_;
  ClientRecords clients_;
  std::map<std::uint64_t, std::string> clientsBySequence_;
  std::uint64_t lastApplySequence_{0};
};

} // namespace cppcache::storage
