// Metadata Management for SimpliDFS
// Let's create a metadata service that will act as the core to track file
// blocks, replication, and file locations.

#include "metaserver/metaserver.h"
#include "blake3.h"
#include "utilities/blockio.hpp"
#include "utilities/checkpoint.hpp"
#include "utilities/chunk_store.hpp"
#include "utilities/cid_utils.hpp"
#include "utilities/client.h"
#include "utilities/filesystem.h" // For FileSystem, though not directly used by MM itself for FUSE ops
#include "utilities/logger.h" // Include the Logger header
#include "utilities/merkle_tree.hpp"
#include "utilities/message.h" // Including message for node communication
#include "utilities/metrics.h"
#include "utilities/networkexception.h"
#include "utilities/private_pilot.hpp"
#include "utilities/raft.h"
#include "utilities/replica_read.h"
#include "utilities/server.h"
#include "utilities/var_dir.hpp"
#include <algorithm> // For std::min, std::remove
#include <cerrno>    // For ENOENT, EACCES etc.
#include <charconv>
#include <chrono>
#include <fcntl.h> // For open flags like O_RDONLY, O_WRONLY
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <sodium.h>
#include <sstream>
#include <stdexcept>
#include <string> // Required for std::string, std::to_string
#include <string_view>
#include <sys/stat.h> // For S_IFDIR, S_IFREG modes
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Define persistence file paths and separators (already in metaserver.h)

// Networking::Server server(50505); // Global server instance REMOVED
MetadataManager metadataManager;     // Global metadata manager instance
std::unique_ptr<RaftNode> gRaftNode; // Raft instance for leader election

static bool verify_quote(const std::string &quote) {
  const char *expected = std::getenv("SIMPLIDFS_EXPECTED_PCR7");
  if (!expected || !*expected)
    return true; // no policy
  unsigned char digest[BLAKE3_OUT_LEN];
  blake3_hasher hasher;
  blake3_hasher_init(&hasher);
  blake3_hasher_update(&hasher, reinterpret_cast<const uint8_t *>(quote.data()),
                       quote.size());
  blake3_hasher_finalize(&hasher, digest, BLAKE3_OUT_LEN);
  std::ostringstream hex;
  for (size_t i = 0; i < sizeof(digest); ++i) {
    hex << std::hex << std::setw(2) << std::setfill('0')
        << static_cast<int>(digest[i]);
  }
  return hex.str() == expected;
}

// --- MetadataManager Method Implementations ---

bool MetadataManager::waitForFileMetadata(const std::string &filename,
                                          int retries, int delay_ms) {
  for (int i = 0; i <= retries; ++i) {
    {
      std::lock_guard<std::mutex> lock(metadataMutex);
      if (fileMetadata.count(filename))
        return true;
    }
    if (i < retries) {
      Logger::getInstance().log(LogLevel::DEBUG,
                                "[MetadataManager] waitForFileMetadata retry " +
                                    std::to_string(i + 1) + " for " + filename);
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
  }
  return false;
}

namespace {
// Check the unquoted checkpoint format before creating replicas or moving
// metadata. One invalid name would block every subsequent periodic save.
bool fitsCheckpointField(std::string_view value) {
  return !value.empty() &&
         value.find(METADATA_SEPARATOR) == std::string_view::npos &&
         value.find_first_of("\r\n\0", 0, 3) == std::string_view::npos;
}
} // namespace

int MetadataManager::addFile(const std::string &filename,
                             const std::vector<std::string> &preferredNodes,
                             unsigned int mode) {
  if (!fitsCheckpointField(filename))
    return EINVAL;

  // Keep another create or unlink from racing this attempt's rollback.
  const auto fileLock = getFileWriteLock(filename);
  std::lock_guard<std::mutex> fileGuard(*fileLock);
  std::unique_lock<std::mutex> lock(metadataMutex);
  if (fileMetadata.count(filename))
    return EEXIST;

  struct Target {
    std::string id;
    std::string address;
    bool created = false;
  };
  const auto pilot = simplidfs::pilot::active();
  if (pilot && (fileMetadata.size() >= simplidfs::pilot::FileCount ||
                filename.size() > 255))
    return ENOSPC;
  const size_t required = pilot ? 2 : DEFAULT_REPLICATION_FACTOR;
  std::vector<Target> targets;
  const auto select = [&](const std::string &id, const NodeInfo &node) {
    if (node.isAlive && !healthTracker_.isNodeDead(id) &&
        healthCache_.state(id) == NodeState::ALIVE &&
        std::none_of(targets.begin(), targets.end(), [&](const Target &t) {
          return t.address == node.nodeAddress ||
                 (pilot && pilot->sameHost(id, t.id));
        }))
      targets.push_back({id, node.nodeAddress});
  };
  for (const auto &id : preferredNodes) {
    if (targets.size() == required)
      break;
    const auto it = registeredNodes.find(id);
    if (it != registeredNodes.end())
      select(id, it->second);
  }
  for (const auto &[id, node] : registeredNodes) {
    if (targets.size() == required)
      break;
    select(id, node);
  }
  lock.unlock();

  const auto confirmed = [&](const Target &target, MessageType type,
                             const std::string &expected) {
    try {
      const auto endpoint = simplidfs::parseReplicaEndpoint(target.address);
      if (!endpoint)
        throw std::invalid_argument("invalid replica endpoint");
      Message message{};
      message._Type = type;
      message._Filename = filename;
      Networking::Client client(endpoint->first.c_str(), endpoint->second);
      if (client.Send(Message::Serialize(message).c_str()) <= 0 ||
          simplidfs::receiveReadFrame(client) != expected)
        throw std::runtime_error("missing or invalid acknowledgement");
      healthTracker_.recordSuccess(target.id);
      healthCache_.recordSuccess(target.id);
      return true;
    } catch (const std::exception &e) {
      healthCache_.recordFailure(target.id);
      const std::string operation =
          type == MessageType::WriteFile ? "create" : "rollback delete";
      Logger::getInstance().log(
          LogLevel::ERROR, "Unconfirmed " + operation + " on " + target.id +
                               " for " + filename + ": " + e.what());
      return false;
    }
  };

  std::vector<std::string> successes;
  const auto created = "File " + filename + " created successfully.";
  for (auto &target : targets) {
    target.created = confirmed(target, MessageType::WriteFile, created);
    if (target.created)
      successes.push_back(target.id);
  }
  if (successes.empty())
    return ERR_NO_REPLICA;

  lock.lock();
  const auto stillRegistered = [&](const Target &target) {
    const auto it = registeredNodes.find(target.id);
    return it != registeredNodes.end() && it->second.isAlive &&
           it->second.nodeAddress == target.address;
  };
  if ((pilot && fileMetadata.size() >= simplidfs::pilot::FileCount) ||
      successes.size() != required ||
      !std::all_of(targets.begin(), targets.end(), stillRegistered)) {
    lock.unlock();
    // A lost reply can leave an orphan. Never delete a pre-existing or
    // ambiguous replica, or redirect cleanup to a newly registered address.
    const auto deleted = "File " + filename + " deleted.";
    for (const auto &target : targets) {
      if (target.created)
        confirmed(target, MessageType::DeleteFile, deleted);
    }
    return ERR_INSUFFICIENT_REPLICA;
  }

  fileMetadata[filename] = successes;
  fileModes[filename] = mode;
  fileSizes[filename] = 0;
  {
    BlockIO bio;
    DigestResult dr = bio.finalize_hashed();
    fileHashes[filename] = dr.cid;
  }
  markDirty();
  lock.unlock();

  std::ostringstream oss_add;
  oss_add << "[MetadataManager] File " << filename << " added with mode "
          << std::oct << mode << std::dec << ". Assigned to nodes: ";
  for (const auto &n : successes)
    oss_add << n << ' ';
  Logger::getInstance().log(LogLevel::INFO, oss_add.str());

  if (raftNode_) {
    std::ostringstream cmd;
    cmd << "ADD|" << filename << "|" << mode;
    raftNode_->appendCommand(cmd.str());
    std::string rootCid = computeMerkleRoot();
    raftNode_->appendCommand("ROOT|" + rootCid);
  }

  return 0;
}

// Modified removeFile to update new maps and return bool
bool MetadataManager::removeFile(const std::string &filename) {
  const auto fileLock = getFileWriteLock(filename);
  std::lock_guard<std::mutex> fileGuard(*fileLock);
  std::vector<std::string> nodesToNotify;
  std::vector<std::string> nodeAddrs;
  std::unique_lock<std::mutex> lock(metadataMutex);
  if (!fileMetadata.count(filename)) {
    Logger::getInstance().log(LogLevel::WARN,
                              "[MetadataManager] removeFile: File not found: " +
                                  filename);
    return false; // Indicate file not found or already removed
  }

  nodesToNotify = fileMetadata[filename];
  for (const auto &nodeID : nodesToNotify) {
    auto it = registeredNodes.find(nodeID);
    if (it != registeredNodes.end()) {
      nodeAddrs.push_back(it->second.nodeAddress);
    } else {
      nodeAddrs.push_back("");
    }
  }

  fileMetadata.erase(filename);
  fileModes.erase(filename);
  fileSizes.erase(filename);
  fileHashes.erase(filename);

  Logger::getInstance().log(LogLevel::INFO, "[MetadataManager] File " +
                                                filename +
                                                " removed from metadata.");
  lock.unlock();

  // Notify each node to remove its replica of the file
  Message delMsg;
  delMsg._Type = MessageType::DeleteFile;
  delMsg._Filename = filename;

  for (size_t i = 0; i < nodesToNotify.size(); ++i) {
    const std::string &nodeID = nodesToNotify[i];
    const std::string &addr = nodeAddrs[i];
    if (addr.empty())
      continue;
    std::string ip = addr.substr(0, addr.find(':'));
    int port = std::stoi(addr.substr(addr.find(':') + 1));

    try {
      Networking::Client client(ip.c_str(), port);
      client.Send(Message::Serialize(delMsg).c_str());
      (void)client.Receive();
      client.Disconnect();
      healthTracker_.recordSuccess(nodeID);
      healthCache_.recordSuccess(nodeID);
    } catch (const std::exception &e) {
      Logger::getInstance().log(
          LogLevel::ERROR,
          "[MetadataManager] Failed to send delete command to node " + nodeID +
              ": " + e.what());
      healthCache_.recordFailure(nodeID);
    }
  }
  if (raftNode_) {
    raftNode_->appendCommand("DEL|" + filename);
    std::string rootCid = computeMerkleRoot();
    raftNode_->appendCommand("ROOT|" + rootCid);
  }
  return true; // Success
}

int MetadataManager::getFileAttributes(const std::string &filename,
                                       uint32_t &mode, uint32_t &uid,
                                       uint32_t &gid, uint64_t &size) {
  if (!waitForFileMetadata(filename)) {
    return ENOENT;
  }
  std::lock_guard<std::mutex> lock(metadataMutex);
  mode = fileModes.count(filename) ? fileModes.at(filename)
                                   : (S_IFREG | 0644); // Default if not in map
  size = fileSizes.count(filename) ? fileSizes.at(filename)
                                   : 0; // Default if not in map
  uid = 0; // Placeholder UID, SimpliDFS doesn't manage users yet
  gid = 0; // Placeholder GID, SimpliDFS doesn't manage groups yet
  std::ostringstream oss_attr;
  oss_attr << "[MetadataManager] getFileAttributes for " << filename
           << ": mode=" << std::oct << mode << std::dec << ", size=" << size;
  Logger::getInstance().log(LogLevel::DEBUG, oss_attr.str());
  return 0; // Success
}

std::vector<std::string> MetadataManager::getAllFileNames() {
  std::lock_guard<std::mutex> lock(metadataMutex);
  std::vector<std::string> names;
  names.reserve(fileMetadata.size());
  for (const auto &pair : fileMetadata) {
    names.push_back(pair.first);
  }
  return names;
}

int MetadataManager::checkAccess(const std::string &filename,
                                 uint32_t access_mask) {
  if (!waitForFileMetadata(filename)) {
    return ENOENT;
  }
  std::lock_guard<std::mutex> lock(metadataMutex);

  uint32_t mode =
      fileModes.count(filename) ? fileModes.at(filename) : (S_IFREG | 0644);
  uint32_t perms = mode & 0777; // only permission bits

  if ((access_mask & R_OK) && !(perms & (S_IRUSR | S_IRGRP | S_IROTH))) {
    return EACCES;
  }
  if ((access_mask & W_OK) && !(perms & (S_IWUSR | S_IWGRP | S_IWOTH))) {
    return EACCES;
  }
  if ((access_mask & X_OK) && !(perms & (S_IXUSR | S_IXGRP | S_IXOTH))) {
    return EACCES;
  }

  Logger::getInstance().log(LogLevel::DEBUG,
                            "[MetadataManager] checkAccess for " + filename +
                                " (mask: " + std::to_string(access_mask) +
                                ") passed.");
  return 0;
}

int MetadataManager::openFile(const std::string &filename, uint32_t flags) {
  return openFile(filename, flags, 0);
}

int MetadataManager::openFile(const std::string &filename, uint32_t flags,
                              uint32_t uid) {
  if (!waitForFileMetadata(filename)) {
    return ENOENT;
  }
  std::unique_lock<std::mutex> lock(metadataMutex);

  // O_EXCL without O_CREAT is invalid per POSIX
  if ((flags & O_EXCL) && !(flags & O_CREAT)) {
    return EINVAL;
  }

  uint32_t mode =
      fileModes.count(filename) ? fileModes.at(filename) : (S_IFREG | 0644);
  uint32_t perms = mode & 0777;

  bool writeRequested =
      (flags & O_WRONLY) || (flags & O_RDWR) || (flags & O_TRUNC);
  bool readRequested = !(flags & O_WRONLY); // read for RDONLY or RDWR

  if (writeRequested && !(perms & (S_IWUSR | S_IWGRP | S_IWOTH))) {
    return EACCES;
  }
  if (readRequested && !(perms & (S_IRUSR | S_IRGRP | S_IROTH))) {
    return EACCES;
  }

  if (flags & O_TRUNC) {
    lock.unlock();
    return truncateFile(filename, 0, uid);
  }

  Logger::getInstance().log(LogLevel::DEBUG,
                            "[MetadataManager] openFile for " + filename +
                                " (flags: " + std::to_string(flags) +
                                ") succeeded.");
  return 0;
}

// Match BlockIO's BLAKE3 CID without buffering a second copy of the file.
// Offset writes retain the untouched prefix and suffix and zero-fill holes.
static std::string fileCid(std::string_view original, size_t logicalSize,
                           size_t offset = 0, std::string_view patch = {}) {
  blake3_hasher hasher;
  blake3_hasher_init(&hasher);
  const auto ingest = [&](std::string_view part) {
    if (!part.empty())
      blake3_hasher_update(&hasher, part.data(), part.size());
  };
  const auto pad = [&](size_t count) {
    static constexpr char zeros[4096] = {};
    while (count > 0) {
      const auto length = std::min(count, sizeof(zeros));
      ingest({zeros, length});
      count -= length;
    }
  };
  ingest(original.substr(0, offset));
  if (offset > original.size())
    pad(offset - original.size());
  ingest(patch);
  const size_t end = offset + patch.size();
  if (end < original.size())
    ingest(original.substr(end));
  // FUSE preallocation can extend the logical size before the last block
  // reaches storage. Include those trailing zeros in the acknowledged CID.
  const size_t stored = std::max(end, original.size());
  if (logicalSize > stored)
    pad(logicalSize - stored);
  sgns::utils::DigestArray digest{};
  blake3_hasher_finalize(&hasher, digest.data(), digest.size());
  return sgns::utils::digest_to_cid(digest);
}

static bool matchesFile(std::string_view bytes, uint64_t size,
                        const std::string &cid) {
  if (cid.empty())
    return bytes.size() == size;
  return bytes.size() <= size && size <= std::numeric_limits<uint32_t>::max() &&
         fileCid(bytes, size) == cid;
}

void MetadataManager::checkForDeadNodes() {
  std::vector<std::pair<std::string, std::string>> repairs;
  {
    std::lock_guard<std::mutex> lock(metadataMutex);
    const auto now = std::time(nullptr);
    for (auto &[id, node] : registeredNodes) {
      if (node.isAlive &&
          (std::difftime(now, node.lastHeartbeat) > NODE_TIMEOUT_SECONDS ||
           healthCache_.state(id) == NodeState::DEAD)) {
        node.isAlive = false;
        markDirty();
      }
    }
    // An offline slot is the retry record, including after a checkpoint reload.
    for (const auto &[filename, nodes] : fileMetadata) {
      for (const auto &id : nodes) {
        const auto node = registeredNodes.find(id);
        if (node != registeredNodes.end() && !node->second.isAlive &&
            (!simplidfs::pilot::active() ||
             std::difftime(now, node->second.lastHeartbeat) >
                 NODE_TIMEOUT_SECONDS))
          repairs.emplace_back(filename, id);
      }
    }
  }
  for (const auto &[filename, id] : repairs)
    repairReplica(filename, id);
}

namespace {
// Only the node can match the decrypted bytes and save its whole state
// under one filesystem lock. A socket write is never an acknowledgement.
bool checkpointReplica(const std::string &address, const std::string &name,
                       uint64_t size, const std::string &cid, uint32_t uid) {
  const auto peer = simplidfs::parseReplicaEndpoint(address);
  if (!peer)
    return false;
  Message request{};
  request._Type = MessageType::CheckpointReplica;
  request._Filename = name;
  request._Size = size;
  request._Content = cid;
  request._Uid = uid;
  Networking::Client client(peer->first.c_str(), peer->second);
  return client.Send(Message::Serialize(request).c_str()) > 0 &&
         simplidfs::receiveReadFrame(client) == "Checkpointed.";
}
} // namespace

int MetadataManager::checkpointFile(const std::string &filename, uint32_t uid) {
  const auto pilot = simplidfs::pilot::active();
  if (!pilot)
    return EOPNOTSUPP;

  const auto fileLock = getFileWriteLock(filename);
  std::lock_guard<std::mutex> fileGuard(*fileLock);
  std::unique_lock<std::mutex> lock(metadataMutex);
  if (!fileMetadata.count(filename))
    return ENOENT;
  const auto nodes = fileMetadata.at(filename);
  const auto size = fileSizes.at(filename);
  const auto cid = fileHashes.at(filename);
  if (nodes.size() != 2 || pilot->sameHost(nodes[0], nodes[1]) || cid.empty())
    return EIO;
  std::vector<NodeInfo> peers;
  for (const auto &id : nodes) {
    const auto peer = registeredNodes.find(id);
    if (peer == registeredNodes.end() || !peer->second.isAlive)
      return EIO;
    peers.push_back(peer->second);
  }
  lock.unlock();
  try {
    for (const auto &peer : peers)
      if (!checkpointReplica(peer.nodeAddress, filename, size, cid, uid))
        return EIO;

    lock.lock();
    if (!fileMetadata.count(filename) || fileMetadata.at(filename) != nodes ||
        fileSizes.at(filename) != size || fileHashes.at(filename) != cid)
      return EIO;
    for (size_t i = 0; i < nodes.size(); ++i) {
      const auto &peer = registeredNodes.at(nodes[i]);
      if (!peer.isAlive || peer.nodeAddress != peers[i].nodeAddress ||
          peer.registrationEpoch != peers[i].registrationEpoch)
        return EIO;
    }
    saveMetadataLocked(simplidfs::fileMetadataPath(),
                       simplidfs::nodeRegistryPath());
    return 0;
  } catch (const std::exception &) {
    return EIO;
  }
}

// A readable but divergent pilot spare requires a new registration before
// another attempt. Keep transport failures retryable and separate from this.
enum class CopyResult { Verified, Conflict };
static CopyResult copyReplica(const std::string &filename,
                              const std::string &sourceAddress,
                              const std::string &targetAddress, uint64_t size,
                              const std::string &cid) {
  const auto endpoint = simplidfs::parseReplicaEndpoint(targetAddress);
  if (!endpoint)
    throw std::invalid_argument("invalid replacement endpoint");
  const auto &ip = endpoint->first;
  const int port = endpoint->second;
  const auto request = [&](MessageType type, const std::string &expected) {
    Message message;
    message._Type = type;
    message._Filename = filename;
    message._NodeAddress = sourceAddress;
    Networking::Client client(ip.c_str(), port);
    if (client.Send(Message::Serialize(message).c_str()) < 0 ||
        simplidfs::receiveReadFrame(client) != expected)
      throw std::runtime_error("unconfirmed replica repair");
  };

  // ReceiveFileCommand replaces an existing file. Only explicit ENOENT
  // permits creation. Never turn a failed read into an empty file.
  constexpr auto strict = simplidfs::ReadPolicy::RequireStatus;
  try {
    const auto prior = simplidfs::readReplica(ip, port, filename, strict);
    if (simplidfs::pilot::active())
      return matchesFile(prior, size, cid) ? CopyResult::Verified
                                           : CopyResult::Conflict;
  } catch (const simplidfs::ReplicaNotFound &) {
    request(MessageType::WriteFile,
            "File " + filename + " created successfully.");
  }
  request(MessageType::ReceiveFileCommand, "Receive command processed.");
  if (!matchesFile(simplidfs::readReplica(ip, port, filename, strict), size,
                   cid))
    throw std::runtime_error("replacement differs from acknowledged file");
  return CopyResult::Verified;
}

void MetadataManager::repairReplica(const std::string &filename,
                                    const std::string &failed) {
  const auto fileLock = getFileWriteLock(filename);
  std::lock_guard<std::mutex> fileGuard(*fileLock);
  std::unique_lock<std::mutex> lock(metadataMutex);
  const auto offline = [&] {
    const auto it = registeredNodes.find(failed);
    return it != registeredNodes.end() && !it->second.isAlive;
  };
  if (!offline() || !fileMetadata.count(filename))
    return;
  const auto nodes = fileMetadata.at(filename);
  const auto slot = std::find(nodes.begin(), nodes.end(), failed);
  if (slot == nodes.end())
    return;
  const auto cid = fileHashes.at(filename);
  if (cid.empty())
    return; // Legacy size alone cannot qualify a new replica.
  const auto size = fileSizes.at(filename);
  using Peer = std::pair<std::string, std::string>;
  std::vector<Peer> sources;
  struct RepairTarget {
    std::string id;
    std::string address;
    std::uint64_t epoch;
  };
  std::vector<RepairTarget> targets;
  std::unordered_set<std::string> addresses;
  for (const auto &id : nodes) {
    const auto it = registeredNodes.find(id);
    if (it == registeredNodes.end())
      continue;
    addresses.insert(it->second.nodeAddress);
    if (it->second.isAlive)
      sources.emplace_back(id, it->second.nodeAddress);
  }
  const auto pilot = simplidfs::pilot::active();
  for (const auto &[id, node] : registeredNodes) {
    if (node.isAlive && !addresses.count(node.nodeAddress) &&
        (!pilot || (!node.repairConflict && pilot->sameHost(id, failed))))
      targets.push_back({id, node.nodeAddress, node.registrationEpoch});
  }
  if (targets.empty())
    return;
  lock.unlock();

  const auto current =
      std::find_if(sources.begin(), sources.end(), [&](const Peer &peer) {
        const auto &[source, address] = peer;
        try {
          const auto endpoint = simplidfs::parseReplicaEndpoint(address);
          if (!endpoint ||
              !matchesFile(simplidfs::readReplica(
                               endpoint->first, endpoint->second, filename,
                               simplidfs::ReadPolicy::RequireStatus),
                           size, cid))
            throw std::runtime_error("unverified repair source");
          healthCache_.recordSuccess(source);
          return true;
        } catch (const std::exception &e) {
          healthCache_.recordFailure(source);
          Logger::getInstance().log(LogLevel::WARN, "Repair source " + source +
                                                        ": " + e.what());
          return false;
        }
      });
  if (current == sources.end())
    return;

  for (const auto &[target, destination, epoch] : targets) {
    try {
      if (copyReplica(filename, current->second, destination, size, cid) ==
          CopyResult::Conflict) {
        // A mismatch is a data conflict, not a liveness failure. Avoid
        // downloading the same bytes across the private link every sweep.
        {
          std::lock_guard<std::mutex> guard(metadataMutex);
          const auto peer = registeredNodes.find(target);
          if (peer != registeredNodes.end() &&
              peer->second.registrationEpoch == epoch &&
              peer->second.nodeAddress == destination)
            peer->second.repairConflict = true;
        }
        Logger::getInstance().log(
            LogLevel::WARN,
            "Repair target " + target +
                " holds different data. Inspect before re-registering.");
        continue;
      }
      if (pilot && !checkpointReplica(destination, filename, size, cid, 0))
        throw std::runtime_error("replacement checkpoint not confirmed");
    } catch (const std::exception &e) {
      healthCache_.recordFailure(target);
      Logger::getInstance().log(LogLevel::WARN,
                                "Repair target " + target + ": " + e.what());
      continue;
    }
    lock.lock();
    const auto peer = registeredNodes.find(target);
    if (!offline() || peer == registeredNodes.end() || !peer->second.isAlive ||
        peer->second.nodeAddress != destination ||
        (pilot && (peer->second.registrationEpoch != epoch ||
                   peer->second.repairConflict)) ||
        healthCache_.state(target) == NodeState::DEAD ||
        !fileMetadata.count(filename) || fileMetadata.at(filename) != nodes ||
        fileSizes.at(filename) != size || fileHashes.at(filename) != cid)
      return;
    // Registration can change during I/O. Never count one address twice.
    for (const auto &id : nodes) {
      const auto it = registeredNodes.find(id);
      if (it != registeredNodes.end() && it->second.nodeAddress == destination)
        return;
    }
    fileMetadata.at(filename)[static_cast<size_t>(slot - nodes.begin())] =
        target;
    markDirty();
    healthCache_.recordSuccess(target);
    return;
  }
}

int MetadataManager::readFileData(const std::string &filename, int64_t offset,
                                  uint64_t size_to_read, std::string &out_data,
                                  uint64_t &out_size_read) {
  out_data.clear();
  out_size_read = 0;
  if (!waitForFileMetadata(filename)) {
    return ENOENT;
  }

  const auto fileLock = getFileWriteLock(filename);
  std::lock_guard<std::mutex> fileGuard(*fileLock);
  std::string full_data;
  uint64_t current_file_size = 0;
  if (const int error =
          readVerifiedFile(filename, full_data, current_file_size))
    return error;

  if (offset < 0)
    offset = 0;
  uint64_t u_offset = static_cast<uint64_t>(offset);

  if (u_offset >= current_file_size) {
    out_data.clear();
    out_size_read = 0;
    Logger::getInstance().log(LogLevel::DEBUG,
                              "[MetadataManager] readFileData for " + filename +
                                  ": offset past EOF");
    return 0;
  }

  uint64_t available_len = current_file_size - u_offset;
  out_size_read = std::min(size_to_read, available_len);
  // A missing zero tail is usable only after verification of the entire CID.
  if (u_offset < full_data.size())
    out_data.assign(full_data, u_offset, out_size_read);
  out_data.resize(out_size_read, '\0');

  Logger::getInstance().log(LogLevel::DEBUG,
                            "[MetadataManager] readFileData for " + filename +
                                ": returned " + std::to_string(out_size_read) +
                                " bytes.");
  return 0;
}

int MetadataManager::readVerifiedFile(const std::string &filename,
                                      std::string &full_data,
                                      uint64_t &current_file_size) {
  std::vector<std::pair<std::string, std::string>> nodeAddrs;
  std::string expectedCid;
  {
    std::lock_guard<std::mutex> lock(metadataMutex);
    const auto file = fileMetadata.find(filename);
    if (file == fileMetadata.end())
      return ENOENT;
    const auto &nodes = file->second;
    expectedCid = fileHashes.at(filename);
    for (const auto &n : nodes) {
      // Hashless legacy metadata cannot establish a secondary's freshness.
      if (expectedCid.empty() && n != nodes.front())
        break;
      auto it = registeredNodes.find(n);
      if (it != registeredNodes.end()) {
        nodeAddrs.emplace_back(n, it->second.nodeAddress);
      }
    }
    current_file_size = fileSizes.count(filename) ? fileSizes.at(filename) : 0;
  }

  if (nodeAddrs.empty()) {
    Logger::getInstance().log(
        LogLevel::ERROR,
        "[MetadataManager] readFileData: no available replicas for " +
            filename);
    return ERR_NO_REPLICA;
  }


  for (const auto &entry : nodeAddrs) {
    const std::string &nodeID = entry.first;
    const std::string &addr = entry.second;
    try {
      const auto endpoint = simplidfs::parseReplicaEndpoint(addr);
      if (!endpoint)
        throw std::invalid_argument("invalid replica endpoint");
      const auto &[ip, port] = *endpoint;

      full_data = simplidfs::readReplica(ip, port, filename,
                                         simplidfs::ReadPolicy::AllowLegacy);
      if (!matchesFile(full_data, current_file_size, expectedCid))
        throw std::runtime_error("replica differs from acknowledged file");
      healthTracker_.recordSuccess(nodeID);
      healthCache_.recordSuccess(nodeID);
      return 0;
    } catch (const std::exception &e) {
      Logger::getInstance().log(LogLevel::ERROR,
                                "[MetadataManager] Failed to read from node " +
                                    nodeID + ": " + e.what());
      healthCache_.recordFailure(nodeID);
    }
  }

  return EIO;
}

int MetadataManager::writeFileData(const std::string &filename, int64_t offset,
                                   const std::string &data_to_write,
                                   uint64_t &out_size_written) {
  out_size_written = 0;
  if (!waitForFileMetadata(filename)) {
    return ENOENT;
  }

  auto file_lock = getFileWriteLock(filename);
  std::lock_guard<std::mutex> file_guard(*file_lock);

  uint64_t previousSize = 0;
  std::string previousCid;
  std::vector<std::string> nodes;
  std::vector<std::pair<std::string, std::string>> nodeAddrs;
  {
    std::lock_guard<std::mutex> lock(metadataMutex);
    const auto file = fileMetadata.find(filename);
    if (file == fileMetadata.end())
      return ENOENT;
    if (data_to_write.empty())
      return 0;
    previousSize = fileSizes.at(filename);
    previousCid = fileHashes.at(filename);
    nodes = file->second;
    if (nodes.empty() || !registeredNodes.count(nodes.front()))
      return EIO;
    for (const auto &node : nodes) {
      const auto it = registeredNodes.find(node);
      if (it != registeredNodes.end())
        nodeAddrs.emplace_back(node, it->second.nodeAddress);
    }
  }

  offset = std::max<int64_t>(offset, 0);
  // Reads carry the entire file in a single uint32_t-length frame.
  constexpr auto maxSize = std::numeric_limits<uint32_t>::max();
  const auto position = static_cast<uint64_t>(offset);
  if (simplidfs::pilot::active() &&
      (position > simplidfs::pilot::FileLimit ||
       data_to_write.size() > simplidfs::pilot::FileLimit - position))
    return EFBIG;
  if (previousSize > maxSize || position > maxSize ||
      data_to_write.size() > maxSize - position)
    return EFBIG;
  const uint64_t end = position + data_to_write.size();
  const auto newSize = std::max(previousSize, end);
  std::string newCid;
  const auto &[primaryID, addr] = nodeAddrs.front();
  const auto separator = addr.find(':');
  const auto ip = addr.substr(0, separator);
  int port;
  try {
    if (separator == std::string::npos)
      throw std::invalid_argument("missing port");
    port = std::stoi(addr.substr(separator + 1));

    // Do not bless stale untouched bytes by hashing an unverified readback.
    std::string original;
    if (previousSize && (position != 0 || end < previousSize)) {
      original = simplidfs::readReplica(ip, port, filename,
                                        simplidfs::ReadPolicy::AllowLegacy);
      if (!matchesFile(original, previousSize, previousCid))
        throw std::runtime_error("primary differs from previous file");
    }
    newCid = fileCid(original, newSize, position, data_to_write);

    Message writeMsg;
    writeMsg._Type = MessageType::WriteFile;
    writeMsg._Filename = filename;
    writeMsg._Content = data_to_write;
    writeMsg._Offset = offset;

    const std::string request = Message::Serialize(writeMsg);
    if (request.size() > maxSize)
      return EFBIG;
    Networking::Client client(ip.c_str(), port);
    if (client.Send(request.c_str()) < 0)
      throw std::runtime_error("could not send request");
    const auto reply = client.Receive();
    const std::string response(reply.begin(), reply.end());
    if (response == "Access denied")
      return EACCES;
    if (response != "File " + filename + " written successfully.")
      throw std::runtime_error("write was not confirmed");
    healthTracker_.recordSuccess(primaryID);
    healthCache_.recordSuccess(primaryID);
  } catch (const std::exception &e) {
    Logger::getInstance().log(LogLevel::ERROR,
                              "[MetadataManager] Primary write failed on " +
                                  primaryID + ": " + e.what());
    healthCache_.recordFailure(primaryID);
    return EIO;
  }

  // The existing node reply confirms the write operation, without a
  // durability guarantee. Do not publish size or hash before that reply.
  {
    std::lock_guard<std::mutex> lock(metadataMutex);
    const auto file = fileMetadata.find(filename);
    if (file == fileMetadata.end() || file->second != nodes)
      return EIO;
    if (fileSizes.at(filename) != previousSize ||
        fileHashes.at(filename) != previousCid)
      return EIO;
    fileSizes[filename] = newSize;
    fileHashes[filename] = std::move(newCid);
    markDirty();
  }
  out_size_written = data_to_write.size();

  // Replicate to other nodes
  for (size_t i = 1; i < nodeAddrs.size(); ++i) {
    const std::string &replicaID = nodeAddrs[i].first;
    const std::string &replicaAddr = nodeAddrs[i].second;
    const auto endpoint = simplidfs::parseReplicaEndpoint(replicaAddr);
    if (!endpoint) {
      Logger::getInstance().log(
          LogLevel::ERROR,
          "[MetadataManager] Invalid address for replica " + replicaID);
      healthCache_.recordFailure(replicaID);
      continue;
    }
    const auto &[replicaIp, replicaPort] = *endpoint;

    Message replicateMsg;
    replicateMsg._Type = MessageType::ReplicateFileCommand;
    replicateMsg._Filename = filename;
    replicateMsg._NodeAddress = replicaAddr;
    replicateMsg._Content = primaryID;

    Message receiveMsg;
    receiveMsg._Type = MessageType::ReceiveFileCommand;
    receiveMsg._Filename = filename;
    receiveMsg._NodeAddress = addr;
    receiveMsg._Content = replicaID;

    // One exact pull replaces the full secondary in the private pilot.
    // Avoid sending the entire file twice across the link.
    if (!simplidfs::pilot::active()) {
      try {
        Networking::Client clientPrimary(ip.c_str(), port);
        if (clientPrimary.Send(Message::Serialize(replicateMsg).c_str()) < 0 ||
            simplidfs::receiveReadFrame(clientPrimary) !=
                "Replication command processed.")
          throw std::runtime_error("unconfirmed replication command");
        healthTracker_.recordSuccess(primaryID);
        healthCache_.recordSuccess(primaryID);
      } catch (const std::exception &e) {
        Logger::getInstance().log(
            LogLevel::ERROR,
            "[MetadataManager] Failed to send replicate command to " +
                primaryID + ": " + e.what());
        healthCache_.recordFailure(primaryID);
      }
    }

    try {
      Networking::Client clientReplica(replicaIp.c_str(), replicaPort);
      if (clientReplica.Send(Message::Serialize(receiveMsg).c_str()) < 0 ||
          simplidfs::receiveReadFrame(clientReplica) !=
              "Receive command processed.")
        throw std::runtime_error("unconfirmed receive command");
      healthTracker_.recordSuccess(replicaID);
      healthCache_.recordSuccess(replicaID);
    } catch (const std::exception &e) {
      Logger::getInstance().log(
          LogLevel::ERROR,
          "[MetadataManager] Failed to send receive command to " + replicaID +
              ": " + e.what());
      healthCache_.recordFailure(replicaID);
    }
  }

  if (raftNode_) {
    std::string rootCid = computeMerkleRoot();
    raftNode_->appendCommand("ROOT|" + rootCid);
  }

  Logger::getInstance().log(LogLevel::DEBUG,
                            "[MetadataManager] writeFileData for " + filename +
                                ": " + std::to_string(out_size_written) +
                                " bytes written at offset " +
                                std::to_string(offset) + ".");
  return 0; // Success
}

int MetadataManager::truncateFile(const std::string &filename, uint64_t size) {
  return truncateFile(filename, size, 0);
}

int MetadataManager::truncateFile(const std::string &filename, uint64_t size,
                                  uint32_t uid) {
  if (!waitForFileMetadata(filename))
    return ENOENT;
  const auto fileLock = getFileWriteLock(filename);
  std::lock_guard<std::mutex> fileGuard(*fileLock);
  std::unique_lock<std::mutex> lock(metadataMutex);
  if (!fileMetadata.count(filename))
    return ENOENT;
  const auto oldSize = fileSizes.at(filename);
  if (size == oldSize)
    return 0;
  if (size > std::numeric_limits<uint32_t>::max() ||
      (simplidfs::pilot::active() && size > simplidfs::pilot::FileLimit))
    return EFBIG;
  const auto oldCid = fileHashes.at(filename);
  const auto nodes = fileMetadata.at(filename);
  std::vector<std::string> addresses;
  if (size < oldSize) {
    if (nodes.empty())
      return ERR_NO_REPLICA;
    for (const auto &node : nodes) {
      auto it = registeredNodes.find(node);
      addresses.push_back(it == registeredNodes.end() ? ""
                                                      : it->second.nodeAddress);
    }
  }
  lock.unlock();

  // Never turn an unverified slice of a stale replica into authoritative data.
  std::string prefix;
  if (oldSize) {
    uint64_t verifiedSize = 0;
    if (const int error = readVerifiedFile(filename, prefix, verifiedSize))
      return error;
    if (verifiedSize != oldSize)
      return EIO;
    if (prefix.size() > size)
      prefix.resize(size);
  }
  auto newCid = fileCid(prefix, size);
  std::string request;
  const auto replace = [&](size_t index) -> int {
    const auto &id = nodes[index];
    try {
      const auto endpoint = simplidfs::parseReplicaEndpoint(addresses[index]);
      if (!endpoint)
        throw std::runtime_error("invalid replica endpoint");
      const auto &[ip, port] = *endpoint;
      Networking::Client client(ip.c_str(), port);
      if (client.Send(request.c_str()) < 0)
        throw std::runtime_error("could not send truncate request");
      const auto reply = simplidfs::receiveReadFrame(client);
      if (reply == "Access denied")
        return EACCES;
      if (reply != "Truncated.")
        throw std::runtime_error("unconfirmed truncate");
      healthTracker_.recordSuccess(id);
      healthCache_.recordSuccess(id);
      return 0;
    } catch (const std::exception &e) {
      Logger::getInstance().log(LogLevel::ERROR,
                                "[MetadataManager] Truncate failed on " + id +
                                    ": " + e.what());
      healthCache_.recordFailure(id);
      return EIO;
    }
  };
  if (size < oldSize) {
    // Send only stored bytes. The logical zero tail stays sparse. WriteFile
    // would preserve the suffix, or treat an empty prefix as a create.
    Message msg;
    msg._Type = MessageType::TruncateFile;
    msg._Filename = filename;
    msg._Uid = uid;
    msg._Size = prefix.size();
    msg._Content = std::move(prefix);
    request = Message::Serialize(msg);
    if (request.size() > std::numeric_limits<uint32_t>::max())
      return EFBIG;
    if (const int error = replace(0))
      return error;
  }

  lock.lock();
  if (!fileMetadata.count(filename))
    return ENOENT;
  if (fileMetadata.at(filename) != nodes || fileSizes.at(filename) != oldSize ||
      fileHashes.at(filename) != oldCid)
    return EIO;
  fileHashes.at(filename) = std::move(newCid);
  fileSizes.at(filename) = size;
  markDirty();
  lock.unlock();
  for (size_t i = 1; i < addresses.size(); ++i)
    replace(i);
  if (raftNode_)
    raftNode_->appendCommand("ROOT|" + computeMerkleRoot());
  return 0;
}

int MetadataManager::renameFileEntry(const std::string &old_filename,
                                     const std::string &new_filename) {
  if (!fitsCheckpointField(new_filename))
    return EINVAL;
  if (!waitForFileMetadata(old_filename)) {
    return ENOENT;
  }
  const auto destination = getFileWriteLock(new_filename);
  std::lock_guard<std::mutex> destinationGuard(*destination);
  std::lock_guard<std::mutex> lock(metadataMutex);
  if (fileMetadata.count(new_filename)) {
    return EEXIST;
  }

  // Rename in fileMetadata (node list)
  auto node_fh = fileMetadata.extract(old_filename);
  if (node_fh.empty())
    return ENOENT; // Should not happen if count check passed
  node_fh.key() = new_filename;
  fileMetadata.insert(std::move(node_fh));

  // Rename in fileModes
  if (fileModes.count(old_filename)) {
    auto mode_fh = fileModes.extract(old_filename);
    if (!mode_fh.empty()) {
      mode_fh.key() = new_filename;
      fileModes.insert(std::move(mode_fh));
    }
  }
  // Rename in fileSizes
  if (fileSizes.count(old_filename)) {
    auto size_fh = fileSizes.extract(old_filename);
    if (!size_fh.empty()) {
      size_fh.key() = new_filename;
      fileSizes.insert(std::move(size_fh));
    }
  }
  if (fileHashes.count(old_filename)) {
    auto hash_fh = fileHashes.extract(old_filename);
    if (!hash_fh.empty()) {
      hash_fh.key() = new_filename;
      fileHashes.insert(std::move(hash_fh));
    }
  }
  Logger::getInstance().log(LogLevel::INFO, "[MetadataManager] Renamed " +
                                                old_filename + " to " +
                                                new_filename);
  if (raftNode_) {
    raftNode_->appendCommand("REN|" + old_filename + "|" + new_filename);
    std::string rootCid = computeMerkleRoot();
    raftNode_->appendCommand("ROOT|" + rootCid);
  }
  return 0; // Success
}

bool MetadataManager::applySnapshotDelta(const std::string &nodeIdentifier,
                                         const std::string &delta) {
  std::istringstream ss(delta);
  std::string line;
  bool changed = false;

  while (std::getline(ss, line)) {
    if (line.rfind("Added: ", 0) == 0) {
      std::string file = line.substr(7);
      if (!file.empty() && !fileExists(file)) {
        if (addFile(file, {nodeIdentifier}, 0644) == 0) {
          changed = true;
        }
      }
    } else if (line.rfind("Deleted: ", 0) == 0) {
      std::string file = line.substr(9);
      if (!file.empty() && removeFile(file)) {
        changed = true;
      }
    } else if (line.rfind("Modified: ", 0) == 0) {
      std::string file = line.substr(10);
      if (!file.empty() && fileExists(file)) {
        Logger::getInstance().log(LogLevel::INFO,
                                  "[MetadataManager] Marking modified file " +
                                      file + " from node " + nodeIdentifier);
        changed = true;
      }
    }
  }
  return changed;
}

namespace {
// The text format has no quoting. Never replace a readable checkpoint with
// records that the loader cannot distinguish from additional fields or rows.
void checkField(const std::string &value, bool nodeId = false) {
  if (!fitsCheckpointField(value) ||
      (nodeId && value.find(NODE_LIST_SEPARATOR) != std::string::npos))
    throw std::runtime_error("Invalid metaserver checkpoint field");
}

template <typename T> T parseDecimal(const std::string &field) {
  T value{};
  const auto *end = field.data() + field.size();
  const auto result = std::from_chars(field.data(), end, value);
  if (result.ec == std::errc::result_out_of_range)
    throw std::out_of_range("Checkpoint number out of range");
  if (result.ec != std::errc{} || result.ptr != end)
    throw std::runtime_error("Invalid checkpoint number");
  return value;
}

template <typename Consume>
void readCheckpoint(const std::string &path, Consume consume) {
  std::ifstream input(path);
  if (!input)
    throw std::runtime_error("Cannot open checkpoint " + path);
  input.exceptions(std::ios::badbit);
  std::string line;
  while (std::getline(input, line)) {
    // Every writer terminates every record, including the last one.
    if (input.eof())
      throw std::runtime_error("Unterminated checkpoint record in " + path);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    std::vector<std::string> fields;
    size_t start = 0;
    for (;;) {
      const auto end = line.find(METADATA_SEPARATOR, start);
      fields.push_back(line.substr(start, end - start));
      if (end == std::string::npos)
        break;
      if (fields.size() == 5)
        throw std::runtime_error("Extra checkpoint fields in " + path);
      start = end + 1;
    }
    consume(fields);
  }
  if (!input.eof())
    throw std::runtime_error("Cannot read checkpoint " + path);
}
} // namespace

void MetadataManager::loadMetadata(const std::string &fileMetadataPath,
                                   const std::string &nodeRegistryPath) {
  std::lock_guard<std::mutex> lock(metadataMutex);
  namespace fs = std::filesystem;
  const auto files = fs::symlink_status(fileMetadataPath);
  const auto nodes = fs::symlink_status(nodeRegistryPath);
  if (!fs::exists(files) && !fs::exists(nodes))
    return;
  if (!fs::is_regular_file(files) || !fs::is_regular_file(nodes) ||
      fs::equivalent(fileMetadataPath, nodeRegistryPath))
    throw std::runtime_error("Checkpoint requires two distinct regular files");

  decltype(fileMetadata) replicas;
  decltype(fileModes) modes;
  decltype(fileSizes) sizes;
  decltype(fileHashes) hashes;
  decltype(registeredNodes) registry;

  readCheckpoint(fileMetadataPath, [&](const auto &row) {
    if (row.size() != 2 && row.size() != 4 && row.size() != 5)
      throw std::runtime_error("Invalid file metadata record");
    const auto &name = row.front();
    checkField(name);
    auto [entry, inserted] = replicas.try_emplace(name);
    if (!inserted)
      throw std::runtime_error("Duplicate file metadata");
    if (row.size() == 5 && !row[1].empty())
      checkField(row[1]);
    hashes.emplace(name, row.size() == 5 ? row[1] : "");
    try {
      const auto count = row.size();
      modes.emplace(name,
                    count == 2 ? 0U : parseDecimal<uint32_t>(row[count - 3]));
      sizes.emplace(name,
                    count == 2 ? 0U : parseDecimal<uint64_t>(row[count - 2]));
    } catch (const std::out_of_range &) {
      throw std::runtime_error("File mode or size out of range");
    }
    const auto &list = row.back();
    if (!list.empty() && list.back() == NODE_LIST_SEPARATOR)
      throw std::runtime_error("Incomplete replica list");
    std::istringstream ids(list);
    ids.exceptions(std::ios::badbit);
    std::string id;
    while (std::getline(ids, id, NODE_LIST_SEPARATOR)) {
      checkField(id, true);
      entry->second.push_back(id);
    }
  });

  readCheckpoint(nodeRegistryPath, [&](const auto &row) {
    if (row.size() != 5 || (row[4] != "0" && row[4] != "1"))
      throw std::runtime_error("Invalid node registry record");
    checkField(row[0], true);
    checkField(row[1]);
    NodeInfo info{};
    info.nodeAddress = row[1];
    info.isAlive = row[4] == "1";
    try {
      info.registrationTime = parseDecimal<time_t>(row[2]);
      info.lastHeartbeat = parseDecimal<time_t>(row[3]);
    } catch (const std::out_of_range &) {
      // Legacy registry recovery skips nodes with unrepresentable times.
      std::cerr << "Skipping out-of-range registry timestamp\n";
      return;
    }
    if (!registry.emplace(row[0], std::move(info)).second)
      throw std::runtime_error("Duplicate registry node");
  });

  if (const auto pilot = simplidfs::pilot::active()) {
    if (replicas.size() > simplidfs::pilot::FileCount)
      throw std::runtime_error("private pilot file quota exceeded");
    for (auto &[id, info] : registry) {
      const auto peer = pilot->find(id);
      if (!peer ||
          info.nodeAddress != "127.0.0.1:" + std::to_string(peer->port))
        throw std::runtime_error(
            "registry differs from private pilot topology");
      info.isAlive = false; // Wait for a fresh registration or heartbeat.
      info.lastHeartbeat = time(nullptr);
    }
    for (const auto &[name, ids] : replicas) {
      if (name.size() > 255 || sizes.at(name) > simplidfs::pilot::FileLimit ||
          hashes.at(name).empty() || ids.size() != 2 ||
          !registry.count(ids[0]) || !registry.count(ids[1]) ||
          pilot->sameHost(ids[0], ids[1]))
        throw std::runtime_error("invalid private pilot replica placement");
    }
  }
  fileMetadata.swap(replicas);
  fileModes.swap(modes);
  fileSizes.swap(sizes);
  fileHashes.swap(hashes);
  registeredNodes.swap(registry);
}

void MetadataManager::saveMetadata(const std::string &fileMetadataPath,
                                   const std::string &nodeRegistryPath) {
  std::lock_guard<std::mutex> lock(metadataMutex);
  saveMetadataLocked(fileMetadataPath, nodeRegistryPath);
}

void MetadataManager::saveMetadataLocked(const std::string &fileMetadataPath,
                                         const std::string &nodeRegistryPath) {
  saveState_ = SaveState::Saving;
  try {
    namespace fs = std::filesystem;
    if (fs::weakly_canonical(fs::absolute(fileMetadataPath)) ==
        fs::weakly_canonical(fs::absolute(nodeRegistryPath)))
      throw std::runtime_error("Metadata and registry need distinct paths");

    std::ostringstream files;
    files.exceptions(std::ios::badbit | std::ios::failbit);
    for (const auto &[name, nodes] : fileMetadata) {
      checkField(name);
      files << name << METADATA_SEPARATOR;
      if (const auto hash = fileHashes.find(name); hash != fileHashes.end())
        files << hash->second;
      files << METADATA_SEPARATOR
            << (fileModes.count(name) ? fileModes.at(name) : 0)
            << METADATA_SEPARATOR
            << (fileSizes.count(name) ? fileSizes.at(name) : 0)
            << METADATA_SEPARATOR;
      for (size_t i = 0; i < nodes.size(); ++i) {
        if (i != 0)
          files << NODE_LIST_SEPARATOR;
        checkField(nodes[i], true);
        files << nodes[i];
      }
      files << '\n';
    }
    simplidfs::detail::StagedCheckpoint metadata(fileMetadataPath, files.str());
    if (!metadata.ready())
      throw std::runtime_error("Could not stage file metadata");

    std::ostringstream nodes;
    nodes.exceptions(std::ios::badbit | std::ios::failbit);
    for (const auto &[id, info] : registeredNodes) {
      checkField(id, true);
      checkField(info.nodeAddress);
      nodes << id << METADATA_SEPARATOR << info.nodeAddress
            << METADATA_SEPARATOR << info.registrationTime << METADATA_SEPARATOR
            << info.lastHeartbeat << METADATA_SEPARATOR << info.isAlive << '\n';
    }
    simplidfs::detail::StagedCheckpoint registry(nodeRegistryPath, nodes.str());
    if (!registry.publish())
      throw std::runtime_error("Could not persist node registry");
    if (!metadata.publish())
      throw std::runtime_error("Could not publish file metadata");

    // markDirty can run outside metadataMutex. Retain any such notification.
    auto expected = SaveState::Saving;
    saveState_.compare_exchange_strong(expected, SaveState::Clean);
  } catch (...) {
    markDirty();
    throw;
  }
}

// --- HandleClientConnection Update ---

// Helper function to normalize FUSE paths
static std::string normalize_path_to_filename(const std::string &fuse_path) {
  if (fuse_path.empty()) {
    return "";
  }
  if (fuse_path.front() == '/') {
    // Skip the leading '/'
    return fuse_path.substr(1);
  }
  return fuse_path;
}

void HandleClientConnection(Networking::Server &server_instance,
                            Networking::ClientConnection _pClient) {
  std::cerr << "DIAGNOSTIC: HandleClientConnection: Thread started for client "
            << server_instance.GetClientIPAddress(_pClient) << std::endl;
  std::string client_ip_str = server_instance.GetClientIPAddress(
      _pClient); // Store for logging after disconnect
  metadataManager.registerClientThread(std::this_thread::get_id());

  while (true) { // Loop to handle multiple requests
    try {
      Logger::getInstance().log(
          LogLevel::DEBUG,
          "Handling client connection from " + client_ip_str +
              ", active clients: " +
              std::to_string(metadataManager.getActiveClientCount()));
      std::vector<char> received_vector = server_instance.Receive(_pClient);
      std::cerr << "DIAGNOSTIC: HandleClientConnection: Received "
                << received_vector.size() << " bytes from client." << std::endl;
      if (received_vector.empty()) {
        Logger::getInstance().log(
            LogLevel::INFO,
            "Client " + client_ip_str +
                " disconnected or receive failed. Closing connection.");
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Thread finishing due "
                     "to empty receive for client "
                  << client_ip_str << std::endl;
        break;
      }
      std::string received_data_str(received_vector.begin(),
                                    received_vector.end());
      Logger::getInstance().log(LogLevel::DEBUG, "Received data from " +
                                                     client_ip_str + ": " +
                                                     received_data_str);

      Message request;
      try {
        request = Message::Deserialize(received_data_str);
        std::cerr
            << "DIAGNOSTIC: HandleClientConnection: Deserialized request type "
            << static_cast<int>(request._Type) << " for path '" << request._Path
            << "' from client." << std::endl;
      } catch (const std::runtime_error &re) {
        Logger::getInstance().log(LogLevel::ERROR,
                                  "Failed to deserialize message from " +
                                      client_ip_str + ": " + re.what() +
                                      ". Closing connection.");
        break; // Critical error, terminate connection handling
      }

      bool shouldSave = false;
      Message response_to_send; // To hold the message to be sent, avoids
                                // serializing multiple times if not needed for
                                // some paths.

      switch (request._Type) {
      case MessageType::GetAttr: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "GetAttr for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(LogLevel::INFO,
                                  "[Metaserver] Received GetAttr for: " +
                                      request._Path);
        Message res_msg;
        res_msg._Type = MessageType::GetAttrResponse;

        if (request._Path == "/") {
          res_msg._ErrorCode = 0;
          res_msg._Mode = S_IFDIR | 0755;
          res_msg._Uid = 0;
          res_msg._Gid = 0;
          res_msg._Size = 4096;
        } else {
          std::string norm_path = normalize_path_to_filename(request._Path);
          res_msg._ErrorCode = metadataManager.getFileAttributes(
              norm_path, res_msg._Mode, res_msg._Uid, res_msg._Gid,
              res_msg._Size);
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case GetAttr, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      case MessageType::Readdir: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "Readdir for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(LogLevel::INFO,
                                  "[Metaserver] Received Readdir for: " +
                                      request._Path);
        Message res_msg;
        res_msg._Type = MessageType::ReaddirResponse;
        if (request._Path == "/") {
          std::vector<std::string> names = metadataManager.getAllFileNames();
          res_msg._Data.clear();
          for (const auto &name : names) {
            res_msg._Data.append(name);
            res_msg._Data.push_back('\0');
          }
          res_msg._ErrorCode = 0;
        } else {
          res_msg._ErrorCode = ENOTDIR;
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case Readdir, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      case MessageType::Access: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "Access for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(
            LogLevel::INFO,
            "[Metaserver] Received Access for: " + request._Path +
                " with mode " + std::to_string(request._Mode));
        Message res_msg;
        res_msg._Type = MessageType::AccessResponse;

        if (request._Path == "/") {
          res_msg._ErrorCode = 0;
        } else {
          std::string norm_path = normalize_path_to_filename(request._Path);
          res_msg._ErrorCode = metadataManager.checkAccess(
              norm_path, static_cast<uint32_t>(request._Mode));
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case Access, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      case MessageType::Open: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case Open "
                     "for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(
            LogLevel::INFO, "[Metaserver] Received Open for: " + request._Path +
                                " with flags " + std::to_string(request._Mode));
        Message res_msg;
        res_msg._Type = MessageType::OpenResponse;

        if (request._Path == "/") {
          res_msg._ErrorCode = 0;
        } else {
          std::string norm_path = normalize_path_to_filename(request._Path);
          // O_CREAT is typically handled by a separate `create` call from FUSE
          // This open is more about checking if file exists and can be opened
          // based on flags (RDONLY, WRONLY, etc.) which checkAccess implicitly
          // does for now.
          res_msg._ErrorCode = metadataManager.openFile(
              norm_path, static_cast<uint32_t>(request._Mode), request._Uid);
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case Open, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      case MessageType::CreateFile: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "CreateFile for path '"
                  << request._Path << "'" << std::endl;
        std::ostringstream oss_create;
        oss_create << "[Metaserver] Received CreateFile for: " << request._Path
                   << " with mode " << std::oct << request._Mode << std::dec;
        Logger::getInstance().log(LogLevel::INFO, oss_create.str());
        Message res_msg;
        res_msg._Type = MessageType::CreateFileResponse;
        std::string norm_path_filename =
            normalize_path_to_filename(request._Path);

        if (norm_path_filename == "/" || norm_path_filename.empty() ||
            norm_path_filename.rfind('/') != std::string::npos) {
          res_msg._ErrorCode = EINVAL;
        } else {
          // Preferred nodes list is empty for now, can be enhanced later
          res_msg._ErrorCode = metadataManager.addFile(
              norm_path_filename, {}, static_cast<uint32_t>(request._Mode));
          if (res_msg._ErrorCode == 0) {
            shouldSave = true;
          }
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case CreateFile, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      case MessageType::ReadFile: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "ReadFile for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(
            LogLevel::INFO, "[Metaserver] Received Read for: " + request._Path +
                                " Offset: " + std::to_string(request._Offset) +
                                " Size: " + std::to_string(request._Size));
        Message res_msg;
        res_msg._Type = MessageType::ReadResponse;
        std::string norm_path_filename =
            normalize_path_to_filename(request._Path);

        res_msg._ErrorCode = metadataManager.readFileData(
            norm_path_filename, request._Offset, request._Size, res_msg._Data,
            res_msg._Size);
        // readFileData sets res_msg._Size to actual bytes read/to be sent
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case ReadFile, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      case MessageType::WriteFile: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "WriteFile for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(
            LogLevel::INFO,
            "[Metaserver] Received Write for: " + request._Path +
                " Offset: " + std::to_string(request._Offset) +
                " Size: " + std::to_string(request._Size) +
                " DataLen: " + std::to_string(request._Data.length()));
        Message res_msg;
        res_msg._Type = MessageType::WriteResponse;
        std::string norm_path_filename =
            normalize_path_to_filename(request._Path);
        uint64_t bytes_written_confirmed;

        res_msg._ErrorCode = metadataManager.writeFileData(
            norm_path_filename, request._Offset, request._Data,
            bytes_written_confirmed);
        if (res_msg._ErrorCode == 0) {
          res_msg._Size = bytes_written_confirmed; // Set the size in response
                                                   // to what was "written"
          shouldSave = true;
        } else {
          res_msg._Size = 0; // Ensure size is 0 on error
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case WriteFile, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      case MessageType::TruncateFile: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "TruncateFile for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(
            LogLevel::INFO,
            "[Metaserver] Received TruncateFile for: " + request._Path +
                " size " + std::to_string(request._Size));
        Message res_msg;
        res_msg._Type = MessageType::TruncateFileResponse;
        std::string norm_path = normalize_path_to_filename(request._Path);
        res_msg._ErrorCode = metadataManager.truncateFile(
            norm_path, request._Size, request._Uid);
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case TruncateFile, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        if (res_msg._ErrorCode == 0)
          shouldSave = true;
        break;
      }
      case MessageType::Unlink: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "Unlink for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(LogLevel::INFO,
                                  "[Metaserver] Received Unlink for: " +
                                      request._Path);
        Message res_msg;
        res_msg._Type = MessageType::UnlinkResponse;
        std::string norm_path_filename =
            normalize_path_to_filename(request._Path);

        if (norm_path_filename == "/" || norm_path_filename.empty() ||
            norm_path_filename.rfind('/') != std::string::npos) {
          res_msg._ErrorCode = EISDIR;
        } else {
          if (metadataManager.removeFile(norm_path_filename)) {
            res_msg._ErrorCode = 0;
            shouldSave = true;
          } else {
            res_msg._ErrorCode = ENOENT;
          }
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case Unlink, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      case MessageType::Rename: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "Rename for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(
            LogLevel::INFO, "[Metaserver] Received Rename for: " +
                                request._Path + " to " + request._NewPath);
        Message res_msg;
        res_msg._Type = MessageType::RenameResponse;
        std::string norm_old_filename =
            normalize_path_to_filename(request._Path);
        std::string norm_new_filename =
            normalize_path_to_filename(request._NewPath);

        bool invalid_paths =
            norm_old_filename == "/" || norm_old_filename.empty() ||
            norm_old_filename.rfind('/') != std::string::npos ||
            norm_new_filename == "/" || norm_new_filename.empty() ||
            norm_new_filename.rfind('/') != std::string::npos;

        if (invalid_paths) {
          res_msg._ErrorCode = EINVAL;
        } else {
          res_msg._ErrorCode = metadataManager.renameFileEntry(
              norm_old_filename, norm_new_filename);
          if (res_msg._ErrorCode == 0) {
            shouldSave = true;
          }
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case Rename, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      // Node Management Cases (existing)
      case MessageType::CheckpointFile: {
        Message reply{};
        reply._Type = MessageType::CheckpointFileResponse;
        reply._Path = request._Path;
        reply._ErrorCode = metadataManager.checkpointFile(
            normalize_path_to_filename(request._Path), request._Uid);
        server_instance.Send(Message::Serialize(reply).c_str(), _pClient);
        break;
      }
      case MessageType::RegisterNode: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "RegisterNode for node '"
                  << request._Filename << "'" << std::endl;
        Message reg_res;
        reg_res._Type = MessageType::RegisterNode;
        const auto pilot = simplidfs::pilot::active();
        if (pilot)
          reg_res._Filename = request._Filename;
        if ((pilot && !pilot->matches(request._Filename, request._NodeAddress,
                                      request._NodePort)) ||
            !verify_quote(request._Data)) {
          reg_res._ErrorCode = EPERM;
        } else {
          metadataManager.registerNode(request._Filename, request._NodeAddress,
                                       request._NodePort);
          shouldSave = true;
          reg_res._ErrorCode = 0;
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case RegisterNode, node '"
                  << request._Filename << "'" << std::endl;
        server_instance.Send(Message::Serialize(reg_res).c_str(), _pClient);
        Logger::getInstance().log(LogLevel::INFO,
                                  "Sent registration confirmation to node " +
                                      request._Filename);
        break;
      }
      case MessageType::GetFileNodeLocationsRequest: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "GetFileNodeLocationsRequest for path '"
                  << request._Path << "'" << std::endl;
        Logger::getInstance().log(
            LogLevel::INFO,
            "[Metaserver] Received GetFileNodeLocationsRequest for: " +
                request._Path);
        Message res_msg;
        res_msg._Type = MessageType::GetFileNodeLocationsResponse;
        res_msg._Path = request._Path; // Echo back the path for context

        std::string norm_path = normalize_path_to_filename(request._Path);

        if (norm_path.empty()) {
          res_msg._ErrorCode =
              EINVAL; // Invalid argument if path is empty or just "/"
        } else {
          try {
            std::vector<std::string> node_ids =
                metadataManager.getFileNodes(norm_path);
            if (node_ids.empty()) {
              // This case might mean file exists but has no nodes (should
              // ideally not happen if addFile ensures nodes) Or getFileNodes
              // throws if file doesn't exist, so this path might not be hit for
              // "no nodes".
              Logger::getInstance().log(
                  LogLevel::WARN, "[Metaserver] File " + norm_path +
                                      " found but has no associated nodes.");
              res_msg._ErrorCode =
                  ENOENT; // Or a more specific error like ENODATA
            } else {
              std::stringstream ss_node_addresses;
              for (size_t i = 0; i < node_ids.size(); ++i) {
                try {
                  NodeInfo node_info = metadataManager.getNodeInfo(node_ids[i]);
                  ss_node_addresses << node_info.nodeAddress;
                  if (i < node_ids.size() - 1) {
                    ss_node_addresses << ",";
                  }
                } catch (const std::runtime_error &re_node) {
                  // Log that a specific node ID couldn't be resolved, but
                  // continue if possible
                  Logger::getInstance().log(
                      LogLevel::ERROR,
                      "[Metaserver] Error getting info for node ID " +
                          node_ids[i] + " for file " + norm_path + ": " +
                          re_node.what());
                  // Depending on desired behavior, could set an error here or
                  // just skip this node
                }
              }
              res_msg._Data = ss_node_addresses.str();
              if (res_msg._Data.empty() && !node_ids.empty()) {
                // This means all node_ids lookup failed, which is an error.
                Logger::getInstance().log(LogLevel::ERROR,
                                          "[Metaserver] Failed to resolve any "
                                          "node addresses for file " +
                                              norm_path);
                res_msg._ErrorCode =
                    EHOSTUNREACH; // Or some other suitable error
              } else if (res_msg._Data.empty() && node_ids.empty()) {
                // Explicitly set ENOENT if no nodes were found (e.g. file
                // exists but node list is empty)
                res_msg._ErrorCode = ENOENT;
              } else {
                res_msg._ErrorCode = 0; // Success
              }
            }
          } catch (const std::runtime_error &re_file) {
            Logger::getInstance().log(
                LogLevel::WARN, "[Metaserver] GetFileNodeLocationsRequest: "
                                "File not found or error for " +
                                    norm_path + ": " + re_file.what());
            res_msg._ErrorCode = ENOENT; // File not found
          }
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case GetFileNodeLocationsRequest, path '"
                  << request._Path << "'" << std::endl;
        server_instance.Send(Message::Serialize(res_msg).c_str(), _pClient);
        break;
      }
      case MessageType::Heartbeat: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "Heartbeat for node '"
                  << request._Filename << "'" << std::endl;
        Logger::getInstance().log(LogLevel::DEBUG,
                                  "Received Heartbeat from node " +
                                      request._Filename);
        if (const auto pilot = simplidfs::pilot::active()) {
          Message reply{};
          reply._Type = MessageType::Heartbeat;
          reply._Filename = request._Filename;
          if (!pilot->matches(request._Filename, request._NodeAddress,
                              request._NodePort) ||
              !metadataManager.isNodeRegistered(request._Filename)) {
            reply._ErrorCode = EPERM;
          } else {
            metadataManager.processHeartbeat(request._Filename);
            shouldSave = true;
          }
          server_instance.Send(Message::Serialize(reply).c_str(), _pClient);
        } else {
          metadataManager.processHeartbeat(request._Filename);
        }
        break;
      }
      case MessageType::SnapshotDelta: {
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "SnapshotDelta from node '"
                  << request._Filename << "'" << std::endl;
        // A pilot has one metadata writer. Never replay an old hot-cache
        // delta over the checkpoint after the authority restarts.
        const bool pilot = simplidfs::pilot::active() != nullptr;
        const bool changed = !pilot && metadataManager.applySnapshotDelta(
                                           request._Filename, request._Content);
        Message res{};
        res._Type = MessageType::SnapshotDelta;
        res._ErrorCode = pilot ? EOPNOTSUPP : 0;
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case SnapshotDelta"
                  << std::endl;
        server_instance.Send(Message::Serialize(res).c_str(), _pClient);
        if (changed)
          shouldSave = true;
        break;
      }
      case MessageType::DeleteFile: { // Legacy DeleteFile, treat like unlink
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "DeleteFile for path '"
                  << request._Filename << "'" << std::endl;
        Logger::getInstance().log(
            LogLevel::INFO,
            "[Metaserver] Received (legacy) DeleteFile request for " +
                request._Filename);
        Message del_res;
        del_res._Type = MessageType::FileRemoved;
        std::string file_to_delete =
            normalize_path_to_filename(request._Filename);

        if (file_to_delete == "/" || file_to_delete.empty() ||
            file_to_delete.rfind('/') != std::string::npos) {
          del_res._ErrorCode = EISDIR;
        } else if (metadataManager.removeFile(file_to_delete)) {
          del_res._ErrorCode = 0;
          shouldSave = true;
        } else {
          del_res._ErrorCode = ENOENT;
        }
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case DeleteFile, path '"
                  << request._Filename << "'" << std::endl;
        server_instance.Send(Message::Serialize(del_res).c_str(), _pClient);
        Logger::getInstance().log(
            LogLevel::INFO,
            "[Metaserver] Sent DeleteFile processing result for " +
                file_to_delete);
        break;
      }
      case MessageType::RaftRequestVote:
      case MessageType::RaftRequestVoteResponse:
      case MessageType::RaftAppendEntries:
      case MessageType::RaftAppendEntriesResponse: {
        if (gRaftNode) {
          gRaftNode->handleMessage(request, request._NodeAddress);
        }
        break;
      }
      default:
        std::cerr << "DIAGNOSTIC: HandleClientConnection: Processing case "
                     "Default (Unknown Type) for type "
                  << static_cast<int>(request._Type) << std::endl;
        Logger::getInstance().log(
            LogLevel::WARN,
            "Received unhandled or unknown message type: " +
                std::to_string(static_cast<int>(request._Type)) +
                " from client " + server_instance.GetClientIPAddress(_pClient));
        Message err_res;
        err_res._Type = request._Type;
        err_res._ErrorCode = ENOSYS;
        std::cerr << "DIAGNOSTIC: HandleClientConnection: About to send "
                     "response for case Default (Unknown Type)"
                  << std::endl;
        server_instance.Send(Message::Serialize(err_res).c_str(), _pClient);
        break;
      }

      if (shouldSave) {
        Logger::getInstance().log(
            LogLevel::DEBUG,
            "[Metaserver] Metadata modified, marking as dirty.");
        metadataManager.markDirty();
      }
    } catch (const Networking::NetworkException &ne) {
      std::cerr
          << "DIAGNOSTIC: HandleClientConnection: NetworkException caught: "
          << ne.what() << " for client " << client_ip_str << std::endl;
      Logger::getInstance().log(
          LogLevel::ERROR, "Network error in HandleClientConnection for " +
                               client_ip_str + ": " + std::string(ne.what()));
      break; // Exit loop on network error
    } catch (const std::runtime_error &re) {
      std::cerr << "DIAGNOSTIC: HandleClientConnection: runtime_error caught: "
                << re.what() << " for client " << client_ip_str << std::endl;
      Logger::getInstance().log(
          LogLevel::ERROR, "Runtime error (e.g., deserialization) in "
                           "HandleClientConnection for " +
                               client_ip_str + ": " + std::string(re.what()));
      break; // Exit loop on runtime error
    } catch (const std::exception &e) {
      std::cerr << "DIAGNOSTIC: HandleClientConnection: std::exception caught: "
                << e.what() << " for client " << client_ip_str << std::endl;
      Logger::getInstance().log(
          LogLevel::ERROR, "Generic exception in HandleClientConnection for " +
                               client_ip_str + ": " + std::string(e.what()));
      break; // Exit loop on generic error
    } catch (...) {
      std::cerr << "DIAGNOSTIC: HandleClientConnection: UNHANDLED EXCEPTION "
                   "CAUGHT IN THREAD for client "
                << client_ip_str << ". Thread terminating." << std::endl;
      Logger::getInstance().log(
          LogLevel::ERROR,
          "Unknown exception in HandleClientConnection for " + client_ip_str);
      break; // Exit loop on unknown error
    }
  } // End of while(true) loop

  try {
    if (server_instance.isClientConnected(_pClient)) {
      server_instance.DisconnectClient(_pClient);
    }
    std::cerr << "DIAGNOSTIC: HandleClientConnection: Client " << client_ip_str
              << " disconnected." << std::endl;
    Logger::getInstance().log(LogLevel::INFO,
                              "Disconnected client " + client_ip_str);
  } catch (const Networking::NetworkException &ne) {
    std::cerr << "DIAGNOSTIC: HandleClientConnection: NetworkException during "
                 "DisconnectClient for "
              << client_ip_str << ": " << ne.what() << std::endl;
    Logger::getInstance().log(
        LogLevel::ERROR, "Network error during DisconnectClient for " +
                             client_ip_str + ": " + std::string(ne.what()));
  }

  metadataManager.unregisterClientThread(std::this_thread::get_id());
  std::cerr
      << "DIAGNOSTIC: HandleClientConnection: Thread finishing for client "
      << client_ip_str << std::endl;
}

// ⭐ NEW CODE
std::vector<std::string> MetadataManager::pickLiveNodes(size_t count) {
  std::vector<std::string> healthy = healthCache_.getHealthyNodes();
  std::vector<std::string> result;
  std::lock_guard<std::mutex> lock(metadataMutex);
  for (const auto &id : healthy) {
    auto it = registeredNodes.find(id);
    if (it != registeredNodes.end() && it->second.isAlive &&
        !healthTracker_.isNodeDead(id)) {
      result.push_back(id);
      if (result.size() == count)
        break;
    }
  }
  return result;
}

std::string MetadataManager::computeMerkleRoot() {
  std::lock_guard<std::mutex> lock(metadataMutex);
  ChunkStore store;
  std::vector<std::pair<std::string, std::string>> entries;
  entries.reserve(fileHashes.size());
  for (const auto &kv : fileHashes) {
    entries.emplace_back(kv.first, kv.second);
  }
  merkleRoot_ = MerkleTree::hashDirectory(entries, store);
  MetricsRegistry::instance().setGauge("simplidfs_merkle_root", 1,
                                       {{"cid", merkleRoot_}});
  return merkleRoot_;
}

void MetadataManager::applyRaftLog(const std::vector<RaftLogEntry> &log) {
  std::lock_guard<std::mutex> lock(metadataMutex);
  for (size_t i = lastAppliedIndex_; i < log.size(); ++i) {
    const std::string &cmd = log[i].command;
    if (cmd.rfind("ROOT|", 0) == 0) {
      merkleRoot_ = cmd.substr(5);
      MetricsRegistry::instance().setGauge("simplidfs_merkle_root", 1,
                                           {{"cid", merkleRoot_}});
    }
    lastAppliedIndex_ = static_cast<int>(i) + 1;
  }
}

// main() function has been moved to src/main_metaserver.cpp
