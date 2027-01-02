#include "node/node.h"
#include "utilities/client.h"
#include "utilities/message.h"
#include <chrono>
#include <filesystem>
#include <future>
#include <gtest/gtest.h>
#include <thread>

// Helper to ensure the RBAC policy file is available in the test directory
static void prepare_rbac_policy() {
  namespace fs = std::filesystem;
  fs::path cwd = fs::current_path();
  fs::path policyDest = cwd / "rbac_policy.yaml";
  if (fs::exists(policyDest))
    return; // Already present
  fs::path policySrc = cwd.parent_path().parent_path() / "rbac_policy.yaml";
  if (fs::exists(policySrc)) {
    fs::copy_file(policySrc, policyDest, fs::copy_options::overwrite_existing);
  }
}

/**
 * @brief Test writing and reading a file through Node's network interface.
 *
 * This test starts a Node instance, creates a file using a WriteFile message,
 * writes "Hello World" to it and then reads the content back to verify the
 * operation. This bypasses the FUSE layer entirely.
 */
TEST(NodeIOTests, WriteThenReadHelloWorld) {
  prepare_rbac_policy();
  const int nodePort = 12450; // Port for the test node
  const std::string filename = "hello.txt";
  const std::string fileContent = "Hello World";

  // Start the node which internally launches its server thread
  Node node("testNode", nodePort);
  node.start("127.0.0.1", 50505);

  // Give the server a moment to start listening
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  auto checkReplica = [&](const std::string &status,
                          const std::string &expected, uint32_t uid = 0) {
    Networking::Client client("127.0.0.1", nodePort);
    Message request;
    request._Type = MessageType::ReadReplica;
    request._Filename = filename;
    request._Uid = uid;
    ASSERT_GT(client.Send(Message::Serialize(request).c_str()), 0);
    const auto first = client.Receive();
    ASSERT_EQ(std::string(first.begin(), first.end()), status);
    if (status == "OK") {
      const auto payload = client.Receive();
      EXPECT_TRUE(client.IsConnected());
      EXPECT_EQ(std::string(payload.begin(), payload.end()), expected);
    }
  };

  checkReplica("ENOENT", "");
  // --- Step 1: Create the file on the node ---
  {
    Networking::Client client("127.0.0.1", nodePort);
    ASSERT_TRUE(client.IsConnected());

    // Sending WriteFile with empty content triggers file creation
    Message createMsg;
    createMsg._Type = MessageType::WriteFile;
    createMsg._Filename = filename;
    createMsg._Content = "";
    client.Send(Message::Serialize(createMsg).c_str());
    std::vector<char> resp = client.Receive();
    client.Disconnect();
    ASSERT_FALSE(resp.empty()); // Expect some confirmation text
  }

  checkReplica("OK", "");
  // --- Step 2: Write "Hello World" to the file ---
  {
    Networking::Client client("127.0.0.1", nodePort);
    ASSERT_TRUE(client.IsConnected());

    Message writeMsg;
    writeMsg._Type = MessageType::WriteFile;
    writeMsg._Filename = filename;
    writeMsg._Content = fileContent;
    client.Send(Message::Serialize(writeMsg).c_str());
    std::vector<char> resp = client.Receive();
    client.Disconnect();
    ASSERT_FALSE(resp.empty());
  }

  checkReplica("Access denied", "", 9999);
  checkReplica("OK", fileContent);
  // --- Step 3: Read the file content back ---
  {
    Networking::Client client("127.0.0.1", nodePort);
    ASSERT_TRUE(client.IsConnected());

    Message readMsg;
    readMsg._Type = MessageType::ReadFile;
    readMsg._Filename = filename;
    client.Send(Message::Serialize(readMsg).c_str());
    std::vector<char> resp = client.Receive();
    client.Disconnect();
    std::string data(resp.begin(), resp.end());
    EXPECT_EQ(data, fileContent);
  }

  // Allow any background processing to complete before destruction
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
}

namespace {
// Keep ownership of the accepted sockets in the test listener. Drive the
// real handler synchronously without launching the node's detached workers.
class ReplicaCopyTest : public ::testing::Test {
protected:
  Networking::Server listener{12451};
  Networking::Server peer{12452};
  std::unique_ptr<Node> target;

  void SetUp() override {
    prepare_rbac_policy();
    target = std::make_unique<Node>("destination", 12451);
    ASSERT_TRUE(listener.startListening());
    ASSERT_TRUE(peer.startListening());
    ASSERT_EQ(request(MessageType::WriteFile),
              "File copy created successfully.");
    ASSERT_EQ(request(MessageType::WriteFile, "original bytes"),
              "File copy written successfully.");
  }

  void TearDown() override {
    peer.Shutdown();
    listener.Shutdown();
  }

  std::string request(MessageType type, const std::string &content = {},
                      uint32_t uid = 0, const std::string &name = "copy",
                      const std::string &address = "127.0.0.1:12452",
                      uint64_t size = 0) {
    Message msg{};
    msg._Type = type;
    msg._Filename = name;
    msg._Content = content;
    msg._Size = size;
    msg._NodeAddress = address;
    msg._Uid = uid;
    Networking::Client client("127.0.0.1", 12451);
    EXPECT_GT(client.Send(Message::Serialize(msg).c_str()), 0);
    auto conn = listener.Accept();
    target->handleClient(conn);
    listener.DisconnectClient(conn);
    auto frame = client.Receive();
    EXPECT_TRUE(client.IsConnected());
    if (type == MessageType::ReadReplica) {
      EXPECT_EQ(std::string(frame.begin(), frame.end()), "OK");
      frame = client.Receive();
      EXPECT_TRUE(client.IsConnected());
    }
    return {frame.begin(), frame.end()};
  }

  std::string copyFrom(const std::string &status, const std::string &data = {},
                       bool partial = false, const std::string &name = "copy") {
    auto source = std::async(std::launch::async, [&] {
      auto conn = peer.Accept();
      auto bytes = peer.Receive(conn);
      auto msg = Message::Deserialize({bytes.begin(), bytes.end()});
      EXPECT_EQ(msg._Type, MessageType::ReadReplica);
      EXPECT_EQ(msg._Filename, name);
      EXPECT_EQ(msg._Uid, 1000u);
      if (msg._Type == MessageType::ReadFile) {
        peer.Send("Error: File not found.", conn);
      } else {
        peer.Send(status, conn);
        if (partial) {
          const char incomplete[] = {0, 0, 0, 3, 'a'};
          EXPECT_EQ(::send(conn.clientSocket, incomplete, 5, 0), 5);
        } else if (status == "OK") {
          peer.Send(data, conn);
        }
      }
      peer.DisconnectClient(conn);
    });
    auto result = request(MessageType::ReceiveFileCommand, {}, 1000, name);
    if (source.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
      peer.Shutdown();
    source.get();
    return result;
  }
};

TEST_F(ReplicaCopyTest, CheckpointRequiresConfiguredDestination) {
  BlockIO hash;
  const std::string data = "original bytes";
  hash.ingest(reinterpret_cast<const std::byte *>(data.data()), data.size());
  EXPECT_EQ(request(MessageType::CheckpointReplica, hash.finalize_hashed().cid,
                    1000, "copy", {}, data.size()),
            "EIO");
}

class ReplicaCheckpointTest : public ReplicaCopyTest {
protected:
  std::filesystem::path directory;
  std::string path;

  void SetUp() override {
    char name[] = "replica-checkpoint-XXXXXX";
    ASSERT_NE(::mkdtemp(name), nullptr);
    directory = name;
    path = (directory / "state.yaml").string();
    prepare_rbac_policy();
    target = std::make_unique<Node>(
        "destination", 12451, 1, BlockIO::CipherAlgorithm::XCHACHA20_POLY1305,
        path);
    ASSERT_TRUE(listener.startListening());
    ASSERT_EQ(request(MessageType::WriteFile),
              "File copy created successfully.");
  }

  void TearDown() override {
    ReplicaCopyTest::TearDown();
    if (!directory.empty())
      std::filesystem::remove_all(directory);
  }

  std::string checkpoint(const std::string &expected, uint32_t uid = 1000) {
    BlockIO hash;
    if (!expected.empty())
      hash.ingest(reinterpret_cast<const std::byte *>(expected.data()),
                  expected.size());
    return request(MessageType::CheckpointReplica, hash.finalize_hashed().cid,
                   uid, "copy", {}, expected.size());
  }
};

TEST_F(ReplicaCheckpointTest, ConfirmsEmptyAndBinaryBytesOnlyAfterSave) {
  EXPECT_EQ(checkpoint("", 1001), "Access denied");
  EXPECT_FALSE(std::filesystem::exists(path));
  ASSERT_EQ(checkpoint(""), "Checkpointed.");
  FileSystem restored;
  ASSERT_TRUE(restored.loadState(path));
  EXPECT_TRUE(restored.fileExists("copy"));
  EXPECT_EQ(restored.readFileWithStatus("copy").error, 0);

  const std::string bytes("a\0|b\xff", 5);
  ASSERT_EQ(request(MessageType::WriteFile, bytes),
            "File copy written successfully.");
  EXPECT_EQ(checkpoint("other"), "EIO");
  EXPECT_EQ(checkpoint(bytes, 1001), "Access denied");
  ASSERT_TRUE(restored.loadState(path));
  EXPECT_EQ(restored.readFile("copy"), "");

  ASSERT_EQ(checkpoint(bytes), "Checkpointed.");
  ASSERT_TRUE(restored.loadState(path));
  EXPECT_EQ(restored.readFile("copy"), bytes);
  EXPECT_EQ(request(MessageType::ReadReplica), bytes);
}

TEST_F(ReplicaCheckpointTest, FailedPublicationCanRetry) {
  ASSERT_TRUE(std::filesystem::create_directory(path));
  EXPECT_EQ(checkpoint(""), "EIO");
  ASSERT_TRUE(std::filesystem::remove(path));
  ASSERT_EQ(checkpoint(""), "Checkpointed.");
  EXPECT_TRUE(std::filesystem::is_regular_file(path));
}

TEST_F(ReplicaCopyTest, TruncateRequiresWriteAndAnExactPrefixFrame) {
  const auto truncate = MessageType::TruncateFile;
  EXPECT_EQ(request(truncate, {}, 1001), "Access denied");
  EXPECT_EQ(request(truncate, "partial"), "EIO");
  EXPECT_EQ(request(truncate, {}, 0, "missing"), "EIO");
  EXPECT_EQ(request(MessageType::ReadReplica), "original bytes");
  const std::string prefix("a\0|b\xff", 5);
  EXPECT_EQ(request(truncate, prefix, 1000, "copy", {}, prefix.size()),
            "Truncated.");
  EXPECT_EQ(request(MessageType::ReadReplica), prefix);
  EXPECT_EQ(request(truncate), "Truncated.");
  EXPECT_EQ(request(MessageType::ReadReplica), "");
}

TEST_F(ReplicaCopyTest, ErrorsAndIncompleteFramesPreserveDestination) {
  for (const auto *status : {"ENOENT", "EIO", "Access denied",
                             "Unknown request type.", "unexpected"}) {
    SCOPED_TRACE(status);
    EXPECT_EQ(copyFrom(status), "EIO");
    EXPECT_EQ(request(MessageType::ReadReplica), "original bytes");
  }
  EXPECT_EQ(copyFrom("OK", {}, true), "EIO");
  EXPECT_EQ(request(MessageType::ReadReplica), "original bytes");
}

TEST_F(ReplicaCopyTest, CompleteFramesReplaceAllBytesIncludingEmpty) {
  for (const std::string &data :
       std::vector<std::string>{"Error: File not found.", "Access denied",
                                std::string("a\0|b\xff", 5), ""}) {
    ASSERT_EQ(copyFrom("OK", data), "Receive command processed.");
    EXPECT_EQ(request(MessageType::ReadReplica), data);
  }
}

TEST_F(ReplicaCopyTest, RejectsDeniedInvalidAndUnwritableCopies) {
  EXPECT_EQ(request(MessageType::ReceiveFileCommand, {}, 1001),
            "Access denied");
  EXPECT_EQ(request(MessageType::ReceiveFileCommand, {}, 0, "copy",
                    "127.0.0.1:12452bad"),
            "EIO");
  EXPECT_EQ(copyFrom("OK", "new", false, "absent"), "EIO");
  EXPECT_FALSE(target->checkFileExistsOnNode("absent"));
  EXPECT_EQ(request(MessageType::ReadReplica), "original bytes");
}
} // namespace
