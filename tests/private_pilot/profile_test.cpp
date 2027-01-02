// SPDX-License-Identifier: MIT
#include "utilities/private_pilot.hpp"

#include <filesystem>
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {
using namespace simplidfs::pilot;
namespace fs = std::filesystem;
constexpr auto Spec = "50505,a:50101,b:50102,x:50103,y:50104";

void start(Runtime &runtime, Role role, std::vector<std::string> args,
           std::string spec = Spec) {
  const auto original = static_cast<int>(args.size());
  args.emplace_back("--private-pilot");
  args.push_back(std::move(spec));
  std::vector<char *> argv;
  for (auto &arg : args)
    argv.push_back(arg.data());
  int count = static_cast<int>(argv.size());
  argv.push_back(nullptr);
  runtime.configure(count, argv.data(), role);
  EXPECT_EQ(count, original);
  EXPECT_EQ(argv.at(count), nullptr);
}

TEST(PilotProfile, ValidatesTopologyAndLoopback) {
  const Profile profile(Spec);
  EXPECT_EQ(profile.metadataPort, 50505);
  EXPECT_EQ(profile.peers.size(), 4u);
  EXPECT_TRUE(profile.matches("x", Loopback, 50103));
  EXPECT_TRUE(profile.permits(Loopback, 50505));
  EXPECT_TRUE(profile.permits(Loopback, 50102));
  EXPECT_FALSE(profile.permits("::1", 50505));
  EXPECT_FALSE(profile.permits(Loopback, 65535));
  EXPECT_FALSE(profile.matches("a", "192.0.2.1", 50101));
  EXPECT_FALSE(profile.matches("x", Loopback, 50101));
  EXPECT_FALSE(profile.matches("absent", Loopback, 50101));
  EXPECT_TRUE(profile.sameHost("a", "x"));
  EXPECT_TRUE(profile.sameHost("b", "y"));
  EXPECT_FALSE(profile.sameHost("a", "y"));
  EXPECT_FALSE(profile.sameHost("z", "x"));
  EXPECT_FALSE(profile.sameHost("a", "z"));
  EXPECT_EQ(Profile::port("1024"), 1024);
  EXPECT_EQ(Profile::port("65535"), 65535);
}

TEST(PilotProfile, RejectsBadSpecifications) {
  for (auto bad : {"", "0", "-1", "1023", "65536", "2147483648", "01024",
                   " 1024", "1234x", "+1024"})
    EXPECT_THROW(Profile::port(bad), std::invalid_argument) << bad;
  for (auto bad : {"50505", "50505,a:50101", "50505,a:50101,b:50102,",
                   "50505,a:50101,b", "50505,:50101,b:50102",
                   "50505,x/y:50101,b:50102", "50505,a:50101,b:50505",
                   "50505,a:50101,b:50101", "50505,a:50101,a:50102",
                   "50505,a:50101,b:50102,c:50103,d:50104,e:50105",
                   "50505,abcdefghijklmnopqrstuvwxyz1234567:50101,b:50102"})
    EXPECT_THROW((void)Profile{bad}, std::invalid_argument) << bad;
}

TEST(PilotProfile, UnflaggedCommandRemainsUnchanged) {
  Runtime runtime;
  char program[] = "node", arg[] = "--config", flag[] = "--private-pilot";
  char *argv[] = {program, arg, flag, nullptr};
  int n = 2;
  runtime.configure(n, argv, Role::Node);
  EXPECT_EQ(runtime.get(), nullptr);
  EXPECT_EQ(n, 2);
  EXPECT_EQ(argv[1], arg);
  ++n;
  EXPECT_THROW(runtime.configure(n, argv, Role::Node), std::invalid_argument);
}

class PrivateStart : public ::testing::Test {
protected:
  fs::path dir;
  const std::vector<std::string> meta{"metaserver", "50505"};
  const std::vector<std::string> node{"node", "a", "50101", "127.0.0.1",
                                      "50505"};
  void SetUp() override {
    char path[] = "/tmp/simplidfs-profile-XXXXXX";
    ASSERT_NE(::mkdtemp(path), nullptr);
    dir = path;
    ASSERT_EQ(::setenv("SIMPLIDFS_VAR_DIR", path, 1), 0);
    ASSERT_EQ(
        ::setenv("SIMPLIDFS_CLUSTER_KEY", std::string(64, 'b').c_str(), 1), 0);
    ASSERT_EQ(::unsetenv("RAFT_PEERS"), 0);
  }
  void TearDown() override {
    if (!dir.empty())
      fs::remove_all(dir);
  }
};

TEST_F(PrivateStart, RejectsInvalidCommands) {
  Runtime trial;
  EXPECT_THROW(start(trial, Role::Metadata, {"metaserver", "50506"}),
               std::invalid_argument);
  EXPECT_THROW(
      start(trial, Role::Node, {"node", "a", "50102", "127.0.0.1", "50505"}),
      std::invalid_argument);
  EXPECT_THROW(
      start(trial, Role::Node, {"node", "a", "50101", "192.0.2.1", "50505"}),
      std::invalid_argument);
  EXPECT_THROW(
      start(trial, Role::Node, {"node", "a", "50101", "127.0.0.1", "50506"}),
      std::invalid_argument);
  EXPECT_THROW(
      start(trial, Role::Mount,
            {"mount", "127.0.0.1", "50505", "/mount", "-oallow_other"}),
      std::invalid_argument);
  ASSERT_EQ(::setenv("RAFT_PEERS", "unavailable", 1), 0);
  EXPECT_THROW(start(trial, Role::Metadata, meta), std::invalid_argument);
  ASSERT_EQ(::unsetenv("SIMPLIDFS_CLUSTER_KEY"), 0);
  EXPECT_THROW(start(trial, Role::Node, node), std::invalid_argument);
  ASSERT_EQ(::setenv("SIMPLIDFS_CLUSTER_KEY", std::string(64, 'x').c_str(), 1),
            0);
  EXPECT_THROW(start(trial, Role::Node, node), std::invalid_argument);
  EXPECT_NO_THROW(start(trial, Role::Mount,
                        {"mount", "127.0.0.1", "50505", "/mount", "-f"}));
  EXPECT_NE(trial.get(), nullptr);
  EXPECT_THROW(start(trial, Role::Mount, {"mount"}), std::logic_error);
  EXPECT_TRUE(fs::is_empty(dir));
}

TEST_F(PrivateStart, RefusesUnsafeDirectories) {
  ASSERT_EQ(::setenv("SIMPLIDFS_VAR_DIR", "relative", 1), 0);
  Runtime relative;
  EXPECT_THROW(start(relative, Role::Metadata, meta), std::invalid_argument);
  fs::create_directory_symlink(dir, dir / "link");
  ASSERT_EQ(::setenv("SIMPLIDFS_VAR_DIR", (dir / "link").c_str(), 1), 0);
  Runtime link;
  EXPECT_THROW(start(link, Role::Metadata, meta), std::invalid_argument);
  ASSERT_EQ(::setenv("SIMPLIDFS_VAR_DIR", dir.c_str(), 1), 0);
  ASSERT_EQ(::chmod(dir.c_str(), 0755), 0);
  {
    Runtime shared;
    EXPECT_THROW(start(shared, Role::Metadata, meta), std::invalid_argument);
  }
  ASSERT_EQ(::chmod(dir.c_str(), 0700), 0);
  Runtime occupied;
  EXPECT_THROW(start(occupied, Role::Metadata, meta), std::runtime_error);
  EXPECT_TRUE(fs::is_symlink(dir / "link"));
}

TEST_F(PrivateStart, RequiresTheSameTopologyAndAnExclusiveLock) {
  {
    Runtime first, second;
    start(first, Role::Metadata, meta);
    EXPECT_TRUE(fs::exists(dir / "file_metadata.dat"));
    EXPECT_TRUE(fs::exists(dir / "node_registry.dat"));
    EXPECT_THROW(start(second, Role::Metadata, meta), std::invalid_argument);
  }
  {
    Runtime reload;
    EXPECT_NO_THROW(start(reload, Role::Metadata, meta));
  }
  {
    Runtime other;
    EXPECT_THROW(start(other, Role::Metadata, meta,
                       "50505,a:50101,b:50102,y:50104,x:50103"),
                 std::runtime_error);
  }
  {
    Runtime reuse;
    EXPECT_THROW(start(reuse, Role::Node, node), std::runtime_error);
  }
  fs::remove(dir / "node_registry.dat");
  Runtime missing;
  EXPECT_THROW(start(missing, Role::Metadata, meta), std::runtime_error);
}

TEST_F(PrivateStart, BoundsRestoredState) {
  {
    Runtime first;
    start(first, Role::Node, node);
  }
  auto path = dir / "a_state.yaml";
  fs::resize_file(path, CheckpointLimit + 1);
  Runtime over;
  EXPECT_THROW(start(over, Role::Node, node), std::runtime_error);
  EXPECT_EQ(fs::file_size(path), CheckpointLimit + 1);
}
} // namespace
