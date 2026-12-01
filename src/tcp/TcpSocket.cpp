#include "TcpSocket.h"

#include "TcpProtocol.h"

#include <arpa/inet.h>
#ifndef __linux__
#include <fcntl.h>
#endif
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstring>
#include <memory>
#include <utility>

namespace cppcache::raft::tcp {
namespace {

// Pending-connection queue length passed to listen().
constexpr int kListenBacklog = 128;

class Socket {
public:
  explicit Socket(int descriptor = -1) : descriptor_(descriptor) {}
  ~Socket() {
    if (descriptor_ >= 0)
      ::close(descriptor_);
  }

  Socket(const Socket &) = delete;
  Socket &operator=(const Socket &) = delete;

  Socket(Socket &&other) noexcept
      : descriptor_(std::exchange(other.descriptor_, -1)) {}

  int get() const { return descriptor_; }
  int release() { return std::exchange(descriptor_, -1); }

private:
  int descriptor_;
};

using AddressList = std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)>;

AddressList resolve(const Endpoint &endpoint, bool passive) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = passive ? AI_PASSIVE : 0;
  addrinfo *addresses = nullptr;
  const std::string port = std::to_string(endpoint.port);
  const char *host =
      passive && endpoint.host.empty() ? nullptr : endpoint.host.c_str();
  if (::getaddrinfo(host, port.c_str(), &hints, &addresses) != 0)
    return AddressList(nullptr, ::freeaddrinfo);
  return AddressList(addresses, ::freeaddrinfo);
}

Socket openNonBlockingSocket(const addrinfo &address) {
#ifdef __linux__
  return Socket(::socket(address.ai_family, address.ai_socktype | SOCK_NONBLOCK,
                         address.ai_protocol));
#else
  Socket socket(
      ::socket(address.ai_family, address.ai_socktype, address.ai_protocol));
  if (socket.get() < 0 || ::fcntl(socket.get(), F_SETFL, O_NONBLOCK) < 0)
    return Socket{};
  return socket;
#endif
}

bool waitForSocket(int socket, short events, Deadline deadline) {
  for (;;) {
    const auto remaining = deadline - Deadline::clock::now();
    if (remaining <= Deadline::duration::zero())
      return false;

    const auto timeout =
        std::min(std::chrono::ceil<std::chrono::milliseconds>(remaining),
                 std::chrono::milliseconds(INT_MAX));
    pollfd descriptor{socket, events, 0};
    const int ready = ::poll(&descriptor, 1, static_cast<int>(timeout.count()));
    if (ready > 0)
      return (descriptor.revents & (events | POLLERR | POLLHUP)) != 0;
    if (ready == 0 || errno != EINTR)
      return false;
  }
}

template <typename Byte, typename Transfer>
bool transferAll(int socket, Byte *bytes, std::size_t size, Deadline deadline,
                 short events, int flags, Transfer transfer) {
  while (size > 0) {
    if (Deadline::clock::now() >= deadline)
      return false;
    const ssize_t transferred =
        transfer(socket, bytes, size, flags | MSG_DONTWAIT);
    if (transferred <= 0) {
      if (transferred < 0 && errno == EINTR)
        continue;
      if (transferred < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
          waitForSocket(socket, events, deadline))
        continue;
      return false;
    }
    bytes += transferred;
    size -= static_cast<std::size_t>(transferred);
  }
  return true;
}

bool sendAll(int socket, const void *data, std::size_t size,
             Deadline deadline) {
  return transferAll(socket, static_cast<const char *>(data), size, deadline,
                     POLLOUT, MSG_NOSIGNAL, ::send);
}

bool receiveAll(int socket, void *data, std::size_t size, Deadline deadline) {
  return transferAll(socket, static_cast<char *>(data), size, deadline, POLLIN,
                     0, ::recv);
}

Socket connectTo(const Endpoint &endpoint, Deadline deadline) {
  if (Deadline::clock::now() >= deadline)
    return Socket{};

  const auto addresses = resolve(endpoint, /*passive=*/false);
  for (auto *address = addresses.get();
       address && Deadline::clock::now() < deadline;
       address = address->ai_next) {
    auto candidate = openNonBlockingSocket(*address);
    if (candidate.get() < 0)
      continue;

    const int result = ::connect(candidate.get(), address->ai_addr,
                                 static_cast<socklen_t>(address->ai_addrlen));
    if (result != 0) {
      if (errno != EINPROGRESS ||
          !waitForSocket(candidate.get(), POLLOUT, deadline))
        continue;
      int error = 0;
      socklen_t errorSize = sizeof(error);
      if (::getsockopt(candidate.get(), SOL_SOCKET, SO_ERROR, &error,
                       &errorSize) < 0 ||
          error != 0)
        continue;
    }
    return candidate;
  }
  return Socket{};
}

} // namespace

bool sendFrame(int socket, std::uint8_t type, const std::string &payload,
               Deadline deadline) {
  if (payload.size() >= frameSizeLimit(type))
    return false;
  const std::uint32_t size =
      htonl(static_cast<std::uint32_t>(payload.size() + 1));
  std::array<std::uint8_t, sizeof(size) + 1> header;
  std::memcpy(header.data(), &size, sizeof(size));
  header.back() = type;
  return sendAll(socket, header.data(), header.size(), deadline) &&
         sendAll(socket, payload.data(), payload.size(), deadline);
}

std::optional<std::pair<std::uint8_t, std::string>>
receiveFrame(int socket, Deadline deadline) {
  std::uint32_t networkSize{};
  if (!receiveAll(socket, &networkSize, sizeof(networkSize), deadline))
    return std::nullopt;
  const std::uint32_t size = ntohl(networkSize);
  if (size == 0 || size > kMaxInstallSnapshotFrameSize)
    return std::nullopt;
  std::uint8_t type{};
  if (!receiveAll(socket, &type, sizeof(type), deadline) ||
      size > frameSizeLimit(type))
    return std::nullopt;
  std::string payload(size - 1, '\0');
  if (!receiveAll(socket, payload.data(), payload.size(), deadline))
    return std::nullopt;
  return std::make_pair(type, std::move(payload));
}

int createListener(const Endpoint &endpoint) {
  const auto addresses = resolve(endpoint, /*passive=*/true);
  for (auto *address = addresses.get(); address; address = address->ai_next) {
    auto candidate = openNonBlockingSocket(*address);
    if (candidate.get() < 0)
      continue;
    int reuse = 1;
    (void)::setsockopt(candidate.get(), SOL_SOCKET, SO_REUSEADDR, &reuse,
                       sizeof(reuse));
    if (::bind(candidate.get(), address->ai_addr,
               static_cast<socklen_t>(address->ai_addrlen)) == 0 &&
        ::listen(candidate.get(), kListenBacklog) == 0)
      return candidate.release();
  }
  return -1;
}

std::optional<std::string> callEndpoint(const Endpoint &endpoint,
                                        std::chrono::milliseconds timeout,
                                        std::uint8_t type,
                                        const std::string &payload,
                                        std::uint8_t expectedResponse) {
  return callEndpoint(endpoint, Deadline::clock::now() + timeout, type, payload,
                      expectedResponse);
}

std::optional<std::string> callEndpoint(const Endpoint &endpoint,
                                        Deadline deadline, std::uint8_t type,
                                        const std::string &payload,
                                        std::uint8_t expectedResponse) {
  Socket socket = connectTo(endpoint, deadline);
  if (socket.get() < 0 || !sendFrame(socket.get(), type, payload, deadline))
    return std::nullopt;
  auto response = receiveFrame(socket.get(), deadline);
  if (!response || response->first != expectedResponse)
    return std::nullopt;
  return std::move(response->second);
}

} // namespace cppcache::raft::tcp
