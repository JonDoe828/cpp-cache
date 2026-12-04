#pragma once

#include "raft/RaftTypes.h"

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace cppcache::raft::tcp {

inline constexpr std::uint32_t kMaxFrameSize = 64 * 1024 * 1024;
// Type (1), term (8), leader id (4), included index and term (16), and
// the snapshot length prefix (4) sit outside the stored snapshot bytes.
inline constexpr std::uint32_t kMaxInstallSnapshotFrameSize =
    static_cast<std::uint32_t>(kMaxSnapshotBytes) + 33;
// Leaves room for the AppendEntries envelope around a single command.
inline constexpr std::uint32_t kMaxCommandBytes = kMaxFrameSize - 1024;
inline constexpr std::uint32_t kMaxClientTimeoutMillis = 10'000;

inline constexpr std::uint8_t kRequestVote = 1;
inline constexpr std::uint8_t kRequestVoteResponse = 2;
inline constexpr std::uint8_t kAppendEntries = 3;
inline constexpr std::uint8_t kAppendEntriesResponse = 4;
inline constexpr std::uint8_t kInstallSnapshot = 5;
inline constexpr std::uint8_t kInstallSnapshotResponse = 6;
inline constexpr std::uint8_t kClientRequest = 10;
inline constexpr std::uint8_t kClientResponse = 11;

inline constexpr std::uint32_t frameSizeLimit(std::uint8_t type) {
  return type == kInstallSnapshot ? kMaxInstallSnapshotFrameSize
                                  : kMaxFrameSize;
}

struct ClientWireRequest {
  bool read{false};
  storage::KvCommand command;
  std::uint32_t timeoutMillis{0};
};

struct ClientWireResponse {
  ClientStatus status{ClientStatus::Timeout};
  std::optional<NodeId> leaderId;
  std::optional<storage::ApplyResult> applyResult;
  std::optional<std::string> value;
};

std::string encode(const RequestVoteRequest &request);
RequestVoteRequest decodeRequestVote(std::string_view bytes);

std::string encode(const RequestVoteResponse &response);
RequestVoteResponse decodeRequestVoteResponse(std::string_view bytes);

std::string encode(const AppendEntriesRequest &request);
AppendEntriesRequest decodeAppendEntries(std::string_view bytes);

std::string encode(const AppendEntriesResponse &response);
AppendEntriesResponse decodeAppendEntriesResponse(std::string_view bytes);

std::string encode(const InstallSnapshotRequest &request);
InstallSnapshotRequest decodeInstallSnapshot(std::string_view bytes);

std::string encode(const InstallSnapshotResponse &response);
InstallSnapshotResponse decodeInstallSnapshotResponse(std::string_view bytes);

std::string encode(const ClientWireRequest &request);
ClientWireRequest decodeClientRequest(std::string_view bytes);

std::string encode(const ClientWireResponse &response);
ClientWireResponse decodeClientResponse(std::string_view bytes);

class WireDecodeError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

// An invalid reply payload is equivalent to receiving no usable reply.
template <typename Response>
std::optional<Response>
tryDecodeResponse(const std::optional<std::string> &payload,
                  Response (*decode)(std::string_view)) {
  if (!payload)
    return std::nullopt;
  try {
    return decode(*payload);
  } catch (const WireDecodeError &) {
    return std::nullopt;
  }
}

} // namespace cppcache::raft::tcp
