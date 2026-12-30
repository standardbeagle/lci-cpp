// One process serves several worktrees of a repository, each on its own
// socket. None may answer with another's files, and none may take another
// down with it.

#ifndef _WIN32

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <optional>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include <lci/cli/commands.h>
#include <lci/config.h>
#include <lci/git/worktree.h>
#include <lci/server/client.h>
#include <lci/server/server.h>

#include "../src/cli/index_host.h"
#include "unique_temp.h"

namespace lci {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

class IndexHostTest : public ::testing::Test {
  protected:
    void SetUp() override {
        // Short: a socket path may have about 100 bytes.
        base_ = "/tmp/lci_host_" + test::unique_suffix();
        fs::create_directories(base_ / "rt");
        fs::permissions(base_ / "rt", fs::perms::owner_all);
        if (const char* old = std::getenv("XDG_RUNTIME_DIR")) saved_ = old;
        ::setenv("XDG_RUNTIME_DIR", (base_ / "rt").c_str(), 1);

        fs::create_directories(tree("main") / ".git");
        write("main", "greet.go", "package p\n\nfunc InMain() { Same() }\n");
        write("main", "same.go", "package p\n\nfunc Same() {}\n");
        add_worktree("linked");
        write("linked", "greet.go", "package p\n\nfunc InLinked() { Same() }\n");
    }
    void TearDown() override {
        ::unsetenv("LCI_DEBUG_INDEX_DELAY_MS");
        if (saved_) {
            ::setenv("XDG_RUNTIME_DIR", saved_->c_str(), 1);
        } else {
            ::unsetenv("XDG_RUNTIME_DIR");
        }
        std::error_code ec;
        fs::remove_all(base_, ec);
    }

    fs::path tree(const std::string& name) const { return base_ / name; }

    void write(const std::string& name, const std::string& path,
               const std::string& text) const {
        std::ofstream(tree(name) / path, std::ios::binary) << text;
    }

    /// The files git writes for a linked worktree of main.
    void add_worktree(const std::string& name) const {
        const fs::path admin = tree("main") / ".git" / "worktrees" / name;
        fs::create_directories(admin);
        std::ofstream(admin / "commondir") << "../..\n";
        fs::create_directories(tree(name));
        std::ofstream(tree(name) / ".git")
            << "gitdir: " << admin.string() << "\n";
        fs::copy_file(tree("main") / "same.go", tree(name) / "same.go");
    }

    Config config(const std::string& name) const {
        Config c;
        c.project.root = tree(name).string();
        return c;
    }
    Client client(const std::string& name) const {
        return Client(get_socket_path_for_root(tree(name).string()));
    }

    static bool eventually(const std::function<bool()>& holds,
                           std::chrono::milliseconds limit = 10s) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!holds()) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            std::this_thread::sleep_for(10ms);
        }
        return true;
    }
    bool ready(const std::string& name) const {
        std::string error;
        return client(name).wait_for_ready(10s, error);
    }
    bool answers(const std::string& name) const {
        std::string error;
        return client(name).ping(error).has_value();
    }
    bool defines(const std::string& name, const std::string& symbol) const {
        std::string error;
        const auto found = client(name).get_definition(symbol, 10, error);
        return found && !found->definitions.empty();
    }
    /// From its start to the end of its teardown, when it answers no more.
    bool there(const std::string& name) const {
        return fs::exists(get_socket_path_for_root(tree(name).string()));
    }
    bool registered(const std::string& name) const {
        const auto all = list_server_instances(cli::instance_registry_dir());
        return std::any_of(all.begin(), all.end(), [&](const auto& server) {
            return server.root == tree(name).string();
        });
    }
    std::string join(const std::string& name) const {
        std::string error;
        client("main").add_worktree({{"root", tree(name).string()}}, error);
        return error;
    }

    /// Sends the first part of a request and gives its socket, -1 on failure.
    int begin_request(const std::string& name, const std::string& part) const {
        const std::string address = get_socket_path_for_root(tree(name).string());
        sockaddr_un to{};
        to.sun_family = AF_UNIX;
        if (address.size() >= sizeof(to.sun_path)) return -1;
        std::copy(address.begin(), address.end(), to.sun_path);
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) ==
                0 &&
            ::send(fd, part.data(), part.size(), 0) ==
                static_cast<ssize_t>(part.size())) {
            return fd;
        }
        ::close(fd);
        return -1;
    }

    fs::path base_;
    std::optional<std::string> saved_;
};

TEST_F(IndexHostTest, EachWorktreeAnswersWithItsOwnFiles) {
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));
    ASSERT_EQ(join("linked"), "");
    ASSERT_TRUE(ready("linked"));

    EXPECT_TRUE(defines("main", "InMain"));
    EXPECT_FALSE(defines("main", "InLinked"));
    EXPECT_TRUE(defines("linked", "InLinked"));
    EXPECT_FALSE(defines("linked", "InMain"));
    EXPECT_TRUE(defines("linked", "Same"));

    // An edit is seen in its own worktree only.
    write("linked", "same.go", "package p\n\nfunc Edited() {}\n");
    EXPECT_TRUE(eventually([&] { return defines("linked", "Edited"); }));
    EXPECT_FALSE(defines("linked", "Same"));
    EXPECT_TRUE(defines("main", "Same"));
    EXPECT_FALSE(defines("main", "Edited"));
}

TEST_F(IndexHostTest, ToolsOfALaterWorktreeKnowItsSideEffects) {
    write("linked", "write.go",
          "package p\n\nvar total int\n\nfunc Add() { total = 1 }\n");
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));
    ASSERT_EQ(join("linked"), "");
    ASSERT_TRUE(ready("linked"));

    const nlohmann::json call{
        {"jsonrpc", "2.0"},
        {"id", 1},
        {"method", "tools/call"},
        {"params",
         {{"name", "side_effects"},
          {"arguments", {{"mode", "symbol"}, {"symbol_name", "Add"}}}}}};
    std::string answer;
    std::string error;
    ASSERT_EQ(client("linked").mcp_dispatch(call.dump(), answer, error), 200)
        << error;

    // As a server of its own answers.
    ASSERT_TRUE(client("linked").shutdown(false, error)) << error;
    ASSERT_TRUE(eventually([&] { return !answers("linked") && host.tend(); }));
    cli::IndexHost alone;
    ASSERT_EQ(alone.add(config("linked")), "");
    ASSERT_TRUE(ready("linked"));
    std::string expected;
    ASSERT_EQ(client("linked").mcp_dispatch(call.dump(), expected, error), 200)
        << error;
    EXPECT_EQ(answer, expected);
    EXPECT_NE(answer.find("Add"), std::string::npos) << answer;
}

TEST_F(IndexHostTest, TakesOnlyWorktreesOfItsRepository) {
    fs::create_directories(tree("other") / ".git");
    fs::create_directories(tree("no-repository"));
    fs::create_directories(tree("linked") / "sub");
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");

    for (const char* name : {"other", "no-repository", "linked/sub", "gone"}) {
        EXPECT_NE(join(name), "") << name;
        EXPECT_FALSE(answers(name)) << name;
    }
    std::string error;
    EXPECT_FALSE(client("main").add_worktree({{"root", "linked"}}, error));
    EXPECT_FALSE(client("main").add_worktree(nlohmann::json::array(), error));
    EXPECT_TRUE(answers("main"));
}

TEST_F(IndexHostTest, OneStopsAndTheOthersLiveOn) {
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));
    ASSERT_EQ(join("linked"), "");
    ASSERT_TRUE(ready("linked"));

    // The first one too: a later one may use what it started from.
    std::string error;
    ASSERT_TRUE(client("main").shutdown(true, error)) << error;
    ASSERT_TRUE(eventually([&] { return !answers("main") && host.tend(); }));
    EXPECT_TRUE(defines("linked", "Same"));
    // The end that a forced shutdown sets itself is for its own teardown.
    std::this_thread::sleep_for(5500ms);
    EXPECT_TRUE(defines("linked", "InLinked"));
    EXPECT_FALSE(there("main"));
    host.tend();

    // It can come back, from the one that stayed.
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));
    EXPECT_TRUE(defines("main", "InMain"));
    EXPECT_FALSE(defines("main", "InLinked"));

    ASSERT_TRUE(client("main").shutdown(false, error)) << error;
    ASSERT_TRUE(client("linked").shutdown(false, error)) << error;
    EXPECT_TRUE(eventually([&] { return !host.tend(); }));
    EXPECT_NE(host.add(config("main")), "") << "the process is about to end";
}

// `lci shutdown` waits with wait_for_server_exit. This test is the process that
// `lci server` would be, so it is there to be seen after the last one ended.
TEST_F(IndexHostTest, LastOneIsNotGoneBeforeItsProcessIs) {
    cli::IndexHost host;
    host.process_ends_with_last();
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));
    ASSERT_EQ(join("linked"), "");
    ASSERT_TRUE(ready("linked"));
    const auto says_gone = [&](const std::string& name,
                               std::chrono::milliseconds limit) {
        ServerInstance server;
        server.address = get_socket_path_for_root(tree(name).string());
        return wait_for_server_exit(server, std::chrono::steady_clock::now(),
                                    limit);
    };

    // The process goes on for the other one.
    std::string error;
    ASSERT_TRUE(client("linked").shutdown(false, error)) << error;
    ASSERT_TRUE(eventually([&] {
        return host.tend() && !answers("linked") && says_gone("linked", 1ms);
    }));

    ASSERT_TRUE(client("main").shutdown(false, error)) << error;
    ASSERT_TRUE(eventually([&] { return !host.tend(); }));
    host.stop();
    EXPECT_FALSE(there("main"));
    EXPECT_FALSE(says_gone("main", 200ms)) << "its process still runs";
}

TEST_F(IndexHostTest, WorktreeThatIsRemovedStopsAlone) {
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));
    ASSERT_EQ(join("linked"), "");
    ASSERT_TRUE(ready("linked"));

    fs::remove_all(tree("linked"));
    EXPECT_TRUE(eventually([&] { return !answers("linked") && host.tend(); }));
    EXPECT_TRUE(defines("main", "InMain"));
}

TEST_F(IndexHostTest, StopsWhileItWaitsForTheFirstBuild) {
    ::setenv("LCI_DEBUG_INDEX_DELAY_MS", "3000", 1);
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ::unsetenv("LCI_DEBUG_INDEX_DELAY_MS");
    ASSERT_EQ(join("linked"), "");

    // It is stopped while it waits for main, and then builds nothing itself.
    ::testing::internal::CaptureStderr();
    std::string error;
    ASSERT_TRUE(client("linked").shutdown(false, error)) << error;
    EXPECT_TRUE(eventually(
        [&] { return host.tend() && !there("linked"); }, 2s));
    const std::string said = ::testing::internal::GetCapturedStderr();
    EXPECT_EQ(said.find("index stages"), std::string::npos) << said;
    ASSERT_TRUE(ready("main"));
    EXPECT_TRUE(defines("main", "InMain"));
}

// The endpoint call of third-party clients (docs/INTEGRATION.md) answers with
// JSON alone, also when no process has to start for the root.
TEST_F(IndexHostTest, EndpointOfAWorktreeThatJoinsIsJson) {
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));

    cli::GlobalFlags flags;
    flags.root = tree("linked").string();
    for (const bool started : {true, false}) {
        testing::internal::CaptureStdout();
        const int code = cli::run_server(flags, /*daemon=*/true,
                                         /*foreground=*/false,
                                         /*json_output=*/true);
        const std::string out = testing::internal::GetCapturedStdout();
        EXPECT_EQ(code, 0) << out;
        const auto endpoint = nlohmann::json::parse(out, nullptr, false);
        ASSERT_TRUE(endpoint.is_object()) << out;
        EXPECT_EQ(endpoint.value("started", !started), started) << out;
        EXPECT_EQ(endpoint.value("address", ""),
                  get_socket_path_for_root(tree("linked").string()));
        EXPECT_EQ(endpoint.value("pid", 0), ::getpid()) << out;
        EXPECT_FALSE(endpoint.contains("log")) << out;
    }
    host.stop();
}

TEST_F(IndexHostTest, RootThatIsServedNeedsNoSecondServer) {
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_EQ(join("linked"), "");
    EXPECT_EQ(join("linked"), "");
    EXPECT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("linked"));
    EXPECT_TRUE(defines("linked", "InLinked"));
}

// The one that stopped takes nothing from the one that comes after it.
TEST_F(IndexHostTest, RootComesBackBeforeItsOldServerIsGone) {
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));
    ASSERT_EQ(join("linked"), "");
    ASSERT_TRUE(ready("linked"));

    std::string error;
    ASSERT_TRUE(client("linked").shutdown(false, error)) << error;
    ASSERT_TRUE(eventually([&] { return !answers("linked"); }));
    auto added = std::async(std::launch::async,
                            [&] { return host.add(config("linked")); });
    ASSERT_TRUE(eventually([&] {
        host.tend();
        return added.wait_for(0s) == std::future_status::ready;
    }));
    EXPECT_EQ(added.get(), "");
    host.tend();
    ASSERT_TRUE(ready("linked"));
    EXPECT_TRUE(defines("linked", "InLinked"));
    EXPECT_TRUE(registered("linked"));
}

TEST_F(IndexHostTest, StoppingDoesNotWaitForARequestThatWaitsForIt) {
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));
    ASSERT_EQ(join("linked"), "");
    ASSERT_TRUE(ready("linked"));

    // Main waits for the old server of linked to go, which nobody clears away.
    std::string error;
    client("linked").shutdown(false, error);
    ASSERT_TRUE(eventually([&] { return !answers("linked"); }));
    auto asked = std::async(std::launch::async, [&] { return join("linked"); });
    ASSERT_EQ(asked.wait_for(300ms), std::future_status::timeout);
    client("main").shutdown(false, error);
    ASSERT_TRUE(eventually([&] { return !answers("main"); }));

    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(eventually([&] { return !host.tend(); }));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2500ms);
    EXPECT_NE(asked.get(), "");
}

// It would live on in a process that was told to stop.
TEST_F(IndexHostTest, OneThatStopsTakesNoRootIn) {
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));

    // The request is there before main is told to stop, its end only after.
    const std::string body =
        nlohmann::json{{"root", tree("linked").string()}}.dump();
    const int asked = begin_request(
        "main", "POST /worktree HTTP/1.1\r\nHost: x\r\nContent-Length: " +
                    std::to_string(body.size()) + "\r\n\r\n");
    ASSERT_GE(asked, 0);
    std::this_thread::sleep_for(200ms);
    std::string error;
    ASSERT_TRUE(client("main").shutdown(false, error)) << error;
    ASSERT_TRUE(eventually([&] { return !answers("main"); }));
    ASSERT_EQ(::send(asked, body.data(), body.size(), 0),
              static_cast<ssize_t>(body.size()));

    std::string answer(4096, '\0');
    const auto got = ::recv(asked, answer.data(), answer.size(), 0);
    ::close(asked);
    ASSERT_GT(got, 0);
    EXPECT_NE(answer.find("is stopping"), std::string::npos) << answer.c_str();
    EXPECT_FALSE(answers("linked"));
    EXPECT_TRUE(eventually([&] { return !host.tend(); }));
}

TEST_F(IndexHostTest, OneThatIsSlowToStopHoldsUpNoOther) {
    add_worktree("third");
    cli::IndexHost host;
    ASSERT_EQ(host.add(config("main")), "");
    ASSERT_TRUE(ready("main"));
    ASSERT_EQ(join("linked"), "");
    ASSERT_EQ(join("third"), "");
    ASSERT_TRUE(ready("linked"));
    ASSERT_TRUE(ready("third"));

    // A request to linked whose body never comes: its worker waits for it.
    const int slow = begin_request(
        "linked", "POST /search HTTP/1.1\r\nHost: x\r\nContent-Length: 9\r\n\r\n");
    ASSERT_GE(slow, 0);
    std::this_thread::sleep_for(200ms);

    // Forced: after five seconds the end of the process would follow.
    std::string error;
    ASSERT_TRUE(client("linked").shutdown(true, error)) << error;
    ASSERT_TRUE(eventually([&] { return !answers("linked"); }));
    host.tend();
    ASSERT_TRUE(client("third").shutdown(true, error)) << error;
    EXPECT_TRUE(eventually(
        [&] { return host.tend() && !there("third"); }, 2s));
    EXPECT_TRUE(there("linked")) << "it was not slow";
    const auto until = std::chrono::steady_clock::now() + 6s;
    while (std::chrono::steady_clock::now() < until) {
        host.tend();
        std::this_thread::sleep_for(50ms);
    }
    EXPECT_TRUE(defines("main", "InMain"));

    ::close(slow);
    EXPECT_TRUE(eventually(
        [&] { return host.tend() && !there("linked"); }));
    EXPECT_TRUE(defines("main", "InMain"));
}

TEST_F(IndexHostTest, TakesNoneIntoAProcessWithASettingOfItsOwn) {
    ::setenv("LCI_ERROR_REPORT", "capture", 1);
    cli::IndexHost host;
    const std::string added = host.add(config("main"));
    const std::string joined = join("linked");
    ::unsetenv("LCI_ERROR_REPORT");
    EXPECT_EQ(added, "");
    EXPECT_NE(joined, "");
    EXPECT_FALSE(answers("linked"));
}

TEST_F(IndexHostTest, PlaceIsTheSameInEveryWorktree) {
    fs::create_directories(tree("main") / "sub");
    fs::create_directories(tree("linked") / "sub");
    const auto main = git::place_in_repository(tree("main").string());
    ASSERT_TRUE(main);
    EXPECT_EQ(main, git::place_in_repository(tree("linked").string()));
    const auto sub = git::place_in_repository((tree("main") / "sub").string());
    EXPECT_EQ(sub, git::place_in_repository((tree("linked") / "sub").string()));
    EXPECT_NE(sub, main);
    EXPECT_FALSE(git::place_in_repository(base_.string()));
    EXPECT_FALSE(git::place_in_repository((base_ / "gone").string()));

    // A worktree whose repository is gone is in none.
    fs::remove_all(tree("main"));
    EXPECT_FALSE(git::place_in_repository(tree("linked").string()));
}

}  // namespace
}  // namespace lci

#endif  // _WIN32
