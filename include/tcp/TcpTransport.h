#pragma once

#include "raft/IRaftTransport.h"
#include "tcp/TcpEndpoint.h"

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

// IRaftTransport over TCP. Each listener has its own receive thread, limits
// and worker queues for the traffic it serves.
class TcpTransport final : public IRaftTransport {
public:
  enum class Traffic { Shared, Raft, Client };

  // KV workers are separate from the Raft RPC workers, so slow client writes
  // cannot starve Raft RPCs. Each one blocks in RaftNode::submit() until its
  // write is applied, so this is the most client requests one listener keeps
  // in flight. It matches RaftNode::kMaxGroupCommitEntries so a full group
  // commit can form.
  static constexpr std::size_t kClientWorkerCount = 16;

  TcpTransport(
      NodeId localId, Endpoint listenEndpoint,
      std::unordered_map<NodeId, Endpoint> peers,
      std::chrono::milliseconds rpcTimeout = std::chrono::milliseconds(300));
  ~TcpTransport() override;

  void attach(RaftNode *node);
  void start(Traffic traffic = Traffic::Shared);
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
  struct PendingConnection;
  void receiveLoop(Traffic traffic);
  int acceptConnection(std::size_t pendingCount);
  void finishConnection(Connection &connection, bool complete);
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
  // Wire bytes of client requests that are queued or held by a KV worker.
  std::size_t admittedClientBytes_{0};
};

} // namespace cppcache::raft
