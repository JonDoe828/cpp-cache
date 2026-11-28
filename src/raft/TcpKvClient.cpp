#include "raft/TcpKvClient.h"

#include "TcpProtocol.h"
#include "TcpSocket.h"

#include <chrono>
#include <stdexcept>
#include <thread>
#include <utility>

namespace cppcache::raft {

namespace {

constexpr std::chrono::milliseconds kRetryInterval{50};

} // namespace

TcpKvClient::TcpKvClient(std::vector<Endpoint> servers,
                         std::chrono::milliseconds timeout)
    : servers_(std::move(servers)), timeout_(timeout) {
  if (servers_.empty() || timeout_ <= std::chrono::milliseconds(0) ||
      timeout_ > std::chrono::milliseconds(tcp::kMaxClientTimeoutMillis))
    throw std::invalid_argument("KV client requires servers and a timeout");
}

ReadResult TcpKvClient::get(const std::string &key) {
  const auto deadline = tcp::Deadline::clock::now() + timeout_;
  tcp::ClientWireRequest request;
  request.read = true;
  request.command.operation = storage::KvOperation::Put;
  request.command.key = key;
  request.command.clientId = "read";
  request.command.requestId = 1;
  auto response = sendRequest(std::move(request), deadline);
  return {response.status, response.leaderId, std::move(response.value)};
}

SubmitResult TcpKvClient::put(const std::string &key, const std::string &value,
                              const std::string &clientId,
                              std::uint64_t requestId) {
  return write(storage::KvOperation::Put, key, value, clientId, requestId);
}

SubmitResult TcpKvClient::append(const std::string &key,
                                 const std::string &value,
                                 const std::string &clientId,
                                 std::uint64_t requestId) {
  return write(storage::KvOperation::Append, key, value, clientId, requestId);
}

SubmitResult TcpKvClient::erase(const std::string &key,
                                const std::string &clientId,
                                std::uint64_t requestId) {
  return write(storage::KvOperation::Erase, key, "", clientId, requestId);
}

SubmitResult TcpKvClient::write(storage::KvOperation operation,
                                const std::string &key,
                                const std::string &value,
                                const std::string &clientId,
                                std::uint64_t requestId) {
  const auto deadline = tcp::Deadline::clock::now() + timeout_;
  auto response = sendRequest(
      {false, {operation, key, value, clientId, requestId}}, deadline);
  return {response.status, response.leaderId, std::move(response.applyResult)};
}

tcp::ClientWireResponse TcpKvClient::sendRequest(tcp::ClientWireRequest request,
                                                 tcp::Deadline deadline) {
  const auto order = attemptOrder();
  for (;;) {
    for (std::size_t attempt = 0; attempt < order.size(); ++attempt) {
      const auto now = tcp::Deadline::clock::now();
      if (now >= deadline)
        return {};

      // Reserve time for later servers if this one stops responding.
      const auto serversLeft =
          static_cast<tcp::Deadline::duration::rep>(order.size() - attempt);
      const auto attemptBudget = (deadline - now) / serversLeft;
      if (attemptBudget <= tcp::Deadline::duration::zero())
        continue;
      const auto attemptDeadline = now + attemptBudget;
      request.timeoutMillis = static_cast<std::uint32_t>(
          std::chrono::ceil<std::chrono::milliseconds>(attemptBudget).count());

      const auto index = order[attempt];
      auto payload = tcp::callEndpoint(
          servers_[index], attemptDeadline, tcp::kClientRequest,
          tcp::encode(request), tcp::kClientResponse);
      if (!payload)
        continue;
      auto response = tcp::decodeClientResponse(*payload);
      if (response.status == ClientStatus::Committed) {
        leaderIndex_ = index;
        return response;
      }
    }
    // An empty pass usually means the cluster is electing a leader.
    if (tcp::Deadline::clock::now() + kRetryInterval >= deadline)
      break;
    std::this_thread::sleep_for(kRetryInterval);
  }
  return {};
}

std::vector<std::size_t> TcpKvClient::attemptOrder() const {
  std::vector<std::size_t> order;
  order.reserve(servers_.size());
  if (leaderIndex_ && *leaderIndex_ < servers_.size())
    order.push_back(*leaderIndex_);
  for (std::size_t index = 0; index < servers_.size(); ++index) {
    if (!leaderIndex_ || index != *leaderIndex_)
      order.push_back(index);
  }
  return order;
}

} // namespace cppcache::raft
