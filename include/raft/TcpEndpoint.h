#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

namespace cppcache::raft {

struct Endpoint {
  std::string host;
  std::uint16_t port{0};
};

// Parses "host:port"; the port must be in 1..65535. Throws
// std::invalid_argument on malformed input.
inline Endpoint parseEndpoint(const std::string &text) {
  const auto separator = text.rfind(':');
  if (separator == std::string::npos || separator == 0 ||
      separator + 1 == text.size())
    throw std::invalid_argument("endpoint must have host:port form");
  const auto port = std::stoul(text.substr(separator + 1));
  if (port == 0 || port > 65535)
    throw std::invalid_argument("endpoint port is out of range");
  return {text.substr(0, separator), static_cast<std::uint16_t>(port)};
}

} // namespace cppcache::raft
