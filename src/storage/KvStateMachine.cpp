#include "storage/KvStateMachine.h"

#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace cppcache::storage {
namespace {

std::map<std::uint64_t, std::string>
indexSnapshotClients(const KvSnapshot &snapshot) {
  if (snapshot.clients.size() > KvStateMachine::kMaxTrackedClients)
    throw std::invalid_argument("snapshot has too many client records");

  std::map<std::uint64_t, std::string> clientsBySequence;
  for (const auto &[clientId, record] : snapshot.clients) {
    if (clientId.empty() || record.requestId == 0 ||
        record.applySequence == 0 ||
        record.applySequence > snapshot.lastApplySequence ||
        !clientsBySequence.emplace(record.applySequence, clientId).second)
      throw std::invalid_argument("snapshot has invalid client records");
  }
  return clientsBySequence;
}

} // namespace

KvStateMachine::KvStateMachine(std::unique_ptr<IKvStore> store,
                               ReadMode readMode)
    : store_(std::move(store)), readMode_(readMode) {
  if (!store_)
    throw std::invalid_argument("state machine store must not be null");
}

ApplyResult KvStateMachine::apply(const KvCommand &command) {
  if (!isValidKvOperation(command.operation))
    throw std::invalid_argument("invalid KV operation");
  if (command.operation == KvOperation::NoOp)
    return {true, std::nullopt};
  if (command.clientId.empty())
    throw std::invalid_argument("client id must not be empty");
  if (command.requestId == 0)
    throw std::invalid_argument("request id must be greater than zero");

  std::lock_guard lock(mutex_);
  auto requestIt = clients_.find(command.clientId);
  if (requestIt != clients_.end() &&
      command.requestId <= requestIt->second.requestId) {
    return {false, store_->get(command.key)};
  }
  if (lastApplySequence_ == std::numeric_limits<std::uint64_t>::max())
    throw std::overflow_error("client apply sequence exhausted");

  std::optional<std::string> result;
  switch (command.operation) {
  case KvOperation::Put:
    store_->put(command.key, command.value);
    result = command.value;
    break;
  case KvOperation::Append: {
    std::string value = store_->get(command.key).value_or("");
    value += command.value;
    store_->put(command.key, value);
    result = std::move(value);
    break;
  }
  case KvOperation::Erase:
    result = store_->get(command.key);
    (void)store_->erase(command.key);
    break;
  case KvOperation::NoOp:
    break;
  }

  recordAppliedRequestLocked(command, requestIt);
  return {true, std::move(result)};
}

void KvStateMachine::recordAppliedRequestLocked(
    const KvCommand &command, ClientRecords::iterator requestIt) {
  if (requestIt == clients_.end() && clients_.size() >= kMaxTrackedClients) {
    const auto leastRecent = clientsBySequence_.begin();
    clients_.erase(leastRecent->second);
    clientsBySequence_.erase(leastRecent);
  }
  const std::uint64_t sequence = ++lastApplySequence_;
  const ClientRequestRecord record{command.requestId, sequence};
  if (requestIt != clients_.end()) {
    auto previous = clientsBySequence_.extract(requestIt->second.applySequence);
    requestIt->second = record;
    if (previous) {
      previous.key() = sequence;
      clientsBySequence_.insert(clientsBySequence_.end(), std::move(previous));
      return;
    }
  } else {
    clients_.emplace(command.clientId, record);
  }
  clientsBySequence_.emplace_hint(clientsBySequence_.end(), sequence,
                                  command.clientId);
}

std::optional<std::string> KvStateMachine::get(const std::string &key) {
  if (readMode_ == ReadMode::Concurrent) {
    std::shared_lock lock(mutex_);
    return store_->get(key);
  }
  std::lock_guard lock(mutex_);
  return store_->get(key);
}

std::size_t KvStateMachine::size() const {
  std::lock_guard lock(mutex_);
  return store_->size();
}

KvSnapshot KvStateMachine::snapshot() const {
  std::lock_guard lock(mutex_);
  return {store_->snapshot(), clients_, lastApplySequence_};
}

void KvStateMachine::validateSnapshot(const KvSnapshot &snapshot) {
  (void)indexSnapshotClients(snapshot);
}

void KvStateMachine::restore(const KvSnapshot &snapshot) {
  auto clientsBySequence = indexSnapshotClients(snapshot);
  std::lock_guard lock(mutex_);
  store_->restore(snapshot.entries);
  clients_ = snapshot.clients;
  clientsBySequence_ = std::move(clientsBySequence);
  lastApplySequence_ = snapshot.lastApplySequence;
}

} // namespace cppcache::storage
