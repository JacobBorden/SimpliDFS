#include "utilities/filesystem.h"
#include "utilities/audit_log.hpp"
#include "utilities/blockio.hpp" // Already in .h, but good for explicitness or if .h changes
#include "utilities/checkpoint.hpp"
#include "utilities/chunk_store.hpp"
#include "utilities/cid_utils.hpp" // For digest_to_cid, though BlockIO handles it internally
#include "utilities/key_manager.hpp"
#include "utilities/logger.h" // Include the Logger header
#include "utilities/merkle_tree.hpp"
#include "utilities/metrics.h"
#include "utilities/private_pilot.hpp"
#include <cppcodec/base64_rfc4648.hpp>
#include <yaml-cpp/yaml.h>

#include <algorithm> // For std::copy, std::transform
#include <cerrno>
#include <cstddef> // For std::byte
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>  // For file output
#include <iterator> // For std::back_inserter
#include <map>
#include <stdexcept> // For std::runtime_error
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

// Helper function to convert string to vector<byte>
inline std::vector<std::byte> string_to_bytes(const std::string &str) {
  std::vector<std::byte> bytes(str.size());
  std::transform(str.begin(), str.end(), bytes.begin(),
                 [](char c) { return static_cast<std::byte>(c); });
  return bytes;
}

// Helper function to convert vector<byte> to string
inline std::string bytes_to_string(const std::vector<std::byte> &bytes) {
  std::string str(bytes.size(), '\0');
  std::transform(bytes.begin(), bytes.end(), str.begin(),
                 [](std::byte b) { return static_cast<char>(b); });
  return str;
}

FileSystem::FileSystem(int compression_level,
                       BlockIO::CipherAlgorithm cipher_algo, std::string tier)
    : compression_level_(compression_level), cipher_algo_(cipher_algo),
      tier_(std::move(tier)) {
  updateStorageMetric();
}

bool FileSystem::createFile(const std::string &_pFilename) {
  std::unique_lock<std::mutex> lock(_Mutex);
  if (simplidfs::pilot::active() &&
      (_Files.size() >= simplidfs::pilot::FileCount || _pFilename.size() > 255))
    return false;
  if (_Files.count(_pFilename)) {
    Logger::getInstance().log(LogLevel::WARN,
                              "Attempted to create file that already exists: " +
                                  _pFilename);
    return false;
  }
  _Files[_pFilename] = {}; // Store empty vector<byte>
  Logger::getInstance().log(LogLevel::INFO, "File created: " + _pFilename);
  AuditLog::getInstance().recordCreate(_pFilename);
  updateStorageMetric();
  return true;
}

bool FileSystem::writeFile(const std::string &_pFilename,
                           const std::string &_pContent) {
  std::unique_lock<std::mutex> lock(_Mutex);
  if (simplidfs::pilot::active() &&
      _pContent.size() > simplidfs::pilot::FileLimit)
    return false;
  if (!_Files.count(_pFilename)) {
    Logger::getInstance().log(LogLevel::ERROR,
                              "Attempted to write to non-existent file: " +
                                  _pFilename);
    return false;
  }

  try {
    BlockIO localBlockIO(compression_level_, cipher_algo_);

    // 1. Convert content to std::vector<std::byte>
    std::vector<std::byte> rawData = string_to_bytes(_pContent);

    // 2. Ingest raw data for hashing and get CID
    // Create a separate BlockIO for hashing to ensure clean state if needed,
    // though ingest/finalize_hashed on the same localBlockIO should be fine if
    // it resets or is single-use. For safety, let's assume BlockIO's
    // finalize_hashed might leave it in a state not suitable for further data
    // processing operations like encrypt/compress on its internal buffer. The
    // current BlockIO API takes data as parameter for encrypt/compress, so it's
    // fine.
    BlockIO hasher(compression_level_, cipher_algo_);
    hasher.ingest(rawData.data(), rawData.size());
    DigestResult hashResult = hasher.finalize_hashed();
    std::string cid = hashResult.cid;

    // 3. Retrieve the cluster encryption key
    std::array<unsigned char, crypto_aead_xchacha20poly1305_ietf_KEYBYTES> key;
    simplidfs::KeyManager::getInstance().getClusterKey(key);

    // 4. Encrypt the raw data
    std::vector<unsigned char> nonce;
    std::vector<std::byte> encryptedData =
        localBlockIO.encrypt_data(rawData, key, nonce);

    // 5. Compress the encrypted data
    std::vector<std::byte> compressedData =
        localBlockIO.compress_data(encryptedData);

    // Stage the metadata before replacing either half of an existing file.
    // Even a failed replica write must leave the previous ciphertext readable.
    auto previous = _FileXattrs.find(_pFilename);
    decltype(_FileXattrs)::mapped_type attrs;
    if (previous != _FileXattrs.end())
      attrs = previous->second;
    attrs["user.cid"] = cid;
    attrs["user.nonce"] = std::string(nonce.begin(), nonce.end());
    attrs["user.original_size"] = std::to_string(rawData.size());
    attrs["user.encrypted_size"] = std::to_string(encryptedData.size());

    auto &stored = _Files.at(_pFilename);
    auto [entry, inserted] = _FileXattrs.try_emplace(_pFilename);
    stored.swap(compressedData);
    entry->second.swap(attrs);
    try {
      Logger::getInstance().log(LogLevel::INFO,
                                "File written with encryption/compression: " +
                                    _pFilename + ", CID: " + cid);
      AuditLog::getInstance().recordWrite(_pFilename);
      updateStorageMetric();
    } catch (...) {
      stored.swap(compressedData);
      if (inserted)
        _FileXattrs.erase(entry);
      else
        entry->second.swap(attrs);
      throw;
    }
    return true;

  } catch (const std::exception &e) {
    Logger::getInstance().log(LogLevel::ERROR,
                              "FileSystem::writeFile failed for " + _pFilename +
                                  ": " + e.what());
    return false;
  }
}

std::string FileSystem::readFile(const std::string &_pFilename) {
  return readFileWithStatus(_pFilename).data;
}

FileSystem::ReadResult
FileSystem::readFileWithStatus(const std::string &filename) {
  std::lock_guard lock(_Mutex);
  return readFileLocked(filename);
}

FileSystem::ReadResult
FileSystem::readFileLocked(const std::string &_pFilename) {
  if (!_Files.count(_pFilename)) {
    Logger::getInstance().log(
        LogLevel::ERROR, "Attempted to read non-existent file: " + _pFilename);
    return {ENOENT, {}};
  }

  try {
    const std::vector<std::byte> &compressedData = _Files.at(_pFilename);
    if (compressedData.empty() &&
        getXattrLocked(_pFilename, "user.cid").empty()) {
      // If it's an empty file created by createFile, it has no xattrs and empty
      // data.
      Logger::getInstance().log(LogLevel::INFO,
                                "File read (empty, as created): " + _pFilename);
      return {0, {}};
    }

    // 1. Retrieve metadata
    std::string cid = getXattrLocked(_pFilename, "user.cid");
    std::string nonce_str = getXattrLocked(_pFilename, "user.nonce");
    std::string original_size_str =
        getXattrLocked(_pFilename, "user.original_size");
    std::string encrypted_size_str =
        getXattrLocked(_pFilename, "user.encrypted_size");

    if (cid.empty() || nonce_str.empty() || original_size_str.empty() ||
        encrypted_size_str.empty()) {
      Logger::getInstance().log(LogLevel::ERROR,
                                "Missing metadata for file: " + _pFilename);
      // This might be an old file not written with the new pipeline, or
      // corruption. Depending on policy, could return raw data if available and
      // no CID, or error. For now, assume if metadata is missing, it's an error
      // for this pipeline. If any critical metadata is missing, we cannot
      // proceed with the new pipeline.
      Logger::getInstance().log(
          LogLevel::ERROR, "File " + _pFilename +
                               " is missing critical pipeline metadata (cid, "
                               "nonce, original_size, or encrypted_size). "
                               "Cannot process as new format.");
      throw std::runtime_error(
          "Missing required metadata for new format decryption/decompression.");
    }

    // Convert nonce string (raw bytes) to vector<unsigned char>
    std::vector<unsigned char> nonce(nonce_str.length());
    std::transform(nonce_str.begin(), nonce_str.end(), nonce.begin(),
                   [](char c) { return static_cast<unsigned char>(c); });

    // size_t original_raw_size = std::stoul(original_size_str); // size of
    // original plaintext data
    size_t encrypted_size =
        std::stoul(encrypted_size_str); // size of data before compression (i.e.
                                        // encrypted data size)

    if (simplidfs::pilot::active() &&
        encrypted_size > simplidfs::pilot::FileLimit +
                             crypto_aead_xchacha20poly1305_ietf_ABYTES)
      throw std::runtime_error("private replica exceeds file quota");

    // 2. Retrieve the cluster encryption key
    std::array<unsigned char, crypto_aead_xchacha20poly1305_ietf_KEYBYTES> key;
    simplidfs::KeyManager::getInstance().getClusterKey(key);

    BlockIO localBlockIO(compression_level_, cipher_algo_);

    // 3. Decompress the data
    // The 'original_size' for decompress_data here is the size of the data
    // *before* compression, which is the encrypted_size.
    std::vector<std::byte> decompressedEncryptedData =
        localBlockIO.decompress_data(compressedData, encrypted_size);

    // 4. Decrypt the data
    std::vector<std::byte> decryptedRawData =
        localBlockIO.decrypt_data(decompressedEncryptedData, key, nonce);

    // 5. Verify the hash (CID)
    BlockIO hashVerifierBlockIO(compression_level_, cipher_algo_);
    hashVerifierBlockIO.ingest(decryptedRawData.data(),
                               decryptedRawData.size());
    DigestResult verificationResult = hashVerifierBlockIO.finalize_hashed();
    if (verificationResult.cid != cid) {
      Logger::getInstance().log(
          LogLevel::ERROR,
          "CID mismatch after decryption for file: " + _pFilename +
              ". Expected: " + cid + ", Got: " + verificationResult.cid);
      throw std::runtime_error("CID mismatch after decryption! Data may be "
                               "corrupted or key is wrong.");
    }

    Logger::getInstance().log(LogLevel::INFO,
                              "File read with decryption/decompression: " +
                                  _pFilename + ", CID: " + cid);

    // 6. Convert decrypted data to string and return
    return {0, bytes_to_string(decryptedRawData)};

  } catch (const std::exception &e) {
    Logger::getInstance().log(LogLevel::ERROR,
                              "FileSystem::readFile failed for " + _pFilename +
                                  ": " + e.what());
    return {EIO, {}};
  }
}

bool FileSystem::deleteFile(const std::string &_pFilename) {
  std::unique_lock<std::mutex> lock(_Mutex);
  if (_Files.count(_pFilename)) {
    _Files.erase(_pFilename);
    _FileXattrs.erase(_pFilename); // Also remove associated xattrs
    Logger::getInstance().log(LogLevel::INFO, "File deleted: " + _pFilename);
    AuditLog::getInstance().recordDelete(_pFilename);
    updateStorageMetric();
    return true; // Successfully deleted
  }
  Logger::getInstance().log(
      LogLevel::WARN, "Attempted to delete non-existent file: " + _pFilename);
  return false; // File did not exist
}

bool FileSystem::renameFile(const std::string &_pOldFilename,
                            const std::string &_pNewFilename) {
  std::unique_lock<std::mutex> lock(_Mutex);
  if (_Files.find(_pOldFilename) == _Files.end()) {
    Logger::getInstance().log(LogLevel::WARN,
                              "Attempted to rename non-existent file: " +
                                  _pOldFilename);
    return false; // Old file doesn't exist
  }
  if (_Files.find(_pNewFilename) != _Files.end()) {
    // Overwriting an existing file via rename is typically disallowed or
    // requires a special flag. For now, let's disallow to prevent accidental
    // data loss.
    Logger::getInstance().log(
        LogLevel::WARN,
        "Attempted to rename to an already existing file: " + _pNewFilename);
    return false; // New file already exists
  }

  // Perform the rename for file content
  _Files[_pNewFilename] = std::move(_Files[_pOldFilename]);
  _Files.erase(_pOldFilename);

  // Transfer xattrs
  if (_FileXattrs.count(_pOldFilename)) {
    _FileXattrs[_pNewFilename] = std::move(_FileXattrs[_pOldFilename]);
    _FileXattrs.erase(_pOldFilename);
  }

  Logger::getInstance().log(LogLevel::INFO, "File renamed from " +
                                                _pOldFilename + " to " +
                                                _pNewFilename);
  return true;
}

void FileSystem::setXattr(const std::string &filename,
                          const std::string &attrName,
                          const std::string &attrValue) {
  std::lock_guard lock(_Mutex);
  if (_Files.find(filename) == _Files.end()) {
    // This check is a safeguard. Under normal operation by writeFile, file
    // should exist.
    Logger::getInstance().log(
        LogLevel::ERROR,
        "FileSystem::setXattr called for a file not in _Files: " + filename);
    return;
  }
  _FileXattrs[filename][attrName] = attrValue;
  // Logger::getInstance().log(LogLevel::DEBUG, "xattr set for file: " +
  // filename + ", Attribute: " + attrName);
}

std::string FileSystem::getXattr(const std::string &filename,
                                 const std::string &attrName) {
  std::lock_guard lock(_Mutex);
  return getXattrLocked(filename, attrName);
}

std::string FileSystem::getXattrLocked(const std::string &filename,
                                       const std::string &attrName) const {
  auto it = _FileXattrs.find(filename);
  if (it != _FileXattrs.end()) {
    auto attrIt = it->second.find(attrName);
    if (attrIt != it->second.end()) {
      // Logger::getInstance().log(LogLevel::INFO, "xattr retrieved for file: "
      // + filename + ", Attribute: " + attrName);
      return attrIt->second;
    }
  }
  // Logger::getInstance().log(LogLevel::INFO, "xattr not found for file: " +
  // filename + ", Attribute: " + attrName);
  return "";
}

bool FileSystem::fileExists(const std::string &_pFilename) const {
  std::lock_guard<std::mutex> lock(
      _Mutex); // _Mutex is now mutable in the header
  return _Files.count(_pFilename);
}

std::vector<std::string> FileSystem::listFiles() const {
  std::lock_guard<std::mutex> lock(_Mutex);
  std::vector<std::string> names;
  for (const auto &kv : _Files) {
    names.push_back(kv.first);
  }
  return names;
}

bool FileSystem::verifyFileIntegrity(const std::string &filename) const {
  std::lock_guard<std::mutex> lock(_Mutex);
  auto it = _Files.find(filename);
  if (it == _Files.end())
    return false;

  const auto &compressedData = it->second;
  auto attrIt = _FileXattrs.find(filename);
  if (attrIt == _FileXattrs.end()) {
    return compressedData.empty();
  }

  const auto &attrs = attrIt->second;
  auto cidIt = attrs.find("user.cid");
  auto nonceIt = attrs.find("user.nonce");
  auto encIt = attrs.find("user.encrypted_size");
  if (cidIt == attrs.end() || nonceIt == attrs.end() || encIt == attrs.end()) {
    return false;
  }

  std::string cid = cidIt->second;
  std::string nonce_str = nonceIt->second;
  size_t encrypted_size = 0;
  try {
    encrypted_size = std::stoull(encIt->second);
  } catch (...) {
    return false;
  }

  std::vector<unsigned char> nonce(nonce_str.begin(), nonce_str.end());
  std::array<unsigned char, crypto_aead_xchacha20poly1305_ietf_KEYBYTES> key;
  simplidfs::KeyManager::getInstance().getClusterKey(key);
  try {
    BlockIO bio(compression_level_, cipher_algo_);
    std::vector<std::byte> decrypted = bio.decrypt_data(
        bio.decompress_data(compressedData, encrypted_size), key, nonce);
    BlockIO verify(compression_level_, cipher_algo_);
    if (!decrypted.empty())
      verify.ingest(decrypted.data(), decrypted.size());
    DigestResult dr = verify.finalize_hashed();
    return dr.cid == cid;
  } catch (const std::exception &e) {
    Logger::getInstance().log(LogLevel::ERROR,
                              std::string("verifyFileIntegrity failed for ") +
                                  filename + ": " + e.what());
    return false;
  }
}

bool FileSystem::snapshotCreate(const std::string &name) {
  std::lock_guard<std::mutex> lock(_Mutex);
  if (_Snapshots.count(name)) {
    return false;
  }
  _Snapshots[name] = _Files;
  _SnapshotXattrs[name] = _FileXattrs;
  return true;
}

std::vector<std::string> FileSystem::snapshotList() const {
  std::lock_guard<std::mutex> lock(_Mutex);
  std::vector<std::string> names;
  for (const auto &kv : _Snapshots) {
    names.push_back(kv.first);
  }
  return names;
}

bool FileSystem::snapshotCheckout(const std::string &name) {
  std::lock_guard<std::mutex> lock(_Mutex);
  auto it = _Snapshots.find(name);
  if (it == _Snapshots.end()) {
    return false;
  }
  _Files = it->second;
  _FileXattrs = _SnapshotXattrs[name];
  return true;
}

std::vector<std::string>
FileSystem::snapshotDiff(const std::string &name) const {
  std::lock_guard<std::mutex> lock(_Mutex);
  std::vector<std::string> diff;
  auto it = _Snapshots.find(name);
  if (it == _Snapshots.end()) {
    return diff;
  }
  const auto &snapFiles = it->second;
  for (const auto &kv : snapFiles) {
    const auto &fname = kv.first;
    if (!_Files.count(fname)) {
      diff.push_back("Deleted: " + fname);
    } else if (_Files.at(fname) != kv.second) {
      diff.push_back("Modified: " + fname);
    }
  }
  for (const auto &kv : _Files) {
    if (!snapFiles.count(kv.first)) {
      diff.push_back("Added: " + kv.first);
    }
  }
  return diff;
}

std::unordered_set<std::string> FileSystem::getAllCids() const {
  std::lock_guard<std::mutex> lock(_Mutex);
  std::unordered_set<std::string> cids;
  for (const auto &[file, attrs] : _FileXattrs) {
    auto it = attrs.find("user.cid");
    if (it != attrs.end() && !it->second.empty()) {
      cids.insert(it->second);
    }
  }
  for (const auto &[snapName, snapAttrs] : _SnapshotXattrs) {
    for (const auto &[file, attrs] : snapAttrs) {
      auto it = attrs.find("user.cid");
      if (it != attrs.end() && !it->second.empty()) {
        cids.insert(it->second);
      }
    }
  }
  return cids;
}

// Helper: encode unsigned varint (LEB128)
static void write_uvarint(std::ostream &os, uint64_t value) {
  while (value >= 0x80) {
    uint8_t b = static_cast<uint8_t>(value) | 0x80;
    os.put(static_cast<char>(b));
    value >>= 7;
  }
  os.put(static_cast<char>(value));
}

static bool
write_car_file(const std::map<std::string, std::vector<std::byte>> &chunks,
               const std::string &rootCid, const std::string &path) {
  std::ofstream out(path, std::ios::binary);
  if (!out.is_open())
    return false;

  std::vector<uint8_t> rootBytes = sgns::utils::cid_to_bytes(rootCid);

  // Build minimal CARv1 header using CBOR encoding
  std::vector<uint8_t> header;
  header.push_back(0xa2); // map of 2 items
  header.push_back(0x65);
  header.insert(header.end(), {'r', 'o', 'o', 't', 's'}); // key "roots"
  header.push_back(0x81);                                 // array[1]
  header.push_back(0x58);
  header.push_back(static_cast<uint8_t>(rootBytes.size()));
  header.insert(header.end(), rootBytes.begin(), rootBytes.end());
  header.push_back(0x67);
  header.insert(header.end(),
                {'v', 'e', 'r', 's', 'i', 'o', 'n'}); // key "version"
  header.push_back(0x01);                             // value 1

  write_uvarint(out, header.size());
  out.write(reinterpret_cast<const char *>(header.data()), header.size());

  for (const auto &[cid, data] : chunks) {
    std::vector<uint8_t> cidBytes = sgns::utils::cid_to_bytes(cid);
    uint64_t section_len = cidBytes.size() + data.size();
    write_uvarint(out, section_len);
    out.write(reinterpret_cast<const char *>(cidBytes.data()), cidBytes.size());
    out.write(reinterpret_cast<const char *>(data.data()), data.size());
  }
  return true;
}

bool FileSystem::snapshotExportCar(const std::string &name,
                                   const std::string &carPath) const {
  std::lock_guard<std::mutex> lock(_Mutex);
  auto snapIt = _Snapshots.find(name);
  if (snapIt == _Snapshots.end())
    return false;

  auto attrsIt = _SnapshotXattrs.find(name);
  if (attrsIt == _SnapshotXattrs.end())
    return false;

  ChunkStore store;
  std::vector<std::pair<std::string, std::string>> entries;

  for (const auto &[file, data] : snapIt->second) {
    auto attrMapIt = attrsIt->second.find(file);
    if (attrMapIt == attrsIt->second.end())
      continue;
    const auto &attrMap = attrMapIt->second;
    auto cidIt = attrMap.find("user.cid");
    auto nonceIt = attrMap.find("user.nonce");
    auto encIt = attrMap.find("user.encrypted_size");
    if (cidIt == attrMap.end() || nonceIt == attrMap.end() ||
        encIt == attrMap.end())
      continue;

    std::string cid = cidIt->second;
    std::string nonce_str = nonceIt->second;
    size_t enc_size = std::stoul(encIt->second);

    std::vector<unsigned char> nonce(nonce_str.begin(), nonce_str.end());
    std::array<unsigned char, crypto_aead_xchacha20poly1305_ietf_KEYBYTES> key;
    simplidfs::KeyManager::getInstance().getClusterKey(key);
    BlockIO local(compression_level_, cipher_algo_);
    std::vector<std::byte> decompressed = local.decompress_data(data, enc_size);
    std::vector<std::byte> raw = local.decrypt_data(decompressed, key, nonce);
    store.addChunk(raw); // cid should match but ignore
    entries.emplace_back(file, cid);
  }

  std::string rootCid = MerkleTree::hashDirectory(entries, store);

  std::map<std::string, std::vector<std::byte>> orderedChunks;
  for (const auto &[cid, bytes] : store.getAllChunks()) {
    orderedChunks[cid] = bytes;
  }

  return write_car_file(orderedChunks, rootCid, carPath);
}

bool FileSystem::saveState(const std::string &path) const {
  std::lock_guard lock(_Mutex);
  return saveStateLocked(path);
}

bool FileSystem::checkpointReplica(const std::string &path,
                                   const std::string &filename,
                                   std::uint64_t size, const std::string &cid) {
  std::lock_guard lock(_Mutex);
  const auto replica = readFileLocked(filename);
  if (replica.error || replica.data.size() != size || cid.empty())
    return false;

  // The read verified the stored CID against decrypted bytes. A newly
  // created empty file has no attributes until its first write.
  const auto verified = replica.data.empty()
                            ? BlockIO().finalize_hashed().cid
                            : getXattrLocked(filename, "user.cid");
  return verified == cid && saveStateLocked(path);
}

namespace {
// A checkpoint replaces the whole node. Even an unrelated file with missing
// attributes would make the requested replica unavailable after restart.
bool restorableEntry(
    bool empty, const std::unordered_map<std::string, std::string> *attrs) {
  if (empty)
    return !attrs || !attrs->count("user.cid");
  if (!attrs)
    return false;
  for (const auto *key : {"user.cid", "user.nonce", "user.original_size",
                          "user.encrypted_size"}) {
    const auto value = attrs->find(key);
    if (value == attrs->end() || value->second.empty())
      return false;
  }
  return true;
}
} // namespace

bool FileSystem::saveStateLocked(const std::string &path) const {
  YAML::Node root;
  for (const auto &[name, data] : _Files) {
    std::string encoded = cppcodec::base64_rfc4648::encode(
        reinterpret_cast<const unsigned char *>(data.data()), data.size());
    root["files"][name] = encoded;
    auto it = _FileXattrs.find(name);
    if (!restorableEntry(data.empty(),
                         it == _FileXattrs.end() ? nullptr : &it->second))
      return false;
    if (it != _FileXattrs.end()) {
      YAML::Node xn;
      for (const auto &[k, v] : it->second) {
        std::string enc = cppcodec::base64_rfc4648::encode(
            reinterpret_cast<const unsigned char *>(v.data()), v.size());
        xn[k] = enc;
      }
      root["xattrs"][name] = xn;
    }
  }
  YAML::Emitter yaml;
  yaml << root;
  if (!yaml.good())
    return false;
  return simplidfs::detail::StagedCheckpoint(path, {yaml.c_str(), yaml.size()})
      .publish();
}

namespace {
bool readCheckpoint(const std::string &path, std::string &bytes) {
  if (path.find('\0') != std::string::npos)
    return false;
  simplidfs::detail::CheckpointFd fd(
      ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  struct stat info{};
  if (fd.get() < 0 || ::fstat(fd.get(), &info) != 0 || !S_ISREG(info.st_mode))
    return false;

  // A short read must not turn a valid YAML prefix into the whole checkpoint.
  if (simplidfs::pilot::active() &&
      (info.st_size < 0 ||
       static_cast<uint64_t>(info.st_size) > simplidfs::pilot::CheckpointLimit))
    return false;
  bytes.resize(info.st_size);
  size_t offset = 0;
  while (offset < bytes.size()) {
    const auto count =
        ::read(fd.get(), bytes.data() + offset, bytes.size() - offset);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      return false;
    offset += static_cast<size_t>(count);
  }
  return true;
}

template <typename Map, typename Decode>
bool decodeEntries(const YAML::Node &entries, Map &result, Decode decode) {
  if (!entries.IsMap())
    return false;
  for (const auto &entry : entries) {
    if (!entry.first.IsScalar() || !entry.second.IsScalar())
      return false;
    const auto &encoded = entry.second.Scalar();
    if (encoded.find('\0') != std::string::npos)
      return false;
    auto bytes = cppcodec::base64_rfc4648::decode<std::string>(encoded);
    if (!result.emplace(entry.first.Scalar(), decode(std::move(bytes))).second)
      return false;
  }
  return true;
}
} // namespace

bool FileSystem::loadState(const std::string &path) {
  std::lock_guard<std::mutex> lock(_Mutex);
  std::string bytes;
  if (!readCheckpoint(path, bytes))
    return false;

  decltype(_Files) files;
  decltype(_FileXattrs) attributes;
  // The original writer emits zero bytes for a node with no files.
  if (!bytes.empty()) {
    const auto documents = YAML::LoadAll(bytes);
    if (documents.size() != 1 || !documents.front().IsMap())
      return false;
    const auto &root = documents.front();
    const auto data = root["files"];
    const auto xattrs = root["xattrs"];
    if (!data || root.size() != (xattrs ? 2U : 1U) ||
        !decodeEntries(data, files, string_to_bytes))
      return false;
    if (xattrs) {
      if (!xattrs.IsMap())
        return false;
      for (const auto &entry : xattrs) {
        if (!entry.first.IsScalar())
          return false;
        const auto &name = entry.first.Scalar();
        auto [attrs, inserted] = attributes.try_emplace(name);
        if (!inserted || !files.count(name) ||
            !decodeEntries(entry.second, attrs->second,
                           [](std::string value) { return value; }))
          return false;
      }
    }
    // A truncation between the files and xattrs sections can still parse.
    for (const auto &[name, content] : files) {
      const auto attrs = attributes.find(name);
      if (!restorableEntry(content.empty(), attrs == attributes.end()
                                                ? nullptr
                                                : &attrs->second))
        return false;
    }
  }

  if (simplidfs::pilot::active() && files.size() > simplidfs::pilot::FileCount)
    return false;
  _Files.swap(files);
  _FileXattrs.swap(attributes);
  try {
    // Check the configured key and each decrypted CID before registration.
    // A failed restore must not replace the last good state on disk.
    if (simplidfs::pilot::active()) {
      for (const auto &entry : _Files) {
        const auto read = readFileLocked(entry.first);
        if (entry.first.size() > 255 || read.error ||
            read.data.size() > simplidfs::pilot::FileLimit) {
          _Files.swap(files);
          _FileXattrs.swap(attributes);
          return false;
        }
      }
    }
    updateStorageMetric();
  } catch (...) {
    _Files.swap(files);
    _FileXattrs.swap(attributes);
    throw;
  }
  return true;
}

void FileSystem::setTier(const std::string &tier) {
  std::lock_guard<std::mutex> lg(_Mutex);
  tier_ = tier;
  updateStorageMetric();
}

void FileSystem::updateStorageMetric() {
  size_t total = 0;
  for (const auto &kv : _Files) {
    total += kv.second.size();
  }
  MetricsRegistry::instance().setGauge(
      "simplidfs_tier_bytes", static_cast<double>(total), {{"tier", tier_}});
}
