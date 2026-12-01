#include "raft/FileRaftStorage.h"

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <type_traits>

namespace cppcache::raft {
namespace {

constexpr std::array<char, 8> kMagic{'C', 'P', 'P', 'R', 'A', 'F', 'T', '4'};
constexpr std::uint64_t kMaxStringSize = 64 * 1024 * 1024;
constexpr std::uint64_t kMaxLogEntries = 1'000'000;

template <typename T> void writeNumber(std::ostream &output, T value) {
  static_assert(std::is_integral_v<T>);
  using Unsigned = std::make_unsigned_t<T>;
  const auto unsignedValue = static_cast<Unsigned>(value);
  std::array<char, sizeof(T)> bytes{};
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    const auto shift = static_cast<unsigned>((bytes.size() - 1 - index) * 8);
    bytes[index] = static_cast<char>((unsignedValue >> shift) & Unsigned{0xff});
  }
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!output)
    throw std::runtime_error("failed to write raft state");
}

template <typename T> T readNumber(std::istream &input) {
  static_assert(std::is_integral_v<T>);
  using Unsigned = std::make_unsigned_t<T>;
  std::array<char, sizeof(T)> bytes{};
  input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!input)
    throw std::runtime_error("truncated raft state");

  Unsigned value{};
  for (const char byte : bytes)
    value =
        static_cast<Unsigned>((value << 8) | static_cast<unsigned char>(byte));
  return static_cast<T>(value);
}

void writeString(std::ostream &output, const std::string &value) {
  writeNumber(output, static_cast<std::uint64_t>(value.size()));
  output.write(value.data(), static_cast<std::streamsize>(value.size()));
  if (!output)
    throw std::runtime_error("failed to write raft state string");
}

std::string readString(std::istream &input,
                       std::uint64_t limit = kMaxStringSize) {
  const auto size = readNumber<std::uint64_t>(input);
  if (size > limit)
    throw std::runtime_error("raft state string exceeds size limit");
  std::string value(static_cast<std::size_t>(size), '\0');
  input.read(value.data(), static_cast<std::streamsize>(value.size()));
  if (!input)
    throw std::runtime_error("truncated raft state string");
  return value;
}

void writeCommand(std::ostream &output, const storage::KvCommand &command) {
  writeNumber(output, static_cast<std::uint8_t>(command.operation));
  writeString(output, command.key);
  writeString(output, command.value);
  writeString(output, command.clientId);
  writeNumber(output, command.requestId);
}

storage::KvCommand readCommand(std::istream &input) {
  const auto operation = readNumber<std::uint8_t>(input);
  if (operation > static_cast<std::uint8_t>(storage::KvOperation::NoOp))
    throw std::runtime_error("invalid operation in raft state");
  return {static_cast<storage::KvOperation>(operation), readString(input),
          readString(input), readString(input),
          readNumber<std::uint64_t>(input)};
}

// Rejects state that load() would refuse, so save() never writes a file the
// node cannot read back.
void validateForSave(const PersistedRaftState &state) {
  if (state.snapshot.size() > kMaxSnapshotBytes)
    throw std::runtime_error("raft snapshot exceeds size limit");
  if (state.log.size() > kMaxLogEntries)
    throw std::runtime_error("raft log exceeds entry limit");
  for (const auto &entry : state.log) {
    const auto &command = entry.command;
    if (command.operation < storage::KvOperation::Put ||
        command.operation > storage::KvOperation::NoOp)
      throw std::runtime_error("invalid operation in raft state");
    if (command.key.size() > kMaxStringSize ||
        command.value.size() > kMaxStringSize ||
        command.clientId.size() > kMaxStringSize)
      throw std::runtime_error("raft command exceeds size limit");
  }
}

void syncPath(const std::filesystem::path &path, int flags,
              const char *errorMessage) {
  const int fd = ::open(path.c_str(), flags);
  const bool synced = fd >= 0 && ::fsync(fd) == 0;
  if (fd >= 0)
    ::close(fd);
  if (!synced)
    throw std::runtime_error(errorMessage);
}

} // namespace

FileRaftStorage::FileRaftStorage(std::filesystem::path path)
    : path_(std::move(path)) {
  if (path_.empty())
    throw std::invalid_argument("raft storage path must not be empty");
}

PersistedRaftState FileRaftStorage::load() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!std::filesystem::exists(path_))
    return {};

  std::ifstream input(path_, std::ios::binary);
  if (!input)
    throw std::runtime_error("failed to open raft state for reading");

  std::array<char, kMagic.size()> magic{};
  input.read(magic.data(), static_cast<std::streamsize>(magic.size()));
  if (magic != kMagic)
    throw std::runtime_error("invalid raft state header");

  PersistedRaftState state;
  state.currentTerm = readNumber<Term>(input);
  const bool hasVote = readNumber<std::uint8_t>(input) != 0;
  if (hasVote)
    state.votedFor = readNumber<NodeId>(input);
  state.snapshotIndex = readNumber<LogIndex>(input);
  state.snapshotTerm = readNumber<Term>(input);
  state.snapshot = readString(input, kMaxSnapshotBytes);
  state.commitIndex = readNumber<LogIndex>(input);

  const auto entryCount = readNumber<std::uint64_t>(input);
  if (entryCount > kMaxLogEntries)
    throw std::runtime_error("raft log exceeds entry limit");
  state.log.reserve(static_cast<std::size_t>(entryCount));
  for (std::uint64_t index = 0; index < entryCount; ++index)
    state.log.push_back({readNumber<Term>(input), readCommand(input)});
  return state;
}

void FileRaftStorage::save(const PersistedRaftState &state) {
  validateForSave(state);
  std::lock_guard<std::mutex> lock(mutex_);
  auto parent = path_.parent_path();
  if (parent.empty())
    parent = ".";
  else
    std::filesystem::create_directories(parent);

  auto temporaryPath = path_;
  temporaryPath += ".tmp";
  {
    std::ofstream output(temporaryPath, std::ios::binary | std::ios::trunc);
    if (!output)
      throw std::runtime_error("failed to open temporary raft state");

    output.write(kMagic.data(), static_cast<std::streamsize>(kMagic.size()));
    writeNumber(output, state.currentTerm);
    writeNumber(output, static_cast<std::uint8_t>(state.votedFor.has_value()));
    if (state.votedFor)
      writeNumber(output, *state.votedFor);
    writeNumber(output, state.snapshotIndex);
    writeNumber(output, state.snapshotTerm);
    writeString(output, state.snapshot);
    writeNumber(output, state.commitIndex);
    writeNumber(output, static_cast<std::uint64_t>(state.log.size()));
    for (const auto &entry : state.log) {
      writeNumber(output, entry.term);
      writeCommand(output, entry.command);
    }
    output.flush();
    if (!output)
      throw std::runtime_error("failed to flush raft state");
  }

  syncPath(temporaryPath, O_RDONLY, "failed to sync temporary raft state");

  std::error_code error;
  std::filesystem::rename(temporaryPath, path_, error);
  if (error)
    throw std::runtime_error("failed to replace raft state: " +
                             error.message());

  syncPath(parent, O_RDONLY | O_DIRECTORY,
           "failed to sync raft state directory");
}

} // namespace cppcache::raft
