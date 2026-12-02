#pragma once

#include "raft/InProcessTransport.h"
#include "raft/MemoryRaftStorage.h"
#include "raft/RaftNode.h"
#include "storage/CachedKvStore.h"
#include "storage/InMemoryKvStore.h"
#include "storage/KvStateMachine.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace raft_test {

class ThreeNodeCluster {
  using InProcessTransport = cppcache::raft::InProcessTransport;
  using MemoryRaftStorage = cppcache::raft::MemoryRaftStorage;
  using NodeId = cppcache::raft::NodeId;
  using RaftNode = cppcache::raft::RaftNode;

public:
  ThreeNodeCluster(cppcache::raft::RaftNodeOptions options,
                   std::size_t cacheCapacity)
      : transport_(std::make_shared<InProcessTransport>()) {
    using cppcache::storage::CachedKvStore;
    using cppcache::storage::InMemoryKvStore;
    using cppcache::storage::KvStateMachine;
    for (NodeId id = 1; id <= 3; ++id) {
      std::vector<NodeId> peers;
      for (NodeId peer = 1; peer <= 3; ++peer) {
        if (peer != id)
          peers.push_back(peer);
      }
      auto storage = std::make_shared<MemoryRaftStorage>();
      auto stateMachine =
          std::make_unique<KvStateMachine>(std::make_unique<CachedKvStore>(
              std::make_unique<InMemoryKvStore>(), cacheCapacity));
      storages_.emplace(id, storage);
      nodes_[id] =
          std::make_unique<RaftNode>(id, std::move(peers), std::move(storage),
                                     std::move(stateMachine), options);
      auto &node = nodes_.at(id);
      node->setTransport(transport_);
      transport_->registerNode(id, node.get());
    }

    try {
      for (auto &[id, node] : nodes_)
        node->start();
    } catch (...) {
      shutdown();
      throw;
    }
  }

  ~ThreeNodeCluster() { shutdown(); }

  std::optional<NodeId>
  leader(std::optional<NodeId> excluded = std::nullopt) const {
    for (const auto &[id, node] : nodes_) {
      if ((!excluded || id != *excluded) &&
          node->role() == cppcache::raft::Role::Leader)
        return id;
    }
    return std::nullopt;
  }

  RaftNode &node(NodeId id) { return *nodes_.at(id); }
  const auto &nodes() const { return nodes_; }
  const MemoryRaftStorage &storage(NodeId id) const {
    return *storages_.at(id);
  }
  InProcessTransport &transport() { return *transport_; }

private:
  void shutdown() {
    for (auto &[id, node] : nodes_)
      node->stop();
    for (const auto &[id, node] : nodes_)
      transport_->unregisterNode(id);
  }

  std::shared_ptr<InProcessTransport> transport_;
  std::unordered_map<NodeId, std::shared_ptr<MemoryRaftStorage>> storages_;
  std::unordered_map<NodeId, std::unique_ptr<RaftNode>> nodes_;
};

} // namespace raft_test
