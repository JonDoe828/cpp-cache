#include <catch2/catch_test_macros.hpp>

#include "TcpProtocol.h"
#include "TcpSocket.h"
#include "cache/internal/Sharding.h"
#include "raft/InProcessTransport.h"
#include "raft/MemoryRaftStorage.h"
#include "raft/RaftNode.h"
#include "raft_test_support.h"
#include "storage/CachedKvStore.h"
#include "storage/InMemoryKvStore.h"
#include "tcp/TcpEndpoint.h"
#include "tcp/TcpKvClient.h"
#include "tcp/TcpTransport.h"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using cppcache::raft::ClientStatus;
using cppcache::raft::Endpoint;
using cppcache::raft::InProcessTransport;
using cppcache::raft::MemoryRaftStorage;
using cppcache::raft::NodeId;
using cppcache::raft::RaftNode;
using cppcache::raft::RaftNodeOptions;
using cppcache::raft::ReadResult;
using cppcache::raft::Role;
using cppcache::raft::TcpKvClient;
using cppcache::raft::TcpTransport;
using cppcache::storage::CachedKvStore;
using cppcache::storage::IKvStore;
using cppcache::storage::InMemoryKvStore;
using cppcache::storage::KvStateMachine;
using raft_test::makeInMemoryStateMachine;
using raft_test::waitUntil;
namespace tcp = cppcache::raft::tcp;

namespace {

class LoopbackSocket {
public:
  LoopbackSocket() : socket_(::socket(AF_INET, SOCK_STREAM, 0)) {
    if (socket_ < 0)
      throw std::runtime_error("failed to create loopback socket");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(socket_, reinterpret_cast<sockaddr *>(&address),
               sizeof(address)) != 0) {
      ::close(socket_);
      throw std::runtime_error("failed to bind loopback socket");
    }
    socklen_t size = sizeof(address);
    if (::getsockname(socket_, reinterpret_cast<sockaddr *>(&address), &size) !=
        0) {
      ::close(socket_);
      throw std::runtime_error("failed to inspect loopback socket");
    }
    port_ = ntohs(address.sin_port);
  }

  ~LoopbackSocket() { ::close(socket_); }
  LoopbackSocket(const LoopbackSocket &) = delete;
  LoopbackSocket &operator=(const LoopbackSocket &) = delete;

  int get() const { return socket_; }
  std::uint16_t port() const { return port_; }

private:
  int socket_;
  std::uint16_t port_;
};

std::uint16_t availablePort() { return LoopbackSocket{}.port(); }

std::future<bool> replyWithEmptyPayload(const LoopbackSocket &listener,
                                        std::uint8_t responseType) {
  return std::async(std::launch::async, [&listener, responseType] {
    const auto deadline = tcp::Deadline::clock::now() + 2s;
    pollfd ready{listener.get(), POLLIN, 0};
    if (::poll(&ready, 1, 2000) != 1 || !(ready.revents & POLLIN))
      return false;
    struct AcceptedSocket {
      int fd;
      ~AcceptedSocket() {
        if (fd >= 0)
          ::close(fd);
      }
    } socket{::accept(listener.get(), nullptr, nullptr)};
    return socket.fd >= 0 && tcp::receiveFrame(socket.fd, deadline) &&
           tcp::sendFrame(socket.fd, responseType, {}, deadline);
  });
}

class PausedReplication final : public cppcache::raft::IRaftTransport {
public:
  std::optional<cppcache::raft::RequestVoteResponse>
  requestVote(NodeId,
              const cppcache::raft::RequestVoteRequest &request) override {
    return cppcache::raft::RequestVoteResponse{request.term, true};
  }

  std::optional<cppcache::raft::AppendEntriesResponse>
  appendEntries(NodeId,
                const cppcache::raft::AppendEntriesRequest &request) override {
    for (const auto &entry : request.entries) {
      if (entry.command.key == "first") {
        releaseSignal_.wait_for(6s);
        break;
      }
    }
    const auto match = request.previousLogIndex + request.entries.size();
    return cppcache::raft::AppendEntriesResponse{request.term, true, match,
                                                 match + 1};
  }

  std::optional<cppcache::raft::InstallSnapshotResponse>
  installSnapshot(NodeId,
                  const cppcache::raft::InstallSnapshotRequest &) override {
    return std::nullopt;
  }

  void release() {
    std::call_once(releaseOnce_, [this] { release_.set_value(); });
  }

private:
  std::once_flag releaseOnce_;
  std::promise<void> release_;
  std::shared_future<void> releaseSignal_{release_.get_future()};
};

class PausedBackingRead final : public IKvStore {
public:
  explicit PausedBackingRead(std::string key) : pausedKey_(std::move(key)) {}

  std::optional<std::string> get(const std::string &key) override {
    std::lock_guard<std::mutex> lock(readMutex_);
    if (key == pausedKey_ && !paused_) {
      paused_ = true;
      entered.release();
      if (!resume.try_acquire_for(5s))
        throw std::runtime_error("timed out waiting to resume backing read");
    }
    return store_.get(key);
  }

  void put(const std::string &key, const std::string &value) override {
    store_.put(key, value);
  }
  bool erase(const std::string &key) override { return store_.erase(key); }
  std::size_t size() const override { return store_.size(); }
  Entries snapshot() const override { return store_.snapshot(); }
  void restore(const Entries &entries) override { store_.restore(entries); }

  std::binary_semaphore entered{0};
  std::binary_semaphore resume{0};

private:
  const std::string pausedKey_;
  std::mutex readMutex_;
  bool paused_{false};
  InMemoryKvStore store_;
};

class TcpCluster {
public:
  TcpCluster() {
    for (NodeId id = 1; id <= 3; ++id)
      endpoints[id] = {"127.0.0.1", availablePort()};

    RaftNodeOptions options;
    options.electionTimeout = 200ms;
    options.heartbeatInterval = 40ms;
    options.tickInterval = 5ms;
    options.snapshotThreshold = 4;

    for (NodeId id = 1; id <= 3; ++id) {
      std::vector<NodeId> peerIds;
      std::unordered_map<NodeId, Endpoint> peerEndpoints;
      for (NodeId peer = 1; peer <= 3; ++peer) {
        if (peer == id)
          continue;
        peerIds.push_back(peer);
        peerEndpoints.emplace(peer, endpoints.at(peer));
      }
      auto stateMachine =
          std::make_unique<KvStateMachine>(std::make_unique<CachedKvStore>(
              std::make_unique<InMemoryKvStore>(), 16));
      nodes[id] = std::make_unique<RaftNode>(
          id, peerIds, std::make_shared<MemoryRaftStorage>(),
          std::move(stateMachine), options);
      transports[id] = std::make_shared<TcpTransport>(
          id, endpoints.at(id), std::move(peerEndpoints), 150ms);
      transports[id]->attach(nodes[id].get());
      nodes[id]->setTransport(transports[id]);
    }
    try {
      for (auto &[id, transport] : transports)
        transport->start();
      for (auto &[id, node] : nodes)
        node->start();
    } catch (...) {
      shutdown();
      throw;
    }
  }

  ~TcpCluster() { shutdown(); }

  std::optional<NodeId> leader(std::optional<NodeId> excluded = std::nullopt) {
    for (const auto &[id, node] : nodes) {
      if ((!excluded || id != *excluded) && node->role() == Role::Leader)
        return id;
    }
    return std::nullopt;
  }

  std::vector<Endpoint> serverEndpoints() const {
    return {endpoints.at(1), endpoints.at(2), endpoints.at(3)};
  }

  void stopNode(NodeId id) {
    nodes.at(id)->stop();
    transports.at(id)->stop();
  }

  std::unordered_map<NodeId, Endpoint> endpoints;
  std::unordered_map<NodeId, std::unique_ptr<RaftNode>> nodes;
  std::unordered_map<NodeId, std::shared_ptr<TcpTransport>> transports;

private:
  void shutdown() {
    for (auto &[id, node] : nodes)
      node->stop();
    for (auto &[id, transport] : transports)
      transport->stop();
  }
};

} // namespace

TEST_CASE("TCP endpoint ports require a complete decimal number",
          "[tcp][boundary]") {
  using cppcache::raft::parseEndpoint;

  CHECK(parseEndpoint("localhost:1").port == 1);
  CHECK(parseEndpoint("localhost:65535").port == 65535);
  for (const char *endpoint : {"localhost:0", "localhost:65536", "localhost:-1",
                               "localhost:7000extra"}) {
    CAPTURE(endpoint);
    REQUIRE_THROWS_AS(parseEndpoint(endpoint), std::invalid_argument);
  }
}

TEST_CASE("Raft transports reject aliased peer identities", "[raft][boundary]") {
  const Endpoint local{"127.0.0.1", 9001};
  const Endpoint peer{"127.0.0.1", 9002};
  CHECK_THROWS_AS(TcpTransport(1, local, {{2, peer}, {3, peer}}),
                  std::invalid_argument);
  CHECK_THROWS_AS(TcpTransport(1, local, {{2, local}}), std::invalid_argument);
  CHECK_NOTHROW(TcpTransport(1, local, {{1, local}, {2, peer}}));

  RaftNode node(2, {1}, std::make_shared<MemoryRaftStorage>(),
                makeInMemoryStateMachine());
  cppcache::raft::InProcessTransport transport;
  CHECK_THROWS_AS(transport.registerNode(2, nullptr), std::invalid_argument);
  CHECK_THROWS_AS(transport.registerNode(3, &node), std::invalid_argument);
  CHECK_NOTHROW(transport.registerNode(2, &node));
}

TEST_CASE("TCP preserves binary values and the commit index in a log batch",
          "[raft][tcp]") {
  const std::string value(4'096, '\0');
  const cppcache::raft::AppendEntriesRequest request{
      3, 1, 5, 2, {{2, raft_test::put(value, 1)}, {3, raft_test::put("b", 2)}},
      6};

  const auto decoded = tcp::decodeAppendEntries(tcp::encode(request));
  REQUIRE(decoded.entries.size() == 2);
  CHECK(decoded.entries[0].command.value == value);
  CHECK(decoded.entries[1].command.value == "b");
  CHECK(decoded.entries[1].command.requestId == 2);
  CHECK(decoded.leaderCommit == request.leaderCommit);
}

TEST_CASE("TCP keeps a duplicate write result separate from the read value",
          "[raft][tcp]") {
  const std::string value(4'096, '\0');
  const tcp::ClientWireResponse response{
      ClientStatus::Committed, 1, cppcache::storage::ApplyResult{false, value},
      std::nullopt};

  const auto decoded = tcp::decodeClientResponse(tcp::encode(response));
  REQUIRE(decoded.applyResult);
  CHECK_FALSE(decoded.applyResult->applied);
  CHECK(decoded.applyResult->value == value);
  CHECK_FALSE(decoded.value);
}

TEST_CASE("TCP peer RPCs treat unreadable replies as unavailable", "[raft][tcp]") {
  const LoopbackSocket listener;
  REQUIRE(::listen(listener.get(), SOMAXCONN) == 0);
  TcpTransport transport(1, {"127.0.0.1", 9001},
                         {{2, {"127.0.0.1", listener.port()}}}, 2s);
  const auto checkUnavailable = [&](std::uint8_t responseType, auto request) {
    auto reply = replyWithEmptyPayload(listener, responseType);
    CHECK_FALSE(request());
    CHECK(reply.get());
  };
  checkUnavailable(tcp::kRequestVoteResponse, [&] {
    return transport.requestVote(2, {1, 1, 0, 0});
  });
  checkUnavailable(tcp::kAppendEntriesResponse, [&] {
    return transport.appendEntries(2, {1, 1, 0, 0, {}, 0});
  });
  checkUnavailable(tcp::kInstallSnapshotResponse, [&] {
    return transport.installSnapshot(2, {1, 1, 1, 1, {}});
  });
}

TEST_CASE("TCP receives heartbeats while other frames arrive in fragments",
          "[raft][tcp][integration]") {
  const Endpoint endpoint{"127.0.0.1", availablePort()};
  RaftNode follower(2, {1}, std::make_shared<MemoryRaftStorage>(),
                    makeInMemoryStateMachine());
  TcpTransport receiver(2, endpoint, {});
  receiver.attach(&follower);
  receiver.start();

  const auto payload = tcp::encode(
      cppcache::raft::AppendEntriesRequest{1, 1, 0, 0, {}, 0});
  const auto networkSize = htonl(static_cast<std::uint32_t>(payload.size() + 1));
  std::string frame(reinterpret_cast<const char *>(&networkSize),
                    sizeof(networkSize));
  frame.push_back(static_cast<char>(tcp::kAppendEntries));
  const auto prefixSize = frame.size();
  frame += payload;

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(endpoint.port);
  const std::array<LoopbackSocket, 4> pending;
  const std::array fragmentSizes{sizeof(networkSize) - 1, sizeof(networkSize),
                                 prefixSize, prefixSize + 1};
  for (std::size_t index = 0; index < pending.size(); ++index) {
    const int socket = pending[index].get();
    REQUIRE(::connect(socket, reinterpret_cast<sockaddr *>(&address),
                      sizeof(address)) == 0);
    REQUIRE(::send(socket, frame.data(), fragmentSizes[index], MSG_NOSIGNAL) ==
            static_cast<ssize_t>(fragmentSizes[index]));
  }

  // The complete heartbeat must get a reply while the fragments stay open.
  const auto heartbeat =
      tcp::callEndpoint(endpoint, 600ms, tcp::kAppendEntries, payload,
                        tcp::kAppendEntriesResponse);
  REQUIRE(heartbeat);
  CHECK(tcp::decodeAppendEntriesResponse(*heartbeat).success);

  const auto deadline = tcp::Deadline::clock::now() + 600ms;
  for (std::size_t index = 0; index < pending.size(); ++index) {
    const int socket = pending[index].get();
    const auto remaining = frame.size() - fragmentSizes[index];
    REQUIRE(::send(socket, frame.data() + fragmentSizes[index], remaining,
                   MSG_NOSIGNAL) == static_cast<ssize_t>(remaining));
    REQUIRE(::shutdown(socket, SHUT_WR) == 0);
    const auto response = tcp::receiveFrame(socket, deadline);
    REQUIRE(response);
    REQUIRE(response->first == tcp::kAppendEntriesResponse);
    CHECK(tcp::decodeAppendEntriesResponse(response->second).success);
  }

  const LoopbackSocket oversized;
  REQUIRE(::connect(oversized.get(), reinterpret_cast<sockaddr *>(&address),
                    sizeof(address)) == 0);
  const auto oversizedLength = htonl(tcp::kMaxInstallSnapshotFrameSize + 1);
  REQUIRE(::send(oversized.get(), &oversizedLength, sizeof(oversizedLength),
                 MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(oversizedLength)));
  pollfd rejected{oversized.get(), POLLIN, 0};
  REQUIRE(::poll(&rejected, 1, 600) == 1);
  char byte;
  CHECK(::recv(oversized.get(), &byte, sizeof(byte), MSG_DONTWAIT) == 0);
}

TEST_CASE("TCP releases the client buffer budget after an incomplete frame",
          "[tcp][regression]") {
  const Endpoint endpoint{"127.0.0.1", availablePort()};
  RaftNode node(1, {}, std::make_shared<MemoryRaftStorage>(),
                makeInMemoryStateMachine());
  TcpTransport receiver(1, endpoint, {});
  receiver.attach(&node);
  receiver.start(TcpTransport::Traffic::Client);

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(endpoint.port);
  const LoopbackSocket incomplete;
  const int socket = incomplete.get();
  REQUIRE(::connect(socket, reinterpret_cast<sockaddr *>(&address),
                    sizeof(address)) == 0);
  const auto size = htonl(tcp::kMaxFrameSize);
  REQUIRE(::send(socket, &size, sizeof(size), MSG_NOSIGNAL) ==
          static_cast<ssize_t>(sizeof(size)));
  REQUIRE(::send(socket, &tcp::kClientRequest, 1, MSG_NOSIGNAL) == 1);
  REQUIRE(::shutdown(socket, SHUT_WR) == 0);
  pollfd closed{socket, POLLIN, 0};
  REQUIRE(::poll(&closed, 1, 1000) == 1);
  char byte;
  REQUIRE(::recv(socket, &byte, 1, MSG_DONTWAIT) == 0);

  // This request cannot use the small-frame reserve. The stopped node must
  // still receive it and return a normal NotLeader response.
  const auto payload = tcp::encode(tcp::ClientWireRequest{
      false, raft_test::put(std::string(8192, 'x'), 1), 1000});
  const auto reply = tcp::callEndpoint(endpoint, 1s, tcp::kClientRequest,
                                       payload, tcp::kClientResponse);
  REQUIRE(reply);
  CHECK(tcp::decodeClientResponse(*reply).status == ClientStatus::NotLeader);
}

TEST_CASE("TCP queue bounds requests and discards expired writes",
          "[raft][tcp][integration]") {
  const Endpoint endpoint{"127.0.0.1", availablePort()};
  auto storage = std::make_shared<MemoryRaftStorage>();
  auto replication = std::make_shared<PausedReplication>();
  RaftNodeOptions options;
  options.electionTimeout = 25ms;
  options.heartbeatInterval = 10s;
  RaftNode node(1, {2}, storage, makeInMemoryStateMachine(), options);
  TcpTransport receiver(1, endpoint, {});
  receiver.attach(&node);
  node.setTransport(replication);
  receiver.start();
  node.start();
  REQUIRE(waitUntil([&] { return node.role() == Role::Leader; }, 4s));

  const auto beginWrite = [&](std::string key) {
    return std::async(std::launch::async, [&, key = std::move(key)] {
      TcpKvClient client({endpoint}, 5s);
      return client.put(key, "value", key, 1).status;
    });
  };
  // Replication stalls on "first", so every write waits for its commit. Each
  // one reaches the log before any of them commits: all KV workers are busy
  // with writes in flight at the same time.
  std::vector<std::future<ClientStatus>> writes;
  // Open the replication gate before unwinding the client futures.
  struct ReleaseReplication {
    PausedReplication &replication;
    ~ReleaseReplication() { replication.release(); }
  } release{*replication};
  for (std::size_t worker = 0; worker < TcpTransport::kClientWorkerCount;
       ++worker) {
    writes.push_back(
        beginWrite(worker == 0 ? "first" : "write-" + std::to_string(worker)));
    REQUIRE(waitUntil([&] { return storage->load().log.size() >= worker + 2; },
                      4s));
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(endpoint.port);
  constexpr auto queuedTimeout = 1000ms;
  const auto payload = tcp::encode(tcp::ClientWireRequest{
      false,
      {cppcache::storage::KvOperation::Put, "expired", "value", "late", 1},
      static_cast<std::uint32_t>(queuedTimeout.count())});
  constexpr std::size_t queueLimit = 16;
  const std::array<LoopbackSocket, queueLimit + 1> waiting;
  std::array<pollfd, waiting.size()> pending{};
  const auto logSizeBeforeQueue = storage->load().log.size();
  const auto queuingStarted = tcp::Deadline::clock::now();
  for (std::size_t i = 0; i < waiting.size(); ++i) {
    const int socket = waiting[i].get();
    REQUIRE(::connect(socket, reinterpret_cast<sockaddr *>(&address),
                      sizeof(address)) == 0);
    REQUIRE(tcp::sendFrame(socket, tcp::kClientRequest, payload,
                           tcp::Deadline::clock::now() + 1s));
    pending[i] = {socket, POLLIN, 0};
  }
  // A connection must close while every queued request is still fresh.
  REQUIRE(::poll(pending.data(), pending.size(), 500) > 0);
  REQUIRE(tcp::Deadline::clock::now() < queuingStarted + queuedTimeout);
  const bool rejected =
      std::any_of(pending.begin(), pending.end(), [](const pollfd &socket) {
        if (!(socket.revents & (POLLIN | POLLHUP | POLLERR)))
          return false;
        char byte;
        const auto received =
            ::recv(socket.fd, &byte, sizeof(byte), MSG_PEEK | MSG_DONTWAIT);
        return received == 0 || (received < 0 && errno == ECONNRESET);
      });
  REQUIRE(rejected);

  std::this_thread::sleep_for(queuedTimeout);
  replication->release();

  for (auto &write : writes)
    CHECK(write.get() == ClientStatus::Committed);
  const auto deadline = tcp::Deadline::clock::now() + 2s;
  for (const auto &socket : waiting)
    CHECK_FALSE(tcp::receiveFrame(socket.get(), deadline));
  CHECK(storage->load().log.size() == logSizeBeforeQueue);
  CHECK_FALSE(node.localRead("expired"));
}

TEST_CASE("Separate TCP ingress preserves Raft heartbeats under client load",
          "[raft][tcp][integration]") {
  const Endpoint raftEndpoint{"127.0.0.1", availablePort()};
  RaftNodeOptions options;
  options.electionTimeout = 75ms;
  RaftNode node(2, {1}, std::make_shared<MemoryRaftStorage>(),
                makeInMemoryStateMachine(), options);
  node.setTransport(std::make_shared<PausedReplication>());
  TcpTransport peerIngress(2, raftEndpoint, {}, 5s);
  peerIngress.attach(&node);
  peerIngress.start(TcpTransport::Traffic::Raft);
  const Endpoint clientEndpoint{"127.0.0.1", availablePort()};
  TcpTransport clientIngress(2, clientEndpoint, {}, 5s);
  clientIngress.attach(&node);
  clientIngress.start(TcpTransport::Traffic::Client);
  node.start();
  REQUIRE(waitUntil([&] { return node.role() == Role::Leader; }, 4s));

  TcpKvClient client({clientEndpoint}, 1s);
  REQUIRE(client.put("key", "value", "split-client", 1).status ==
          ClientStatus::Committed);
  CHECK(client.get("key").value == "value");

  const auto currentTerm = node.currentTerm();
  const auto heartbeat = tcp::encode(
      cppcache::raft::AppendEntriesRequest{currentTerm + 1, 1, 0, 0, {}, 0});
  CHECK_FALSE(tcp::callEndpoint(clientEndpoint, 1s, tcp::kAppendEntries,
                                heartbeat, tcp::kAppendEntriesResponse));
  CHECK(node.currentTerm() == currentTerm);
  const auto wrongPortWrite = tcp::encode(tcp::ClientWireRequest{
      false,
      {cppcache::storage::KvOperation::Put, "wrong-port", "value", "misrouted",
       1},
      1000});
  CHECK_FALSE(tcp::callEndpoint(raftEndpoint, 1s, tcp::kClientRequest,
                                wrongPortWrite, tcp::kClientResponse));
  CHECK_FALSE(node.localRead("wrong-port"));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(clientEndpoint.port);
  const std::array<LoopbackSocket, 128> pending;
  const char firstLengthByte = 0;
  for (const auto &socket : pending) {
    REQUIRE(::connect(socket.get(), reinterpret_cast<sockaddr *>(&address),
                      sizeof(address)) == 0);
    REQUIRE(::send(socket.get(), &firstLengthByte, 1, MSG_NOSIGNAL) == 1);
  }

  // Observe the listener reject one more connection before trying the peer port.
  const LoopbackSocket overflow;
  REQUIRE(::connect(overflow.get(), reinterpret_cast<sockaddr *>(&address),
                    sizeof(address)) == 0);
  pollfd rejected{overflow.get(), POLLIN, 0};
  REQUIRE(::poll(&rejected, 1, 1000) == 1);
  char ignored;
  REQUIRE(::recv(overflow.get(), &ignored, 1, MSG_DONTWAIT) == 0);

  const auto reply = tcp::callEndpoint(raftEndpoint, 1s, tcp::kAppendEntries,
                                      heartbeat, tcp::kAppendEntriesResponse);
  REQUIRE(reply);
  CHECK(tcp::decodeAppendEntriesResponse(*reply).success);
}

TEST_CASE("TCP can carry a snapshot at the persistent payload limit",
          "[raft][tcp][snapshot]") {
  struct SocketPair {
    int fds[2]{-1, -1};
    ~SocketPair() {
      for (int fd : fds) {
        if (fd >= 0)
          ::close(fd);
      }
    }
  } sockets;
  REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets.fds) == 0);

  const auto payload = tcp::encode(cppcache::raft::InstallSnapshotRequest{
      1, 1, 1, 1, std::string(cppcache::raft::kMaxSnapshotBytes, 's')});
  const auto deadline = tcp::Deadline::clock::now() + 5s;
  CHECK_FALSE(
      tcp::sendFrame(sockets.fds[0], tcp::kClientRequest, payload, deadline));
  auto receiver = std::async(std::launch::async, [&] {
    return tcp::receiveFrame(sockets.fds[1], deadline);
  });
  const bool sent =
      tcp::sendFrame(sockets.fds[0], tcp::kInstallSnapshot, payload, deadline);
  ::shutdown(sockets.fds[0], SHUT_WR);
  auto received = receiver.get();
  REQUIRE(sent);
  REQUIRE(received);
  CHECK(received->first == tcp::kInstallSnapshot);
  const bool payloadMatches = received->second == payload;
  CHECK(payloadMatches);
}

TEST_CASE("TCP Raft cluster serves replicated KV operations",
          "[raft][tcp][integration]") {
  TcpCluster cluster;
  REQUIRE(waitUntil([&] { return cluster.leader().has_value(); }, 4s));
  TcpKvClient client(cluster.serverEndpoints(), 1s);

  REQUIRE(client.put("key", "a", "tcp-client", 1).status ==
          ClientStatus::Committed);
  const auto appended = client.append("key", "b", "tcp-client", 2);
  REQUIRE(appended.status == ClientStatus::Committed);
  REQUIRE(appended.result);
  CHECK(appended.result->value == "ab");
  const auto value = client.get("key");
  REQUIRE(value.status == ClientStatus::Committed);
  REQUIRE(value.value == "ab");

  REQUIRE(client.erase("key", "tcp-client", 3).status ==
          ClientStatus::Committed);
  const auto missing = client.get("key");
  REQUIRE(missing.status == ClientStatus::Committed);
  REQUIRE_FALSE(missing.value);
}

TEST_CASE("TCP GET hits another cache shard during a paused miss",
          "[raft][tcp][integration][cache]") {
  constexpr int shards = 2;
  const std::string missKey = "cache-miss";
  const auto missShard = cppcache::cache::internal::shardIndex(missKey, shards);
  std::string hitKey;
  for (int suffix = 0; suffix < 64; ++suffix) {
    auto candidate = "cache-hit-" + std::to_string(suffix);
    if (cppcache::cache::internal::shardIndex(candidate, shards) != missShard) {
      hitKey = std::move(candidate);
      break;
    }
  }
  REQUIRE_FALSE(hitKey.empty());

  auto backingStore = std::make_unique<PausedBackingRead>(missKey);
  auto &backing = *backingStore;
  backing.put(missKey, "cold value");
  auto cache = std::make_unique<CachedKvStore>(
      std::move(backingStore), 4, CachedKvStore::Policy::Lru, shards);
  auto stateMachine = std::make_unique<KvStateMachine>(
      std::move(cache), KvStateMachine::ReadMode::Concurrent);
  const RaftNodeOptions options{25ms, 10ms, 2ms, 0};
  RaftNode node(1, {}, std::make_shared<MemoryRaftStorage>(),
                std::move(stateMachine), options);
  node.setTransport(std::make_shared<InProcessTransport>());
  const Endpoint endpoint{"127.0.0.1", availablePort()};
  TcpTransport receiver(1, endpoint, {});
  receiver.attach(&node);
  receiver.start(TcpTransport::Traffic::Client);
  node.start();
  REQUIRE(waitUntil([&] { return node.role() == Role::Leader; }, 4s));

  TcpKvClient writer({endpoint}, 2s);
  REQUIRE(writer.put(hitKey, "warm value", "cache-read-test", 1).status ==
          ClientStatus::Committed);
  std::future<ReadResult> miss;
  std::future<ReadResult> hit;
  {
    struct ResumeBackingRead {
      PausedBackingRead &backing;
      ~ResumeBackingRead() { backing.resume.release(); }
    } release{backing};
    miss = std::async(std::launch::async, [&] {
      return TcpKvClient({endpoint}, 4s).get(missKey);
    });
    REQUIRE(backing.entered.try_acquire_for(2s));
    hit = std::async(std::launch::async, [&] {
      return TcpKvClient({endpoint}, 4s).get(hitKey);
    });
    // The miss still holds the backing store's single read lock here.
    REQUIRE(hit.wait_for(1s) == std::future_status::ready);
    const auto result = hit.get();
    CHECK(result.status == ClientStatus::Committed);
    CHECK(result.value == "warm value");
    CHECK(miss.wait_for(0ms) == std::future_status::timeout);
  }
  const auto result = miss.get();
  CHECK(result.status == ClientStatus::Committed);
  CHECK(result.value == "cold value");
}

TEST_CASE("TCP client finds the replacement leader after node failure",
          "[raft][tcp][integration]") {
  TcpCluster cluster;
  REQUIRE(waitUntil([&] { return cluster.leader().has_value(); }, 4s));
  TcpKvClient client(cluster.serverEndpoints(), 1s);
  REQUIRE(client.put("key", "before", "tcp-client", 1).status ==
          ClientStatus::Committed);

  const auto oldLeader = waitUntil([&] { return cluster.leader(); }, 4s);
  REQUIRE(oldLeader);
  cluster.stopNode(*oldLeader);
  REQUIRE(waitUntil([&] { return cluster.leader(*oldLeader).has_value(); }, 4s));

  REQUIRE(client.put("key", "after", "tcp-client", 2).status ==
          ClientStatus::Committed);
  REQUIRE(client.get("key").value == "after");
}

TEST_CASE("TCP client retries until a replacement leader is elected",
          "[raft][tcp][integration]") {
  TcpCluster cluster;
  REQUIRE(waitUntil([&] { return cluster.leader().has_value(); }, 4s));
  TcpKvClient client(cluster.serverEndpoints(), 3s);
  REQUIRE(client.put("key", "before", "tcp-client", 1).status ==
          ClientStatus::Committed);

  const auto oldLeader = waitUntil([&] { return cluster.leader(); }, 4s);
  REQUIRE(oldLeader);
  cluster.stopNode(*oldLeader);

  // No wait for a new leader: the client itself must retry through the
  // election.
  REQUIRE(client.put("key", "after", "tcp-client", 2).status ==
          ClientStatus::Committed);
  REQUIRE(client.get("key").value == "after");
}

TEST_CASE("TCP client shares a deadline across silent endpoints",
          "[raft][tcp][integration]") {
  const std::array<LoopbackSocket, 3> listeners;
  std::vector<Endpoint> endpoints;
  for (const auto &listener : listeners) {
    // Connections complete, but leave them unanswered in the listen backlog.
    REQUIRE(::listen(listener.get(), SOMAXCONN) == 0);
    endpoints.push_back({"127.0.0.1", listener.port()});
  }
  TcpKvClient client(endpoints, 200ms);

  const auto start = std::chrono::steady_clock::now();
  SECTION("read") { CHECK(client.get("key").status == ClientStatus::Timeout); }
  SECTION("write") {
    CHECK(client.put("key", "value", "tcp-client", 1).status ==
          ClientStatus::Timeout);
  }
  // Allow for scheduling delay. The old per-server timeout totals 900ms.
  CHECK(std::chrono::steady_clock::now() - start < 600ms);
}

TEST_CASE("TCP client tries a later leader after a silent endpoint",
          "[raft][tcp][integration]") {
  TcpCluster cluster;
  const LoopbackSocket listener;
  REQUIRE(::listen(listener.get(), SOMAXCONN) == 0);
  const auto leader = waitUntil([&] { return cluster.leader(); }, 4s);
  REQUIRE(leader);
  TcpKvClient client(
      {{"127.0.0.1", listener.port()}, cluster.endpoints.at(*leader)},
      1s);

  CHECK(client.put("key", "value", "tcp-client", 1).status ==
        ClientStatus::Committed);
}

TEST_CASE("TCP client tries a later leader after an unreadable reply",
          "[raft][tcp][integration]") {
  TcpCluster cluster;
  const LoopbackSocket listener;
  REQUIRE(::listen(listener.get(), SOMAXCONN) == 0);
  const auto leader = waitUntil([&] { return cluster.leader(); }, 4s);
  REQUIRE(leader);
  auto reply = replyWithEmptyPayload(listener, tcp::kClientResponse);
  TcpKvClient client(
      {{"127.0.0.1", listener.port()}, cluster.endpoints.at(*leader)}, 3s);

  CHECK(client.put("key", "value", "tcp-client", 1).status ==
        ClientStatus::Committed);
  CHECK(reply.get());
}

TEST_CASE("TCP client rejects invalid write identities", "[tcp][boundary]") {
  const LoopbackSocket endpoint;
  TcpKvClient client({{"127.0.0.1", endpoint.port()}}, 50ms);
  CHECK_THROWS_AS(client.put("key", "value", "", 1), std::invalid_argument);
  CHECK_THROWS_AS(client.put("key", "value", "client", 0), std::invalid_argument);
}
