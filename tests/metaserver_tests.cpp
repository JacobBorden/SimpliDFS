// Unit Tests for MetadataManager
#include "cluster/NodeHealthCache.h"
#include "metaserver/metaserver.h"
#include "utilities/blockio.hpp"
#include "utilities/message.h"
#include "utilities/metrics.h"
#include "utilities/networkexception.h"
#include "utilities/server.h"
#include "gtest/gtest.h"
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>

// Test Fixture for MetadataManager
class MetadataManagerTest : public ::testing::Test {
protected:
    MetadataManager metadataManager;

    struct DummyServer {
        Networking::Server server;
        std::thread th;
        std::vector<MessageType> received;
        std::atomic<bool> stopping{false};
        using Responder =
            std::function<void(Networking::Server &,
                               Networking::ClientConnection, const Message &)>;
        DummyServer(int port, int expected, Responder respond)
            : DummyServer(port, expected, {}, {}, {}, "OK", {}, {}, false, {},
                          std::move(respond)) {}
        DummyServer(
            int port, int expected, std::vector<std::string> writeReplies = {},
            std::string readReply = {}, std::string incompleteReadFrame = {},
            std::string readStatus = "OK",
            std::string copyReply = "Receive command processed.",
            std::string truncateReply = "Truncated.", bool allowCreate = false,
            std::function<void()> beforeRead = {}, Responder respond = {})
            : server(port) {
          server.startListening();
          th = std::thread([this, expected, allowCreate,
                            beforeRead = std::move(beforeRead),
                            respond = std::move(respond),
                            replies = std::move(writeReplies),
                            readReply = std::move(readReply),
                            readStatus = std::move(readStatus),
                            copyReply = std::move(copyReply),
                            truncateReply = std::move(truncateReply),
                            incompleteReadFrame =
                                std::move(incompleteReadFrame)]() mutable {
            size_t writeCount = 0;
            for (int i = 0; i < expected; i++) {
              Networking::ClientConnection conn;
              try {
                conn = server.Accept();
              } catch (const Networking::NetworkException &) {
                if (stopping)
                  return;
                throw;
              }
              auto raw = server.Receive(conn);
              std::string reply;
              if (!raw.empty()) {
                Message msg =
                    Message::Deserialize(std::string(raw.begin(), raw.end()));
                received.push_back(msg._Type);
                if (respond) {
                  respond(server, conn, msg);
                  server.DisconnectClient(conn);
                  continue;
                }
                if (msg._Type == MessageType::ReadReplica) {
                  if (beforeRead)
                    beforeRead();
                  server.Send(readStatus, conn);
                  if (readStatus != "OK") {
                    server.DisconnectClient(conn);
                    continue;
                  }
                  if (!incompleteReadFrame.empty()) {
                    const auto length =
                        static_cast<int>(incompleteReadFrame.size());
                    EXPECT_EQ(::send(conn.clientSocket,
                                     incompleteReadFrame.data(), length, 0),
                              length);
                    server.DisconnectClient(conn);
                    continue;
                  }
                  reply = readReply;
                } else if (msg._Type == MessageType::DeleteFile) {
                  reply = "File " + msg._Filename + " deleted.";
                } else if (msg._Type == MessageType::WriteFile &&
                           msg._Content.empty()) {
                  if (allowCreate && readStatus == "ENOENT")
                    readStatus = "OK";
                  reply = "File " + msg._Filename + " created successfully.";
                } else if (msg._Type == MessageType::TruncateFile) {
                  EXPECT_EQ(msg._Size, msg._Content.size());
                  if (truncateReply.empty()) {
                    server.DisconnectClient(conn);
                    continue;
                  }
                  reply = truncateReply;
                  if (reply == "Truncated.")
                    readReply = msg._Content;
                } else if (msg._Type == MessageType::ReceiveFileCommand) {
                  reply = copyReply;
                } else if (msg._Type == MessageType::ReplicateFileCommand) {
                  reply = "Replication command processed.";
                } else if (msg._Type == MessageType::ReadFile) {
                  reply = readReply;
                } else if (msg._Type == MessageType::WriteFile &&
                           !msg._Content.empty()) {
                  reply =
                      writeCount < replies.size()
                          ? replies[writeCount++]
                          : "File " + msg._Filename + " written successfully.";
                  if (reply.empty()) {
                    server.DisconnectClient(conn);
                    continue;
                  }
                }
              }
              server.Send(reply, conn);
              server.DisconnectClient(conn);
            }
          });
        }
        void stop() {
            if(th.joinable()) th.join();
            server.Shutdown();
        }
        void cancel() {
          stopping = true;
          server.Shutdown();
          th.join();
        }
    };
};

// Test adding a new file
TEST_F(MetadataManagerTest, AddFile) {
    std::string filename = "testfile.txt";
    std::vector<std::string> nodes = {"Node1", "Node2", "Node3"};
    
    // Register nodes to make them available and alive
    metadataManager.registerNode("Node1", "127.0.0.1", 11001);
    metadataManager.registerNode("Node2", "127.0.0.1", 11002);
    metadataManager.registerNode("Node3", "127.0.0.1", 11003);

    DummyServer s1(11001,1), s2(11002,1), s3(11003,1);

    // int addFile(const std::string& filename, const std::vector<std::string>& preferredNodes, uint32_t mode)
    int add_result = metadataManager.addFile(filename, nodes, 0644);
    ASSERT_EQ(add_result, 0); // 0 indicates success

    std::vector<std::string> storedNodes; 
    ASSERT_NO_THROW({
       storedNodes = metadataManager.getFileNodes(filename);
    });
    EXPECT_EQ(storedNodes, nodes);

    s1.stop(); s2.stop(); s3.stop();
}

// Test retrieving nodes for an existing file
TEST_F(MetadataManagerTest, GetFileNodes) {
    std::string filename = "testfile2.txt";
    std::vector<std::string> nodes = {"Node3", "Node4", "Node5"};

    metadataManager.registerNode("Node3", "127.0.0.1", 11003);
    metadataManager.registerNode("Node4", "127.0.0.1", 11004);
    metadataManager.registerNode("Node5", "127.0.0.1", 11005);

    DummyServer s1(11003,1), s2(11004,1), s3(11005,1);

    // int addFile(const std::string& filename, const std::vector<std::string>& preferredNodes, uint32_t mode)
    int add_result = metadataManager.addFile(filename, nodes, 0644); // Using a common octal mode
    ASSERT_EQ(add_result, 0); // 0 indicates success

    std::vector<std::string> retrievedNodes;
    ASSERT_NO_THROW({
        retrievedNodes = metadataManager.getFileNodes(filename);
    });
    EXPECT_EQ(retrievedNodes, nodes);

    s1.stop(); s2.stop(); s3.stop();
}

// Test retrieving nodes for a non-existent file
TEST_F(MetadataManagerTest, GetFileNodesNonExistent) {
    std::string filename = "nonexistent.txt";
    EXPECT_THROW(metadataManager.getFileNodes(filename), std::runtime_error);
}

// Test removing a file from metadata
TEST_F(MetadataManagerTest, RemoveFile) {
    std::string filename = "testfile3.txt";
    std::vector<std::string> nodes = {"Node5", "Node6", "Node7"};
    // Register nodes to make them available for addFile
    metadataManager.registerNode("Node5", "127.0.0.1", 11005);
    metadataManager.registerNode("Node6", "127.0.0.1", 11006);
    metadataManager.registerNode("Node7", "127.0.0.1", 11007);

    DummyServer s1(11005,2), s2(11006,2), s3(11007,2);
    int add_result = metadataManager.addFile(filename, nodes, 0644); // Using a common octal mode
    ASSERT_EQ(add_result, 0); // Ensure file was added successfully

    // bool removeFile(const std::string& filename)
    bool remove_result = metadataManager.removeFile(filename);
    ASSERT_TRUE(remove_result); // true indicates success
    EXPECT_THROW(metadataManager.getFileNodes(filename), std::runtime_error);

    s1.stop(); s2.stop(); s3.stop();
}

// Test removing a non-existent file
TEST_F(MetadataManagerTest, RemoveNonExistentFile) {
    std::string filename = "nonexistentfile.txt";
    // bool removeFile(const std::string& filename)
    bool remove_result = metadataManager.removeFile(filename);
    ASSERT_FALSE(remove_result); // false indicates file not found or error
}

// Test printing metadata (no assertions, just ensuring no exceptions)
TEST_F(MetadataManagerTest, PrintMetadata) {
    std::string filename = "testfile4.txt";
    std::vector<std::string> nodes = {"Node7", "Node8", "Node9"};
    // Register nodes before adding file that uses them
    metadataManager.registerNode("Node7", "127.0.0.1", 11007);
    metadataManager.registerNode("Node8", "127.0.0.1", 11008);
    metadataManager.registerNode("Node9", "127.0.0.1", 11009);

    DummyServer s1(11007,1), s2(11008,1), s3(11009,1);
    // int addFile(const std::string& filename, const std::vector<std::string>& preferredNodes, uint32_t mode)
    int add_result = metadataManager.addFile(filename, nodes, 0644); // Using a common octal mode
    ASSERT_EQ(add_result, 0); // 0 indicates success

    ASSERT_NO_THROW(metadataManager.printMetadata());

    s1.stop(); s2.stop(); s3.stop();
}

TEST_F(MetadataManagerTest, SaveLoadMetadataWithModesAndSizes) {
    const std::string filename = "persist_file.txt";
    const uint32_t mode = 0100644; // regular file with 0644 permissions
    const std::string node1 = "NodePersist1";
    const std::string node2 = "NodePersist2";
    const std::string node3 = "NodePersist3";

    metadataManager.registerNode(node1, "127.0.0.1", 1111);
    metadataManager.registerNode(node2, "127.0.0.1", 2222);
    metadataManager.registerNode(node3, "127.0.0.1", 3333);

    DummyServer s1(1111,4); // create + write + two replicate
    DummyServer s2(2222,2); // create + receive
    DummyServer s3(3333,2); // create + receive

    std::vector<std::string> nodes = {node1, node2, node3};
    ASSERT_EQ(metadataManager.addFile(filename, nodes, mode), 0);

    uint64_t written = 0;
    ASSERT_EQ(metadataManager.writeFileData(filename, 0, "hello world", written), 0);
    ASSERT_EQ(written, static_cast<uint64_t>(11));

    const std::string fm_path = "meta_save_test.dat";
    const std::string nr_path = "node_save_test.dat";
    metadataManager.saveMetadata(fm_path, nr_path);

    MetadataManager mm2;
    mm2.loadMetadata(fm_path, nr_path);

    ASSERT_TRUE(mm2.fileExists(filename));
    uint32_t loaded_mode, uid, gid; uint64_t loaded_size;
    ASSERT_EQ(mm2.getFileAttributes(filename, loaded_mode, uid, gid, loaded_size), 0);
    EXPECT_EQ(loaded_mode, mode);
    EXPECT_EQ(loaded_size, static_cast<uint64_t>(11));
    std::vector<std::string> loaded_nodes = mm2.getFileNodes(filename);
    EXPECT_EQ(loaded_nodes, nodes);

    BlockIO bio;
    std::vector<std::byte> bytes;
    for(char c : std::string("hello world")) bytes.push_back(std::byte(c));
    bio.ingest(bytes.data(), bytes.size());
    DigestResult dr = bio.finalize_hashed();
    EXPECT_EQ(mm2.getFileHash(filename), dr.cid);

    std::remove(fm_path.c_str());
    std::remove(nr_path.c_str());

    s1.stop(); s2.stop(); s3.stop();
}

namespace {
class MetadataCheckpointTest : public ::testing::Test {
protected:
  const std::vector<std::string> invalidNames{"", "a|b", "a\rb", "a\nb",
                                              std::string("a\0b", 3)};
  MetadataManager manager;
  std::filesystem::path directory;
  std::string files;
  std::string nodes;

  void SetUp() override {
    char name[] = "metadata-XXXXXX";
    ASSERT_NE(::mkdtemp(name), nullptr);
    directory = name;
    files = (directory / "files").string();
    nodes = (directory / "nodes").string();
    ASSERT_TRUE(std::ofstream(files) << "example|cid|420|13|n1,n2\n");
    ASSERT_TRUE(std::ofstream(nodes) << "n1|127.0.0.1:1001|10|11|1\n");
    manager.loadMetadata(files, nodes);
    // Model an older on-disk generation so premature publication is observable.
    ASSERT_TRUE(std::ofstream(files) << "example|old|420|3|n1\n");
    manager.registerNode("n2", "127.0.0.1", 1002);
    manager.markDirty();
  }

  void TearDown() override {
    if (!directory.empty())
      std::filesystem::remove_all(directory);
  }

  void expectOriginalPair() const {
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(directory),
                            std::filesystem::directory_iterator{}),
              2);
    MetadataManager restored;
    restored.loadMetadata(files, nodes);
    EXPECT_EQ(restored.getFileHash("example"), "old");
    EXPECT_TRUE(restored.isNodeRegistered("n1"));
    EXPECT_FALSE(restored.isNodeRegistered("n2"));
  }
};

TEST_F(MetadataCheckpointTest, RejectsBadFileRowsWithoutPublishingPrefix) {
  for (const auto *row :
       {"bad|a|b|c|d|e\n", "bad|n1,\n", "bad\n", "|n1\n", "bad|0|1\n",
        "bad|0|12x|n1\n", "bad|cid|4294967296|2|n1\n", "bad|cid|0|-1|n1\n",
        "bad|cid|0|18446744073709551616|n1\n", "bad|cid|0|1|n1,,n2\n",
        "good|n2\n", "bad|cid|0|1|n1"}) {
    SCOPED_TRACE(row);
    ASSERT_TRUE(std::ofstream(files) << "good|n1\n" << row);
    EXPECT_THROW(manager.loadMetadata(files, nodes), std::runtime_error);
    EXPECT_FALSE(manager.fileExists("good"));
    EXPECT_EQ(manager.getFileHash("example"), "cid");
    EXPECT_TRUE(manager.isNodeRegistered("n2"));
    EXPECT_TRUE(manager.isDirty());
  }
}

TEST_F(MetadataCheckpointTest, RegistryFailureRollsBackAllFileAttributes) {
  for (const auto *row :
       {"bad|addr|1|2\n", "bad|addr|1|2|3\n", "bad|addr|1|2|1",
        "bad|addr|1x|2|1\n", "n3|addr|1|2|1\n"}) {
    SCOPED_TRACE(row);
    ASSERT_TRUE(std::ofstream(nodes) << "n3|addr|1|2|1\n" << row);
    EXPECT_THROW(manager.loadMetadata(files, nodes), std::runtime_error);
    EXPECT_FALSE(manager.isNodeRegistered("n3"));
    EXPECT_TRUE(manager.isNodeRegistered("n2"));
    EXPECT_EQ(manager.getFileHash("example"), "cid");
    EXPECT_EQ(manager.getFileNodes("example"),
              (std::vector<std::string>{"n1", "n2"}));
    uint32_t mode, uid, gid;
    uint64_t size;
    ASSERT_EQ(manager.getFileAttributes("example", mode, uid, gid, size), 0);
    EXPECT_EQ(mode, 420u);
    EXPECT_EQ(size, 13u);
    EXPECT_TRUE(manager.isDirty());
  }
}

TEST_F(MetadataCheckpointTest, DistinguishesFirstBootFromMissingOrUnsafePeer) {
  std::filesystem::remove(nodes);
  EXPECT_THROW(manager.loadMetadata(files, nodes), std::runtime_error);
  std::filesystem::create_directory(nodes);
  EXPECT_THROW(manager.loadMetadata(files, nodes), std::runtime_error);
  std::filesystem::remove(nodes);
  std::filesystem::create_symlink("files", nodes);
  EXPECT_THROW(manager.loadMetadata(files, nodes), std::runtime_error);
  std::filesystem::remove(nodes);
  std::filesystem::create_hard_link(files, nodes);
  EXPECT_THROW(manager.loadMetadata(files, nodes), std::runtime_error);
  std::filesystem::remove(files);
  EXPECT_THROW(manager.loadMetadata(files, nodes), std::runtime_error);
  std::filesystem::remove(nodes);
  EXPECT_NO_THROW(manager.loadMetadata(files, nodes));
  EXPECT_TRUE(manager.isNodeRegistered("n2"));
  EXPECT_EQ(manager.getFileHash("example"), "cid");
}

TEST_F(MetadataCheckpointTest, RestoresLegacyAndEmptyPairsWithoutStaleHashes) {
  ASSERT_TRUE(std::ofstream(files)
              << "oldest|n1,n2\nlegacy|420|13|n1\n"
              << "current||4294967295|18446744073709551615|\n");
  ASSERT_NO_THROW(manager.loadMetadata(files, nodes));
  EXPECT_FALSE(manager.fileExists("example"));
  EXPECT_EQ(manager.getFileHash("example"), "");
  EXPECT_FALSE(manager.isNodeRegistered("n2"));
  EXPECT_EQ(manager.getFileNodes("oldest"),
            (std::vector<std::string>{"n1", "n2"}));
  uint32_t mode, uid, gid;
  uint64_t size;
  ASSERT_EQ(manager.getFileAttributes("legacy", mode, uid, gid, size), 0);
  EXPECT_EQ(mode, 420u);
  EXPECT_EQ(size, 13u);
  ASSERT_EQ(manager.getFileAttributes("current", mode, uid, gid, size), 0);
  EXPECT_EQ(mode, UINT32_MAX);
  EXPECT_EQ(size, UINT64_MAX);
  std::ofstream(files).close();
  std::ofstream(nodes).close();
  ASSERT_NO_THROW(manager.loadMetadata(files, nodes));
  EXPECT_FALSE(manager.fileExists("legacy"));
  EXPECT_FALSE(manager.isNodeRegistered("n1"));
}

TEST_F(MetadataCheckpointTest, RejectsUnsaveableCreateBeforeReplicaSelection) {
  MetadataManager empty;
  for (const auto &name : invalidNames) {
    SCOPED_TRACE(name);
    EXPECT_EQ(empty.addFile(name, {}, 0644), EINVAL);
    EXPECT_FALSE(empty.fileExists(name));
    EXPECT_FALSE(empty.isDirty());
  }
  EXPECT_EQ(empty.addFile("a,b%7C", {}, 0644), ERR_NO_REPLICA);
}

TEST_F(MetadataCheckpointTest, RejectedRenamePreservesCheckpoint) {
  manager.clearDirty();
  for (const auto &name : invalidNames) {
    SCOPED_TRACE(name);
    ASSERT_EQ(manager.renameFileEntry("example", name), EINVAL);
    EXPECT_FALSE(manager.fileExists(name));
    EXPECT_FALSE(manager.isDirty());
  }
  ASSERT_NO_THROW(manager.saveMetadata(files, nodes));
  MetadataManager restored;
  restored.loadMetadata(files, nodes);
  EXPECT_EQ(restored.getFileNodes("example"),
            (std::vector<std::string>{"n1", "n2"}));
  EXPECT_EQ(restored.getFileHash("example"), "cid");
  uint32_t mode, uid, gid;
  uint64_t size;
  ASSERT_EQ(restored.getFileAttributes("example", mode, uid, gid, size), 0);
  EXPECT_EQ(mode, 420u);
  EXPECT_EQ(size, 13u);
}

TEST_F(MetadataCheckpointTest, KeepsLiteralCommaAndPercentInFileName) {
  ASSERT_EQ(manager.renameFileEntry("example", "a,b%7C"), 0);
  manager.saveMetadata(files, nodes);
  MetadataManager restored;
  restored.loadMetadata(files, nodes);
  EXPECT_FALSE(restored.fileExists("example"));
  EXPECT_EQ(restored.getFileHash("a,b%7C"), "cid");
}

TEST_F(MetadataCheckpointTest, CannotPublishUnrepresentableRegistry) {
  manager.registerNode("bad|id", "127.0.0.1", 1111);
  EXPECT_THROW(manager.saveMetadata(files, nodes), std::runtime_error);
  EXPECT_TRUE(manager.isDirty());
  expectOriginalPair();
}

TEST_F(MetadataCheckpointTest, ReplacementPreservesOpenReadersAndClearsDirty) {
  std::ifstream previous(nodes);
  ASSERT_TRUE(previous);
  ASSERT_NO_THROW(manager.saveMetadata(files, nodes));
  EXPECT_FALSE(manager.isDirty());
  EXPECT_EQ(std::string(std::istreambuf_iterator<char>(previous), {}),
            "n1|127.0.0.1:1001|10|11|1\n");
  MetadataManager restored;
  restored.loadMetadata(files, nodes);
  EXPECT_TRUE(restored.isNodeRegistered("n2"));
  EXPECT_EQ(restored.getFileHash("example"), "cid");
  EXPECT_EQ(restored.getFileNodes("example"),
            (std::vector<std::string>{"n1", "n2"}));
}

TEST_F(MetadataCheckpointTest, FailedRegistryStagingPreservesBothAndRetries) {
  const auto link = directory / "link";
  std::filesystem::create_symlink("nodes", link);
  ASSERT_THROW(manager.saveMetadata(files, link.string()), std::runtime_error);
  EXPECT_TRUE(manager.isDirty());
  EXPECT_TRUE(std::filesystem::is_symlink(link));
  std::filesystem::remove(link);
  expectOriginalPair();
  ASSERT_NO_THROW(manager.saveMetadata(files, nodes));
  EXPECT_FALSE(manager.isDirty());
  MetadataManager restored;
  restored.loadMetadata(files, nodes);
  EXPECT_TRUE(restored.isNodeRegistered("n2"));
}

TEST_F(MetadataCheckpointTest, RejectsAliasedPathsAndMissingDirectory) {
  EXPECT_THROW(
      manager.saveMetadata(files, (directory / "." / "files").string()),
      std::runtime_error);
  EXPECT_THROW(manager.saveMetadata(files + "/missing", nodes),
               std::runtime_error);
  EXPECT_TRUE(manager.isDirty());
  expectOriginalPair();
}

TEST_F(MetadataCheckpointTest, ShortWriteToEitherFileLeavesPairIntact) {
  // Eight bytes interrupts metadata. Thirty-two fits metadata but interrupts
  // the larger registry. Restrict only the child running each save.
  for (rlim_t bytes : {8, 32}) {
    EXPECT_EXIT(
        {
          const auto limit = (rlimit{bytes, bytes});
          if (std::signal(SIGXFSZ, SIG_IGN) == SIG_ERR ||
              ::setrlimit(RLIMIT_FSIZE, &limit) != 0)
            ::_exit(2);
          try {
            manager.saveMetadata(files, nodes);
          } catch (const std::runtime_error &) {
            ::_exit(manager.isDirty() ? 0 : 3);
          }
          ::_exit(1);
        },
        ::testing::ExitedWithCode(0), "");
    expectOriginalPair();
  }
}
} // namespace

TEST_F(MetadataManagerTest, PrimaryWriteFailurePreservesSizeAndHash) {
  const std::string filename = "primary-write.txt";
  const std::vector<std::string> nodes = {"Primary", "Replica1", "Replica2"};
  metadataManager.registerNode(nodes[0], "127.0.0.1", 19001);
  metadataManager.registerNode(nodes[1], "127.0.0.1", 19002);
  metadataManager.registerNode(nodes[2], "127.0.0.1", 19003);
  DummyServer primary(19001, 12,
                      {"File primary-write.txt written successfully.",
                       "Access denied", "Error: Unable to write file.", "",
                       "unexpected reply"},
                      "old");
  DummyServer secondary1(19002, 2), secondary2(19003, 2);

  EXPECT_EQ(metadataManager.addFile(filename, nodes, 0644), 0);
  uint64_t written = 99;
  EXPECT_EQ(metadataManager.writeFileData(filename, 0, "old", written), 0);
  EXPECT_EQ(written, 3u);
  const auto hash = metadataManager.getFileHash(filename);
  EXPECT_FALSE(hash.empty());

  EXPECT_EQ(metadataManager.writeFileData(filename, 4096, "", written), 0);
  EXPECT_EQ(written, 0u);
  for (int expected : {EACCES, EIO, EIO, EIO}) {
    SCOPED_TRACE(expected);
    written = 99;
    EXPECT_EQ(metadataManager.writeFileData(filename, 4096, "new", written),
              expected);
    EXPECT_EQ(written, 0u);
    uint32_t mode = 0, uid = 0, gid = 0;
    uint64_t size = 0;
    EXPECT_EQ(metadataManager.getFileAttributes(filename, mode, uid, gid, size),
              0);
    EXPECT_EQ(size, 3u);
    EXPECT_EQ(metadataManager.getFileHash(filename), hash);
  }
  primary.cancel();
  secondary1.stop();
  secondary2.stop();
  EXPECT_EQ(secondary1.received.back(), MessageType::ReceiveFileCommand);
  EXPECT_EQ(secondary2.received.back(), MessageType::ReceiveFileCommand);
}

TEST_F(MetadataManagerTest, InvalidSecondaryEndpointsPreservePrimaryAck) {
  const std::string filename = "invalid-secondary.txt";
  const std::vector<std::string> nodes = {"Primary", "Replica1", "Replica2"};
  metadataManager.registerNode(nodes[0], "127.0.0.1", 19011);
  metadataManager.registerNode(nodes[1], "127.0.0.1", 19012);
  metadataManager.registerNode(nodes[2], "127.0.0.1", 19013);
  DummyServer primary(19011, 2);
  DummyServer secondary1(19012, 1), secondary2(19013, 1);
  EXPECT_EQ(metadataManager.addFile(filename, nodes, 0644), 0);
  secondary1.stop();
  secondary2.stop();

  // Simulate invalid addresses in the registry after the file was created.
  metadataManager.registerNode(nodes[1], "127.0.0.1:bad-port", 19012);
  metadataManager.registerNode(nodes[2], "127.0.0.1", 65536);

  uint64_t written = 0;
  EXPECT_NO_THROW(
      EXPECT_EQ(metadataManager.writeFileData(filename, 4, "new", written), 0));
  primary.stop();

  EXPECT_EQ(written, 3u);
  uint32_t mode = 0, uid = 0, gid = 0;
  uint64_t size = 0;
  EXPECT_EQ(metadataManager.getFileAttributes(filename, mode, uid, gid, size),
            0);
  EXPECT_EQ(size, 7u);
  EXPECT_FALSE(metadataManager.getFileHash(filename).empty());
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[0]), NodeState::ALIVE);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[1]), NodeState::SUSPECT);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[2]), NodeState::SUSPECT);
}

TEST_F(MetadataManagerTest, ReadFailoverSkipsInvalidReplicaEndpoints) {
  const std::string filename = "read-failover.txt";
  const std::string content = "acknowledged bytes";
  const std::vector<std::string> nodes = {"Primary", "Replica1", "Replica2"};
  metadataManager.registerNode(nodes[0], "127.0.0.1", 19021);
  metadataManager.registerNode(nodes[1], "127.0.0.1", 19022);
  metadataManager.registerNode(nodes[2], "127.0.0.1", 19023);
  DummyServer primary(19021, 4), secondary1(19022, 2);
  DummyServer secondary2(19023, 3, {}, content);
  EXPECT_EQ(metadataManager.addFile(filename, nodes, 0644), 0);

  uint64_t written = 0;
  EXPECT_EQ(metadataManager.writeFileData(filename, 0, content, written), 0);
  EXPECT_EQ(written, content.size());
  primary.stop();
  secondary1.stop();
  metadataManager.registerNode(nodes[1], "127.0.0.1:bad-port", 19022);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[1]), NodeState::ALIVE);

  std::string data;
  uint64_t bytesRead = 0;
  EXPECT_NO_THROW(EXPECT_EQ(metadataManager.readFileData(
                                filename, 0, content.size(), data, bytesRead),
                            0));
  secondary2.cancel();
  EXPECT_EQ(bytesRead, content.size());
  EXPECT_EQ(data, content);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[1]), NodeState::SUSPECT);
  EXPECT_EQ(secondary2.received,
            (std::vector<MessageType>{MessageType::WriteFile,
                                      MessageType::ReceiveFileCommand,
                                      MessageType::ReadReplica}));

  metadataManager.registerNode(nodes[2], "127.0.0.1", 65536);
  EXPECT_NO_THROW(EXPECT_EQ(metadataManager.readFileData(
                                filename, 0, content.size(), data, bytesRead),
                            EIO));
}

TEST_F(MetadataManagerTest, ReadSkipsStaleReplicasBeforeSlicing) {
  const std::string content("ack\0|%\nbytes\xff", 13);
  const std::vector<std::string> nodes = {"Primary", "Stale", "Current"};
  for (const auto &stale :
       std::vector<std::string>{"", content.substr(0, 5),
                                content.substr(0, 12) + "!", content + "!"}) {
    SCOPED_TRACE(stale.size());
    MetadataManager manager;
    for (int i = 0; i < 3; ++i)
      manager.registerNode(nodes[i], "127.0.0.1", 19040 + i);
    DummyServer primary(19040, 6, {}, {}, {}, "EIO");
    DummyServer old(19041, 4, {}, stale);
    DummyServer current(19042, 4, {}, content);
    EXPECT_EQ(manager.addFile("binary", nodes, 0644), 0);
    uint64_t count = 0;
    EXPECT_EQ(manager.writeFileData("binary", 0, content, count), 0);
    EXPECT_EQ(count, content.size());

    std::string data;
    EXPECT_EQ(manager.readFileData("binary", 1, 4, data, count), 0);
    EXPECT_EQ(data, content.substr(1, 4));
    EXPECT_EQ(count, 4u);
    EXPECT_EQ(manager.getNodeHealthState("Stale"), NodeState::SUSPECT);
    EXPECT_EQ(manager.readFileData("binary", 0, 99, data, count), 0);
    primary.cancel();
    old.cancel();
    current.cancel();
    EXPECT_EQ(data, content);
    EXPECT_EQ(count, content.size());
    EXPECT_EQ(current.received.size(), 4u);
  }
}

TEST_F(MetadataManagerTest, CopyErrorsAndStaleReadsDoNotConfirmReplicas) {
  const std::vector<std::string> nodes = {"Primary", "Failed", "Unknown"};
  for (int i = 0; i < 3; ++i)
    metadataManager.registerNode(nodes[i], "127.0.0.1", 19043 + i);
  DummyServer primary(19043, 5, {}, "old");
  DummyServer failed(19044, 3, {}, "bad", {}, "OK", "EIO");
  DummyServer unknown(19045, 3, {}, "", {}, "OK", "unexpected");
  EXPECT_EQ(metadataManager.addFile("lost", nodes, 0644), 0);
  uint64_t count = 0;
  EXPECT_EQ(metadataManager.writeFileData("lost", 0, "new", count), 0);
  EXPECT_EQ(count, 3u);
  EXPECT_EQ(metadataManager.getNodeHealthState("Failed"), NodeState::SUSPECT);
  EXPECT_EQ(metadataManager.getNodeHealthState("Unknown"), NodeState::SUSPECT);
  std::string data = "prior";
  EXPECT_EQ(metadataManager.readFileData("lost", 0, 3, data, count), EIO);
  primary.cancel();
  failed.cancel();
  unknown.cancel();
  EXPECT_EQ(count, 0u);
  EXPECT_TRUE(data.empty());
}

TEST_F(MetadataManagerTest, PartialWriteVerifiesUntouchedBytesOnFailover) {
  const std::vector<std::string> nodes = {"Primary", "Stale", "Current"};
  for (int i = 0; i < 3; ++i)
    metadataManager.registerNode(nodes[i], "127.0.0.1", 19046 + i);
  DummyServer primary(19046, 9, {}, "abcde");
  DummyServer old(19047, 4, {}, "xBCde");
  DummyServer current(19048, 4, {}, "aBCde");
  EXPECT_EQ(metadataManager.addFile("partial", nodes, 0644), 0);
  uint64_t count = 0;
  EXPECT_EQ(metadataManager.writeFileData("partial", 0, "abcde", count), 0);
  EXPECT_EQ(metadataManager.writeFileData("partial", 1, "BC", count), 0);
  EXPECT_EQ(count, 2u);
  std::string data;
  EXPECT_EQ(metadataManager.readFileData("partial", 0, 5, data, count), 0);
  primary.cancel();
  old.cancel();
  current.cancel();
  EXPECT_EQ(data, "aBCde");
  EXPECT_EQ(count, 5u);
  EXPECT_EQ(metadataManager.getNodeHealthState("Primary"), NodeState::SUSPECT);
  EXPECT_EQ(metadataManager.getNodeHealthState("Stale"), NodeState::SUSPECT);
}

TEST_F(MetadataManagerTest, RejectsStalePrimaryBeforePartialWrite) {
  const std::vector<std::string> nodes = {"Primary", "Second", "Third"};
  for (int i = 0; i < 3; ++i)
    metadataManager.registerNode(nodes[i], "127.0.0.1", 19049 + i);
  DummyServer primary(19049, 9, {}, "BAD");
  DummyServer second(19050, 3), third(19051, 3);
  EXPECT_EQ(metadataManager.addFile("unchanged", nodes, 0644), 0);
  uint64_t count = 0;
  EXPECT_EQ(metadataManager.writeFileData("unchanged", 0, "abc", count), 0);
  const auto cid = metadataManager.getFileHash("unchanged");
  EXPECT_EQ(metadataManager.writeFileData("unchanged", 1, "z", count), EIO);
  EXPECT_EQ(count, 0u);
  EXPECT_EQ(metadataManager.writeFileData(
                "unchanged", std::numeric_limits<uint32_t>::max(), "z", count),
            EFBIG);
  EXPECT_EQ(count, 0u);
  EXPECT_EQ(metadataManager.getFileHash("unchanged"), cid);
  primary.cancel();
  second.cancel();
  third.cancel();
  ASSERT_EQ(primary.received.size(), 5u);
  EXPECT_EQ(primary.received.back(), MessageType::ReadReplica);
}

TEST_F(MetadataManagerTest, PreallocatedHoleMatchesWholeFileCid) {
  const std::vector<std::string> nodes = {"Primary", "Stale", "Current"};
  for (int i = 0; i < 3; ++i)
    metadataManager.registerNode(nodes[i], "127.0.0.1", 19052 + i);
  DummyServer primary(19052, 12, {}, "abc");
  DummyServer old(19053, 5, {}, "abc");
  std::string stored = "abc";
  stored.resize(4101, '\0');
  stored += "z";
  DummyServer current(19054, 5, {}, stored);
  EXPECT_EQ(metadataManager.addFile("sparse", nodes, 0644), 0);
  uint64_t count = 0;
  EXPECT_EQ(metadataManager.writeFileData("sparse", 0, "abc", count), 0);
  EXPECT_EQ(metadataManager.truncateFile("sparse", 4110), 0);
  std::string data;
  EXPECT_EQ(metadataManager.readFileData("sparse", 4100, 10, data, count), 0);
  EXPECT_EQ(data, std::string(10, '\0'));
  EXPECT_EQ(metadataManager.writeFileData("sparse", 4101, "z", count), 0);
  EXPECT_EQ(count, 1u);
  EXPECT_EQ(metadataManager.readFileData("sparse", 0, 5000, data, count), 0);
  primary.cancel();
  old.cancel();
  current.cancel();
  stored.resize(4110, '\0');
  EXPECT_EQ(data, stored);
  EXPECT_EQ(count, stored.size());
  BlockIO bio;
  bio.ingest(reinterpret_cast<const std::byte *>(stored.data()), stored.size());
  EXPECT_EQ(metadataManager.getFileHash("sparse"), bio.finalize_hashed().cid);
}

TEST_F(MetadataManagerTest, HashlessSnapshotCannotVerifySecondary) {
  const std::string files = "hashless-files.txt",
                    registry = "hashless-nodes.txt";
  std::ofstream(files) << "legacy|420|3|Primary,Second\n";
  std::ofstream(registry) << "Primary|127.0.0.1:19055|1|1|1\n"
                          << "Second|127.0.0.1:19056|1|1|1\n";
  metadataManager.loadMetadata(files, registry);
  std::remove(files.c_str());
  std::remove(registry.c_str());
  DummyServer primary(19055, 1, {}, "ab");
  DummyServer second(19056, 1, {}, "xyz");
  std::string data;
  uint64_t count = 99;
  EXPECT_EQ(metadataManager.readFileData("legacy", 0, 3, data, count), EIO);
  primary.cancel();
  second.cancel();
  EXPECT_TRUE(second.received.empty());
  EXPECT_TRUE(data.empty());
  EXPECT_EQ(count, 0u);
  DummyServer matching(19055, 1, {}, "abc");
  EXPECT_EQ(metadataManager.readFileData("legacy", 0, 3, data, count), 0);
  matching.cancel();
  EXPECT_EQ(data, "abc");
}

TEST_F(MetadataManagerTest, ReadFailoverSkipsIncompleteReplies) {
  const std::string filename = "incomplete-read.txt";
  const std::string content("ack\0bytes", 9);
  const std::vector<std::string> nodes = {"Primary", "Replica1", "Replica2"};
  metadataManager.registerNode(nodes[0], "127.0.0.1", 19024);
  metadataManager.registerNode(nodes[1], "127.0.0.1", 19025);
  metadataManager.registerNode(nodes[2], "127.0.0.1", 19026);

  // The primary closes mid-header. The first replica advertises two bytes,
  // sends one and closes. The final replica serves the acknowledged bytes.
  DummyServer primary(19024, 5, {}, {}, std::string("\0\0", 2));
  DummyServer secondary1(19025, 3, {}, {}, std::string{0, 0, 0, 2, 'a'});
  DummyServer secondary2(19026, 3, {}, content);
  EXPECT_EQ(metadataManager.addFile(filename, nodes, 0644), 0);
  uint64_t written = 0;
  EXPECT_EQ(metadataManager.writeFileData(filename, 0, content, written), 0);
  EXPECT_EQ(written, content.size());

  std::string data;
  uint64_t bytesRead = 0;
  EXPECT_EQ(metadataManager.readFileData(filename, 0, content.size(), data,
                                         bytesRead),
            0);
  primary.cancel();
  secondary1.cancel();
  secondary2.cancel();

  EXPECT_EQ(data, content);
  EXPECT_EQ(bytesRead, content.size());
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[0]), NodeState::SUSPECT);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[1]), NodeState::SUSPECT);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[2]), NodeState::ALIVE);
}

TEST_F(MetadataManagerTest, ReadRetriesMissingReplicasBeforeBinarySuccess) {
  const std::string filename = "missing-replica.txt";
  const std::string content("ack\0|%\nbytes", 12);
  const std::vector<std::string> nodes = {"Primary", "Replica1", "Replica2"};
  metadataManager.registerNode(nodes[0], "127.0.0.1", 19030);
  metadataManager.registerNode(nodes[1], "127.0.0.1", 19031);
  metadataManager.registerNode(nodes[2], "127.0.0.1", 19032);

  DummyServer primary(19030, 5, {}, {}, {}, "ENOENT");
  DummyServer legacy(19031, 4, {}, "Error: File not found.", {},
                     "Unknown request type.");
  DummyServer healthy(19032, 3, {}, content);
  EXPECT_EQ(metadataManager.addFile(filename, nodes, 0644), 0);
  uint64_t written = 0;
  EXPECT_EQ(metadataManager.writeFileData(filename, 0, content, written), 0);
  EXPECT_EQ(written, content.size());

  std::string data;
  uint64_t count = 0;
  EXPECT_EQ(metadataManager.readFileData(filename, 0, 100, data, count), 0);
  primary.cancel();
  legacy.cancel();
  healthy.cancel();
  EXPECT_EQ(data, content);
  EXPECT_EQ(count, written);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[0]), NodeState::SUSPECT);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[1]), NodeState::SUSPECT);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[2]), NodeState::ALIVE);
}

TEST_F(MetadataManagerTest, ReadPreservesLiteralErrorTextAndEof) {
  const std::string filename = "literal.txt";
  const std::string content = "Error: File not found.";
  const std::vector<std::string> nodes = {"Primary", "Replica1", "Replica2"};
  metadataManager.registerNode(nodes[0], "127.0.0.1", 19033);
  metadataManager.registerNode(nodes[1], "127.0.0.1", 19034);
  metadataManager.registerNode(nodes[2], "127.0.0.1", 19035);
  DummyServer primary(19033, 6, {}, content);
  DummyServer second(19034, 2), third(19035, 2);
  EXPECT_EQ(metadataManager.addFile(filename, nodes, 0644), 0);
  uint64_t written = 0;
  EXPECT_EQ(metadataManager.writeFileData(filename, 0, content, written), 0);
  EXPECT_EQ(written, content.size());

  std::string data;
  uint64_t count = 0;
  EXPECT_EQ(metadataManager.readFileData(filename, 0, 100, data, count), 0);
  EXPECT_EQ(data, content);
  EXPECT_EQ(count, written);
  EXPECT_EQ(metadataManager.readFileData(filename, written, 1, data, count), 0);
  primary.cancel();
  second.cancel();
  third.cancel();
  EXPECT_TRUE(data.empty());
  EXPECT_EQ(count, 0u);
}

TEST_F(MetadataManagerTest, ReadFailsWhenEveryReplicaReportsAnError) {
  const std::string filename = "lost.txt";
  const std::vector<std::string> nodes = {"Primary", "Replica1", "Replica2"};
  metadataManager.registerNode(nodes[0], "127.0.0.1", 19036);
  metadataManager.registerNode(nodes[1], "127.0.0.1", 19037);
  metadataManager.registerNode(nodes[2], "127.0.0.1", 19038);
  DummyServer primary(19036, 2, {}, {}, {}, "ENOENT");
  DummyServer second(19037, 2, {}, {}, {}, "EIO");
  DummyServer third(19038, 3, {}, "Access denied", {}, "Unknown request type.");
  EXPECT_EQ(metadataManager.addFile(filename, nodes, 0644), 0);

  std::string data;
  uint64_t count = 0;
  EXPECT_EQ(metadataManager.readFileData(filename, 0, 100, data, count), EIO);
  primary.cancel();
  second.cancel();
  third.cancel();
  EXPECT_TRUE(data.empty());
  EXPECT_EQ(count, 0u);
  for (const auto &node : nodes)
    EXPECT_EQ(metadataManager.getNodeHealthState(node), NodeState::SUSPECT);
}

TEST_F(MetadataManagerTest, ReadAcceptsCompleteEmptyReply) {
  const std::string filename = "empty-read.txt";
  const std::vector<std::string> nodes = {"Primary", "Replica1", "Replica2"};
  metadataManager.registerNode(nodes[0], "127.0.0.1", 19027);
  metadataManager.registerNode(nodes[1], "127.0.0.1", 19028);
  metadataManager.registerNode(nodes[2], "127.0.0.1", 19029);
  DummyServer primary(19027, 2);
  DummyServer secondary1(19028, 2, {}, "unexpected fallback");
  DummyServer secondary2(19029, 1);
  EXPECT_EQ(metadataManager.addFile(filename, nodes, 0644), 0);

  std::string data = "unset";
  uint64_t bytesRead = 1;
  EXPECT_EQ(metadataManager.readFileData(filename, 0, 1, data, bytesRead), 0);
  primary.cancel();
  secondary1.cancel();
  secondary2.cancel();
  EXPECT_TRUE(data.empty());
  EXPECT_EQ(bytesRead, 0u);
  EXPECT_EQ(metadataManager.getNodeHealthState(nodes[0]), NodeState::ALIVE);
  EXPECT_EQ(secondary1.received,
            (std::vector<MessageType>{MessageType::WriteFile}));
}

TEST_F(MetadataManagerTest, LoadNodeRegistrySkipsOutOfRangeTimestamps) {
  struct SnapshotFiles {
    const char *metadata = "range_test_metadata.dat";
    const char *registry = "range_test_registry.dat";

    ~SnapshotFiles() {
      std::remove(metadata);
      std::remove(registry);
    }
  } files;

  {
    std::ofstream metadata(files.metadata);
    ASSERT_TRUE(metadata);
    std::ofstream registry(files.registry);
    ASSERT_TRUE(registry);
    const std::string aboveMax =
        std::to_string(std::numeric_limits<long>::max()) + "0";
    const std::string belowMin =
        std::to_string(std::numeric_limits<long>::min()) + "0";
    const auto writeRecord = [&](const char *id, const std::string &registered,
                                 const std::string &heartbeat) {
      registry << id << METADATA_SEPARATOR << "127.0.0.1:1234"
               << METADATA_SEPARATOR << registered << METADATA_SEPARATOR
               << heartbeat << METADATA_SEPARATOR << "1\n";
    };
    writeRecord("Before", "1", "2");
    writeRecord("InvalidRegistration", aboveMax, "2");
    writeRecord("InvalidHeartbeat", "1", belowMin);
    writeRecord("After", "3", "4");
    registry.close();
    ASSERT_TRUE(registry);
  }

  ASSERT_NO_THROW(metadataManager.loadMetadata(files.metadata, files.registry));
  EXPECT_TRUE(metadataManager.isNodeRegistered("Before"));
  EXPECT_FALSE(metadataManager.isNodeRegistered("InvalidRegistration"));
  EXPECT_FALSE(metadataManager.isNodeRegistered("InvalidHeartbeat"));
  ASSERT_TRUE(metadataManager.isNodeRegistered("After"));
  const auto last = metadataManager.getNodeInfo("After");
  EXPECT_EQ(last.registrationTime, 3);
  EXPECT_EQ(last.lastHeartbeat, 4);
  EXPECT_TRUE(last.isAlive);
}

TEST_F(MetadataManagerTest, InsufficientNodesAddFileFails) {
    metadataManager.registerNode("Node1", "127.0.0.1", 11001);
    metadataManager.registerNode("Node2", "127.0.0.1", 11002);
    std::vector<std::string> nodes = {"Node1", "Node2"};
    int res = metadataManager.addFile("insuff.txt", nodes, 0644);
    EXPECT_EQ(res, ERR_NO_REPLICA);
    EXPECT_FALSE(metadataManager.fileExists("insuff.txt"));
}

TEST_F(MetadataManagerTest, ZeroReplicaFails) {
    metadataManager.registerNode("A", "127.0.0.1", 13001);
    metadataManager.registerNode("B", "127.0.0.1", 13002);
    metadataManager.registerNode("C", "127.0.0.1", 13003);
    std::vector<std::string> nodes = {"A","B","C"};
    int res = metadataManager.addFile("zero.txt", nodes, 0644);
    EXPECT_EQ(res, ERR_NO_REPLICA);
    EXPECT_FALSE(metadataManager.fileExists("zero.txt"));
}

TEST_F(MetadataManagerTest, CreateRequiresCompleteMatchingReplies) {
  for (const std::string reply :
       {"Access denied", "", "File other created successfully.",
        "File denied (already exists) processed successfully.", "partial"}) {
    SCOPED_TRACE(reply);
    MetadataManager manager;
    const auto respond = [&](auto &server, auto conn, const Message &) {
      if (reply != "partial") {
        server.Send(reply, conn);
        return;
      }
      // Advertise one more byte than the entire success string, then close.
      const std::string payload = "File denied created successfully.";
      const auto size = htonl(payload.size() + 1);
      const std::string frame =
          std::string(reinterpret_cast<const char *>(&size), sizeof(size)) +
          payload;
      EXPECT_EQ(::send(conn.clientSocket, frame.data(), frame.size(), 0),
                static_cast<ssize_t>(frame.size()));
    };
    DummyServer peer(14004, 2, respond);
    manager.registerNode("A", "127.0.0.1", 14004);
    manager.clearDirty();
    EXPECT_EQ(manager.addFile("denied", {"A"}, 0644), ERR_NO_REPLICA);
    peer.cancel();
    EXPECT_EQ(peer.received,
              (std::vector<MessageType>{MessageType::WriteFile}));
    EXPECT_EQ(manager.getNodeHealthState("A"), NodeState::SUSPECT);
    EXPECT_FALSE(manager.fileExists("denied"));
    EXPECT_FALSE(manager.isDirty());
  }
}

TEST_F(MetadataManagerTest, CreateRechecksRegistrationAndRollbackReply) {
  metadataManager.registerNode("A", "127.0.0.1", 14005);
  metadataManager.registerNode("B", "127.0.0.1", 14006);
  metadataManager.registerNode("C", "127.0.0.1", 14007);
  const auto respond = [&](auto &server, auto conn, const Message &msg) {
    if (msg._Type == MessageType::WriteFile) {
      metadataManager.registerNode("A", "127.0.0.1", 14008);
      server.Send("File moved created successfully.", conn);
    } else {
      server.Send("Access denied", conn);
    }
  };
  DummyServer a(14005, 3), b(14006, 3);
  DummyServer c(14007, 3, respond);
  EXPECT_EQ(metadataManager.addFile("moved", {"A", "B", "C"}, 0644),
            ERR_INSUFFICIENT_REPLICA);
  a.cancel();
  b.cancel();
  c.cancel();
  EXPECT_FALSE(metadataManager.fileExists("moved"));
  for (auto *peer : {&a, &b, &c})
    EXPECT_EQ(peer->received,
              (std::vector<MessageType>{MessageType::WriteFile,
                                        MessageType::DeleteFile}));
  EXPECT_EQ(metadataManager.getNodeHealthState("C"), NodeState::SUSPECT);
}

TEST_F(MetadataManagerTest, CreateCountsDistinctEndpointsOnce) {
  metadataManager.registerNode("A", "127.0.0.1", 14009);
  metadataManager.registerNode("alias", "127.0.0.1", 14009);
  metadataManager.registerNode("B", "127.0.0.1", 14010);
  metadataManager.registerNode("C", "127.0.0.1", 14011);
  DummyServer a(14009, 5), b(14010, 5), c(14011, 5);
  metadataManager.clearDirty();
  const auto create = [&] {
    return metadataManager.addFile("race", {"A", "alias", "B", "C"}, 0644);
  };
  auto other = std::async(std::launch::async, create);
  const auto first = create();
  const auto second = other.get();
  a.cancel();
  b.cancel();
  c.cancel();
  EXPECT_TRUE((first == 0 && second == EEXIST) ||
              (second == 0 && first == EEXIST));
  EXPECT_TRUE(metadataManager.isDirty());
  EXPECT_EQ(metadataManager.getFileNodes("race"),
            (std::vector<std::string>{"A", "B", "C"}));
  for (auto *peer : {&a, &b, &c})
    EXPECT_EQ(peer->received,
              (std::vector<MessageType>{MessageType::WriteFile}));
}

TEST_F(MetadataManagerTest, CreateRejectsMalformedEndpoint) {
  metadataManager.registerNode("bad", "127.0.0.1:invalid", 14012);
  EXPECT_EQ(metadataManager.addFile("bad", {"bad"}, 0644), ERR_NO_REPLICA);
  EXPECT_FALSE(metadataManager.fileExists("bad"));
  EXPECT_EQ(metadataManager.getNodeHealthState("bad"), NodeState::SUSPECT);
}

TEST_F(MetadataManagerTest, RollbackOnPartial) {
    metadataManager.registerNode("A", "127.0.0.1", 14001);
    metadataManager.registerNode("B", "127.0.0.1", 14002);
    metadataManager.registerNode("C", "127.0.0.1", 14003);
    DummyServer sa(14001,2); // create then delete
    std::vector<std::string> nodes = {"A","B","C"};
    int res = metadataManager.addFile("part.txt", nodes, 0644);
    EXPECT_EQ(res, ERR_INSUFFICIENT_REPLICA);
    EXPECT_FALSE(metadataManager.fileExists("part.txt"));
    sa.stop();
    ASSERT_EQ(sa.received.size(), 2u);
    EXPECT_EQ(sa.received[0], MessageType::WriteFile);
    EXPECT_EQ(sa.received[1], MessageType::DeleteFile);
}

TEST_F(MetadataManagerTest, NodeHealthCacheMarksFailures) {
    metadataManager.registerNode("A", "127.0.0.1", 15001);
    metadataManager.registerNode("B", "127.0.0.1", 15002);
    metadataManager.registerNode("C", "127.0.0.1", 15003);

    DummyServer sb(15002,2), sc(15003,2); // A has no server -> fails
    std::vector<std::string> nodes = {"A","B","C"};

    int res = metadataManager.addFile("health.txt", nodes, 0644);
    EXPECT_EQ(res, ERR_INSUFFICIENT_REPLICA);
    EXPECT_EQ(metadataManager.getNodeHealthState("A"), NodeState::SUSPECT);
    EXPECT_EQ(metadataManager.getNodeHealthState("B"), NodeState::ALIVE);

    sb.stop();
    sc.stop();
}

TEST(NodeHealthCache, FailureEscalation) {
    NodeHealthCache cache(2, 3, std::chrono::seconds(1));
    cache.recordFailure("X");
    cache.recordFailure("X");
    EXPECT_EQ(cache.state("X"), NodeState::DEAD);
}

TEST(NodeHealthCache, RecordsFailureMetric) {
    MetricsRegistry::instance().reset();
    NodeHealthCache cache(1, 1, std::chrono::seconds(0));
    cache.recordFailure("N1");
    std::string metrics = MetricsRegistry::instance().toPrometheus();
    EXPECT_NE(metrics.find("simplidfs_replication_failures{node=\"N1\"} 1"),
              std::string::npos);
}

TEST_F(MetadataManagerTest, ApplySnapshotDeltaAddsFile) {
    metadataManager.registerNode("A", "127.0.0.1", 16001);
    metadataManager.registerNode("B", "127.0.0.1", 16002);
    metadataManager.registerNode("C", "127.0.0.1", 16003);

    // applySnapshotDelta internally calls addFile, which replicates the new
    // file across all healthy nodes. Each server should therefore receive a
    // single WriteFile request.
    DummyServer sa(16001,1), sb(16002,1), sc(16003,1);

    std::string delta = "Added: delta.txt\n";
    bool changed = metadataManager.applySnapshotDelta("A", delta);
    EXPECT_TRUE(changed);
    EXPECT_TRUE(metadataManager.fileExists("delta.txt"));

    sa.stop(); sb.stop(); sc.stop();
}

TEST_F(MetadataManagerTest, ReadFileDataReturnsWrittenContent) {
    const std::string filename = "readback.txt";
    const uint32_t mode = 0100644;
    const std::string node1 = "NodeRead1";
    const std::string node2 = "NodeRead2";
    const std::string node3 = "NodeRead3";

    metadataManager.registerNode(node1, "127.0.0.1", 17001);
    metadataManager.registerNode(node2, "127.0.0.1", 17002);
    metadataManager.registerNode(node3, "127.0.0.1", 17003);

    // Older nodes reject ReadReplica and serve the original raw ReadFile.
    DummyServer s1(17001, 6, {}, "hello world", {}, "Unknown request type.");
    DummyServer s2(17002,2), s3(17003,2);

    std::vector<std::string> nodes = {node1, node2, node3};
    ASSERT_EQ(metadataManager.addFile(filename, nodes, mode), 0);

    uint64_t written = 0;
    ASSERT_EQ(metadataManager.writeFileData(filename, 0, "hello world", written), 0);
    ASSERT_EQ(written, static_cast<uint64_t>(11));

    std::string out;
    uint64_t read = 0;
    ASSERT_EQ(metadataManager.readFileData(filename, 0, 5, out, read), 0);
    EXPECT_EQ(read, 5u);
    EXPECT_EQ(out, "hello");

    s1.cancel();
    s2.cancel();
    s3.cancel();
    ASSERT_EQ(s1.received.size(), 6u);
    EXPECT_EQ(s1.received[4], MessageType::ReadReplica);
    EXPECT_EQ(s1.received[5], MessageType::ReadFile);
}

TEST_F(MetadataManagerTest, ShrinkPreservesBinaryPrefixAndEofAfterReload) {
  const std::string original("ack\0|%\nbytes\xff", 13);
  const std::vector<std::string> nodes = {"Primary", "Second", "Third"};
  struct Case {
    size_t length;
    bool viaOpen;
  };
  for (const auto &[length, viaOpen] :
       {Case{5, false}, Case{0, false}, Case{0, true}}) {
    SCOPED_TRACE(length);
    SCOPED_TRACE(viaOpen);
    MetadataManager manager;
    for (int i = 0; i < 3; ++i)
      manager.registerNode(nodes[i], "127.0.0.1", 19060 + i);
    DummyServer primary(19060, 12, {}, original);
    DummyServer second(19061, 8, {}, original);
    DummyServer third(19062, 8, {}, original);
    EXPECT_EQ(manager.addFile("small", nodes, 0644), 0);
    uint64_t count = 0;
    EXPECT_EQ(manager.writeFileData("small", 0, original, count), 0);
    EXPECT_EQ(count, original.size());
    const auto prefix = original.substr(0, length);
    manager.clearDirty();
    const auto error = viaOpen ? manager.openFile("small", O_WRONLY | O_TRUNC)
                               : manager.truncateFile("small", prefix.size());
    EXPECT_EQ(error, 0);
    EXPECT_TRUE(manager.isDirty());
    BlockIO hash;
    hash.ingest(reinterpret_cast<const std::byte *>(prefix.data()),
                prefix.size());
    EXPECT_EQ(manager.getFileHash("small"), hash.finalize_hashed().cid);
    std::string data;
    EXPECT_EQ(manager.readFileData("small", 0, 99, data, count), 0);
    EXPECT_EQ(data, prefix);
    EXPECT_EQ(count, prefix.size());
    manager.saveMetadata("shrink-files.txt", "shrink-nodes.txt");
    MetadataManager restored;
    restored.loadMetadata("shrink-files.txt", "shrink-nodes.txt");
    std::remove("shrink-files.txt");
    std::remove("shrink-nodes.txt");
    EXPECT_EQ(restored.getFileHash("small"), manager.getFileHash("small"));
    primary.cancel();
    EXPECT_EQ(restored.readFileData("small", 0, 99, data, count), 0);
    EXPECT_EQ(data, prefix);
    EXPECT_EQ(count, prefix.size());
    EXPECT_EQ(restored.readFileData("small", prefix.size(), 99, data, count),
              0);
    EXPECT_TRUE(data.empty());
    EXPECT_EQ(count, 0u);
    second.cancel();
    third.cancel();
    ASSERT_FALSE(third.received.empty());
    EXPECT_EQ(third.received.back(), MessageType::TruncateFile);
  }
}

TEST_F(MetadataManagerTest, ShrinkRejectsUnconfirmedPrimary) {
  const std::vector<std::string> nodes = {"Primary", "Second", "Third"};
  for (const auto *reply :
       {"EIO", "Unknown request type.", "Access denied", ""}) {
    SCOPED_TRACE(reply);
    MetadataManager manager;
    for (int i = 0; i < 3; ++i)
      manager.registerNode(nodes[i], "127.0.0.1", 19063 + i);
    DummyServer primary(19063, 9, {}, "abc", {}, "OK",
                        "Receive command processed.", reply);
    DummyServer second(19064, 5), third(19065, 5);
    EXPECT_EQ(manager.addFile("unchanged", nodes, 0644), 0);
    uint64_t count = 0;
    EXPECT_EQ(manager.writeFileData("unchanged", 0, "abc", count), 0);
    const auto cid = manager.getFileHash("unchanged");
    manager.clearDirty();
    EXPECT_EQ(manager.truncateFile("unchanged", 1),
              std::string(reply) == "Access denied" ? EACCES : EIO);
    EXPECT_FALSE(manager.isDirty());
    EXPECT_EQ(manager.getFileHash("unchanged"), cid);
    std::string data;
    EXPECT_EQ(manager.readFileData("unchanged", 0, 3, data, count), 0);
    EXPECT_EQ(data, "abc");
    primary.cancel();
    second.cancel();
    third.cancel();
    EXPECT_EQ(second.received.size(), 2u);
    EXPECT_EQ(third.received.size(), 2u);
  }
}

TEST_F(MetadataManagerTest, ShrinkRequiresVerifiedSourceAndSkipsFailedCopy) {
  const std::vector<std::string> nodes = {"Primary", "Second", "Third"};
  for (bool current : {false, true}) {
    MetadataManager manager;
    for (int i = 0; i < 3; ++i)
      manager.registerNode(nodes[i], "127.0.0.1", 19066 + i);
    DummyServer primary(19066, 9, {}, "bad");
    DummyServer second(19067, 8, {}, "old", {}, "OK",
                       "Receive command processed.", "EIO");
    DummyServer third(19068, 8, {}, current ? "abc" : "ab!");
    EXPECT_EQ(manager.addFile("verified", nodes, 0644), 0);
    uint64_t count = 0;
    EXPECT_EQ(manager.writeFileData("verified", 0, "abc", count), 0);
    const auto cid = manager.getFileHash("verified");
    EXPECT_EQ(manager.truncateFile("verified", 2), current ? 0 : EIO);
    primary.cancel();
    if (current) {
      // Both the stale source and the rejected replacement count as failures.
      EXPECT_EQ(manager.getNodeHealthState("Second"), NodeState::DEAD);
      std::string data;
      EXPECT_EQ(manager.readFileData("verified", 0, 99, data, count), 0);
      EXPECT_EQ(data, "ab");
    } else {
      EXPECT_EQ(manager.getFileHash("verified"), cid);
      EXPECT_EQ(primary.received.size(), 5u);
    }
    second.cancel();
    third.cancel();
  }
}

TEST_F(MetadataManagerTest, TruncateFileUpdatesSize) {
    std::string filename = "trunc.txt";
    const std::string n1 = "NodeT1";
    const std::string n2 = "NodeT2";
    const std::string n3 = "NodeT3";
    metadataManager.registerNode(n1, "127.0.0.1", 18001);
    metadataManager.registerNode(n2, "127.0.0.1", 18002);
    metadataManager.registerNode(n3, "127.0.0.1", 18003);
    DummyServer s1(18001,1), s2(18002,1), s3(18003,1);

    ASSERT_EQ(metadataManager.addFile(filename, {n1, n2, n3}, 0644), 0);
    ASSERT_EQ(metadataManager.truncateFile(filename, 4096), 0);

    uint32_t mode, uid, gid; uint64_t size;
    ASSERT_EQ(metadataManager.getFileAttributes(filename, mode, uid, gid, size), 0);
    EXPECT_EQ(size, static_cast<uint64_t>(4096));

    s1.stop();
    s2.stop();
    s3.stop();
}

namespace {
const std::vector<std::string> originalNodes{"lost", "source", "other"};
const std::vector<std::string> repairedNodes{"spare", "source", "other"};

void seedRepair(MetadataManager &manager, const std::string &bytes,
                bool legacy = false) {
  BlockIO hash;
  hash.ingest(reinterpret_cast<const std::byte *>(bytes.data()), bytes.size());
  {
    std::ofstream files("repair-files.txt");
    files << "repair|";
    if (!legacy)
      files << hash.finalize_hashed().cid << '|';
    files << "420|" << bytes.size() << "|lost,source,other\n";
  }
  std::ofstream("repair-nodes.txt").close();
  manager.loadMetadata("repair-files.txt", "repair-nodes.txt");
  std::remove("repair-files.txt");
  std::remove("repair-nodes.txt");
  manager.registerNode("lost", "127.0.0.1", 19100);
  manager.registerNode("source", "127.0.0.1", 19101);
  manager.registerNode("other", "127.0.0.1", 19102);
  manager.registerNode("spare", "127.0.0.1", 19103);
  manager.healthCache().recordFailure("lost");
  manager.healthCache().recordFailure("lost");
  manager.clearDirty();
}
} // namespace

TEST_F(MetadataManagerTest, RedistributionRetriesFailedCopyAfterReload) {
  const std::string bytes("ack\0|data", 9);
  seedRepair(metadataManager, bytes);
  DummyServer source(19101, 6, {}, bytes);
  DummyServer failed(19103, 4, {}, bytes, {}, "OK", "EIO");
  metadataManager.checkForDeadNodes();
  failed.cancel();
  EXPECT_EQ(metadataManager.getFileNodes("repair"), originalNodes);
  EXPECT_EQ(metadataManager.getNodeHealthState("spare"), NodeState::SUSPECT);
  EXPECT_EQ(failed.received,
            (std::vector<MessageType>{MessageType::ReadReplica,
                                      MessageType::ReceiveFileCommand}));
  EXPECT_TRUE(metadataManager.isDirty());
  metadataManager.saveMetadata("retry-files.txt", "retry-nodes.txt");
  MetadataManager restored;
  restored.loadMetadata("retry-files.txt", "retry-nodes.txt");
  std::remove("retry-files.txt");
  std::remove("retry-nodes.txt");
  restored.clearDirty();
  DummyServer spare(19104, 6, {}, bytes);
  restored.registerNode("spare", "127.0.0.1", 19104);
  restored.checkForDeadNodes();
  EXPECT_TRUE(restored.isDirty());
  EXPECT_EQ(restored.getFileNodes("repair"), repairedNodes);
  EXPECT_EQ(restored.getFileHash("repair"),
            metadataManager.getFileHash("repair"));
  restored.clearDirty();
  restored.checkForDeadNodes();
  EXPECT_FALSE(restored.isDirty());
  std::string result;
  uint64_t count = 0;
  EXPECT_EQ(restored.readFileData("repair", 0, 99, result, count), 0);
  EXPECT_EQ(result, bytes);
  source.cancel();
  spare.cancel();
  EXPECT_EQ(spare.received,
            (std::vector<MessageType>{
                MessageType::ReadReplica, MessageType::ReceiveFileCommand,
                MessageType::ReadReplica, MessageType::ReadReplica}));
}

TEST_F(MetadataManagerTest, RedistributionRejectsStaleReadbackAndRetries) {
  seedRepair(metadataManager, "valid");
  DummyServer source(19101, 5, {}, "valid");
  DummyServer stale(19103, 5, {}, "stale");
  metadataManager.checkForDeadNodes();
  stale.cancel();
  EXPECT_EQ(metadataManager.getFileNodes("repair"), originalNodes);
  EXPECT_EQ(metadataManager.getNodeHealthState("spare"), NodeState::SUSPECT);

  DummyServer current(19104, 5, {}, "valid");
  metadataManager.registerNode("spare", "127.0.0.1", 19104);
  metadataManager.clearDirty();
  metadataManager.checkForDeadNodes();
  source.cancel();
  current.cancel();
  EXPECT_EQ(metadataManager.getFileNodes("repair"), repairedNodes);
  EXPECT_TRUE(metadataManager.isDirty());
}

TEST_F(MetadataManagerTest, RedistributionSkipsStaleSourceAndCreatesEmptyCopy) {
  seedRepair(metadataManager, "");
  DummyServer stale(19101, 3, {}, "unexpected");
  DummyServer current(19102, 3);
  DummyServer spare(19103, 6, {}, {}, {}, "ENOENT",
                    "Receive command processed.", "Truncated.", true);
  metadataManager.checkForDeadNodes();
  stale.cancel();
  current.cancel();
  spare.cancel();
  EXPECT_EQ(metadataManager.getNodeHealthState("source"), NodeState::SUSPECT);
  EXPECT_EQ(metadataManager.getFileNodes("repair"), repairedNodes);
  EXPECT_EQ(spare.received,
            (std::vector<MessageType>{
                MessageType::ReadReplica, MessageType::WriteFile,
                MessageType::ReceiveFileCommand, MessageType::ReadReplica}));
}

TEST_F(MetadataManagerTest, RedistributionRequiresVerifiedSource) {
  seedRepair(metadataManager, "valid");
  DummyServer stale(19101, 3, {}, "stale");
  DummyServer error(19102, 3, {}, {}, {}, "EIO");
  DummyServer spare(19103, 3);
  metadataManager.checkForDeadNodes();
  stale.cancel();
  error.cancel();
  spare.cancel();
  EXPECT_EQ(metadataManager.getFileNodes("repair"), originalNodes);
  EXPECT_EQ(metadataManager.getNodeHealthState("source"), NodeState::SUSPECT);
  EXPECT_EQ(metadataManager.getNodeHealthState("other"), NodeState::SUSPECT);
  EXPECT_TRUE(spare.received.empty());
}

TEST_F(MetadataManagerTest, RedistributionRefusesHashlessAndAliasedReplicas) {
  DummyServer source(19101, 4);
  DummyServer spare(19103, 4);
  seedRepair(metadataManager, "", true);
  metadataManager.checkForDeadNodes();
  EXPECT_EQ(metadataManager.getFileNodes("repair"), originalNodes);
  MetadataManager manager;
  seedRepair(manager, "");
  manager.registerNode("spare", "127.0.0.1", 19101);
  manager.checkForDeadNodes();
  source.cancel();
  spare.cancel();
  EXPECT_EQ(manager.getFileNodes("repair"), originalNodes);
  EXPECT_TRUE(source.received.empty());
  EXPECT_TRUE(spare.received.empty());
}

TEST_F(MetadataManagerTest, RedistributionRejectsIncompleteTargetRead) {
  seedRepair(metadataManager, "");
  DummyServer source(19101, 4);
  DummyServer spare(19103, 5, {}, {}, std::string(2, '\0'));
  metadataManager.checkForDeadNodes();
  source.cancel();
  spare.cancel();
  EXPECT_EQ(metadataManager.getFileNodes("repair"), originalNodes);
  EXPECT_EQ(metadataManager.getNodeHealthState("spare"), NodeState::SUSPECT);
  EXPECT_EQ(spare.received,
            (std::vector<MessageType>{MessageType::ReadReplica}));
}

TEST_F(MetadataManagerTest, RedistributionRechecksRegistrationAfterCopy) {
  seedRepair(metadataManager, "valid");
  DummyServer source(19101, 4, {}, "valid");
  int reads = 0;
  DummyServer spare(19103, 5, {}, "valid", {}, "OK",
                    "Receive command processed.", "Truncated.", false, [&] {
                      if (++reads == 2)
                        metadataManager.registerNode("spare", "127.0.0.1",
                                                     19104);
                    });
  metadataManager.checkForDeadNodes();
  source.cancel();
  spare.cancel();
  EXPECT_EQ(reads, 2);
  EXPECT_EQ(metadataManager.getFileNodes("repair"), originalNodes);
}

TEST_F(MetadataManagerTest, RedistributionRejectsMalformedDestination) {
  seedRepair(metadataManager, "valid");
  DummyServer source(19101, 4, {}, "valid");
  metadataManager.registerNode("spare", "127.0.0.1:invalid", 19103);
  EXPECT_NO_THROW(metadataManager.checkForDeadNodes());
  source.cancel();
  EXPECT_EQ(metadataManager.getFileNodes("repair"), originalNodes);
  EXPECT_EQ(metadataManager.getNodeHealthState("spare"), NodeState::SUSPECT);
}
