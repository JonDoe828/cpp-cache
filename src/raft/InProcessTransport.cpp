#include "raft/InProcessTransport.h"

#include "raft/RaftNode.h"

#include <algorithm>
#include <stdexcept>

namespace cppcache::raft {
namespace {

template <typename Request, typename Response>
std::optional<Response>
forwardRpc(RaftNode *node, const Request &request,
           Response (RaftNode::*handler)(const Request &)) {
  if (!node)
    return std::nullopt;
  try {
    return (node->*handler)(request);
  } catch (...) {
    // A failing peer looks unreachable, as over the TCP transport.
    return std::nullopt;
  }
}

} // namespace

void InProcessTransport::registerNode(NodeId id, RaftNode *node) {
  if (!node || node->id() != id)
    throw std::invalid_argument("in-process transport node id mismatch");
  std::lock_guard<std::mutex> lock(mutex_);
  nodes_[id] = node;
}

void InProcessTransport::unregisterNode(NodeId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  nodes_.erase(id);
}

void InProcessTransport::disconnect(NodeId first, NodeId second) {
  std::lock_guard<std::mutex> lock(mutex_);
  disconnected_.insert(link(first, second));
}

void InProcessTransport::reconnect(NodeId first, NodeId second) {
  std::lock_guard<std::mutex> lock(mutex_);
  disconnected_.erase(link(first, second));
}

void InProcessTransport::isolate(NodeId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto &[peer, node] : nodes_) {
    if (peer != id)
      disconnected_.insert(link(id, peer));
  }
}

void InProcessTransport::heal(NodeId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::erase_if(disconnected_, [id](const Link &link) {
    return link.first == id || link.second == id;
  });
}

std::optional<RequestVoteResponse>
InProcessTransport::requestVote(NodeId target,
                                const RequestVoteRequest &request) {
  return forwardRpc(resolve(request.candidateId, target), request,
                    &RaftNode::handleRequestVote);
}

std::optional<AppendEntriesResponse>
InProcessTransport::appendEntries(NodeId target,
                                  const AppendEntriesRequest &request) {
  return forwardRpc(resolve(request.leaderId, target), request,
                    &RaftNode::handleAppendEntries);
}

std::optional<InstallSnapshotResponse>
InProcessTransport::installSnapshot(NodeId target,
                                    const InstallSnapshotRequest &request) {
  return forwardRpc(resolve(request.leaderId, target), request,
                    &RaftNode::handleInstallSnapshot);
}

InProcessTransport::Link InProcessTransport::link(NodeId first, NodeId second) {
  return std::minmax(first, second);
}

RaftNode *InProcessTransport::resolve(NodeId source, NodeId target) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (disconnected_.contains(link(source, target)))
    return nullptr;
  auto it = nodes_.find(target);
  return it == nodes_.end() ? nullptr : it->second;
}

} // namespace cppcache::raft
