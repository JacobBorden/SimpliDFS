// SPDX-License-Identifier: MIT
#include "crypto/sha256.hpp"
#include "utilities/chunk_store.hpp"
#include "utilities/digest.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

[[noreturn]] void fail(const char *operation) {
  throw std::system_error(errno, std::generic_category(), operation);
}

class Descriptor {
public:
  explicit Descriptor(int fd) : fd_(fd) {
    if (fd_ < 0)
      fail("open");
  }
  Descriptor(const Descriptor &) = delete;
  Descriptor(Descriptor &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  Descriptor &operator=(const Descriptor &) = delete;
  Descriptor &operator=(Descriptor &&) = delete;
  ~Descriptor() {
    if (fd_ >= 0)
      ::close(fd_);
  }

  int get() const { return fd_; }
  void sync() const {
    if (::fsync(fd_) < 0)
      fail("fsync");
  }
  void closeChecked() {
    if (::close(std::exchange(fd_, -1)) < 0)
      fail("close");
  }

private:
  int fd_;
};

void checkName(const std::string &sha256) {
  if (sha256.size() != 2 * sgns::utils::DIGEST_SIZE ||
      sha256.find_first_not_of("0123456789abcdef") != std::string::npos)
    throw std::invalid_argument("expected lowercase SHA-256");
}

void verify(const std::vector<std::byte> &data, const std::string &expected) {
  const auto digest = sgns::utils::sha256(data);
  constexpr char hex[] = "0123456789abcdef";
  for (std::size_t i = 0; i < digest.size(); ++i)
    if (hex[digest[i] >> 4] != expected[2 * i] ||
        hex[digest[i] & 15] != expected[2 * i + 1])
      throw std::runtime_error("object digest mismatch");
}

Descriptor directory(const std::string &root) {
  if (root.empty() || root.find('\0') != std::string::npos)
    throw std::invalid_argument("invalid object directory");
  // A trailing slash would otherwise make a symlink an intermediate path.
  const auto end = root.find_last_not_of('/');
  if (end == std::string::npos)
    throw std::invalid_argument("expected a dedicated object directory");
  Descriptor dir(::open(root.substr(0, end + 1).c_str(),
                        O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
  struct stat info{};
  if (::fstat(dir.get(), &info) < 0)
    fail("stat directory");
  if (info.st_uid != ::geteuid() || (info.st_mode & (S_IWGRP | S_IWOTH)))
    throw std::runtime_error("object directory must be trusted");
  return dir;
}

std::vector<std::byte> readObject(int dir, const std::string &name,
                                  const std::string &sha256,
                                  bool syncExisting) {
  Descriptor input(::openat(dir, name.c_str(),
                            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  struct stat info{};
  if (::fstat(input.get(), &info) < 0)
    fail("fstat");
  if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
      static_cast<std::uintmax_t>(info.st_size) > ChunkStore::MaxObjectBytes)
    throw std::runtime_error("invalid object type or size");

  std::vector<std::byte> result(static_cast<std::size_t>(info.st_size));
  std::size_t offset = 0;
  while (offset < result.size()) {
    const auto n =
        ::read(input.get(), result.data() + offset, result.size() - offset);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      fail("read");
    if (n == 0)
      throw std::runtime_error("truncated object");
    offset += static_cast<std::size_t>(n);
  }
  std::byte extra{};
  ssize_t last;
  do {
    last = ::read(input.get(), &extra, 1);
  } while (last < 0 && errno == EINTR);
  if (last != 0)
    throw std::runtime_error("cannot confirm end of object");
  verify(result, sha256);
  if (syncExisting)
    input.sync();
  input.closeChecked();
  return result;
}

// Stage relative to the opened directory. Never expose the final name until
// all bytes and the inode have reached a successful fsync and checked close.
class StagedObject {
public:
  explicit StagedObject(int dir) : dir_(dir) {
    std::random_device random;
    name_ =
        ".pending-" + std::to_string(random()) + "-" + std::to_string(random());
  }
  StagedObject(const StagedObject &) = delete;
  StagedObject &operator=(const StagedObject &) = delete;
  StagedObject(StagedObject &&) = delete;
  StagedObject &operator=(StagedObject &&) = delete;
  ~StagedObject() {
    if (created_)
      ::unlinkat(dir_, name_.c_str(), 0);
  }

  void write(const std::vector<std::byte> &data) {
    Descriptor output(::openat(
        dir_, name_.c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, S_IRUSR));
    created_ = true;
    std::size_t offset = 0;
    while (offset < data.size()) {
      const auto n =
          ::write(output.get(), data.data() + offset, data.size() - offset);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0)
        fail("write");
      if (n == 0)
        throw std::runtime_error("zero-length write");
      offset += static_cast<std::size_t>(n);
    }
    output.sync();
    output.closeChecked();
  }

  void publish(const std::string &sha256) {
    readObject(dir_, name_, sha256, false);
    // linkat creates the name only when absent. Revalidate a racing winner
    // or a previous interrupted publication before acknowledging a retry.
    if (::linkat(dir_, name_.c_str(), dir_, sha256.c_str(), 0) < 0) {
      if (errno != EEXIST)
        fail("linkat");
      readObject(dir_, sha256, sha256, true);
    }
    if (::unlinkat(dir_, name_.c_str(), 0) < 0)
      fail("unlinkat");
    created_ = false;
  }

private:
  const int dir_;
  std::string name_;
  bool created_{false};
};

} // namespace

void ChunkStore::publishVerified(const std::string &root,
                                 const std::string &sha256,
                                 const std::vector<std::byte> &data) {
  checkName(sha256);
  if (data.size() > MaxObjectBytes)
    throw std::length_error("object too large");
  verify(data, sha256);
  auto dir = directory(root);
  struct stat info{};
  if (::fstatat(dir.get(), sha256.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0) {
    // A replay must not require extra disk space for another staging file.
    readObject(dir.get(), sha256, sha256, true);
  } else {
    if (errno != ENOENT)
      fail("stat object");
    StagedObject staged(dir.get());
    staged.write(data);
    staged.publish(sha256);
  }
  dir.sync();
  dir.closeChecked();
}

std::vector<std::byte> ChunkStore::readVerified(const std::string &root,
                                                const std::string &sha256) {
  checkName(sha256);
  const auto dir = directory(root);
  return readObject(dir.get(), sha256, sha256, false);
}

void ChunkStore::verifyStored(const std::string &root,
                              const std::string &sha256) {
  checkName(sha256);
  const auto dir = directory(root);
  (void)readObject(dir.get(), sha256, sha256, false);
}

std::size_t ChunkStore::prunePending(const std::string &root,
                                     std::uint64_t minAgeSeconds) {
  auto dir = directory(root);
  const int dupFd = ::dup(dir.get());
  if (dupFd < 0)
    fail("dup");
  DIR *dp = ::fdopendir(dupFd);
  if (!dp) {
    ::close(dupFd);
    fail("fdopendir");
  }
  struct DirGuard {
    DIR *ptr;
    ~DirGuard() { ::closedir(ptr); }
  } guard{dp};

  const std::time_t now = ::time(nullptr);
  if (now < 0)
    fail("time");

  constexpr const char *kPendingPrefix = ".pending-";
  const std::size_t prefixLen = std::strlen(kPendingPrefix);
  std::size_t removed = 0;

  for (;;) {
    errno = 0;
    struct dirent *entry = ::readdir(dp);
    if (!entry) {
      if (errno != 0)
        fail("readdir");
      break;
    }
    if (std::strncmp(entry->d_name, kPendingPrefix, prefixLen) != 0)
      continue;
    struct stat info{};
    if (::fstatat(dir.get(), entry->d_name, &info, AT_SYMLINK_NOFOLLOW) < 0) {
      if (errno == ENOENT)
        continue;
      fail("fstatat");
    }
    if (!S_ISREG(info.st_mode))
      continue;
    if (info.st_mtime < 0 || info.st_mtime > now)
      continue;
    const std::uint64_t age = static_cast<std::uint64_t>(now - info.st_mtime);
    if (age < minAgeSeconds)
      continue;
    if (::unlinkat(dir.get(), entry->d_name, 0) < 0) {
      if (errno == ENOENT)
        continue;
      fail("unlinkat");
    }
    ++removed;
  }

  if (removed > 0)
    dir.sync();
  dir.closeChecked();
  return removed;
}
