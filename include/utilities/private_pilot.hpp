// SPDX-License-Identifier: MIT
#pragma once

#include "utilities/checkpoint.hpp"
#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace simplidfs::pilot {

// The transport owns authentication. All callbacks use the same loopback
// port on both sides of an isolated, mutually authenticated forward.
inline constexpr std::string_view Loopback = "127.0.0.1";
inline constexpr size_t FileLimit = 64U * 1024U;
inline constexpr size_t FrameLimit = 4 * FileLimit;
inline constexpr size_t FileCount = 8;
inline constexpr size_t CheckpointLimit = 2U * 1024U * 1024U;
inline constexpr size_t ClientLimit = 16;

enum class Role { Metadata, Node, Mount };

struct Peer {
  std::string id;
  int port;
  size_t host;
};

/// Immutable after startup. All readers may use the same instance.
struct Profile {
  int metadataPort = 0;
  std::vector<Peer> peers;

  static int port(std::string_view text) {
    if (text.empty())
      throw std::invalid_argument("empty private pilot port");
    int value = 0;
    const auto *end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value < 1024 ||
        value > 65535 || std::to_string(value) != text)
      throw std::invalid_argument("invalid private pilot port");
    return value;
  }

  const Peer *find(std::string_view id) const {
    for (const auto &peer : peers)
      if (peer.id == id)
        return &peer;
    return nullptr;
  }

  bool permits(std::string_view host, int number) const {
    return host == Loopback &&
           (number == metadataPort ||
            std::any_of(peers.begin(), peers.end(),
                        [number](const Peer &p) { return p.port == number; }));
  }

  bool matches(std::string_view id, std::string_view host, int number) const {
    const auto peer = find(id);
    return peer && host == Loopback && number == peer->port;
  }

  // Slots alternate between the two physical hosts. A spare may only
  // replace its own host's slot, even if both spare and primary are live.
  bool sameHost(std::string_view a, std::string_view b) const {
    const auto first = find(a);
    const auto second = find(b);
    return first && second && first->host == second->host;
  }

  explicit Profile(std::string_view spec) {
    auto comma = spec.find(',');
    metadataPort = port(spec.substr(0, comma));
    while (comma != spec.npos) {
      spec.remove_prefix(comma + 1);
      comma = spec.find(',');
      const auto entry = spec.substr(0, comma);
      auto colon = entry.find(':');
      const auto id = entry.substr(0, colon);
      if (peers.size() == 4 || colon == entry.npos || id.empty() ||
          id.size() > 32 || find(id) ||
          id.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                               "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
              id.npos)
        throw std::invalid_argument("invalid or duplicate private pilot node");
      const auto number = port(entry.substr(colon + 1));
      if (permits(Loopback, number))
        throw std::invalid_argument("duplicate private pilot port");
      peers.push_back({std::string(id), number, peers.size() % 2});
    }
    if (peers.size() < 2)
      throw std::invalid_argument("two private pilot nodes required");
  }
};

/// Configure once on the main thread, before any service starts.
/// A second writer must never share a pilot checkpoint directory.
class Runtime {
  std::optional<Profile> profile;
  int directory = -1;

  // Empty paths are reserved for a new pilot only. A restart must find the
  // original role, topology and checkpoints. Never silently adopt a legacy
  // volume or replace a missing checkpoint with an empty node.
  static void prepare(const std::filesystem::path &dir, Role role,
                      const std::string &id, const std::string &spec) {
    namespace fs = std::filesystem;
    const auto marker = dir / ".simplidfs-pilot";
    const bool meta = role == Role::Metadata;
    const std::string binding = "v1 " + spec + (meta ? " meta" : " node " + id);
    const auto names = meta ? std::vector<std::string>{"file_metadata.dat",
                                                       "node_registry.dat"}
                            : std::vector<std::string>{id + "_state.yaml"};
    if (fs::is_empty(dir)) {
      for (const auto &name : names)
        if (!detail::StagedCheckpoint((dir / name).string(), {}).publish())
          throw std::runtime_error("cannot initialize private checkpoint");
      if (!detail::StagedCheckpoint(marker.string(), binding).publish())
        throw std::runtime_error("cannot initialize private topology");
      return;
    }

    if (!fs::is_regular_file(fs::symlink_status(marker)) ||
        fs::file_size(marker) != binding.size())
      throw std::runtime_error("missing or incorrect private topology");
    std::string stored(binding.size(), '\0');
    if (!std::ifstream(marker).read(
            stored.data(), static_cast<std::streamsize>(stored.size())) ||
        stored != binding)
      throw std::runtime_error("private topology mismatch");
    for (const auto &name : names) {
      const auto path = dir / name;
      if (!fs::is_regular_file(fs::symlink_status(path)) ||
          fs::file_size(path) > CheckpointLimit)
        throw std::runtime_error("missing or invalid private checkpoint");
    }
  }

public:
  Runtime() = default;
  Runtime(const Runtime &) = delete;
  Runtime &operator=(const Runtime &) = delete;
  ~Runtime() {
    if (directory >= 0)
      ::close(directory);
  }

  const Profile *get() const { return profile ? &*profile : nullptr; }

  void configure(int &argc, char **argv, Role role) {
    int index = 1;
    while (index < argc &&
           std::string_view(argv[index]).find("--private-pilot") != 0)
      ++index;
    if (index == argc)
      return;
    if (index + 2 != argc || std::string_view(argv[index]) != "--private-pilot")
      throw std::invalid_argument("expected final --private-pilot PEERS");
    if (profile || directory >= 0)
      throw std::logic_error("private pilot already configured");
    const std::string spec(argv[index + 1]);
    Profile p(spec);
    argc = index;
    argv[index] = nullptr;
    if (role == Role::Metadata) {
      if (argc != 2 || Profile::port(argv[1]) != p.metadataPort ||
          std::getenv("RAFT_PEERS"))
        throw std::invalid_argument("expected one private metaserver");
    } else if (role == Role::Node) {
      if (argc != 5 || !p.matches(argv[1], Loopback, Profile::port(argv[2])) ||
          argv[3] != Loopback || Profile::port(argv[4]) != p.metadataPort)
        throw std::invalid_argument("unexpected private node endpoint");
    } else if (argc != 5 || argv[1] != Loopback ||
               Profile::port(argv[2]) != p.metadataPort ||
               std::string_view(argv[4]) != "-f") {
      throw std::invalid_argument("expected private foreground mount");
    }
    ::umask(0077);
    if (role != Role::Mount) {
      const auto key = std::getenv("SIMPLIDFS_CLUSTER_KEY");
      if (!key || std::strlen(key) != 64 ||
          std::strspn(key, "0123456789abcdefABCDEF") != 64)
        throw std::invalid_argument(
            "private pilot requires a stable cluster key");
      const auto path = std::getenv("SIMPLIDFS_VAR_DIR");
      if (!path || path[0] != '/')
        throw std::invalid_argument("expected an absolute private state path");
      directory = ::open(path, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      struct stat info{};
      if (directory < 0 || ::fstat(directory, &info) != 0 ||
          info.st_uid != ::geteuid() || (info.st_mode & 0777) != 0700 ||
          ::flock(directory, LOCK_EX | LOCK_NB) != 0)
        throw std::invalid_argument(
            "expected an exclusive private state directory");
      prepare(path, role, argv[1], spec);
    }
    profile.emplace(std::move(p));
  }
};

inline Runtime runtime;
/// Thread-safe after main-thread configuration and before shutdown.
[[nodiscard]] inline const Profile *active() { return runtime.get(); }

} // namespace simplidfs::pilot
