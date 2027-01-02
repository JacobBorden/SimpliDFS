#include "node/node.h"
#include "utilities/fips.h"
#include "utilities/key_manager.hpp"
#include "utilities/logger.h"
#include "utilities/private_pilot.hpp"
#include "utilities/var_dir.hpp"
#include <atomic>
#include <chrono> // For std::chrono::seconds
#include <csignal>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread> // For std::this_thread::sleep_for
#include <yaml-cpp/yaml.h>

struct RuntimeOptions {
  int compressionLevel = 1;
  std::string cipherAlgorithm = "XChaCha20-Poly1305";
};

static RuntimeOptions loadRuntimeOptions() {
  RuntimeOptions opts;
  const char *cfg = std::getenv("SIMPLIDFS_CONFIG");
  if (!cfg)
    cfg = "simplidfs_config.yaml";
  try {
    YAML::Node node = YAML::LoadFile(cfg);
    if (node["compression_level"])
      opts.compressionLevel = node["compression_level"].as<int>();
    if (node["cipher_algorithm"])
      opts.cipherAlgorithm = node["cipher_algorithm"].as<std::string>();
  } catch (...) {
  }
  if (const char *env = std::getenv("SIMPLIDFS_COMPRESSION_LEVEL"))
    opts.compressionLevel = std::atoi(env);
  if (const char *env = std::getenv("SIMPLIDFS_CIPHER_ALGO"))
    opts.cipherAlgorithm = env;
  return opts;
}

std::atomic<bool> g_running(true);
static_assert(std::atomic<bool>::is_always_lock_free,
              "The signal handler requires a lock-free stop flag");
constexpr auto SaveInterval = std::chrono::seconds(30);

void handle_signal(int) { g_running = false; }

int main(int argc, char *argv[]) {
  try {
    simplidfs::pilot::runtime.configure(argc, argv,
                                        simplidfs::pilot::Role::Node);
  } catch (const std::exception &e) {
    std::cerr << "FATAL: " << e.what() << std::endl;
    return 1;
  }

  if (argc < 5) {
    std::cerr << "Usage: " << argv[0]
              << " <NodeName> <Port> <MetaserverAddress> <MetaserverPort> "
                 "[--cert CERT] [--key KEY] [--ca CA] [--quote QUOTE]"
              << std::endl;
    return 1;
  }

  if (simplidfs::pilot::active())
    std::signal(SIGPIPE, SIG_IGN);
  std::string nodeName = argv[1];
  int port = 0;
  try {
    port = std::stoi(argv[2]);
  } catch (const std::invalid_argument &ia) {
    std::cerr << "Invalid port number: " << argv[2] << ". " << ia.what()
              << std::endl;
    return 1;
  } catch (const std::out_of_range &oor) {
    std::cerr << "Port number out of range: " << argv[2] << ". " << oor.what()
              << std::endl;
    return 1;
  }

  try {
    std::filesystem::create_directories(simplidfs::getVarDir());
  } catch (...) {
  }
  std::string statePath =
      simplidfs::getVarDir() + "/" + nodeName + "_state.yaml";
  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);

  try {
    std::string logDir = simplidfs::logsDir();
    try {
      std::filesystem::create_directories(logDir);
    } catch (...) {
    }
    Logger::init(logDir + "/" + nodeName + ".log",
                 simplidfs::pilot::active() ? LogLevel::WARN : LogLevel::INFO);
  } catch (const std::exception &e) {
    std::cerr << "FATAL: Logger initialization failed for node " << nodeName
              << ": " << e.what() << std::endl;
    return 1;
  }

  if (!fips_self_test()) {
    std::cerr << "FATAL: FIPS self test failed" << std::endl;
    return 1;
  }

  try {
    simplidfs::KeyManager::getInstance().initialize();
  } catch (const std::exception &e) {
    std::cerr << "FATAL: KeyManager initialization failed: " << e.what()
              << std::endl;
    return 1;
  }

  Logger::getInstance().log(LogLevel::INFO, "Node " + nodeName +
                                                " starting on port " +
                                                std::to_string(port));

  RuntimeOptions opts = loadRuntimeOptions();
  BlockIO::CipherAlgorithm algo = BlockIO::CipherAlgorithm::XCHACHA20_POLY1305;
  if (opts.cipherAlgorithm == "AES-256-GCM" &&
      crypto_aead_aes256gcm_is_available()) {
    algo = BlockIO::CipherAlgorithm::AES_256_GCM;
  } else if (opts.cipherAlgorithm != "XChaCha20-Poly1305") {
    Logger::getInstance().log(
        LogLevel::WARN, "Unsupported cipher algorithm " + opts.cipherAlgorithm +
                            ", defaulting to XChaCha20-Poly1305");
  }

  std::string metaserverAddress = argv[3];
  int metaserverPort = 0;
  try {
    metaserverPort = std::stoi(argv[4]);
  } catch (const std::invalid_argument &ia) {
    std::cerr << "Invalid metaserver port number: " << argv[4] << ". "
              << ia.what() << std::endl;
    return 1;
  } catch (const std::out_of_range &oor) {
    std::cerr << "Metaserver port number out of range: " << argv[4] << ". "
              << oor.what() << std::endl;
    return 1;
  }

  std::string certFile;
  std::string keyFile;
  std::string caFile;
  std::string quoteFile;
  for (int i = 5; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--cert" && i + 1 < argc) {
      certFile = argv[++i];
    } else if (arg == "--key" && i + 1 < argc) {
      keyFile = argv[++i];
    } else if (arg == "--ca" && i + 1 < argc) {
      caFile = argv[++i];
    } else if (arg == "--quote" && i + 1 < argc) {
      quoteFile = argv[++i];
    }
  }

  try {
    Node node(nodeName, port, opts.compressionLevel, algo, statePath);
    Logger::getInstance().log(LogLevel::INFO,
                              "Node object '" + nodeName +
                                  "' created. Compression level " +
                                  std::to_string(opts.compressionLevel) +
                                  ", cipher " + opts.cipherAlgorithm);
    // Only an absent directory entry permits first boot. A dangling symlink
    // or a failed restore must never start a writer with empty state.
    bool restored = false;
    try {
      restored = std::filesystem::symlink_status(statePath).type() ==
                     std::filesystem::file_type::not_found ||
                 node.loadState(statePath);
    } catch (...) {
      // Parser diagnostics may contain checkpoint data.
    }
    if (!restored) {
      const auto message =
          "Node " + nodeName + " checkpoint restore failed at " + statePath;
      std::cerr << message << std::endl;
      Logger::getInstance().log(LogLevel::ERROR, message);
      return 1;
    }

    if (!certFile.empty() && !keyFile.empty()) {
      if (!node.enableServerTLS(certFile, keyFile)) {
        std::cerr << "FATAL: Failed to enable TLS" << std::endl;
        return 1;
      }
    }

    node.start(metaserverAddress, metaserverPort);
    Logger::getInstance().log(LogLevel::INFO,
                              "Node " + nodeName + " server started.");

    // Register with the MetadataManager using provided address and port
    Logger::getInstance().log(
        LogLevel::INFO,
        "Node " + nodeName + " registering with MetadataManager at " +
            metaserverAddress + ":" + std::to_string(metaserverPort) + ".");
    node.registerWithMetadataManager(metaserverAddress, metaserverPort,
                                     quoteFile);
    Logger::getInstance().log(LogLevel::INFO,
                              "Node " + nodeName +
                                  " registration attempt completed.");

    // The filesystem lock serializes these saves with replica checkpoints.
    auto checkpoint = [&](const char *phase) {
      try {
        if (node.saveState(statePath))
          return true;
      } catch (...) {
        // Serialization can throw. Never include file data in diagnostics.
      }
      const auto message = "Node " + nodeName + " " + phase +
                           " checkpoint failed at " + statePath;
      // The log may be on the same failing filesystem.
      std::cerr << message << std::endl;
      Logger::getInstance().log(LogLevel::ERROR, message);
      return false;
    };

    auto nextSave = std::chrono::steady_clock::now() + SaveInterval;
    while (g_running.load()) {
      if (std::chrono::steady_clock::now() >= nextSave) {
        checkpoint("periodic");
        nextSave = std::chrono::steady_clock::now() + SaveInterval;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    if (!checkpoint("final"))
      return 1;
  } catch (const std::exception &e) {
    Logger::getInstance().log(LogLevel::FATAL, "Unhandled exception in node " +
                                                   nodeName + ": " +
                                                   std::string(e.what()));
    return 1;
  } catch (...) {
    Logger::getInstance().log(LogLevel::FATAL,
                              "Unhandled non-standard exception in node " +
                                  nodeName + ".");
    return 1;
  }

  Logger::getInstance().log(LogLevel::INFO,
                            "Node " + nodeName + " shutting down.");
  return 0;
}
