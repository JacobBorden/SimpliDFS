// SPDX-License-Identifier: MIT
#include "utilities/chunk_store.hpp"

#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {
std::vector<std::byte> readInput() {
  std::vector<std::byte> data;
  constexpr std::size_t BufferBytes = 64 * 1024;
  std::array<std::byte, BufferBytes> buffer{};
  for (;;) {
    const auto n = ::read(STDIN_FILENO, buffer.data(), buffer.size());
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw std::runtime_error("stdin read failed");
    if (n == 0)
      return data;
    if (static_cast<std::size_t>(n) > ChunkStore::MaxObjectBytes - data.size())
      throw std::length_error("object too large");
    data.insert(data.end(), buffer.begin(), buffer.begin() + n);
  }
}

bool parseNonNegativeU64(std::string_view text, std::uint64_t &out) {
  if (text.empty())
    return false;
  if (text.size() > 1 && text.front() == '0')
    return false;
  const char *end = text.data() + text.size();
  const auto res = std::from_chars(text.data(), end, out);
  return res.ec == std::errc{} && res.ptr == end;
}
} // namespace

int main(int argc, char *argv[]) {
  if (argc != 4) {
    (void)std::fputs(
        "usage: simplidfs-object put|get|verify ROOT SHA256 | prune-pending ROOT MIN_AGE_SECONDS\n",
        stderr);
    return 2;
  }
  const std::string_view mode(argv[1]);
  if (mode != "put" && mode != "get" && mode != "verify" &&
      mode != "prune-pending") {
    (void)std::fputs(
        "usage: simplidfs-object put|get|verify ROOT SHA256 | prune-pending ROOT MIN_AGE_SECONDS\n",
        stderr);
    return 2;
  }
  std::uint64_t minAge = 0;
  if (mode == "prune-pending" && !parseNonNegativeU64(argv[3], minAge)) {
    (void)std::fputs(
        "usage: simplidfs-object prune-pending ROOT MIN_AGE_SECONDS\n",
        stderr);
    return 2;
  }
  try {
    if (mode == "put") {
      ChunkStore::publishVerified(argv[2], argv[3], readInput());
    } else if (mode == "verify") {
      ChunkStore::verifyStored(argv[2], argv[3]);
    } else if (mode == "prune-pending") {
      const auto removed = ChunkStore::prunePending(argv[2], minAge);
      if (std::printf("%zu\n", removed) < 0 || std::fflush(stdout) != 0)
        throw std::runtime_error("stdout write failed");
    } else {
      const auto data = ChunkStore::readVerified(argv[2], argv[3]);
      if ((!data.empty() &&
           std::fwrite(data.data(), 1, data.size(), stdout) != data.size()) ||
          std::fflush(stdout) != 0)
        throw std::runtime_error("stdout write failed");
    }
    return 0;
  } catch (const std::exception &error) {
    (void)std::fprintf(stderr, "simplidfs-object: %s\n", error.what());
    return 1;
  }
}
