#include "tcp/TcpTransport.h"

#include "TcpProtocol.h"
#include "TcpSocket.h"
#include "raft/RaftNode.h"

#include <arpa/inet.h>
#ifdef __linux__
#include <sys/epoll.h>
#else
#include <poll.h>
#endif
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <new>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace cppcache::raft {
namespace {

// Workers serving inbound Raft RPCs.
constexpr int kRaftRpcWorkerCount = 4;
// Fewer KV workers than the group commit limit would cap every batch below it.
static_assert(TcpTransport::kClientWorkerCount >=
              RaftNode::kMaxGroupCommitEntries);
constexpr std::size_t kMaxPendingConnections = 128;
constexpr std::size_t kMaxQueuedClientRequests = 16;
// Shared by queued requests and the ones KV workers are serving, so more
// workers do not raise the memory held by client requests.
constexpr std::size_t kMaxAdmittedClientBytes = tcp::kMaxFrameSize;
constexpr std::size_t kMaxInboundFrameBytes =
    kRaftRpcWorkerCount * tcp::kMaxInstallSnapshotFrameSize;
constexpr std::size_t kSmallFrameBytes = 4096;
constexpr std::size_t kReadChunkBytes = 256 * 1024;
// Check idle connection deadlines and running_ even when no socket is ready.
constexpr int kReceivePollIntervalMillis = 100;
// Extra socket timeout for accepted connections on top of the RPC timeout.
constexpr std::chrono::milliseconds kAcceptedSocketTimeoutMargin{2000};

enum class ReadStatus { Pending, Complete, Failed };

ReadStatus readChunk(int socket, char *data, std::size_t size,
                     std::size_t &offset) {
  if (offset == size)
    return ReadStatus::Complete;
  const auto received = ::recv(socket, data + offset,
                               std::min(size - offset, kReadChunkBytes),
                               MSG_DONTWAIT);
  if (received > 0) {
    offset += static_cast<std::size_t>(received);
    return offset == size ? ReadStatus::Complete : ReadStatus::Pending;
  }
  if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
    return ReadStatus::Pending;
  return ReadStatus::Failed;
}

} // namespace

TcpTransport::TcpTransport(NodeId localId, Endpoint listenEndpoint,
                           std::unordered_map<NodeId, Endpoint> peers,
                           std::chrono::milliseconds rpcTimeout)
    : localId_(localId), listenEndpoint_(std::move(listenEndpoint)),
      peers_(std::move(peers)), rpcTimeout_(rpcTimeout) {
  if (listenEndpoint_.port == 0 || rpcTimeout_ <= std::chrono::milliseconds(0))
    throw std::invalid_argument("invalid TCP transport configuration");

  std::set<std::pair<std::string_view, std::uint16_t>> endpoints;
  endpoints.emplace(listenEndpoint_.host, listenEndpoint_.port);
  for (const auto &[id, endpoint] : peers_) {
    if (id != localId_ && !endpoints.emplace(endpoint.host, endpoint.port).second)
      throw std::invalid_argument("Raft peers must use distinct TCP endpoints");
  }
}

TcpTransport::~TcpTransport() { stop(); }

void TcpTransport::attach(RaftNode *node) {
  if (!node || node->id() != localId_)
    throw std::invalid_argument("TCP transport node id mismatch");
  node_ = node;
}

void TcpTransport::start(Traffic traffic) {
  if (!node_)
    throw std::logic_error("attach a Raft node before starting TCP transport");
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true))
    return;
  try {
    listenSocket_ = tcp::createListener(listenEndpoint_);
    if (listenSocket_ < 0)
      throw std::runtime_error("failed to listen on TCP endpoint " +
                               listenEndpoint_.host + ':' +
                               std::to_string(listenEndpoint_.port));
#ifdef __linux__
    epollFd_ = ::epoll_create1(EPOLL_CLOEXEC);
    epoll_event listener{};
    listener.events = EPOLLIN;
    listener.data.fd = listenSocket_;
    if (epollFd_ < 0 ||
        ::epoll_ctl(epollFd_, EPOLL_CTL_ADD, listenSocket_, &listener) != 0) {
      const int error = errno;
      throw std::system_error(error, std::generic_category(),
                              "failed to monitor TCP listener");
    }
#endif
    const int dispatchWorkers =
        traffic == Traffic::Client ? 1 : kRaftRpcWorkerCount;
    for (int index = 0; index < dispatchWorkers; ++index)
      workers_.emplace_back(&TcpTransport::workerLoop, this);
    if (traffic != Traffic::Raft) {
      for (std::size_t index = 0; index < kClientWorkerCount; ++index)
        clientWorkers_.emplace_back(&TcpTransport::clientWorkerLoop, this);
    }
    receiveThread_ = std::thread(&TcpTransport::receiveLoop, this, traffic);
  } catch (...) {
    stop();
    throw;
  }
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
  if (receiveThread_.joinable())
    receiveThread_.join();
#ifdef __linux__
  if (epollFd_ >= 0) {
    ::close(epollFd_);
    epollFd_ = -1;
  }
#endif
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
    inboundFrameBytes_.store(0, std::memory_order_relaxed);
  }
  {
    std::lock_guard<std::mutex> lock(clientQueueMutex_);
    for (const auto &connection : clientConnections_)
      ::close(connection.socket);
    clientConnections_.clear();
    admittedClientBytes_ = 0;
  }
}

std::optional<RequestVoteResponse>
TcpTransport::requestVote(NodeId target, const RequestVoteRequest &request) {
  return tcp::tryDecodeResponse(
      call(target, tcp::kRequestVote, tcp::encode(request),
           tcp::kRequestVoteResponse),
      tcp::decodeRequestVoteResponse);
}

std::optional<AppendEntriesResponse>
TcpTransport::appendEntries(NodeId target,
                            const AppendEntriesRequest &request) {
  return tcp::tryDecodeResponse(
      call(target, tcp::kAppendEntries, tcp::encode(request),
           tcp::kAppendEntriesResponse),
      tcp::decodeAppendEntriesResponse);
}

std::optional<InstallSnapshotResponse>
TcpTransport::installSnapshot(NodeId target,
                              const InstallSnapshotRequest &request) {
  return tcp::tryDecodeResponse(
      call(target, tcp::kInstallSnapshot, tcp::encode(request),
           tcp::kInstallSnapshotResponse),
      tcp::decodeInstallSnapshotResponse);
}

std::optional<std::string> TcpTransport::call(NodeId target, std::uint8_t type,
                                              const std::string &payload,
                                              std::uint8_t expectedResponse) {
  if (const auto endpoint = peers_.find(target); endpoint != peers_.end())
    return tcp::callEndpoint(endpoint->second, rpcTimeout_, type, payload,
                             expectedResponse);
  return std::nullopt;
}

struct TcpTransport::PendingConnection {
  Connection connection;
  std::array<char, sizeof(std::uint32_t) + 1> header{};
  std::size_t headerOffset{0};
  std::size_t payloadOffset{0};

  ReadStatus readFrame(Traffic traffic,
                       std::atomic<std::size_t> &bufferedBytes) {
    if (headerOffset < header.size()) {
      const auto status = readChunk(connection.socket, header.data(),
                                    header.size(), headerOffset);
      if (status == ReadStatus::Failed || headerOffset < sizeof(std::uint32_t))
        return status;
      std::uint32_t networkSize;
      std::memcpy(&networkSize, header.data(), sizeof(networkSize));
      const auto size = ntohl(networkSize);
      if (size == 0 || size > tcp::kMaxInstallSnapshotFrameSize)
        return ReadStatus::Failed;
      if (status != ReadStatus::Complete)
        return status;
      connection.type = static_cast<std::uint8_t>(header.back());
      if (!preparePayload(traffic, size, bufferedBytes))
        return ReadStatus::Failed;
    }
    return readChunk(connection.socket, connection.payload.get(),
                     connection.payloadSize, payloadOffset);
  }

private:
  bool preparePayload(Traffic traffic, std::uint32_t size,
                      std::atomic<std::size_t> &bufferedBytes) {
    const bool raftRequest = connection.type == tcp::kRequestVote ||
                             connection.type == tcp::kAppendEntries ||
                             connection.type == tcp::kInstallSnapshot;
    if ((traffic == Traffic::Raft && !raftRequest) ||
        (traffic == Traffic::Client && connection.type != tcp::kClientRequest))
      return false;
    if (size > tcp::frameSizeLimit(connection.type))
      return false;
    const std::size_t payloadSize = size - 1;
    // Leave room for small RPCs if large frames use up their buffer budget.
    constexpr auto smallFrameHeadroom =
        kSmallFrameBytes * kMaxPendingConnections;
    const auto inboundBudget =
        traffic == Traffic::Client ? tcp::kMaxFrameSize : kMaxInboundFrameBytes;
    const auto limit =
        inboundBudget +
        (payloadSize <= kSmallFrameBytes ? smallFrameHeadroom : 0);
    const auto buffered = bufferedBytes.load(std::memory_order_relaxed);
    if (buffered + payloadSize > limit)
      return false;
    if (payloadSize > 0) {
      connection.payload.reset(new (std::nothrow) char[payloadSize]);
      if (!connection.payload)
        return false;
    }
    connection.payloadSize = payloadSize;
    bufferedBytes.fetch_add(payloadSize, std::memory_order_relaxed);
    return true;
  }
};

int TcpTransport::acceptConnection(std::size_t pendingCount) {
  const int socket = ::accept(listenSocket_, nullptr, nullptr);
  if (socket < 0) {
    if (errno != EINTR && errno != ECONNABORTED && errno != EAGAIN &&
        errno != EWOULDBLOCK)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return -1;
  }
  {
    std::lock_guard<std::mutex> lock(queueMutex_);
    const auto waiting = pendingCount + connections_.size();
    if (!running_.load() || waiting >= kMaxPendingConnections) {
      ::close(socket);
      return -1;
    }
  }
#ifdef __linux__
  epoll_event reader{};
  reader.events = EPOLLIN;
  reader.data.fd = socket;
  if (::epoll_ctl(epollFd_, EPOLL_CTL_ADD, socket, &reader) != 0) {
    ::close(socket);
    return -1;
  }
#endif
  return socket;
}

void TcpTransport::finishConnection(Connection &connection, bool complete) {
  const int socket = connection.socket;
#ifdef __linux__
  (void)::epoll_ctl(epollFd_, EPOLL_CTL_DEL, socket, nullptr);
#endif
  bool queued = false;
  if (complete) {
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (running_.load()) {
      connections_.push_back(std::move(connection));
      queued = true;
    }
  }
  if (queued) {
    queueCondition_.notify_one();
  } else {
    ::close(socket);
    connection.payload.reset();
    inboundFrameBytes_.fetch_sub(connection.payloadSize,
                                 std::memory_order_relaxed);
  }
}

void TcpTransport::receiveLoop(Traffic traffic) {
  std::unordered_map<int, PendingConnection> pending;
  const auto frameTimeout = rpcTimeout_ + kAcceptedSocketTimeoutMargin;

  while (running_.load()) {
#ifdef __linux__
    std::array<epoll_event, kMaxPendingConnections + 1> events;
    const int result = ::epoll_wait(epollFd_, events.data(), events.size(),
                                    kReceivePollIntervalMillis);
    const int count = result;
    const auto readySocket = [&](int index) { return events[index].data.fd; };
#else
    std::array<pollfd, kMaxPendingConnections + 1> descriptors;
    int count = 0;
    descriptors[count++] = {listenSocket_, POLLIN, 0};
    for (const auto &entry : pending)
      descriptors[count++] = {entry.first, POLLIN, 0};
    const int result =
        ::poll(descriptors.data(), count, kReceivePollIntervalMillis);
    const auto readySocket = [&](int index) {
      return descriptors[index].revents ? descriptors[index].fd : -1;
    };
#endif
    if (result < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (!running_.load())
      break;

    bool listenerReady = false;
    for (int index = 0; index < count; ++index) {
      const int socket = readySocket(index);
      if (socket == listenSocket_) {
        listenerReady = true;
        continue;
      }
      const auto position = pending.find(socket);
      if (position == pending.end())
        continue;
      auto &reader = position->second;
      const auto deadline = reader.connection.acceptedAt + frameTimeout;
      const auto status = tcp::Deadline::clock::now() < deadline
                              ? reader.readFrame(traffic, inboundFrameBytes_)
                              : ReadStatus::Failed;
      if (status != ReadStatus::Pending) {
        finishConnection(reader.connection, status == ReadStatus::Complete);
        pending.erase(position);
      }
    }
    const auto now = tcp::Deadline::clock::now();
    for (auto position = pending.begin(); position != pending.end();) {
      auto &connection = position->second.connection;
      if (now >= connection.acceptedAt + frameTimeout) {
        finishConnection(connection, false);
        position = pending.erase(position);
      } else {
        ++position;
      }
    }

    // Accept after consuming the batch so a reused fd cannot match an old
    // event.
    if (!listenerReady)
      continue;
    const int socket = acceptConnection(pending.size());
    if (socket < 0)
      continue;
    auto &connection = pending[socket].connection;
    connection.socket = socket;
    connection.acceptedAt = tcp::Deadline::clock::now();
  }
  for (auto &entry : pending)
    finishConnection(entry.second.connection, false);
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
      connection = std::move(connections_.front());
      connections_.pop_front();
    }
    if (!handleConnection(connection))
      ::close(connection.socket);
    connection.payload.reset();
    inboundFrameBytes_.fetch_sub(connection.payloadSize,
                                std::memory_order_relaxed);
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
    }
    handleClientRequest(connection);
    ::close(connection.socket);
    std::lock_guard<std::mutex> lock(clientQueueMutex_);
    admittedClientBytes_ -= connection.wireBytes;
  }
}

bool TcpTransport::handleConnection(const Connection &connection) {
  try {
    const int socket = connection.socket;
    const auto frameDeadline =
        connection.acceptedAt + rpcTimeout_ + kAcceptedSocketTimeoutMargin;
    if (tcp::Deadline::clock::now() >= frameDeadline)
      return false;
    const auto payload = connection.payload
                             ? std::string_view(connection.payload.get(),
                                                connection.payloadSize)
                             : std::string_view{};
    if (connection.type == tcp::kClientRequest) {
      auto request = tcp::decodeClientRequest(payload);
      const auto deadline = connection.acceptedAt +
                            std::chrono::milliseconds(request.timeoutMillis);
      const std::size_t wireBytes = payload.size();
      {
        std::lock_guard<std::mutex> lock(clientQueueMutex_);
        if (!running_.load() || std::chrono::steady_clock::now() >= deadline ||
            clientConnections_.size() >= kMaxQueuedClientRequests ||
            wireBytes > kMaxAdmittedClientBytes - admittedClientBytes_)
          return false;
        clientConnections_.push_back({socket, request.read,
                                      std::move(request.command), deadline,
                                      wireBytes});
        admittedClientBytes_ += wireBytes;
      }
      clientQueueCondition_.notify_one();
      return true;
    }
    switch (connection.type) {
    case tcp::kRequestVote: {
      const auto response =
          node_->handleRequestVote(tcp::decodeRequestVote(payload));
      (void)tcp::sendFrame(socket, tcp::kRequestVoteResponse,
                           tcp::encode(response), frameDeadline);
      break;
    }
    case tcp::kAppendEntries: {
      const auto response =
          node_->handleAppendEntries(tcp::decodeAppendEntries(payload));
      (void)tcp::sendFrame(socket, tcp::kAppendEntriesResponse,
                           tcp::encode(response), frameDeadline);
      break;
    }
    case tcp::kInstallSnapshot: {
      const auto response = node_->handleInstallSnapshot(
          tcp::decodeInstallSnapshot(payload));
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
      auto result = node_->read(connection.command.key, timeout);
      response.status = result.status;
      response.leaderId = result.leaderId;
      response.value = std::move(result.value);
    } else {
      auto result = node_->submit(connection.command, timeout);
      response.status = result.status;
      response.leaderId = result.leaderId;
      response.applyResult = std::move(result.result);
    }
    (void)tcp::sendFrame(connection.socket, tcp::kClientResponse,
                         tcp::encode(response), connection.deadline);
  } catch (const std::exception &) {
    // A failed request just closes the connection; the client sees the
    // missing response as a failed request and retries.
  }
}

} // namespace cppcache::raft
