#include "raft/TcpTransport.h"

#include "TcpProtocol.h"
#include "TcpSocket.h"
#include "raft/RaftNode.h"

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <utility>

namespace cppcache::raft {
namespace {

// Workers serving inbound Raft RPCs.
constexpr int kRaftRpcWorkerCount = 4;
// Workers serving inbound client requests, kept separate so slow client
// operations cannot starve Raft RPCs.
constexpr int kClientWorkerCount = 2;
constexpr std::size_t kMaxPendingConnections = 128;
constexpr std::size_t kMaxQueuedClientRequests = 16;
constexpr std::size_t kMaxQueuedClientBytes = tcp::kMaxFrameSize;
// How long the accept loop waits for a connection before re-checking
// whether the transport is still running.
constexpr int kAcceptPollIntervalMillis = 100;
// Extra socket timeout for accepted connections on top of the RPC timeout.
constexpr std::chrono::milliseconds kAcceptedSocketTimeoutMargin{2000};

} // namespace

TcpTransport::TcpTransport(NodeId localId, Endpoint listenEndpoint,
                           std::unordered_map<NodeId, Endpoint> peers,
                           std::chrono::milliseconds rpcTimeout)
    : localId_(localId), listenEndpoint_(std::move(listenEndpoint)),
      peers_(std::move(peers)), rpcTimeout_(rpcTimeout) {
  if (listenEndpoint_.port == 0 || rpcTimeout_ <= std::chrono::milliseconds(0))
    throw std::invalid_argument("invalid TCP transport configuration");
}

TcpTransport::~TcpTransport() { stop(); }

void TcpTransport::attach(RaftNode *node) {
  if (!node || node->id() != localId_)
    throw std::invalid_argument("TCP transport node id mismatch");
  node_ = node;
}

void TcpTransport::start() {
  if (!node_)
    throw std::logic_error("attach a Raft node before starting TCP transport");
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true))
    return;
  listenSocket_ = tcp::createListener(listenEndpoint_);
  if (listenSocket_ < 0) {
    running_.store(false);
    throw std::runtime_error("failed to listen on TCP endpoint");
  }
  for (int index = 0; index < kRaftRpcWorkerCount; ++index)
    workers_.emplace_back(&TcpTransport::workerLoop, this);
  for (int index = 0; index < kClientWorkerCount; ++index)
    clientWorkers_.emplace_back(&TcpTransport::clientWorkerLoop, this);
  acceptThread_ = std::thread(&TcpTransport::acceptLoop, this);
}

void TcpTransport::stop() {
  {
    // Both queue predicates read running_ under their respective mutexes.
    std::scoped_lock lock(queueMutex_, clientQueueMutex_);
    if (!running_.exchange(false))
      return;
  }
  queueCondition_.notify_all();
  clientQueueCondition_.notify_all();
  if (acceptThread_.joinable())
    acceptThread_.join();
  if (listenSocket_ >= 0) {
    ::close(listenSocket_);
    listenSocket_ = -1;
  }
  for (auto &worker : workers_) {
    if (worker.joinable())
      worker.join();
  }
  workers_.clear();
  for (auto &worker : clientWorkers_) {
    if (worker.joinable())
      worker.join();
  }
  clientWorkers_.clear();
  {
    std::lock_guard<std::mutex> lock(queueMutex_);
    for (const auto &connection : connections_)
      ::close(connection.socket);
    connections_.clear();
  }
  {
    std::lock_guard<std::mutex> lock(clientQueueMutex_);
    for (const auto &connection : clientConnections_)
      ::close(connection.socket);
    clientConnections_.clear();
    queuedClientBytes_ = 0;
  }
}

std::optional<RequestVoteResponse>
TcpTransport::requestVote(NodeId target, const RequestVoteRequest &request) {
  auto payload = call(target, tcp::kRequestVote, tcp::encode(request),
                      tcp::kRequestVoteResponse);
  if (!payload)
    return std::nullopt;
  return tcp::decodeRequestVoteResponse(*payload);
}

std::optional<AppendEntriesResponse>
TcpTransport::appendEntries(NodeId target,
                            const AppendEntriesRequest &request) {
  auto payload = call(target, tcp::kAppendEntries, tcp::encode(request),
                      tcp::kAppendEntriesResponse);
  if (!payload)
    return std::nullopt;
  return tcp::decodeAppendEntriesResponse(*payload);
}

std::optional<InstallSnapshotResponse>
TcpTransport::installSnapshot(NodeId target,
                              const InstallSnapshotRequest &request) {
  auto payload = call(target, tcp::kInstallSnapshot, tcp::encode(request),
                      tcp::kInstallSnapshotResponse);
  if (!payload)
    return std::nullopt;
  return tcp::decodeInstallSnapshotResponse(*payload);
}

std::optional<std::string> TcpTransport::call(NodeId target, std::uint8_t type,
                                              const std::string &payload,
                                              std::uint8_t expectedResponse) {
  auto endpoint = peers_.find(target);
  if (endpoint == peers_.end())
    return std::nullopt;
  return tcp::callEndpoint(endpoint->second, rpcTimeout_, type, payload,
                           expectedResponse);
}

void TcpTransport::acceptLoop() {
  while (running_.load()) {
    pollfd descriptor{listenSocket_, POLLIN, 0};
    const int ready = ::poll(&descriptor, 1, kAcceptPollIntervalMillis);
    if (ready < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (ready == 0 || !running_.load())
      continue;
    const int socket = ::accept(listenSocket_, nullptr, nullptr);
    if (socket < 0) {
      // Never leave the loop: a transient failure such as EMFILE must not
      // leave the node deaf. Back off so exhausted descriptors do not spin.
      if (errno != EINTR && errno != ECONNABORTED)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    const auto acceptedAt = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> lock(queueMutex_);
      if (!running_.load() || connections_.size() >= kMaxPendingConnections) {
        ::close(socket);
        continue;
      }
      connections_.push_back({socket, acceptedAt});
    }
    queueCondition_.notify_one();
  }
}

void TcpTransport::workerLoop() {
  while (true) {
    Connection connection;
    {
      std::unique_lock<std::mutex> lock(queueMutex_);
      queueCondition_.wait(
          lock, [&] { return !running_.load() || !connections_.empty(); });
      if (!running_.load())
        return;
      connection = connections_.front();
      connections_.pop_front();
    }
    if (!handleConnection(connection))
      ::close(connection.socket);
  }
}

void TcpTransport::clientWorkerLoop() {
  while (true) {
    ClientConnection connection;
    {
      std::unique_lock<std::mutex> lock(clientQueueMutex_);
      clientQueueCondition_.wait(lock, [&] {
        return !running_.load() || !clientConnections_.empty();
      });
      if (!running_.load())
        return;
      connection = std::move(clientConnections_.front());
      clientConnections_.pop_front();
      queuedClientBytes_ -= connection.wireBytes;
    }
    handleClientRequest(connection);
    ::close(connection.socket);
  }
}

bool TcpTransport::handleConnection(const Connection &connection) {
  try {
    const int socket = connection.socket;
    const auto frameDeadline =
        connection.acceptedAt + rpcTimeout_ + kAcceptedSocketTimeoutMargin;
    auto frame = tcp::receiveFrame(socket, frameDeadline);
    if (!frame)
      return false;
    if (frame->first == tcp::kClientRequest) {
      auto request = tcp::decodeClientRequest(frame->second);
      const auto deadline = connection.acceptedAt +
                            std::chrono::milliseconds(request.timeoutMillis);
      const std::size_t wireBytes = frame->second.size();
      {
        std::lock_guard<std::mutex> lock(clientQueueMutex_);
        if (!running_.load() || std::chrono::steady_clock::now() >= deadline ||
            clientConnections_.size() >= kMaxQueuedClientRequests ||
            wireBytes > kMaxQueuedClientBytes - queuedClientBytes_)
          return false;
        clientConnections_.push_back({socket, request.read,
                                      std::move(request.command), deadline,
                                      wireBytes});
        queuedClientBytes_ += wireBytes;
      }
      clientQueueCondition_.notify_one();
      return true;
    }
    switch (frame->first) {
    case tcp::kRequestVote: {
      const auto response =
          node_->handleRequestVote(tcp::decodeRequestVote(frame->second));
      (void)tcp::sendFrame(socket, tcp::kRequestVoteResponse,
                           tcp::encode(response), frameDeadline);
      break;
    }
    case tcp::kAppendEntries: {
      const auto response =
          node_->handleAppendEntries(tcp::decodeAppendEntries(frame->second));
      (void)tcp::sendFrame(socket, tcp::kAppendEntriesResponse,
                           tcp::encode(response), frameDeadline);
      break;
    }
    case tcp::kInstallSnapshot: {
      const auto response = node_->handleInstallSnapshot(
          tcp::decodeInstallSnapshot(frame->second));
      (void)tcp::sendFrame(socket, tcp::kInstallSnapshotResponse,
                           tcp::encode(response), frameDeadline);
      break;
    }
    default:
      break;
    }
  } catch (const std::exception &) {
    // A malformed frame just closes the connection; the caller sees the
    // missing response as a failed RPC and retries.
  }
  return false;
}

void TcpTransport::handleClientRequest(const ClientConnection &connection) {
  try {
    const auto remaining =
        connection.deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero())
      return;
    const auto timeout =
        std::chrono::ceil<std::chrono::milliseconds>(remaining);
    tcp::ClientWireResponse response;
    if (connection.read) {
      const auto result = node_->read(connection.command.key, timeout);
      response.status = result.status;
      response.leaderId = result.leaderId;
      response.value = result.value;
    } else {
      const auto result = node_->submit(connection.command, timeout);
      response.status = result.status;
      response.leaderId = result.leaderId;
      response.applyResult = result.result;
    }
    (void)tcp::sendFrame(connection.socket, tcp::kClientResponse,
                         tcp::encode(response), connection.deadline);
  } catch (const std::exception &) {
    // A failed request just closes the connection; the client sees the
    // missing response as a failed request and retries.
  }
}

} // namespace cppcache::raft
