// SPDX-License-Identifier: MIT
// Test-only link wrappers. No fault selector is present in the production CLI.
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace {
bool fault(const char *mode) {
  const auto *choice = std::getenv("SIMPLIDFS_TEST_FAULT");
  return choice != nullptr && std::strcmp(choice, mode) == 0;
}

bool regular(int fd) {
  struct stat info{};
  return ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
}
} // namespace

extern "C" {
ssize_t __real_read(int, void *, size_t);
ssize_t __real_write(int, const void *, size_t);
int __real_close(int);
int __real_fsync(int);
int __real_linkat(int, const char *, int, const char *, int);

ssize_t __wrap_read(int fd, void *data, size_t size) {
  if (fd == STDIN_FILENO && fault("stdin")) {
    errno = EIO;
    return -1;
  }
  if (fd > STDERR_FILENO && regular(fd)) {
    if (fault("read-error")) {
      errno = EIO;
      return -1;
    }
    if (fault("eof"))
      return 0;
    if (fault("growth") && size == 1)
      return 1;
    if (fault("read-retry")) {
      static unsigned attempts = 0;
      ++attempts;
      if (attempts == 1 || (size == 1 && attempts == 3)) {
        errno = EINTR;
        return -1;
      }
    }
  }
  return __real_read(fd, data, size);
}

ssize_t __wrap_write(int fd, const void *data, size_t size) {
  if (fd > STDERR_FILENO && regular(fd)) {
    if (fault("short") && size > 1)
      return __real_write(fd, data, size / 2);
    if (fault("zero"))
      return 0;
    if (fault("wrong-bytes"))
      return __real_write(fd, "?", 1);
    if (fault("interrupted")) {
      static bool first = true;
      if (first) {
        first = false;
        errno = EINTR;
        return -1;
      }
    }
    if (fault("full")) {
      if (size > 1)
        return __real_write(fd, data, size - 1);
      errno = ENOSPC;
      return -1;
    }
  }
  return __real_write(fd, data, size);
}

int __wrap_close(int fd) {
  const bool inject = fault("close") && fd > STDERR_FILENO && regular(fd);
  const int status = __real_close(fd);
  if (inject) {
    errno = EIO;
    return -1;
  }
  return status;
}

int __wrap_fsync(int fd) {
  if (fault(regular(fd) ? "file-sync" : "directory-sync")) {
    errno = EIO;
    return -1;
  }
  return __real_fsync(fd);
}

int __wrap_linkat(int oldDir, const char *oldName, int newDir,
                  const char *newName, int flags) {
  if (fault("link")) {
    errno = EOPNOTSUPP;
    return -1;
  }
  if (fault("before"))
    (void)std::raise(SIGKILL);
  const int result = __real_linkat(oldDir, oldName, newDir, newName, flags);
  if (fault("after"))
    (void)std::raise(SIGKILL);
  return result;
}
}
