#include "tcp/TcpEndpoint.h"
#include "tcp/TcpKvClient.h"

#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::vector<cppcache::raft::Endpoint> parseServers(const std::string &text) {
  std::vector<cppcache::raft::Endpoint> servers;
  std::size_t begin = 0;
  while (begin < text.size()) {
    const auto end = text.find(',', begin);
    servers.push_back(
        cppcache::raft::parseEndpoint(text.substr(begin, end - begin)));
    if (end == std::string::npos)
      break;
    begin = end + 1;
  }
  return servers;
}

std::string clientId() {
  std::array<char, 256> hostname{};
  if (::gethostname(hostname.data(), hostname.size()) != 0)
    throw std::runtime_error("failed to determine client hostname");
  hostname.back() = '\0';
  std::random_device random;
  const std::uint64_t nonce =
      (static_cast<std::uint64_t>(random()) << 32) ^ random();
  return "cpp-cache-cli-" + std::to_string(::getuid()) + "@" + hostname.data() +
         ":" + std::to_string(::getpid()) + ":" + std::to_string(nonce);
}

void printUsage() {
  std::cerr
      << "usage: cpp_cache_cli host:port[,host:port...] get KEY\n"
         "       cpp_cache_cli host:port[,host:port...] put KEY VALUE\n"
         "       cpp_cache_cli host:port[,host:port...] append KEY VALUE\n"
         "       cpp_cache_cli host:port[,host:port...] erase KEY\n";
}

} // namespace

int main(int argc, char **argv) {
  const std::string_view operation = argc > 2 ? argv[2] : "";
  const bool keyOnly = operation == "get" || operation == "erase";
  const bool keyAndValue = operation == "put" || operation == "append";
  if (!(keyOnly && argc == 4) && !(keyAndValue && argc == 5)) {
    printUsage();
    return 2;
  }
  try {
    // Leaves room for a leader election (300-600 ms per round with the node's
    // default timeouts) before the client gives up.
    cppcache::raft::TcpKvClient client(parseServers(argv[1]),
                                       std::chrono::seconds(3));
    const std::string key = argv[3];
    if (operation == "get") {
      const auto result = client.get(key);
      if (result.status != cppcache::raft::ClientStatus::Committed)
        return 1;
      if (result.value)
        std::cout << *result.value << '\n';
      else
        std::cout << "(nil)\n";
      return 0;
    }

    constexpr std::uint64_t id = 1;
    const std::string stableClientId = clientId();
    cppcache::raft::SubmitResult result;
    if (operation == "put") {
      result = client.put(key, argv[4], stableClientId, id);
    } else if (operation == "append") {
      result = client.append(key, argv[4], stableClientId, id);
    } else {
      result = client.erase(key, stableClientId, id);
    }
    if (result.status != cppcache::raft::ClientStatus::Committed)
      return 1;
    // Every run uses a fresh client id, so a duplicate (applied == false)
    // can only be this request retried after a lost response: it took effect.
    std::cout << "OK\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "client error: " << error.what() << '\n';
    return 1;
  }
}
