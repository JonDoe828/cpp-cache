#include "raft/FileRaftStorage.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <type_traits>

namespace cppcache::raft {
namespace {

constexpr std::array<char, 8> kMagic{'C', 'P', 'P', 'R', 'A', 'F', 'T', '4'};
constexpr std::uint64_t kMaxStringSize = 64 * 1024 * 1024;
constexpr std::uint64_t kMaxLogEntries = 1'000'000;
// Term, operation, three string lengths, and request ID.
constexpr std::uint64_t kMinimumLogEntryBytes =
    sizeof(Term) + sizeof(std::uint8_t) + 4 * sizeof(std::uint64_t);

void writeBytes(std::FILE *output, const char *bytes, std::size_t size) {
  if (std::fwrite(bytes, 1, size, output) != size)
    throw std::system_error(errno, std::generic_category(),
                            "failed to write raft state");
}

template <typename T> void writeNumber(std::FILE *output, T value) {
  static_assert(std::is_integral_v<T>);
  using Unsigned = std::make_unsigned_t<T>;
  const auto unsignedValue = static_cast<Unsigned>(value);
  std::array<char, sizeof(T)> bytes{};
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    const auto shift = static_cast<unsigned>((bytes.size() - 1 - index) * 8);
    bytes[index] = static_cast<char>((unsignedValue >> shift) & Unsigned{0xff});
  }
  writeBytes(output, bytes.data(), bytes.size());
}

class StateReader {
public:
  explicit StateReader(const std::filesystem::path &path)
      : input_(path, std::ios::binary | std::ios::ate) {
    const auto size = input_.tellg();
    if (size < 0 || !input_.seekg(0))
      throw std::runtime_error("failed to open raft state for reading");
    remaining_ = static_cast<std::uint64_t>(size);
  }

  void require(std::uint64_t size) const {
    if (size > remaining_)
      throw std::runtime_error("truncated raft state");
  }

  void read(char *bytes, std::size_t size) {
    require(size);
    if (!input_.read(bytes, static_cast<std::streamsize>(size)))
      throw std::runtime_error("truncated raft state");
    remaining_ -= size;
  }

  void finish() const {
    if (remaining_ != 0)
      throw std::runtime_error("trailing bytes in raft state");
  }

private:
  std::ifstream input_;
  std::uint64_t remaining_;
};

template <typename T> T readNumber(StateReader &input) {
  static_assert(std::is_integral_v<T>);
  using Unsigned = std::make_unsigned_t<T>;
  std::array<char, sizeof(T)> bytes{};
  input.read(bytes.data(), bytes.size());

  Unsigned value{};
  for (const char byte : bytes)
    value =
        static_cast<Unsigned>((value << 8) | static_cast<unsigned char>(byte));
  return static_cast<T>(value);
}

void writeString(std::FILE *output, const std::string &value) {
  writeNumber(output, static_cast<std::uint64_t>(value.size()));
  writeBytes(output, value.data(), value.size());
}

std::string readString(StateReader &input,
                       std::uint64_t limit = kMaxStringSize) {
  const auto size = readNumber<std::uint64_t>(input);
  if (size > limit)
    throw std::runtime_error("raft state string exceeds size limit");
  input.require(size);
  std::string value(static_cast<std::size_t>(size), '\0');
  input.read(value.data(), value.size());
  return value;
}

void writeCommand(std::FILE *output, const storage::KvCommand &command) {
  writeNumber(output, static_cast<std::uint8_t>(command.operation));
  writeString(output, command.key);
  writeString(output, command.value);
  writeString(output, command.clientId);
  writeNumber(output, command.requestId);
}

storage::KvCommand readCommand(StateReader &input) {
  const auto operation =
      static_cast<storage::KvOperation>(readNumber<std::uint8_t>(input));
  if (!storage::isValidKvOperation(operation))
    throw std::runtime_error("invalid operation in raft state");
  return {operation, readString(input), readString(input), readString(input),
          readNumber<std::uint64_t>(input)};
}

int syncError(int fd) {
  int result;
  do {
    result = ::fsync(fd);
  } while (result != 0 && errno == EINTR);
  return result == 0 ? 0 : errno;
}

void syncDirectory(const std::filesystem::path &path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY);
  if (fd < 0)
    throw std::system_error(errno, std::generic_category(),
                            "failed to open raft state directory");
  const int error = syncError(fd);
  ::close(fd);
  if (error != 0)
    throw std::system_error(error, std::generic_category(),
                            "failed to sync raft state directory");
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

  StateReader input(path_);
  std::array<char, kMagic.size()> magic{};
  input.read(magic.data(), magic.size());
  if (magic != kMagic)
    throw std::runtime_error("invalid raft state header");

  PersistedRaftState state;
  state.currentTerm = readNumber<Term>(input);
  const auto hasVote = readNumber<std::uint8_t>(input);
  if (hasVote > 1)
    throw std::runtime_error("invalid vote flag in raft state");
  if (hasVote)
    state.votedFor = readNumber<NodeId>(input);
  state.snapshotIndex = readNumber<LogIndex>(input);
  state.snapshotTerm = readNumber<Term>(input);
  state.snapshot = readString(input, kMaxSnapshotBytes);
  state.commitIndex = readNumber<LogIndex>(input);

  const auto entryCount = readNumber<std::uint64_t>(input);
  if (entryCount > kMaxLogEntries)
    throw std::runtime_error("raft log exceeds entry limit");
  input.require(entryCount * kMinimumLogEntryBytes);
  state.log.reserve(static_cast<std::size_t>(entryCount));
  for (std::uint64_t index = 0; index < entryCount; ++index)
    state.log.push_back({readNumber<Term>(input), readCommand(input)});
  input.finish();
  if (!hasValidRaftProgress(state))
    throw std::runtime_error("invalid indices in raft state");
  return state;
}

bool FileRaftStorage::supportsCommandSize(
    const storage::KvCommand &command) const noexcept {
  return command.key.size() <= kMaxStringSize &&
         command.value.size() <= kMaxStringSize &&
         command.clientId.size() <= kMaxStringSize;
}

// Rejects state that load() would refuse, so save() never writes a file the
// node cannot read back.
void FileRaftStorage::validateForSave(const PersistedRaftState &state) const {
  if (!hasValidRaftProgress(state))
    throw std::runtime_error("invalid indices in raft state");
  if (state.snapshot.size() > kMaxSnapshotBytes)
    throw std::runtime_error("raft snapshot exceeds size limit");
  if (state.log.size() > kMaxLogEntries)
    throw std::runtime_error("raft log exceeds entry limit");
  for (const auto &entry : state.log) {
    if (!storage::isValidKvOperation(entry.command.operation))
      throw std::runtime_error("invalid operation in raft state");
    if (!supportsCommandSize(entry.command))
      throw std::runtime_error("raft command exceeds size limit");
  }
}

void FileRaftStorage::save(const PersistedRaftState &state) {
  validateForSave(state);
  std::lock_guard<std::mutex> lock(mutex_);
  auto parent = path_.parent_path();
  if (parent.empty())
    parent = ".";
  else if (!std::filesystem::exists(parent)) {
    // Remember the parents that will receive new directory entries. Keep
    // this list if saving or syncing fails so a retry also syncs the links.
    auto directory = parent;
    do {
      directory = directory.parent_path();
      if (directory.empty())
        directory = ".";
      if (std::ranges::find(pendingDirectorySyncs_, directory) ==
          pendingDirectorySyncs_.end())
        pendingDirectorySyncs_.push_back(directory);
    } while (!std::filesystem::exists(directory));
    std::filesystem::create_directories(parent);
  }

  auto temporaryPath = (parent / ".raft-state-XXXXXX").string();
  const int fd = ::mkstemp(temporaryPath.data());
  if (fd < 0)
    throw std::system_error(errno, std::generic_category(),
                            "failed to create temporary raft state");
  struct TemporaryFile {
    const std::string &path;
    bool renamed{false};
    ~TemporaryFile() {
      if (!renamed)
        ::unlink(path.c_str());
    }
  } temporary{temporaryPath};
  auto closeStream = [](std::FILE *file) { std::fclose(file); };
  std::unique_ptr<std::FILE, decltype(closeStream)> output(
      ::fdopen(fd, "wb"), closeStream);
  if (!output) {
    const int error = errno;
    ::close(fd);
    throw std::system_error(error, std::generic_category(),
                            "failed to open temporary raft state stream");
  }

  std::FILE *const stream = output.get();
  writeBytes(stream, kMagic.data(), kMagic.size());
  writeNumber(stream, state.currentTerm);
  writeNumber(stream, static_cast<std::uint8_t>(state.votedFor.has_value()));
  if (state.votedFor)
    writeNumber(stream, *state.votedFor);
  writeNumber(stream, state.snapshotIndex);
  writeNumber(stream, state.snapshotTerm);
  writeString(stream, state.snapshot);
  writeNumber(stream, state.commitIndex);
  writeNumber(stream, static_cast<std::uint64_t>(state.log.size()));
  for (const auto &entry : state.log) {
    writeNumber(stream, entry.term);
    writeCommand(stream, entry.command);
  }
  if (std::fflush(stream) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "failed to flush temporary raft state");
  // Sync the writing descriptor so writeback errors are reported here.
  if (const int error = syncError(fd); error != 0)
    throw std::system_error(error, std::generic_category(),
                            "failed to sync temporary raft state");
  if (std::fclose(output.release()) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "failed to close temporary raft state");

  std::error_code error;
  std::filesystem::rename(temporaryPath, path_, error);
  if (error)
    throw std::runtime_error("failed to replace raft state: " +
                             error.message());
  temporary.renamed = true;

  syncDirectory(parent);
  for (const auto &directory : pendingDirectorySyncs_)
    syncDirectory(directory);
  pendingDirectorySyncs_.clear();
}

} // namespace cppcache::raft
