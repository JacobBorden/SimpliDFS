/**
 * @file node.h
 * @brief Defines the Node class for the SimpliDFS distributed file system.
 *
 * The Node class represents a storage node in the system. It is responsible
 * for:
 * - Listening for incoming requests from clients or other nodes.
 * - Handling file operations (read, write, delete) by interacting with its
 * local FileSystem.
 * - Registering with the MetadataManager.
 * - Periodically sending heartbeats to the MetadataManager.
 * - Interacting with the networking library for
 *   communication.
 */

#include "utilities/client.h"
#include "utilities/filesystem.h"
#include "utilities/message.h"
#include "utilities/networkexception.h"
#include "utilities/private_pilot.hpp"
#include "utilities/rbac.h"
#include "utilities/replica_read.h"
#include "utilities/server.h"
#include <cerrno>
#include <chrono> // Required for std::chrono
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector> // Required for std::vector

/**
 * @brief Represents a storage node in the SimpliDFS system.
 *
 * Each Node instance runs a server to listen for requests, manages a local
 * FileSystem instance for storing file data, and communicates with the
 * MetadataManager for registration and heartbeats. It also handles commands
 * from the MetadataManager for file replication.
 */
class Node {
private:
  std::string nodeName;      ///< Unique identifier for this node.
  Networking::Server server; ///< Server instance from NetworkingLibrary to
                             ///< listen for incoming connections.
  FileSystem fileSystem;     ///< Local file system manager for this node.
  SimpliDFS::RBACPolicy rbacPolicy; ///< Access control policy loaded from YAML.
  const std::string checkpointPath;
  bool hotCacheMode{false};
  std::string hotCacheSnapshotName;
  std::vector<std::string> hotCacheDeltas;
  bool lastHeartbeatSuccess{true};

  // Both healing and requested copies must fail closed on legacy raw replies.
  bool pullReplica(const std::string &filename, const std::string &address,
                   uint32_t uid) {
    const auto endpoint = simplidfs::parseReplicaEndpoint(address);
    if (!endpoint)
      return false;
    if (const auto pilot = simplidfs::pilot::active();
        pilot && (endpoint->second == pilot->metadataPort ||
                  endpoint->second == server.GetPort()))
      return false;
    try {
      const auto &[ip, port] = *endpoint;
      const auto data = simplidfs::readReplica(
          ip, port, filename, simplidfs::ReadPolicy::RequireStatus, uid);
      return fileSystem.writeFile(filename, data);
    } catch (const std::exception &e) {
      std::cerr << "[NODE " << nodeName << "] Replica copy from " << address
                << " failed: " << e.what() << std::endl;
      return false;
    }
  }

  void verifyLoop(const std::string &metaAddr, int metaPort,
                  int intervalSeconds) {
    while (true) {
      for (const auto &f : fileSystem.listFiles()) {
        if (!fileSystem.verifyFileIntegrity(f)) {
          std::cout << "[NODE " << nodeName << "] Detected corruption in " << f
                    << std::endl;

          Message req;
          req._Type = MessageType::GetFileNodeLocationsRequest;
          req._Path = f;
          try {
            Networking::Client mc(metaAddr.c_str(), metaPort);
            mc.Send(Message::Serialize(req).c_str());
            std::vector<char> respVec = mc.Receive();
            mc.Disconnect();
            if (!respVec.empty()) {
              Message resp = Message::Deserialize(
                  std::string(respVec.begin(), respVec.end()));
              if (resp._Type != MessageType::GetFileNodeLocationsResponse ||
                  resp._ErrorCode != 0)
                continue;
              std::stringstream ss(resp._Data);
              std::string addr;
              while (std::getline(ss, addr, ',')) {
                if (addr.empty())
                  continue;
                if (addr == "127.0.0.1:" + std::to_string(server.GetPort()))
                  continue;
                if (pullReplica(f, addr, req._Uid)) {
                  std::cout << "[NODE " << nodeName << "] Healed " << f
                            << " from " << addr << std::endl;
                  break;
                }
              }
            }
          } catch (...) {
            std::cerr << "[NODE " << nodeName
                      << "] Error contacting metaserver for healing"
                      << std::endl;
          }
        }
      }
      std::this_thread::sleep_for(std::chrono::seconds(intervalSeconds));
    }
  }

  void enterHotCacheMode() {
    if (!hotCacheMode) {
      hotCacheSnapshotName = "hotcache_base";
      fileSystem.snapshotCreate(hotCacheSnapshotName);
      hotCacheDeltas.clear();
      hotCacheMode = true;
      std::cout << "[NODE " << nodeName << "] Hot cache mode enabled."
                << std::endl;
    }
  }

  void recordSnapshotDelta() {
    if (!hotCacheMode)
      return;
    auto diff = fileSystem.snapshotDiff(hotCacheSnapshotName);
    if (!diff.empty()) {
      std::string combined;
      for (const auto &d : diff) {
        combined += d + "\n";
      }
      hotCacheDeltas.push_back(combined);
      hotCacheSnapshotName =
          "hotcache_" + std::to_string(hotCacheDeltas.size());
      fileSystem.snapshotCreate(hotCacheSnapshotName);
    }
  }

  void forwardSnapshotDeltas(const std::string &addr, int port) {
    for (const auto &d : hotCacheDeltas) {
      Message m;
      m._Type = MessageType::SnapshotDelta;
      m._Filename = nodeName;
      m._Content = d;
      sendMessageToMetadataManager(addr, port, m);
    }
    if (!hotCacheDeltas.empty()) {
      std::cout << "[NODE " << nodeName << "] Snapshot deltas forwarded."
                << std::endl;
    }
    hotCacheDeltas.clear();
  }

public:
  /**
   * @brief Checks if a file exists on the node's local filesystem.
   * @param filename The name of the file to check.
   * @return True if the file exists, false otherwise.
   */
  bool
  checkFileExistsOnNode(const std::string &filename) const; // Made const again

  /**
   * @brief Constructs a Node object.
   * @param name The unique name (identifier) for this node.
   * @param port The port number on which this node's server should listen.
   * @param statePath Private checkpoint destination, fixed before serving.
   * An empty path disables on-demand replica checkpoints.
   */
  Node(const std::string &name, int port, int compression_level = 1,
       BlockIO::CipherAlgorithm cipher_algo =
           BlockIO::CipherAlgorithm::XCHACHA20_POLY1305,
       const std::string &statePath = {})
      : nodeName(name), server(port),
        fileSystem(compression_level, cipher_algo), checkpointPath(statePath) {
    const bool policyLoaded = rbacPolicy.loadFromFile("rbac_policy.yaml");
    if (!policyLoaded && simplidfs::pilot::active())
      throw std::runtime_error("missing private node access policy");
    std::cerr << "Node " << nodeName
              << " RBAC policy path=rbac_policy.yaml loaded=" << policyLoaded
              << std::endl;
  }

  /**
   * @brief Enables TLS on the node's internal server.
   * Must be called before start().
   * @param certFile Path to the PEM encoded certificate file.
   * @param keyFile Path to the PEM encoded private key.
   * @return True on success, false otherwise.
   */
  bool enableServerTLS(const std::string &certFile,
                       const std::string &keyFile) {
    return server.enableTLS(certFile, keyFile);
  }

  bool saveState(const std::string &path) const;

  bool loadState(const std::string &path);

  /**
   * @brief Starts the node's operations.
   *
   * This includes starting the server to listen for requests and initiating
   * the periodic heartbeat sender.
   * @param metadataManagerAddress Address of the MetadataManager to connect to
   *                               for heartbeats and verification.
   * @param metadataManagerPort    Port of the MetadataManager.
   */
  void start(const std::string &metadataManagerAddress = "127.0.0.1",
             int metadataManagerPort = 50505) {
    std::cout << "Node " << nodeName << ": Attempting to start server on port "
              << server.GetPort() << std::endl;
    if (!this->server.startListening()) {
      std::cerr << "Node " << nodeName
                << ": CRITICAL - Failed to start server listening on port "
                << server.GetPort() << "." << std::endl;
      if (simplidfs::pilot::active())
        throw std::runtime_error("private listener failed");
      return;
    }
    std::cout << "Node " << nodeName << ": Server started successfully on port "
              << server.GetPort() << std::endl;

    // Start the node's server in a separate thread to listen to requests
    std::thread serverThread(&Node::listenForRequests, this);
    serverThread.detach();
    std::cout << "Node " << nodeName << ": Listener thread detached."
              << std::endl;

    // Start the heartbeat thread using the provided MetadataManager address
    // and port. Heartbeat interval is 10 seconds.
    std::thread heartbeatThread(&Node::sendHeartbeatPeriodically, this,
                                metadataManagerAddress, metadataManagerPort,
                                10);
    heartbeatThread.detach();
    std::cout << "Node " << nodeName << ": Heartbeat thread detached."
              << std::endl;

    std::thread verifyThread(&Node::verifyLoop, this, metadataManagerAddress,
                             metadataManagerPort, 60);
    verifyThread.detach();
    std::cout << "Node " << nodeName << ": Verifier thread detached."
              << std::endl;

    // Original log: std::cout << "Node " << nodeName << " started on port " <<
    // server.GetPort() << std::endl; This is now logged above after successful
    // startListening()
  }

  /**
   * @brief Registers this node with the MetadataManager.
   * Sends a RegisterNode message containing this node's name, address
   * and listening port. Private pilots advertise the loopback forward.
   * @param metadataManagerAddress The IP address or hostname of the
   * MetadataManager.
   * @param metadataManagerPort The port number of the MetadataManager.
   */
  void registerWithMetadataManager(const std::string &metadataManagerAddress,
                                   int metadataManagerPort,
                                   const std::string &quotePath = "") {
    Message msg;
    msg._Type = MessageType::RegisterNode;
    msg._Filename =
        this->nodeName; // Using _Filename to carry the node identifier
    std::string localAddr = "127.0.0.1";
    if (!simplidfs::pilot::active()) {
      try {
        Networking::Client tmpClient;
        localAddr = tmpClient.GetLocalIPAddress();
      } catch (const std::exception &e) {
        Logger::getInstance().log(
            LogLevel::WARN,
            "Failed to get local IP address: " + std::string(e.what()) +
                ". Defaulting to 127.0.0.1");
      }
    }
    msg._NodeAddress = localAddr;           // Node's actual address
    msg._NodePort = this->server.GetPort(); // Node's listening port
    if (!quotePath.empty()) {
      std::ifstream qf(quotePath, std::ios::binary);
      if (qf.is_open()) {
        std::ostringstream ss;
        ss << qf.rdbuf();
        msg._Data = ss.str();
      }
    }

    sendMessageToMetadataManager(metadataManagerAddress, metadataManagerPort,
                                 msg);
    std::cout << "Node " << nodeName
              << " attempting to register with MetadataManager at "
              << metadataManagerAddress << ":" << metadataManagerPort
              << std::endl;
  }

  /**
   * @brief Listens for incoming client connections and spawns threads to handle
   * them. This method runs in a loop as long as the server is running.
   */
  void listenForRequests() {
    while (server.ServerIsRunning()) {
      Networking::ClientConnection client = server.Accept();
      if (simplidfs::pilot::active() &&
          server.getClients().size() > simplidfs::pilot::ClientLimit) {
        server.DisconnectClient(client);
        continue;
      }
      std::thread clientThread(&Node::handleClient, this, client);
      clientThread.detach();
    }
  }

  /**
   * @brief Handles an individual client connection.
   * Receives a message, deserializes it, and processes it based on its type.
   * Supported message types include WriteFile, ReadFile, DeleteFile,
   * ReplicateFileCommand, and ReceiveFileCommand.
   * @param client The ClientConnection object representing the connected
   * client.
   * @note This method uses the local FileSystem to perform file operations.
   *       Error handling for message deserialization and network operations is
   * included.
   */
  void handleClient(Networking::ClientConnection client) {
    auto disconnect = [this](Networking::ClientConnection *connection) {
      try {
        server.DisconnectClient(*connection);
      } catch (const std::exception &e) {
        std::cerr << "Error disconnecting client: " << e.what() << std::endl;
      }
    };
    // The server also disconnects on transport errors, so cleanup must be
    // safe for an already closed connection.
    std::unique_ptr<Networking::ClientConnection, decltype(disconnect)>
        closeOnExit(&client, disconnect);
    try {
      std::vector<char> request_vector = server.Receive(client);
      if (request_vector.empty()) {
        std::cerr << "Node " << nodeName << " received empty data."
                  << std::endl;
        return;
      }
      std::string request_str(request_vector.begin(), request_vector.end());
      Message message = Message::Deserialize(request_str);
      if (simplidfs::pilot::active() &&
          (message._Filename.size() > 255 || message._Offset < 0 ||
           static_cast<uint64_t>(message._Offset) >
               simplidfs::pilot::FileLimit ||
           message._Content.size() > simplidfs::pilot::FileLimit -
                                         static_cast<size_t>(message._Offset) ||
           message._Size > simplidfs::pilot::FileLimit ||
           message._Type == MessageType::ReplicateFileCommand)) {
        server.Send("EIO", client);
        return;
      }

      auto allowed = [&](const std::string &op) {
        if (!rbacPolicy.isAllowed(message._Uid, op)) {
          std::cerr << "Node " << nodeName
                    << " RBAC denied uid=" << message._Uid
                    << " operation=" << op << std::endl;
          server.Send("Access denied", client);
          return false;
        }
        return true;
      };

      switch (message._Type) {
      case MessageType::WriteFile: {
        if (!allowed("write"))
          break;
        bool success = false;
        if (message._Content
                .empty()) { // Treat empty content write as create file
          success = fileSystem.createFile(message._Filename);
          if (success) {
            server.Send(("File " + message._Filename + " created successfully.")
                            .c_str(),
                        client);
            recordSnapshotDelta();
          } else {
            // createFile logs if it already exists or other errors.
            // Check if it already exists to send a different success message
            // for idempotency.
            if (fileSystem.readFile(message._Filename).empty() &&
                !fileSystem.getXattr(message._Filename, "user.cid").empty()) {
              // This is tricky: readFile returns "" for non-existent or for
              // truly empty (but existing) files. If it has xattrs, it must
              // exist. A file created by createFile will have empty content and
              // no xattrs. A proper fileSystem.fileExists() would be better.
              // For now, if createFile fails, assume it might be due to already
              // existing. Let's refine: if createFile returns false, it means
              // it already existed (as per its log). This can be treated as
              // success for "ensure exists".
              Logger::getInstance().log(
                  LogLevel::INFO,
                  "Node " + nodeName +
                      ": WriteFile with empty content for existing file " +
                      message._Filename + " (treated as success).");
              server.Send(("File " + message._Filename +
                           " (already exists) processed successfully.")
                              .c_str(),
                          client);
              success = true; // Idempotent success
            } else {
              server.Send(("Error: Unable to create file " + message._Filename +
                           " (may already exist or other issue).")
                              .c_str(),
                          client);
            }
          }
        } else {
          // Non-empty content: perform an in-place update at the requested
          // offset. The FUSE layer sends the target byte position via
          // message._Offset.
          size_t writeOffset = 0;
          if (message._Offset > 0) {
            writeOffset = static_cast<size_t>(message._Offset);
          }
          success = writeFileAtOffset(message._Filename, message._Content,
                                      writeOffset);
          if (success) {
            server.Send(("File " + message._Filename + " written successfully.")
                            .c_str(),
                        client);
            recordSnapshotDelta();
          } else {
            server.Send(
                ("Error: Unable to write file " + message._Filename + ".")
                    .c_str(),
                client);
          }
        }
        break;
      }
      case MessageType::TruncateFile: {
        if (!allowed("write"))
          break;
        // The metaserver supplies the verified physical prefix. Replace the
        // entire existing file even when the prefix is empty.
        if (message._Size != message._Content.size() ||
            !fileSystem.writeFile(message._Filename, message._Content)) {
          server.Send("EIO", client);
          break;
        }
        server.Send("Truncated.", client);
        recordSnapshotDelta();
        break;
      }
      case MessageType::CheckpointReplica: {
        if (!allowed("write") || !allowed("read"))
          break;
        bool saved = false;
        try {
          saved =
              !checkpointPath.empty() &&
              fileSystem.checkpointReplica(checkpointPath, message._Filename,
                                           message._Size, message._Content);
        } catch (...) {
          // Serialization errors may contain private checkpoint data.
        }
        server.Send(saved ? "Checkpointed." : "EIO", client);
        break;
      }
      case MessageType::ReadReplica: {
        if (!allowed("read"))
          break;
        const auto result = fileSystem.readFileWithStatus(message._Filename);
        if (result.error) {
          server.Send(result.error == ENOENT ? "ENOENT" : "EIO", client);
        } else {
          server.Send("OK", client);
          server.Send(result.data, client);
        }
        break;
      }
      case MessageType::ReadFile: {
        if (!allowed("read"))
          break;
        std::string content = fileSystem.readFile(message._Filename);
        if (!content.empty()) {
          server.Send(content, client);
        } else {
          server.Send("Error: File not found.", client);
        }
        break;
      }
      // Note: The case for MessageType::RemoveFile has been removed.
      // It was using fileSystem.writeFile with empty content, which is not a
      // true delete. MessageType::DeleteFile is handled below and uses
      // fileSystem.deleteFile. If MessageType::RemoveFile is a distinct, valid
      // message type that should exist, it needs to be re-added to the
      // MessageType enum in message.h. For now, assuming it was superseded by
      // DeleteFile.
      case MessageType::ReplicateFileCommand: {
        std::string filenameToReplicate = message._Filename;
        std::string targetNodeAddress = message._NodeAddress;
        std::string sourceNodeForConfirmation =
            message
                ._Content; // Original source node ID for logging/confirmation
        std::cout << "[NODE " << nodeName << "] Replicating "
                  << filenameToReplicate << " to " << targetNodeAddress
                  << std::endl;
        std::string data = fileSystem.readFile(filenameToReplicate);
        if (!data.empty()) {
          std::string ip =
              targetNodeAddress.substr(0, targetNodeAddress.find(':'));
          int port = std::stoi(
              targetNodeAddress.substr(targetNodeAddress.find(':') + 1));
          try {
            Networking::Client c(ip.c_str(), port);
            Message w;
            w._Type = MessageType::WriteFile;
            w._Filename = filenameToReplicate;
            w._Content = data;
            c.Send(Message::Serialize(w).c_str());
            (void)c.Receive();
            c.Disconnect();
          } catch (...) {
            std::cerr << "[NODE " << nodeName << "] Replication to "
                      << targetNodeAddress << " failed" << std::endl;
          }
        }
        server.Send("Replication command processed.", client);
        break;
      }
      case MessageType::ReceiveFileCommand: {
        if (!allowed("write"))
          break;
        const bool copied =
            pullReplica(message._Filename, message._NodeAddress, message._Uid);
        server.Send(copied ? "Receive command processed." : "EIO", client);
        break;
      }
      case MessageType::DeleteFile: {
        if (!allowed("delete"))
          break;
        if (fileSystem.deleteFile(message._Filename)) {
          recordSnapshotDelta();
          server.Send("File " + message._Filename + " deleted.", client);
        } else {
          server.Send("Error deleting " + message._Filename, client);
        }
        break;
      }
      default: {
        server.Send("Unknown request type.", client);
        break;
      }
      }
    } catch (const std::runtime_error
                 &e) { // Catching more specific runtime_error from Deserialize
      std::cerr
          << "Error deserializing message or runtime issue in handleClient: "
          << e.what() << std::endl;
      // Optionally, send an error response to the client if appropriate
      // server.Send("Error: Malformed message received.", client);
    } catch (const std::exception &e) { // Catching other general exceptions
      std::cerr << "Error handling client: " << e.what() << std::endl;
    }
  }

  /**
   * @brief Overwrite a portion of a file at the given offset.
   *
   * This helper reads the existing file contents, expands the data
   * buffer if the offset is beyond the current end, and replaces the
   * specified range with the provided data.
   *
   * @param filename Name of the file to modify.
   * @param data     Data to write.
   * @param offset   Byte offset where @p data should be placed.
   * @return True on success, false if the file does not exist or the
   *         underlying write fails.
   */
  bool writeFileAtOffset(const std::string &filename, const std::string &data,
                         size_t offset) {
    if (!fileSystem.fileExists(filename)) {
      return false;
    }
    std::string current = fileSystem.readFile(filename);
    if (current.size() < offset) {
      current.resize(offset, '\0');
    }
    if (offset + data.size() > current.size()) {
      current.resize(offset + data.size());
    }
    current.replace(offset, data.size(), data);
    return fileSystem.writeFile(filename, current);
  }

  /**
   * @brief Sends a message to the MetadataManager.
   * Serializes the given Message object and sends it using the
   * Networking::Client.
   * @param metadataManagerAddress The IP address or hostname of the
   * MetadataManager.
   * @param metadataManagerPort The port number of the MetadataManager.
   * @param message The Message object to send.
   * Pilot registration and heartbeat require an explicit matching
   * acknowledgement.
   */
  bool sendMessageToMetadataManager(const std::string &metadataManagerAddress,
                                    int metadataManagerPort,
                                    const Message &message) {
    try {
      Networking::Client client(metadataManagerAddress.c_str(),
                                metadataManagerPort);
      if (simplidfs::pilot::active())
        return acknowledged(client, message);
      std::string serializedMessage = Message::Serialize(message);
      client.Send(serializedMessage.c_str());
      std::vector<char> response_vector = client.Receive();
      client.Disconnect();
      if (response_vector.empty()) {
        std::cout << "Node " << nodeName
                  << " received empty response from MetadataManager."
                  << std::endl;
        // Handle empty response, maybe log or retry
      }
      // Only construct string if not empty, or handle empty string case
      std::string response = "";
      if (!response_vector.empty()) {
        response = std::string(response_vector.begin(), response_vector.end());
      }
      // Suppress noisy cout during tests, consider logging framework if complex
      // logs needed std::cout << "Response from MetadataManager: " << response
      // << std::endl;
      return true;
    } catch (const Networking::NetworkException &ne) {
      std::cerr << "Network error sending message to MetadataManager: "
                << ne.what() << std::endl;
    } catch (const std::exception &e) { // Catching other potential exceptions
      std::cerr << "Error sending message to MetadataManager: " << e.what()
                << std::endl;
    }
    return false;
  }

private:
  // The caller owns the connection for the entire request/response pair.
  bool acknowledged(Networking::Client &client, const Message &message) const {
    if (client.Send(Message::Serialize(message).c_str()) <= 0)
      return false;
    const auto data = client.Receive();
    if (!client.IsConnected() || data.empty())
      return false;
    const auto reply =
        Message::Deserialize(std::string(data.begin(), data.end()));
    return reply._Type == message._Type && reply._ErrorCode == 0 &&
           reply._Filename == nodeName;
  }

  // The heartbeat thread alone owns this link. A fresh TLS handshake for
  // every idle heartbeat can dominate the monthly transfer budget.
  void privateHeartbeats(const std::string &address, int port,
                         int intervalSeconds) {
    Message heartbeat{};
    heartbeat._Type = MessageType::Heartbeat;
    heartbeat._Filename = nodeName;
    heartbeat._NodeAddress = "127.0.0.1";
    heartbeat._NodePort = server.GetPort();
    std::unique_ptr<Networking::Client> connection;
    for (;;) {
      // main registers immediately after starting the listener.
      std::this_thread::sleep_for(std::chrono::seconds(intervalSeconds));
      try {
        if (!connection)
          connection =
              std::make_unique<Networking::Client>(address.c_str(), port);
        if (acknowledged(*connection, heartbeat))
          continue;
      } catch (const std::exception &) {
        // Discard a broken or ambiguous stream before re-registering.
      }
      connection.reset();
      registerWithMetadataManager(address, port);
    }
  }

  /**
   * @brief Periodically sends heartbeat messages to the MetadataManager.
   * This method runs in a separate thread.
   * @param metadataManagerAddress The IP address or hostname of the
   * MetadataManager.
   * @param metadataManagerPort The port number of the MetadataManager.
   * @param intervalSeconds The interval in seconds at which to send heartbeats.
   */
  void sendHeartbeatPeriodically(const std::string &metadataManagerAddress,
                                 int metadataManagerPort, int intervalSeconds) {
    if (simplidfs::pilot::active()) {
      privateHeartbeats(metadataManagerAddress, metadataManagerPort,
                        intervalSeconds);
      return;
    }
    while (true) {
      Message msg;
      msg._Type = MessageType::Heartbeat;
      msg._Filename =
          this->nodeName; // Using _Filename to carry the node identifier

      bool success = sendMessageToMetadataManager(metadataManagerAddress,
                                                  metadataManagerPort, msg);
      if (!success && lastHeartbeatSuccess) {
        enterHotCacheMode();
      } else if (success && !lastHeartbeatSuccess) {
        forwardSnapshotDeltas(metadataManagerAddress, metadataManagerPort);
        hotCacheMode = false;
      }
      lastHeartbeatSuccess = success;

      std::this_thread::sleep_for(std::chrono::seconds(intervalSeconds));
    }
  }
};