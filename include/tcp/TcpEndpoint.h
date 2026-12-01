#pragma once

#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <system_error>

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
  std::uint16_t port{};
  const auto end = text.data() + text.size();
  const auto result = std::from_chars(text.data() + separator + 1, end, port);
  if (result.ec != std::errc{} || result.ptr != end || port == 0)
    throw std::invalid_argument("endpoint port must be a number in 1..65535");
  return {text.substr(0, separator), port};
}

} // namespace cppcache::raft
