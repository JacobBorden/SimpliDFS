#pragma once

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace simplidfs::detail {
class CheckpointFd {
public:
  explicit CheckpointFd(int fd) : fd_(fd) {}
  CheckpointFd(const CheckpointFd &) = delete;
  CheckpointFd &operator=(const CheckpointFd &) = delete;
  ~CheckpointFd() {
    if (fd_ >= 0)
      ::close(fd_);
  }

  int get() const { return fd_; }
  bool close() { return ::close(std::exchange(fd_, -1)) == 0; }

private:
  int fd_;
};

// Single writer, stable private directory. Own the temporary name until
// rename succeeds, including when staging another file fails or throws.
class StagedCheckpoint {
public:
  StagedCheckpoint(const std::string &path, std::string_view bytes)
      : path_(path), directory_(openParent(path)) {
    if (directory_.get() < 0)
      return;

    struct stat target{};
    if (::lstat(path.c_str(), &target) == 0) {
      if (!S_ISREG(target.st_mode) || ::access(path.c_str(), W_OK) != 0)
        return;
    } else if (errno != ENOENT) {
      return;
    }

    temporary_ = path + ".tmp.XXXXXX";
    CheckpointFd file(::mkostemp(temporary_.data(), O_CLOEXEC));
    if (file.get() < 0)
      return;
    ownsTemporary_ = true;
    while (!bytes.empty()) {
      const auto n = ::write(file.get(), bytes.data(), bytes.size());
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        return;
      bytes.remove_prefix(static_cast<size_t>(n));
    }
    ready_ = ::fsync(file.get()) == 0 && file.close();
  }

  StagedCheckpoint(const StagedCheckpoint &) = delete;
  StagedCheckpoint &operator=(const StagedCheckpoint &) = delete;
  ~StagedCheckpoint() {
    if (ownsTemporary_)
      ::unlink(temporary_.c_str());
  }

  bool ready() const { return ready_; }

  bool publish() {
    if (!std::exchange(ready_, false) ||
        ::rename(temporary_.c_str(), path_.c_str()) != 0)
      return false;
    ownsTemporary_ = false;
    // A failed directory sync leaves the replacement visible but unconfirmed.
    return ::fsync(directory_.get()) == 0;
  }

private:
  static int openParent(const std::string &path) {
    if (path.empty() || path.find('\0') != std::string::npos)
      return -1;
    const auto parent = std::filesystem::path(path).parent_path();
    return ::open(parent.empty() ? "." : parent.c_str(),
                  O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  }

  std::string path_;
  CheckpointFd directory_;
  std::string temporary_;
  bool ownsTemporary_ = false;
  bool ready_ = false;
};
} // namespace simplidfs::detail
