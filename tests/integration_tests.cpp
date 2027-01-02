#include "metaserver/metaserver.h"
#include "node/node.h"
#include "utilities/client.h"
#include "utilities/message.h"
#include "utilities/replica_read.h"
#include "utilities/server.h"
#include <array>
#include <cerrno>
#include <future>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

// Same entry point and process-local registry as main_metaserver.cpp.
extern MetadataManager metadataManager;
void HandleClientConnection(Networking::Server &, Networking::ClientConnection);

namespace {
constexpr char Host[] = "127.0.0.1";

void check(int result, const char *operation) {
  if (result < 0)
    throw std::system_error(errno, std::generic_category(), operation);
}

struct Socket {
  explicit Socket(int fd) : descriptor(fd) { check(fd, "socket or accept"); }
  Socket(const Socket &) = delete;
  Socket &operator=(const Socket &) = delete;
  ~Socket() { ::close(descriptor); }
  const int descriptor;
};

// Bind only loopback and let the kernel allocate ports. The test owns the
// sockets because these connections never enter Server::Accept's registry.
class Listener {
  Socket listener{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  sockaddr_in address{};

public:
  Listener() {
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto *addr = reinterpret_cast<sockaddr *>(&address);
    socklen_t size = sizeof(address);
    check(::bind(listener.descriptor, addr, size), "bind");
    check(::getsockname(listener.descriptor, addr, &size), "getsockname");
    // Linux applies this to accept and inherits it on the accepted socket.
    const timeval timeout{5, 0};
    check(::setsockopt(listener.descriptor, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                       sizeof(timeout)),
          "receive timeout");
    check(::listen(listener.descriptor, 1), "listen");
  }

  int port() const { return ntohs(address.sin_port); }

  template <typename Handler> void serveOne(Handler handler) const {
    Networking::ClientConnection peer{};
    socklen_t size = sizeof(peer.clientInfo);
    Socket accepted{::accept(listener.descriptor,
                             reinterpret_cast<sockaddr *>(&peer.clientInfo),
                             &size)};
    peer.clientSocket = accepted.descriptor;
    handler(peer);
  }
};

struct Replica {
  std::string id;
  Listener listener;
  Node node;

  explicit Replica(const char *name) : id(name), node(id, listener.port()) {}

  // Run only the real request handler. Node::start would detach long-lived
  // workers that could access the fixture after teardown.
  std::future<void> serve(unsigned requests = 1) {
    return std::async(std::launch::async, [this, requests] {
      for (unsigned i = 0; i < requests; ++i)
        listener.serveOne([this](auto peer) { node.handleClient(peer); });
    });
  }
};

TEST(IntegrationTest, EndToEndFileCreation) {
  Listener meta;
  Networking::Server server(meta.port());
  std::array<Replica, 3> replicas{Replica("node1"), Replica("node2"),
                                  Replica("node3")};
  auto session = std::async(std::launch::async, [&] {
    meta.serveOne([&](auto peer) { HandleClientConnection(server, peer); });
  });
  // Declare the client last so early returns disconnect before joining.
  Networking::Client client(Host, meta.port());
  auto exchange = [&](const Message &request) {
    EXPECT_GT(client.Send(Message::Serialize(request).c_str()), 0);
    return Message::Deserialize(simplidfs::receiveReadFrame(client));
  };

  for (const auto &replica : replicas) {
    Message registration{};
    registration._Type = MessageType::RegisterNode;
    registration._Filename = replica.id;
    registration._NodeAddress = Host;
    registration._NodePort = replica.listener.port();
    const auto reply = exchange(registration);
    ASSERT_EQ(reply._Type, MessageType::RegisterNode);
    ASSERT_EQ(reply._ErrorCode, 0);
  }

  // The handler's registry survives repeated runs in the same process.
  static unsigned iteration = 0;
  const auto name = "newfile-" + std::to_string(++iteration) + ".txt";
  Message create{};
  create._Type = MessageType::CreateFile;
  create._Path = "/" + name;
  create._Mode = S_IFREG | 0640;
  std::array<std::future<void>, 3> writes;
  for (size_t i = 0; i < replicas.size(); ++i)
    writes[i] = replicas[i].serve();
  const auto created = exchange(create);
  ASSERT_EQ(created._Type, MessageType::CreateFileResponse);
  ASSERT_EQ(created._ErrorCode, 0);
  for (auto &write : writes)
    write.get();

  Message lookup{};
  lookup._Type = MessageType::GetAttr;
  lookup._Path = create._Path;
  const auto attributes = exchange(lookup);
  ASSERT_EQ(attributes._Type, MessageType::GetAttrResponse);
  ASSERT_EQ(attributes._ErrorCode, 0);
  EXPECT_EQ(attributes._Mode, create._Mode);
  EXPECT_EQ(attributes._Size, 0u);
  client.Disconnect();
  session.get();

  EXPECT_THAT(metadataManager.getFileNodes(name),
              testing::UnorderedElementsAre("node1", "node2", "node3"));
  for (auto &replica : replicas) {
    SCOPED_TRACE(replica.id);
    ASSERT_TRUE(replica.node.checkFileExistsOnNode(name));
    auto read = replica.serve();
    EXPECT_EQ(simplidfs::readReplica(Host, replica.listener.port(), name,
                                     simplidfs::ReadPolicy::RequireStatus),
              "");
    read.get();
  }
}

TEST(IntegrationTest, CreateRollbackPreservesExistingBytes) {
  MetadataManager manager;
  Replica first("first"), existing("existing"), last("last");
  for (auto *replica : {&first, &existing, &last})
    manager.registerNode(replica->id, Host, replica->listener.port());

  const std::string name = "occupied";
  const std::string bytes("old\0bytes", 9);
  auto seed = existing.serve();
  {
    Networking::Client client(Host, existing.listener.port());
    Message create{};
    create._Type = MessageType::WriteFile;
    create._Filename = name;
    ASSERT_GT(client.Send(Message::Serialize(create).c_str()), 0);
    ASSERT_EQ(simplidfs::receiveReadFrame(client),
              "File occupied created successfully.");
  }
  seed.get();
  ASSERT_TRUE(existing.node.writeFileAtOffset(name, bytes, 0));

  auto a = first.serve(2);
  auto b = existing.serve();
  auto c = last.serve(2);
  manager.clearDirty();
  EXPECT_EQ(manager.addFile(name, {first.id, existing.id, last.id}, 0640),
            ERR_INSUFFICIENT_REPLICA);
  EXPECT_FALSE(manager.fileExists(name));
  EXPECT_TRUE(manager.getFileHash(name).empty());
  EXPECT_FALSE(manager.isDirty());
  a.get();
  b.get();
  c.get();
  EXPECT_FALSE(first.node.checkFileExistsOnNode(name));
  EXPECT_FALSE(last.node.checkFileExistsOnNode(name));
  EXPECT_EQ(manager.getNodeHealthState(first.id), NodeState::ALIVE);
  EXPECT_EQ(manager.getNodeHealthState(last.id), NodeState::ALIVE);
  auto read = existing.serve();
  EXPECT_EQ(simplidfs::readReplica(Host, existing.listener.port(), name,
                                   simplidfs::ReadPolicy::RequireStatus),
            bytes);
  read.get();
}
} // namespace
