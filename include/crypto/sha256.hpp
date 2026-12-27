// SPDX-License-Identifier: MIT
#pragma once

#include "utilities/digest.hpp"
#include <sodium.h>
#include <stdexcept>
#include <vector>

namespace sgns::utils {

/// Thread-safe one-shot SHA-256 for BlockIO and content-addressed objects.
inline DigestArray sha256(const std::vector<std::byte> &data) {
  static_assert(crypto_hash_sha256_BYTES == DIGEST_SIZE);
  DigestArray digest{};
  if (sodium_init() < 0 ||
      crypto_hash_sha256(digest.data(),
                         reinterpret_cast<const unsigned char *>(data.data()),
                         data.size()) != 0)
    throw std::runtime_error("SHA-256 failed");
  return digest;
}

} // namespace sgns::utils
