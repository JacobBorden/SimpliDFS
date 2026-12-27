// SPDX-License-Identifier: MIT
#include "utilities/chunk_store.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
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
} // namespace

int main(int argc, char *argv[]) {
  if (argc != 4 || (std::string_view(argv[1]) != "put" &&
                    std::string_view(argv[1]) != "get")) {
    (void)std::fputs("usage: simplidfs-object put|get ROOT SHA256\n", stderr);
    return 2;
  }
  try {
    if (std::string_view(argv[1]) == "put") {
      ChunkStore::publishVerified(argv[2], argv[3], readInput());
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
