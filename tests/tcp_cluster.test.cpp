#include <catch2/catch_test_macros.hpp>

#include "TcpProtocol.h"
#include "TcpSocket.h"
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

#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace std::chrono_literals;
using cppcache::raft::ClientStatus;
using cppcache::raft::Endpoint;
using cppcache::raft::MemoryRaftStorage;
using cppcache::raft::NodeId;
using cppcache::raft::RaftNode;
using cppcache::raft::RaftNodeOptions;
using cppcache::raft::Role;
using cppcache::raft::TcpKvClient;
using cppcache::raft::TcpTransport;
using cppcache::storage::CachedKvStore;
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
    for (auto &[id, transport] : transports)
      transport->start();
    for (auto &[id, node] : nodes)
      node->start();
  }

  ~TcpCluster() {
    for (auto &[id, node] : nodes)
      node->stop();
    for (auto &[id, transport] : transports)
      transport->stop();
  }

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
  const std::array fragmentSizes{sizeof(networkSize) - 1, prefixSize + 1,
                                 sizeof(networkSize) - 1, prefixSize + 1};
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
  const auto payload = tcp::encode(tcp::ClientWireRequest{
      false,
      {cppcache::storage::KvOperation::Put, "expired", "value", "late", 1},
      200});
  std::vector<std::unique_ptr<LoopbackSocket>> waiting;
  std::vector<pollfd> pending;
  // Every KV worker is occupied. The seventeenth waiting request must be
  // refused while the buffered writes wait for their deadlines.
  for (int request = 0; request < 17; ++request) {
    auto socket = std::make_unique<LoopbackSocket>();
    REQUIRE(::connect(socket->get(), reinterpret_cast<sockaddr *>(&address),
                      sizeof(address)) == 0);
    REQUIRE(tcp::sendFrame(socket->get(), tcp::kClientRequest, payload,
                           tcp::Deadline::clock::now() + 1s));
    pending.push_back({socket->get(), POLLIN, 0});
    waiting.push_back(std::move(socket));
  }
  CHECK(::poll(pending.data(), pending.size(), 500) > 0);
  std::this_thread::sleep_for(250ms);
  replication->release();

  for (auto &write : writes)
    CHECK(write.get() == ClientStatus::Committed);
  const auto deadline = tcp::Deadline::clock::now() + 2s;
  for (const auto &socket : waiting)
    CHECK_FALSE(tcp::receiveFrame(socket->get(), deadline));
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
