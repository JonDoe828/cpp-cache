#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace cppcache::storage {

enum class KvOperation { Put, Append, Erase, NoOp };

constexpr bool isValidKvOperation(KvOperation operation) noexcept {
  return operation >= KvOperation::Put && operation <= KvOperation::NoOp;
}

struct KvCommand {
  KvOperation operation{KvOperation::Put};
  std::string key;
  std::string value;
  std::string clientId;
  std::uint64_t requestId{0};

  constexpr std::size_t stringBytes() const noexcept {
    return key.size() + value.size() + clientId.size();
  }
};

struct ApplyResult {
  bool applied;
  std::optional<std::string> value;
};

} // namespace cppcache::storage
