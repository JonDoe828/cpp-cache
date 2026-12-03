#include "raft/FileRaftStorage.h"
#include "raft/RaftNode.h"
#include "storage/CachedKvStore.h"
#include "storage/InMemoryKvStore.h"
#include "tcp/TcpEndpoint.h"
#include "tcp/TcpTransport.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using CachePolicy = cppcache::storage::CachedKvStore::Policy;
using cppcache::raft::Endpoint;
using cppcache::raft::NodeId;
using cppcache::raft::TcpTransport;
using cppcache::storage::KvStateMachine;

struct CachePolicyOption {
  std::string_view name;
  CachePolicy policy;
};

constexpr CachePolicyOption kDefaultCachePolicy{"auto", CachePolicy::Auto};
constexpr CachePolicyOption kCachePolicies[]{kDefaultCachePolicy,
                                             {"lru", CachePolicy::Lru},
                                             {"lfu", CachePolicy::Lfu},
                                             {"arc", CachePolicy::Arc},
                                             {"lru-k", CachePolicy::LruK},
                                             {"lfu-k", CachePolicy::LfuK},
                                             {"arc-k", CachePolicy::ArcK}};

CachePolicyOption parseCachePolicy(std::string_view value) {
  for (const auto &option : kCachePolicies) {
    if (value == option.name)
      return option;
  }
  throw std::invalid_argument(
      "invalid --cache-policy '" + std::string(value) +
      "' (expected auto, lru, lfu, arc, lru-k, lfu-k, or arc-k)");
}

std::string_view cachePolicyName(CachePolicy policy) {
  for (const auto &option : kCachePolicies) {
    if (policy == option.policy)
      return option.name;
  }
  return "unknown";
}

void logCachePolicies(const std::vector<CachePolicy> &policies,
                      const std::vector<CachePolicy> &previous) {
  for (std::size_t shard = 0; shard < policies.size(); ++shard) {
    if (!previous.empty() && previous[shard] == policies[shard])
      continue;
    std::cout << "active cache policy ";
    if (policies.size() > 1)
      std::cout << "for shard " << shard << ": ";
    std::cout << cachePolicyName(policies[shard]) << '\n';
  }
  std::cout.flush();
}

std::atomic_flag stopRequested{};

void requestStop(int) { stopRequested.test_and_set(std::memory_order_relaxed); }

template <typename Number>
Number parseNumber(std::string_view value, std::string_view option) {
  Number number{};
  const auto end = value.data() + value.size();
  const auto result = std::from_chars(value.data(), end, number);
  if (result.ec != std::errc{} || result.ptr != end)
    throw std::invalid_argument("invalid number for " + std::string(option));
  return number;
}

struct Configuration {
  NodeId id{0};
  Endpoint listen;
  std::optional<Endpoint> peerListen;
  std::unordered_map<NodeId, Endpoint> peers;
  std::string dataPath;
  std::size_t cacheCapacity{1024};
  int cacheShards{4};
  CachePolicyOption cachePolicy{kDefaultCachePolicy};
  std::size_t snapshotThreshold{1000};
};

Configuration parseArguments(int argc, char **argv) {
  Configuration configuration;
  for (int index = 1; index < argc; ++index) {
    const std::string option = argv[index];
    if (index + 1 >= argc)
      throw std::invalid_argument("missing value for " + option);
    const std::string value = argv[++index];
    if (option == "--id") {
      configuration.id = parseNumber<NodeId>(value, option);
    } else if (option == "--listen") {
      configuration.listen = cppcache::raft::parseEndpoint(value);
    } else if (option == "--peer-listen") {
      configuration.peerListen = cppcache::raft::parseEndpoint(value);
    } else if (option == "--peer") {
      const auto separator = value.find('=');
      if (separator == std::string::npos)
        throw std::invalid_argument("peer must have id=host:port form");
      const auto id = parseNumber<NodeId>(
          std::string_view(value).substr(0, separator), option);
      if (id == 0)
        throw std::invalid_argument("--peer id must be greater than zero");
      auto endpoint = cppcache::raft::parseEndpoint(value.substr(separator + 1));
      if (!configuration.peers.emplace(id, std::move(endpoint)).second)
        throw std::invalid_argument("duplicate --peer id: " + std::to_string(id));
    } else if (option == "--data") {
      configuration.dataPath = value;
    } else if (option == "--cache-capacity") {
      configuration.cacheCapacity = parseNumber<std::size_t>(value, option);
    } else if (option == "--cache-shards") {
      configuration.cacheShards = parseNumber<int>(value, option);
      if (configuration.cacheShards < 1)
        throw std::invalid_argument("--cache-shards must be positive");
    } else if (option == "--cache-policy") {
      configuration.cachePolicy = parseCachePolicy(value);
    } else if (option == "--snapshot-threshold") {
      configuration.snapshotThreshold = parseNumber<std::size_t>(value, option);
    } else {
      throw std::invalid_argument("unknown option: " + option);
    }
  }
  if (configuration.id == 0 || configuration.listen.port == 0 ||
      configuration.dataPath.empty())
    throw std::invalid_argument("--id, --listen and --data are required");
  if (configuration.peerListen &&
      configuration.peerListen->host == configuration.listen.host &&
      configuration.peerListen->port == configuration.listen.port)
    throw std::invalid_argument(
        "--peer-listen and --listen must use different endpoints");
  configuration.peers.erase(configuration.id);
  return configuration;
}

} // namespace

int main(int argc, char **argv) {
  try {
    const Configuration configuration = parseArguments(argc, argv);
    std::vector<cppcache::raft::NodeId> peerIds;
    peerIds.reserve(configuration.peers.size());
    for (const auto &[id, endpoint] : configuration.peers)
      peerIds.push_back(id);

    auto raftStorage = std::make_shared<cppcache::raft::FileRaftStorage>(
        configuration.dataPath);
    auto cachedStore = std::make_unique<cppcache::storage::CachedKvStore>(
        std::make_unique<cppcache::storage::InMemoryKvStore>(),
        configuration.cacheCapacity, configuration.cachePolicy.policy,
        configuration.cacheShards);
    const auto *cacheStatus = cachedStore.get();
    auto activePolicies = cacheStatus->activePolicies();
    const auto readMode = activePolicies.size() > 1
                              ? KvStateMachine::ReadMode::Concurrent
                              : KvStateMachine::ReadMode::Serialized;
    auto stateMachine =
        std::make_unique<KvStateMachine>(std::move(cachedStore), readMode);
    cppcache::raft::RaftNodeOptions options;
    options.snapshotThreshold = configuration.snapshotThreshold;
    cppcache::raft::RaftNode node(configuration.id, peerIds, raftStorage,
                                  std::move(stateMachine), options);
    const auto raftEndpoint =
        configuration.peerListen.value_or(configuration.listen);
    auto transport = std::make_shared<TcpTransport>(
        configuration.id, raftEndpoint,
        configuration.peers);
    transport->attach(&node);
    node.setTransport(transport);
    std::unique_ptr<TcpTransport> clientTransport;
    if (configuration.peerListen) {
      clientTransport = std::make_unique<TcpTransport>(
          configuration.id, configuration.listen,
          std::unordered_map<NodeId, Endpoint>{});
      clientTransport->attach(&node);
    }

    {
      struct StopOnExit {
        cppcache::raft::RaftNode &node;
        TcpTransport &peerTransport;
        TcpTransport *clientTransport;

        ~StopOnExit() {
          // Wake pending client requests before joining their TCP handlers.
          node.stop();
          if (clientTransport)
            clientTransport->stop();
          peerTransport.stop();
        }
      } stopOnExit{node, *transport, clientTransport.get()};

      const bool automatic =
          configuration.cachePolicy.policy == CachePolicy::Auto;
      std::signal(SIGINT, requestStop);
      std::signal(SIGTERM, requestStop);
      transport->start(clientTransport ? TcpTransport::Traffic::Raft
                                       : TcpTransport::Traffic::Shared);
      if (clientTransport)
        clientTransport->start(TcpTransport::Traffic::Client);
      node.start();
      std::cout << "node " << configuration.id << " listening on "
                << configuration.listen.host << ':' << configuration.listen.port
                << '\n'
                << "cache policy " << configuration.cachePolicy.name << '\n'
                << "cache shards " << activePolicies.size() << '\n';
      if (configuration.peerListen)
        std::cout << "Raft peers listening on " << configuration.peerListen->host
                  << ':' << configuration.peerListen->port << '\n';
      if (automatic)
        logCachePolicies(activePolicies, {});
      while (!stopRequested.test(std::memory_order_relaxed) &&
             !node.workerFailure()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (automatic) {
          auto selectedPolicies = cacheStatus->activePolicies();
          if (activePolicies != selectedPolicies) {
            logCachePolicies(selectedPolicies, activePolicies);
            activePolicies = std::move(selectedPolicies);
          }
        }
      }
    }
    if (const auto failure = node.workerFailure()) {
      std::cerr << "node worker failed: " << *failure << '\n';
      return 1;
    }
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "node error: " << error.what() << '\n';
    return 1;
  }
}
