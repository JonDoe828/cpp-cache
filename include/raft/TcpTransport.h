#pragma once

#include "raft/IRaftTransport.h"
#include "raft/TcpEndpoint.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cppcache::raft {

class RaftNode;

// IRaftTransport over TCP, and the server side that feeds inbound RPCs and
// client requests to the attached RaftNode. Runs one receive thread, a pool of
// Raft RPC workers and a smaller pool of client-request workers.
class TcpTransport final : public IRaftTransport {
public:
  TcpTransport(
      NodeId localId, Endpoint listenEndpoint,
      std::unordered_map<NodeId, Endpoint> peers,
      std::chrono::milliseconds rpcTimeout = std::chrono::milliseconds(300));
  ~TcpTransport() override;

  void attach(RaftNode *node);
  void start();
  void stop();

  std::optional<RequestVoteResponse>
  requestVote(NodeId target, const RequestVoteRequest &request) override;
  std::optional<AppendEntriesResponse>
  appendEntries(NodeId target, const AppendEntriesRequest &request) override;
  std::optional<InstallSnapshotResponse>
  installSnapshot(NodeId target,
                  const InstallSnapshotRequest &request) override;

private:
  struct Connection {
    int socket{-1};
    std::chrono::steady_clock::time_point acceptedAt;
    std::uint8_t type{0};
    std::unique_ptr<char[]> payload;
    std::size_t payloadSize{0};
  };

  struct ClientConnection {
    int socket{-1};
    bool read{false};
    storage::KvCommand command;
    std::chrono::steady_clock::time_point deadline;
    std::size_t wireBytes{0};
  };

  std::optional<std::string> call(NodeId target, std::uint8_t type,
                                  const std::string &payload,
                                  std::uint8_t expectedResponse);
  void receiveLoop();
  void workerLoop();
  void clientWorkerLoop();
  bool handleConnection(const Connection &connection);
  void handleClientRequest(const ClientConnection &connection);

  NodeId localId_;
  Endpoint listenEndpoint_;
  std::unordered_map<NodeId, Endpoint> peers_;
  std::chrono::milliseconds rpcTimeout_;
  RaftNode *node_{nullptr};

  std::atomic<bool> running_{false};
  int listenSocket_{-1};
#ifdef __linux__
  int epollFd_{-1};
#endif
  std::thread receiveThread_;
  std::vector<std::thread> workers_;
  std::mutex queueMutex_;
  std::condition_variable queueCondition_;
  std::deque<Connection> connections_;
  std::atomic<std::size_t> inboundFrameBytes_{0};

  std::vector<std::thread> clientWorkers_;
  std::mutex clientQueueMutex_;
  std::condition_variable clientQueueCondition_;
  std::deque<ClientConnection> clientConnections_;
  std::size_t queuedClientBytes_{0};
};

} // namespace cppcache::raft
