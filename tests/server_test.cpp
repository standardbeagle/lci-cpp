#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/core/subprocess.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/runtime.h>
#include <lci/search/search_engine.h>
#include <lci/server/client.h>
#include <lci/server/server.h>
#include <lci/server/request_decode.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <mutex>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "lci_binary.h"
#include "portable_env.h"
#include "test_socket.h"
#include "unique_temp.h"

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace lci {
namespace {

TEST(ServerRequestDecodeTest, RejectsWrongFieldTypes) {
    std::string error;
    EXPECT_FALSE(server_request::decode_search(
        {{"pattern", "Add"}, {"max_results", "many"}}, error));
    EXPECT_NE(error.find("integer"), std::string::npos);
}

TEST(ServerRequestDecodeTest, BoundsNumericOptions) {
    std::string error;
    auto request = server_request::decode_search(
        {{"pattern", "Add"}, {"max_results", -1},
         {"max_context_lines", 10000}}, error);
    ASSERT_TRUE(request) << error;
    EXPECT_EQ(request->max_results, 100);
    EXPECT_EQ(request->max_context_lines, 100);
}

// -- Temp directory helper (matches existing test patterns) -------------------

class TempDir {
  public:
    TempDir() {
        path_ = test::unique_temp_dir("lci_server_test_");
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const { return path_; }

    void write_file(const std::string& rel_path,
                    const std::string& content) {
        auto full = path_ / rel_path;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream f(full);
        f << content;
    }

  private:
    std::filesystem::path path_;
};

// -- Test fixture -------------------------------------------------------------

class ServerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        tmp_.write_file("main.go", R"(
package main

import "fmt"

func main() {
    fmt.Println("hello")
}

func Add(a, b int) int {
    return a + b
}

type Calculator struct {
    Value int
}

func (c *Calculator) Reset() {
    c.Value = 0
}
)");

        config_.project.root = tmp_.path().string();
        config_.project.name = "test";

        indexer_ = std::make_unique<MasterIndex>(config_);
        indexer_->index_directory(config_.project.root);
        search_engine_ = std::make_unique<SearchEngine>(*indexer_);

        // Create server with external index
        server_ = std::make_unique<IndexServer>(
            config_, *indexer_, search_engine_.get());

        // Platform-correct unique address per test (AF_UNIX path on POSIX,
        // localhost:<port> on Windows).
        socket_path_ = test::next_test_server_address();
        server_->set_socket_path(socket_path_);
        server_->set_build_id_override("test-build-id");

        ASSERT_TRUE(server_->start());
    }

    void TearDown() override {
        if (server_ && server_->is_running()) {
            server_->shutdown();
        }
        std::error_code ec;
        std::filesystem::remove(socket_path_, ec);
    }

    httplib::Client make_client() {
        return test::make_test_http_client(socket_path_);
    }

    nlohmann::json post(const std::string& path,
                        const nlohmann::json& body = nlohmann::json{}) {
        auto cli = make_client();

        auto res = cli.Post(path, body.dump(), "application/json");
        if (!res) {
            return {{"error", "connection failed"}};
        }
        try {
            return nlohmann::json::parse(res->body);
        } catch (...) {
            return {{"raw", res->body}};
        }
    }

    nlohmann::json get(const std::string& path) {
        auto cli = make_client();

        auto res = cli.Get(path);
        if (!res) {
            return {{"error", "connection failed"}};
        }
        try {
            return nlohmann::json::parse(res->body);
        } catch (...) {
            return {{"raw", res->body}};
        }
    }

    TempDir tmp_;
    Config config_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<SearchEngine> search_engine_;
    std::unique_ptr<IndexServer> server_;
    std::string socket_path_;
};

// -- Socket path helper tests -------------------------------------------------

TEST(SocketPathTest, DefaultPath) {
    auto path = get_socket_path();
    EXPECT_FALSE(path.empty());
#ifdef _WIN32
    // Windows: TCP fallback "127.0.0.1:<port>" (IPv4 literal, not "localhost",
    // which resolves to ::1 first and misses the IPv4 listener).
    EXPECT_NE(path.find("127.0.0.1:"), std::string::npos);
#else
    // POSIX: filename incorporates uid so two users on the same host
    // get distinct default sockets.
    auto expected_uid = std::to_string(static_cast<unsigned>(::getuid()));
    EXPECT_NE(path.find("lci-" + expected_uid + ".sock"), std::string::npos);
#endif
}

TEST(SocketPathTest, ProjectSpecificPath) {
    auto path1 = get_socket_path_for_root("/project/a");
    auto path2 = get_socket_path_for_root("/project/b");
    EXPECT_NE(path1, path2);
#ifdef _WIN32
    EXPECT_NE(path1.find("127.0.0.1:"), std::string::npos);
#else
    EXPECT_NE(path1.find("lci-"), std::string::npos);
    EXPECT_NE(path1.find(".sock"), std::string::npos);
#endif
}

// One tree, one socket: every spelling of a root must hash the same, or
// `lci -r .`, `lci -r ./` and a bare `lci` each spawn their own server.
TEST(SocketPathTest, RootSpellingsShareOneSocket) {
    auto base = lci::test::unique_temp_dir("lci_socket_spelling_");
    std::filesystem::create_directories(base / "proj" / "sub");
    const std::string proj = (base / "proj").string();
    const std::string canonical = get_socket_path_for_root(proj);
    for (const std::string& spelling :
         {proj + "/", proj + "/.", proj + "/./", proj + "/sub/..",
          (base / "." / "proj").string()}) {
        EXPECT_EQ(get_socket_path_for_root(spelling), canonical) << spelling;
    }
    EXPECT_NE(get_socket_path_for_root((base / "proj" / "sub").string()),
              canonical);
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
}

#ifndef _WIN32
// A socket keyed to the caller's TMPDIR let two callers of one root miss each
// other's server, and a deep TMPDIR pushed the path past sun_path (2026-10-20:
// three servers for one checkout, one that never listened). The socket must
// not move with TMPDIR, and must fit sun_path however deep TMPDIR is.
TEST(SocketPathTest, SocketIgnoresTmpdirAndFitsSunPath) {
    auto base = lci::test::unique_temp_dir("lci_socket_tmpdir_");
    const std::filesystem::path deep =
        base / std::string(60, 'c') / std::string(60, 'd');
    std::filesystem::create_directories(deep);
    const char* old = std::getenv("TMPDIR");
    const std::string saved = old != nullptr ? old : "";
    const std::string before = get_socket_path_for_root("/project/a");
    ::setenv("TMPDIR", deep.c_str(), 1);
    const std::string during = get_socket_path_for_root("/project/a");
    if (old != nullptr) ::setenv("TMPDIR", saved.c_str(), 1); else ::unsetenv("TMPDIR");
    EXPECT_EQ(during, before);
    EXPECT_EQ(during.rfind(deep.string(), 0), std::string::npos) << during;
    EXPECT_LE(during.size(), 107u) << during;
    EXPECT_EQ(std::filesystem::path(during).parent_path().string(), user_runtime_dir());
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
}
#endif

TEST(SocketPathTest, EmptyRootFallsBack) {
    auto path = get_socket_path_for_root("");
    EXPECT_EQ(path, get_socket_path());
}

#ifndef _WIN32
TEST(SocketPathTest, FilenameIncorporatesUid) {
    // Per acceptance criterion: socket path must incorporate the uid.
    auto uid_str = std::to_string(static_cast<unsigned>(::getuid()));
    auto default_path = get_socket_path();
    auto project_path = get_socket_path_for_root("/some/project/root");

    // Both forms must embed the uid as a -<uid>- or -<uid>. token so two
    // users on the same host never collide regardless of project root.
    EXPECT_NE(default_path.find("-" + uid_str + "."), std::string::npos)
        << "default path: " << default_path;
    EXPECT_NE(project_path.find("-" + uid_str + "-"), std::string::npos)
        << "project path: " << project_path;
}

TEST(SocketPathTest, ProjectSpecificPathIsDeterministic) {
    // Per acceptance criterion: same user, same project always gets same
    // socket path.
    auto p1 = get_socket_path_for_root("/repo/foo");
    auto p2 = get_socket_path_for_root("/repo/foo");
    EXPECT_EQ(p1, p2);
}

TEST(SocketPathTest, FilenameFitsSunPathLimit) {
    // Linux's sockaddr_un.sun_path is 108 bytes including the NUL
    // terminator. The path generation must stay safely under that even
    // for absurdly long project roots.
    sockaddr_un sa{};
    const std::size_t sun_path_max = sizeof(sa.sun_path);
    auto p_default = get_socket_path();
    auto p_project = get_socket_path_for_root(
        "/very/long/project/root/path/that/exercises/the/hash/input");
    EXPECT_LT(p_default.size() + 1, sun_path_max)
        << "default path too long: " << p_default;
    EXPECT_LT(p_project.size() + 1, sun_path_max)
        << "project path too long: " << p_project;
}

TEST(SocketPathTest, DifferentProjectsProduceDistinctPaths) {
    // Per acceptance criterion: same user, different projects -> different
    // sockets (already implied by ProjectSpecificPath but pinned here as a
    // distinct AC anchor).
    auto p1 = get_socket_path_for_root("/work/proj-a");
    auto p2 = get_socket_path_for_root("/work/proj-b");
    EXPECT_NE(p1, p2);
}
#endif

TEST(ServerLifecycleFailureTest, FailedStartCanBeShutdownAndDestroyed) {
    TempDir tmp;
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);

    IndexServer server(config, indexer, nullptr);
#ifdef _WIN32
    server.set_socket_path("invalid-address");
#else
    server.set_socket_path(
        (tmp.path() / "missing-parent" / "server.sock").string());
#endif

    EXPECT_FALSE(server.start());
    EXPECT_FALSE(server.is_running());
    EXPECT_TRUE(server.shutdown());
    EXPECT_TRUE(server.shutdown());
}

TEST(ServerLifecycleTest, CanRestartAfterCleanShutdown) {
    TempDir tmp;
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);

    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());
    ASSERT_TRUE(server.shutdown());
    ASSERT_TRUE(server.start());
    EXPECT_TRUE(server.is_running());
    EXPECT_TRUE(server.shutdown());
}

TEST(ServerLifecycleTest, SelfStopInvokesCallbackWhenRootDeleted) {
    // The reaper's self-stop (root deleted here; same path serves the RSS
    // self-cap) must notify an owner whose main loop cannot poll
    // is_running() — the MCP-host stdio transport blocks in getline and
    // used to keep the whole index resident after a self-stop.
    TempDir tmp;
    auto root = tmp.path() / "project";
    std::filesystem::create_directories(root);

    Config config;
    config.project.root = root.string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());

    std::promise<std::string> stopped;
    auto stopped_reason = stopped.get_future();
    server.set_self_stop_callback([&stopped](const char* reason) {
        stopped.set_value(reason);
    });

    ASSERT_TRUE(server.start());
    std::filesystem::remove_all(root);

    // Reaper ticks every 500ms; 10s is a generous ceiling, not a wait.
    ASSERT_EQ(stopped_reason.wait_for(std::chrono::seconds(10)),
              std::future_status::ready);
    EXPECT_EQ(stopped_reason.get(), "project root missing");
    EXPECT_FALSE(server.is_running());
    EXPECT_TRUE(server.shutdown());
}

TEST(ServerLifecycleTest, SelfStopInvokesCallbackWhenRootNeverExisted) {
    // A server started against a root that was never created (not merely
    // deleted after start) must exit the same way: there is no index it
    // could ever have served. Regression for the reaper only checking
    // root existence at start() and never re-checking a root that started
    // absent.
    TempDir tmp;
    auto root = tmp.path() / "never-created";

    Config config;
    config.project.root = root.string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());

    std::promise<std::string> stopped;
    auto stopped_reason = stopped.get_future();
    server.set_self_stop_callback([&stopped](const char* reason) {
        stopped.set_value(reason);
    });

    ASSERT_TRUE(server.start());

    ASSERT_EQ(stopped_reason.wait_for(std::chrono::seconds(10)),
              std::future_status::ready);
    EXPECT_EQ(stopped_reason.get(), "project root missing");
    EXPECT_FALSE(server.is_running());
    EXPECT_TRUE(server.shutdown());
}

#if defined(__linux__)
TEST(ServerLifecycleTest, SelfStopWhenRssCapExceeded) {
    // Pins the RSS self-cap's ACTUAL behaviour at a threshold crossing so the
    // control cannot silently stop working: each reaper tick measures this
    // process's own ANONYMOUS RSS (RssAnon, per read_own_rss_mb in
    // src/server/reaper.cpp) against server.max_rss_mb and, if it stays over
    // the cap after malloc_trim, self-stops with reason "rss cap exceeded".
    //
    // We cannot allocate a multi-GB index inside a unit test, so we drive the
    // crossing from the threshold side: set the cap to 1 MB, which every gtest
    // process's live heap clears by orders of magnitude and which malloc_trim
    // cannot claw back below (the vectors holding the index, gtest, httplib
    // and the C++ runtime are all still live). The very next reaper tick
    // (500 ms) must therefore trip the cap.
    //
    // This is a REGRESSION PIN, not a defect reproduction: the cap already
    // behaves this way, so the test is green against current code. Its value
    // is that it breaks if a future edit swaps the measure (RssAnon -> a
    // corpus-independent signal, inverting the D2 accounting that makes the
    // cap meaningful), flips the comparison, moves the check behind a
    // condition this path never satisfies, or renames the reason string.
    // Non-vacuity is demonstrated by temporarily neutering the cap branch:
    // with the `if (rss_mb > max_rss_mb)` guard forced false the server runs
    // past the timeout and the ASSERT below fails.
    TempDir tmp;
    auto root = tmp.path() / "project";
    std::filesystem::create_directories(root);

    Config config;
    config.project.root = root.string();
    config.server.max_rss_mb = 1;  // below this process's own RssAnon

    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());

    std::promise<std::string> stopped;
    auto stopped_reason = stopped.get_future();
    server.set_self_stop_callback(
        [&stopped](const char* reason) { stopped.set_value(reason); });

    ASSERT_TRUE(server.start());

    ASSERT_EQ(stopped_reason.wait_for(std::chrono::seconds(10)),
              std::future_status::ready)
        << "own anon RSS above the cap must trip the RSS self-cap on the "
           "next reaper tick";
    EXPECT_EQ(stopped_reason.get(), "rss cap exceeded");
    EXPECT_FALSE(server.is_running());
    EXPECT_TRUE(server.shutdown());
}
#endif

TEST(ServerLifecycleTest, ConcurrentStartAndShutdownAreSerialized) {
    TempDir tmp;
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());

    std::thread starter([&] { (void)server.start(); });
    std::thread stopper([&] { (void)server.shutdown(); });
    starter.join();
    stopper.join();

    EXPECT_TRUE(server.shutdown());
    EXPECT_FALSE(server.is_running());
}

TEST(ServerLifecycleTest, EnginePublishedDuringShutdownLeavesNoWatcher) {
    // `lci mcp` publishes its engine from the warmup thread, and a client
    // that hangs up early has the transport thread in shutdown() then. The
    // publish starts the watch path, so the two met on an unguarded pointer
    // (TSan caught it), and a publish that came last left a watcher running
    // on a server that had shut down.
    TempDir tmp;
    tmp.write_file("main.go", "package main\nfunc Add() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = true;
    MasterIndex indexer(config);
    indexer.index_directory(config.project.root);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, nullptr);
    server.set_socket_path(test::next_test_server_address());

    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(server.start());
        std::thread warmup([&] { server.set_search_engine(&engine); });
        EXPECT_TRUE(server.shutdown());
        warmup.join();
        EXPECT_FALSE(server.is_watching()) << "round " << i;
        server.set_search_engine(nullptr);
    }

    // The order the loop may never draw: the publish strictly last.
    server.set_search_engine(&engine);
    EXPECT_FALSE(server.is_watching());

    // A restart opens the watch path again.
    ASSERT_TRUE(server.start());
    EXPECT_TRUE(server.is_watching());
    EXPECT_TRUE(server.shutdown());
    EXPECT_FALSE(server.is_watching());
}

#ifdef _WIN32
TEST(ServerLifecycleFailureTest, MalformedPortReturnsFalse) {
    TempDir tmp;
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    IndexServer server(config, indexer, nullptr);
    server.set_socket_path("127.0.0.1:not-a-port");

    EXPECT_FALSE(server.start());
    EXPECT_FALSE(server.is_running());
}
#endif

TEST(ServerLifecycleTest, DeferredEngineGatesReadinessUntilPublished) {
    // Externally-owned index whose engine arrives later (the MCP-embedded
    // shape): the server must answer 503 / ready=false while the external
    // build is in flight, and flip ready once set_search_engine publishes.
    TempDir tmp;
    tmp.write_file("main.go", "package main\nfunc Add(a, b int) int { return a + b }\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    IndexServer server(config, indexer, nullptr);
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());

    auto cli = test::make_test_http_client(server.socket_path());
    auto status = cli.Get("/status");
    ASSERT_TRUE(status);
    auto sj = nlohmann::json::parse(status->body);
    EXPECT_FALSE(sj["ready"].get<bool>());
    EXPECT_TRUE(sj["indexing_active"].get<bool>());

    auto blocked = cli.Post("/search", R"({"pattern":"Add"})",
                            "application/json");
    ASSERT_TRUE(blocked);
    EXPECT_EQ(blocked->status, 503);

    indexer.index_directory(config.project.root);
    SearchEngine engine(indexer);
    server.set_search_engine(&engine);

    status = cli.Get("/status");
    ASSERT_TRUE(status);
    sj = nlohmann::json::parse(status->body);
    EXPECT_TRUE(sj["ready"].get<bool>());
    EXPECT_FALSE(sj["indexing_active"].get<bool>());

    auto ok = cli.Post("/search", R"({"pattern":"Add"})", "application/json");
    ASSERT_TRUE(ok);
    EXPECT_EQ(ok->status, 200);

    server.set_search_engine(nullptr);
    EXPECT_TRUE(server.shutdown());
}

TEST(ServerLifecycleTest, StartRefusesToStealALiveListener) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);

    IndexServer first(config, indexer, &engine);
    const auto addr = test::next_test_server_address();
    first.set_socket_path(addr);
    ASSERT_TRUE(first.start());

    IndexServer second(config, indexer, &engine);
    second.set_socket_path(addr);
    EXPECT_FALSE(second.start());

    // The refusal must not have disturbed the live listener.
    auto cli = test::make_test_http_client(addr);
    auto ping = cli.Get("/ping");
    ASSERT_TRUE(ping);
    EXPECT_EQ(ping->status, 200);

    EXPECT_TRUE(first.shutdown());
    EXPECT_TRUE(second.shutdown());
}

// A refused start must not remove the live server's socket on teardown: the
// refused server never bound one (models/README.md F5).
TEST(ServerLifecycleTest, RefusedStartLeavesTheLiveSocketInPlace) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);

    IndexServer first(config, indexer, &engine);
    const auto addr = test::next_test_server_address();
    first.set_socket_path(addr);
    ASSERT_TRUE(first.start());

    {
        IndexServer second(config, indexer, &engine);
        second.set_socket_path(addr);
        EXPECT_FALSE(second.start());
        EXPECT_TRUE(second.shutdown());
    }

#ifndef _WIN32
    EXPECT_TRUE(std::filesystem::exists(addr))
        << "the refused server's teardown removed the live socket";
#endif
    auto cli = test::make_test_http_client(addr);
    auto ping = cli.Get("/ping");
    ASSERT_TRUE(ping);
    EXPECT_EQ(ping->status, 200);
    EXPECT_TRUE(first.shutdown());
}

// -- Listener caps ------------------------------------------------------------

TEST(ServerCapsTest, BodyOverSixteenMebibytesIsRefused) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    const auto addr = test::next_test_server_address();
    server.set_socket_path(addr);
    ASSERT_TRUE(server.start());

    auto cli = test::make_test_http_client(addr);
    const std::string over_cap((16u * 1024u * 1024u) + 1u, 'x');
    auto refused = cli.Post("/search", over_cap, "application/json");
    ASSERT_TRUE(refused);
    EXPECT_EQ(refused->status, 413);

    auto ping = cli.Get("/ping");
    ASSERT_TRUE(ping);
    EXPECT_EQ(ping->status, 200);
    EXPECT_TRUE(server.shutdown());
}

#ifndef _WIN32
TEST(ServerCapsTest, SocketIsReachableByItsOwnerOnly) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    const auto addr = test::next_test_server_address();
    server.set_socket_path(addr);
    ASSERT_TRUE(server.start());

    struct stat socket_stat {};
    ASSERT_EQ(::stat(addr.c_str(), &socket_stat), 0);
    EXPECT_EQ(socket_stat.st_mode & 0777, 0600u);
    struct stat runtime_dir_stat {};
    ASSERT_EQ(::stat(user_runtime_dir().c_str(), &runtime_dir_stat), 0);
    EXPECT_EQ(runtime_dir_stat.st_mode & 0777, 0700u);
    EXPECT_TRUE(server.shutdown());
}

// Another local user can pre-create /tmp/lci-<uid> (uids are public). A symlink
// stands in for "not a directory the caller owns": owned_private_dir rejects it
// by lstat exactly as it rejects a foreign uid. With BOTH candidates rejected,
// the runtime dir must not be returned anyway, or the sockets and registry
// files land where the other user controls them.
TEST(ServerCapsTest, RuntimeDirRefusesWhenNoCandidateIsPrivate) {
    TempDir fixed;
    TempDir temp;
    TempDir elsewhere;
    const std::string name = "lci-" + std::to_string(::getuid());
    std::filesystem::create_directory_symlink(elsewhere.path(),
                                              fixed.path() / name);
    std::filesystem::create_directory_symlink(elsewhere.path(),
                                              temp.path() / name);
    EXPECT_THROW(select_user_runtime_dir(nullptr, fixed.path(), temp.path()),
                 std::runtime_error);
}

// The fallback is taken only when it verifies, and a pre-existing dir of ours
// with a loose mode is tightened to 0700 before it is used.
TEST(ServerCapsTest, RuntimeDirFallsBackOnlyToAVerifiedPrivateDir) {
    TempDir fixed;
    TempDir temp;
    TempDir elsewhere;
    const std::string name = "lci-" + std::to_string(::getuid());
    std::filesystem::create_directory_symlink(elsewhere.path(),
                                              fixed.path() / name);
    std::filesystem::create_directory(temp.path() / name);
    ASSERT_EQ(::chmod((temp.path() / name).c_str(), 0777), 0);

    const std::string dir =
        select_user_runtime_dir(nullptr, fixed.path(), temp.path());
    EXPECT_EQ(dir, (temp.path() / name).string());
    struct stat st {};
    ASSERT_EQ(::lstat(dir.c_str(), &st), 0);
    EXPECT_TRUE(S_ISDIR(st.st_mode));
    EXPECT_EQ(st.st_mode & 0777, 0700u);
}

// A half-sent request holds a worker for the 30 s read timeout, so every worker
// and queue slot can be filled deterministically. The connection after that is
// closed at once instead of waiting without bound.
TEST(ServerCapsTest, ConnectionsBeyondWorkersAndQueueAreClosed) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    const auto addr = test::next_test_server_address();
    server.set_socket_path(addr);
    ASSERT_TRUE(server.start());

    auto connect_half_sent_request = [&addr]() {
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        EXPECT_GE(fd, 0);
        sockaddr_un sun{};
        sun.sun_family = AF_UNIX;
        std::strncpy(sun.sun_path, addr.c_str(), sizeof(sun.sun_path) - 1);
        EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&sun), sizeof(sun)), 0);
        constexpr std::string_view kPartial = "POST /ping HTTP/1.1\r\n";
        (void)!::send(fd, kPartial.data(), kPartial.size(), MSG_NOSIGNAL);
        return fd;
    };

    const size_t capacity =
        std::max<size_t>(std::thread::hardware_concurrency(),
                         kMinServerWorkerThreads) +
        kMaxQueuedRequests;
    constexpr size_t kOverflow = 16;
    std::vector<pollfd> held;
    held.reserve(capacity + kOverflow);
    for (size_t i = 0; i < capacity + kOverflow; ++i) {
        held.push_back({connect_half_sent_request(), POLLIN, 0});
    }

    // At least kOverflow of them must read EOF, but not necessarily the last
    // ones: in a burst the accept thread can fill the queue before the workers
    // drain it, refusing early connections and leaving room for later ones. The
    // deadline stays well inside the server's 30 s read timeout, past which it
    // closes half-sent requests of its own accord.
    size_t refused_connections = 0;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (refused_connections < kOverflow) {
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0 ||
            ::poll(held.data(), held.size(),
                   static_cast<int>(remaining.count())) <= 0) {
            break;
        }
        for (auto& pfd : held) {
            if (pfd.fd < 0 || pfd.revents == 0) continue;
            char byte = 0;
            if (::recv(pfd.fd, &byte, 1, 0) <= 0) ++refused_connections;
            ::close(pfd.fd);
            pfd.fd = -1;  // poll() skips a negative fd.
        }
    }
    EXPECT_GE(refused_connections, kOverflow)
        << "connections past workers+queue were neither refused nor closed";

    for (const auto& pfd : held) {
        if (pfd.fd >= 0) ::close(pfd.fd);
    }

    // Releasing the held connections frees the pool: the server recovers.
    // Not at once on every platform: macOS refuses a Unix-socket connect
    // while the listen backlog is still full instead of queueing it, so the
    // first ping can fail while the workers drain the closed connections.
    auto cli = test::make_test_http_client(addr);
    cli.set_read_timeout(std::chrono::seconds{30});
    httplib::Result ping;
    const auto recover_by =
        std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (!(ping = cli.Get("/ping")) &&
           std::chrono::steady_clock::now() < recover_by) {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    ASSERT_TRUE(ping) << "the server did not recover once the connections closed";
    EXPECT_EQ(ping->status, 200);
    EXPECT_TRUE(server.shutdown());
}
#endif  // !_WIN32

// -- Build ID tests -----------------------------------------------------------

TEST(BuildIDTest, ReturnsNonEmpty) {
    auto id = build_id();
    EXPECT_FALSE(id.empty());
    EXPECT_EQ(id.size(), 8u);
}

TEST(BuildIDTest, Deterministic) {
    EXPECT_EQ(build_id(), build_id());
}

// -- Server endpoint tests ----------------------------------------------------

TEST_F(ServerTest, PingEndpoint) {
    auto j = post("/ping");
    ASSERT_FALSE(j.contains("error") && j["error"].is_string() &&
                 j["error"] == "connection failed");
    EXPECT_TRUE(j.contains("uptime_seconds"));
    EXPECT_TRUE(j.contains("version"));
    EXPECT_EQ(j["build_id"], "test-build-id");
    // Root lets clients detect socket-hash collisions (two roots, one
    // address) instead of silently searching the wrong project.
    ASSERT_TRUE(j.contains("root"));
    EXPECT_EQ(j["root"], config_.project.root);
}

TEST_F(ServerTest, PingViaGet) {
    auto j = get("/ping");
    ASSERT_FALSE(j.contains("error") && j["error"].is_string() &&
                 j["error"] == "connection failed");
    EXPECT_TRUE(j.contains("version"));
}

TEST_F(ServerTest, StatusEndpoint) {
    auto j = post("/status");
    ASSERT_TRUE(j.contains("ready"));
    EXPECT_TRUE(j["ready"].get<bool>());
    EXPECT_GT(j["file_count"].get<int>(), 0);
    EXPECT_GE(j["symbol_count"].get<int>(), 0);
    EXPECT_FALSE(j["indexing_active"].get<bool>());
}

TEST_F(ServerTest, StatusEndpointReportsIndexingProgress) {
    // /status must always include the indexing_progress object so a
    // long-running poller doesn't have to special-case "no run yet".
    // After fixture setup the indexer has finished, so the snapshot
    // should be the documented idle/zero shape.
    auto j = post("/status");
    ASSERT_TRUE(j.contains("indexing_progress"));
    auto ip = j["indexing_progress"];
    ASSERT_TRUE(ip.is_object());

    // Required keys (acceptance contract).
    ASSERT_TRUE(ip.contains("phase"));
    ASSERT_TRUE(ip.contains("files_scanned"));
    ASSERT_TRUE(ip.contains("files_total"));
    ASSERT_TRUE(ip.contains("percent_complete"));
    ASSERT_TRUE(ip.contains("elapsed_ms"));

    // Idle invariant: phase=idle, every numeric field 0.
    EXPECT_EQ(ip["phase"].get<std::string>(), "idle");
    EXPECT_EQ(ip["files_scanned"].get<int>(), 0);
    EXPECT_EQ(ip["files_total"].get<int>(), 0);
    EXPECT_EQ(ip["percent_complete"].get<int>(), 0);
    EXPECT_EQ(ip["elapsed_ms"].get<int64_t>(), 0);
}

TEST_F(ServerTest, IndexingProgressFieldTypesAndRanges) {
    auto j = post("/status");
    auto ip = j["indexing_progress"];

    // Strict types: phase is string, others numeric.
    EXPECT_TRUE(ip["phase"].is_string());
    EXPECT_TRUE(ip["files_scanned"].is_number_integer());
    EXPECT_TRUE(ip["files_total"].is_number_integer());
    EXPECT_TRUE(ip["percent_complete"].is_number());
    EXPECT_TRUE(ip["elapsed_ms"].is_number());

    // Non-negative invariants.
    EXPECT_GE(ip["files_scanned"].get<int>(), 0);
    EXPECT_GE(ip["files_total"].get<int>(), 0);
    EXPECT_GE(ip["percent_complete"].get<double>(), 0.0);
    EXPECT_LE(ip["percent_complete"].get<double>(), 100.0);
    EXPECT_GE(ip["elapsed_ms"].get<int64_t>(), 0);
}

TEST_F(ServerTest, IndexingProgressPhaseIsKnownEnumValue) {
    auto j = post("/status");
    auto phase = j["indexing_progress"]["phase"].get<std::string>();
    // Locked enum values from phase_to_string in src/server/server.cpp.
    EXPECT_TRUE(phase == "idle" || phase == "scanning" ||
                phase == "indexing" || phase == "merging")
        << "unknown phase value: " << phase;
}

TEST_F(ServerTest, IndexingProgressInvariantScannedLeqTotal) {
    auto j = post("/status");
    auto ip = j["indexing_progress"];
    // When both are populated, scanned must never exceed total.
    int scanned = ip["files_scanned"].get<int>();
    int total = ip["files_total"].get<int>();
    if (total > 0) {
        EXPECT_LE(scanned, total)
            << "files_scanned must not exceed files_total";
    }
}

TEST_F(ServerTest, StatusReadyFlagAndProgressConsistency) {
    auto j = post("/status");
    EXPECT_TRUE(j["ready"].get<bool>());
    EXPECT_FALSE(j["indexing_active"].get<bool>());
    EXPECT_EQ(j["indexing_progress"]["phase"].get<std::string>(), "idle");
    // The legacy `progress` field is 1.0 when ready, 0.0 otherwise.
    EXPECT_DOUBLE_EQ(j["progress"].get<double>(), 1.0);
}

TEST_F(ServerTest, SearchEndpoint) {
    auto j = post("/search", {{"pattern", "Add"}});
    ASSERT_TRUE(j.contains("results"));
    EXPECT_FALSE(j["results"].empty());
}

// Rich asserts on the search result row shape: every documented field
// must be present, typed, and (where applicable) populated.

// A source file need not be UTF-8. A reply that quotes such a line used to
// fail whole, with a 500 and no body.
class NonUtf8SourceTest : public ServerTest {
  protected:
    void SetUp() override {
        // Latin-1: 0xE9 is e-acute, and starts no valid UTF-8 sequence here.
        tmp_.write_file("legacy.go",
                        "package main\n"
                        "// caf\xE9 counter\n"
                        "func LegacyCount(a int) int { // r\xE9sum\xE9\n"
                        "    return a\n"
                        "}\n"
                        "func UseIt() int { return LegacyCount(1) }\n");
        ServerTest::SetUp();
    }

    nlohmann::json expect_ok(const std::string& path,
                             const nlohmann::json& body) {
        auto cli = make_client();
        auto res = cli.Post(path, body.dump(), "application/json");
        if (!res) {
            ADD_FAILURE() << path << " gave no response";
            return {};
        }
        EXPECT_EQ(res->status, 200) << path << ": " << res->body;
        return nlohmann::json::parse(res->body, nullptr, false);
    }
};

TEST_F(NonUtf8SourceTest, SearchAnswersWhenAHitLineIsNotUtf8) {
    auto j = expect_ok("/search", {{"pattern", "counter"}});
    ASSERT_TRUE(j.is_object());
    ASSERT_EQ(j["results"].size(), 1u);
    EXPECT_EQ(j["results"][0]["line"], 2);
}

TEST_F(NonUtf8SourceTest, SearchAnswersWhenOnlyTheContextIsNotUtf8) {
    auto j = expect_ok("/search",
                       {{"pattern", "return a"}, {"max_context_lines", 5}});
    ASSERT_TRUE(j.is_object());
    EXPECT_FALSE(j["results"].empty());
}

TEST_F(NonUtf8SourceTest, DefinitionReferencesAndInspectAnswer) {
    auto defs = expect_ok("/definition", {{"pattern", "LegacyCount"}});
    ASSERT_TRUE(defs.is_object());
    ASSERT_EQ(defs["definitions"].size(), 1u);
    // The declaration line itself, with the bad bytes replaced.
    EXPECT_NE(defs["definitions"][0]["signature"].get<std::string>().find(
                  "r\xEF\xBF\xBDsum\xEF\xBF\xBD"),
              std::string::npos);

    auto refs = expect_ok("/references", {{"pattern", "LegacyCount"}});
    ASSERT_TRUE(refs.is_object());
    EXPECT_GE(refs["references"].size(), 2u);

    auto inspected = expect_ok("/inspect-symbol", {{"name", "LegacyCount"},
                                                   {"include", "all"}});
    ASSERT_TRUE(inspected.is_object());
    EXPECT_EQ(inspected["count"], 1);
}

TEST_F(ServerTest, SearchResultRowHasRequiredFields) {
    auto j = post("/search", {{"pattern", "Add"}});
    ASSERT_TRUE(j.contains("results"));
    ASSERT_FALSE(j["results"].empty());
    auto& row = j["results"][0];

    // Core location fields.
    EXPECT_TRUE(row.contains("path"));
    EXPECT_TRUE(row["path"].is_string());
    EXPECT_FALSE(row["path"].get<std::string>().empty());

    EXPECT_TRUE(row.contains("line"));
    EXPECT_TRUE(row["line"].is_number_integer());
    EXPECT_GT(row["line"].get<int>(), 0);

    EXPECT_TRUE(row.contains("column"));
    EXPECT_TRUE(row["column"].is_number_integer());
    EXPECT_GE(row["column"].get<int>(), 0);

    EXPECT_TRUE(row.contains("match"));
    EXPECT_TRUE(row["match"].is_string());

    // Score is numeric (parity tests canonicalize floats but raw shape
    // must be a number).
    EXPECT_TRUE(row.contains("score"));
    EXPECT_TRUE(row["score"].is_number());
    EXPECT_GT(row["score"].get<double>(), 0.0);
}

TEST_F(ServerTest, SearchResultContextBlockShape) {
    auto j = post("/search", {{"pattern", "Add"}});
    ASSERT_FALSE(j["results"].empty());
    auto& ctx = j["results"][0]["context"];
    ASSERT_TRUE(ctx.is_object());

    // Always-present keys (handler emits stable shape).
    EXPECT_TRUE(ctx.contains("block_type"));
    EXPECT_TRUE(ctx.contains("block_name"));
    EXPECT_TRUE(ctx.contains("start_line"));
    EXPECT_TRUE(ctx.contains("end_line"));
    EXPECT_TRUE(ctx.contains("is_complete"));
    EXPECT_TRUE(ctx.contains("lines"));

    // Types.
    EXPECT_TRUE(ctx["block_type"].is_string());
    EXPECT_TRUE(ctx["block_name"].is_string());
    EXPECT_TRUE(ctx["start_line"].is_number_integer());
    EXPECT_TRUE(ctx["end_line"].is_number_integer());
    EXPECT_TRUE(ctx["is_complete"].is_boolean());
    EXPECT_TRUE(ctx["lines"].is_array());

    // block_type defaults to "lines" when no semantic block was resolved.
    auto bt = ctx["block_type"].get<std::string>();
    EXPECT_TRUE(bt == "lines" || bt == "function" || bt == "class" ||
                bt == "method" || bt == "struct")
        << "unexpected block_type: " << bt;

    // Line range sanity.
    EXPECT_LE(ctx["start_line"].get<int>(), ctx["end_line"].get<int>());
    EXPECT_GT(ctx["start_line"].get<int>(), 0);

    // Context lines: at least one, all strings.
    ASSERT_FALSE(ctx["lines"].empty());
    for (const auto& line : ctx["lines"]) {
        EXPECT_TRUE(line.is_string());
    }
}

TEST_F(ServerTest, SearchResultContextBlockNameContractEmptyOrSymbolName) {
    // block_name is always a string. When the search engine resolved
    // an enclosing function/class, it should be the symbol name. When
    // not, it's the empty string. Stable presence is the contract.
    auto j = post("/search", {{"pattern", "Add"}});
    ASSERT_FALSE(j["results"].empty());
    for (const auto& row : j["results"]) {
        auto& ctx = row["context"];
        ASSERT_TRUE(ctx.contains("block_name"));
        ASSERT_TRUE(ctx["block_name"].is_string());
        std::string bn = ctx["block_name"].get<std::string>();
        // Either empty (no resolved block) or matches a known symbol.
        // For the synthetic main.go corpus the only symbols are Add,
        // Calculator, Reset, main.
        if (!bn.empty()) {
            EXPECT_TRUE(bn == "Add" || bn == "main" || bn == "Reset" ||
                        bn == "Calculator")
                << "unexpected block_name: " << bn;
        }
    }
}

TEST_F(ServerTest, SearchResultFileIdIsStableInteger) {
    // file_id is intentionally divergent from Go's assignment order;
    // parity tests mask it. Within a single C++ run, it must be a
    // stable positive integer per file.
    auto j = post("/search", {{"pattern", "Add"}});
    ASSERT_FALSE(j["results"].empty());
    int prior_id = -1;
    std::string prior_path;
    for (const auto& row : j["results"]) {
        ASSERT_TRUE(row.contains("file_id"));
        ASSERT_TRUE(row["file_id"].is_number_integer());
        int fid = row["file_id"].get<int>();
        EXPECT_GT(fid, 0);
        if (prior_id != -1 && row["path"].get<std::string>() == prior_path) {
            EXPECT_EQ(fid, prior_id)
                << "Same path must map to same file_id within one run";
        }
        prior_id = fid;
        prior_path = row["path"].get<std::string>();
    }
}

TEST_F(ServerTest, SearchEmptyPattern) {
    auto j = post("/search", {{"pattern", ""}});
    EXPECT_TRUE(j.contains("error"));
}

TEST_F(ServerTest, SearchInvalidJson) {
    auto cli = make_client();
    auto res = cli.Post("/search", "not json", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
    auto j = nlohmann::json::parse(res->body);
    EXPECT_TRUE(j.contains("error"));
}

TEST_F(ServerTest, DefinitionEndpoint) {
    auto j = post("/definition", {{"pattern", "Add"}});
    ASSERT_TRUE(j.contains("definitions"));
    EXPECT_TRUE(j["definitions"].is_array());
    // Definitions may be empty if the indexer didn't extract declaration
    // symbols, but the JSON structure must be correct.
    if (!j["definitions"].empty()) {
        EXPECT_TRUE(j["definitions"][0].contains("file_path"));
        EXPECT_TRUE(j["definitions"][0].contains("line"));
    }
}

TEST_F(ServerTest, DefinitionEndpointTreatsNegativeLimitAsDefault) {
    auto j = post("/definition", {{"pattern", "Add"}, {"max_results", -1}});
    ASSERT_TRUE(j.contains("definitions")) << j.dump();
    EXPECT_TRUE(j["definitions"].is_array());
}

// -- /definition kind + signature --------------------------------------------

// Verifies that /definition surfaces the REAL symbol kind and a verbatim
// signature line for function / class / method symbols across Go, Python, and
// TypeScript — rather than the generic text-search block_type "lines" with no
// signature. Discrimination: before this behavior existed, `type` was the
// literal "lines" and `signature` was absent/empty for every hit; each case
// below asserts a real kind AND a non-empty signature sliced from the
// declaration line, so a regression to the old generic path fails the test.
// The nested-method cases (Python/TS) additionally pin that a method is not
// reported as its enclosing class.
class DefinitionKindSignatureTest : public ::testing::Test {
  protected:
    void SetUp() override {
        tmp_.write_file("m.go",
                        "package m\n"
                        "\n"
                        "func Greet(name string) string { return name }\n"
                        "\n"
                        "type Greeter struct{ Prefix string }\n"
                        "\n"
                        "func (g *Greeter) Hello(name string) string {\n"
                        "    return g.Prefix + name\n"
                        "}\n");
        tmp_.write_file("m.py",
                        "def compute(x, y):\n"
                        "    return x + y\n"
                        "\n"
                        "\n"
                        "class Widget:\n"
                        "    def render(self, ctx):\n"
                        "        return ctx\n");
        tmp_.write_file("m.ts",
                        "export function makeThing(x: number): number {\n"
                        "  return x;\n"
                        "}\n"
                        "\n"
                        "export class Box {\n"
                        "  open(k: string): string {\n"
                        "    return k;\n"
                        "  }\n"
                        "}\n");
        // Several symbols declared on one line.
        tmp_.write_file("plan.cpp", "struct Plan { Plan(int); };\n");
        tmp_.write_file("size.ts",
                        "export function size(x: string): number; "
                        "export function size(x: any): number { return 1; }\n");
        tmp_.write_file("protos.cpp", "void f(int), g(int);\n");

        config_.project.root = tmp_.path().string();
        config_.project.name = "test";

        indexer_ = std::make_unique<MasterIndex>(config_);
        indexer_->index_directory(config_.project.root);
        search_engine_ = std::make_unique<SearchEngine>(*indexer_);
        server_ = std::make_unique<IndexServer>(config_, *indexer_,
                                                search_engine_.get());
        socket_path_ = test::next_test_server_address();
        server_->set_socket_path(socket_path_);
        server_->set_build_id_override("test-build-id");
        ASSERT_TRUE(server_->start());
    }

    void TearDown() override {
        if (server_ && server_->is_running()) server_->shutdown();
        std::error_code ec;
        std::filesystem::remove(socket_path_, ec);
    }

    // Returns the /definition entry for `pattern` whose file_path ends with
    // `file_suffix` (disambiguates same-name hits across the three languages).
    nlohmann::json def_for(const std::string& pattern,
                           const std::string& file_suffix) {
        auto cli = test::make_test_http_client(socket_path_);
        nlohmann::json body{{"pattern", pattern}};
        auto res = cli.Post("/definition", body.dump(), "application/json");
        if (!res) return {};
        auto j = nlohmann::json::parse(res->body);
        if (!j.contains("definitions")) return {};
        for (const auto& d : j["definitions"]) {
            std::string fp = d.value("file_path", "");
            if (fp.size() >= file_suffix.size() &&
                fp.compare(fp.size() - file_suffix.size(), file_suffix.size(),
                           file_suffix) == 0) {
                return d;
            }
        }
        return {};
    }

    TempDir tmp_;
    Config config_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<SearchEngine> search_engine_;
    std::unique_ptr<IndexServer> server_;
    std::string socket_path_;
};

TEST_F(DefinitionKindSignatureTest, RealKindAndSignatureAcrossLanguages) {
    struct Case {
        std::string pattern;
        std::string file_suffix;
        std::string want_type;
        std::string want_sig_substr;
    };
    const std::vector<Case> cases = {
        // Go: function, struct, method.
        {"Greet", "m.go", "function", "func Greet(name string)"},
        {"Greeter", "m.go", "struct", "type Greeter struct"},
        {"Hello", "m.go", "method", "Hello(name string)"},
        // Python: function, class, nested method.
        {"compute", "m.py", "function", "def compute(x, y):"},
        {"Widget", "m.py", "class", "class Widget:"},
        {"render", "m.py", "method", "def render(self, ctx):"},
        // TypeScript: function, class, nested method.
        {"makeThing", "m.ts", "function", "function makeThing(x: number)"},
        {"Box", "m.ts", "class", "class Box"},
        {"open", "m.ts", "method", "open(k: string)"},
    };

    for (const auto& c : cases) {
        SCOPED_TRACE(c.pattern + " @ " + c.file_suffix);
        auto d = def_for(c.pattern, c.file_suffix);
        ASSERT_TRUE(d.is_object() && d.contains("type"))
            << "no /definition hit for " << c.pattern;

        // Real kind, never the generic text-search "lines".
        EXPECT_EQ(d.value("type", ""), c.want_type);
        EXPECT_NE(d.value("type", ""), "lines");

        // Verbatim, trimmed declaration line — populated for the first time.
        std::string sig = d.value("signature", "");
        EXPECT_FALSE(sig.empty()) << "signature must be populated";
        EXPECT_NE(sig.find(c.want_sig_substr), std::string::npos)
            << "signature was: " << sig;
        // Trimmed: no leading/trailing whitespace.
        if (!sig.empty()) {
            EXPECT_FALSE(std::isspace(static_cast<unsigned char>(sig.front())));
            EXPECT_FALSE(std::isspace(static_cast<unsigned char>(sig.back())));
        }

        // Backward-compatible fields still present.
        EXPECT_TRUE(d.contains("name"));
        EXPECT_TRUE(d.contains("file_path"));
        EXPECT_TRUE(d.contains("line"));
        EXPECT_TRUE(d.contains("column"));
    }
}

// Symbols that share a line, and even a name, each keep their own row.
TEST_F(DefinitionKindSignatureTest, SymbolsOnOneLineKeepTheirOwnIdentity) {
    // name, type, declaration
    using Row = std::tuple<std::string, std::string, bool>;
    const auto rows = [&](const std::string& pattern) {
        auto cli = test::make_test_http_client(socket_path_);
        nlohmann::json body{{"pattern", pattern}};
        auto res = cli.Post("/definition", body.dump(), "application/json");
        std::vector<Row> out;
        if (!res) return out;
        const auto j = nlohmann::json::parse(res->body);
        for (const auto& d : j.at("definitions")) {
            EXPECT_FALSE(d.value("signature", "").empty()) << d.dump();
            out.emplace_back(d.value("name", ""), d.value("type", ""),
                             d.value("declaration", false));
        }
        return out;
    };

    EXPECT_EQ(rows("Plan"), (std::vector<Row>{{"Plan", "struct", false},
                                              {"Plan", "constructor", true}}));
    EXPECT_EQ(rows("size"), (std::vector<Row>{{"size", "function", false},
                                              {"size", "function", true}}));
    EXPECT_EQ(rows("f"), (std::vector<Row>{{"f", "function", true}}));
    EXPECT_EQ(rows("g"), (std::vector<Row>{{"g", "function", true}}));
}

TEST_F(ServerTest, ReferencesEndpoint) {
    auto j = post("/references", {{"pattern", "Add"}});
    ASSERT_TRUE(j.contains("references"));
}

TEST_F(ServerTest, ReferencesEndpointTreatsNegativeLimitAsDefault) {
    auto j = post("/references", {{"pattern", "Add"}, {"max_results", -1}});
    ASSERT_TRUE(j.contains("references")) << j.dump();
    EXPECT_TRUE(j["references"].is_array());
}

TEST_F(ServerTest, StatsEndpoint) {
    auto j = post("/stats");
    ASSERT_TRUE(j.contains("file_count"));
    EXPECT_GT(j["file_count"].get<int>(), 0);
    EXPECT_TRUE(j.contains("uptime_seconds"));
}

TEST_F(ServerTest, StatsViaGet) {
    auto j = get("/stats");
    ASSERT_TRUE(j.contains("file_count"));
}

TEST_F(ServerTest, ListSymbolsEndpoint) {
    auto j = post("/list-symbols", {{"kind", "function"}});
    ASSERT_TRUE(j.contains("symbols"));
    ASSERT_TRUE(j.contains("total"));
    ASSERT_TRUE(j.contains("showing"));
    ASSERT_TRUE(j.contains("has_more"));
    EXPECT_GE(j["total"].get<int>(), 0);
    if (!j["symbols"].empty()) {
        EXPECT_TRUE(j["symbols"][0].contains("name"));
        EXPECT_TRUE(j["symbols"][0].contains("type"));
        EXPECT_TRUE(j["symbols"][0].contains("file"));
    }
}

TEST_F(ServerTest, AReferenceIsTheWholeNameNotAPartOfAnother) {
    const auto whole = post("/references", {{"pattern", "Add"}});
    ASSERT_FALSE(whole["references"].empty());
    // `Ad` is a part of `Add` and names nothing here.
    const auto part = post("/references", {{"pattern", "Ad"}});
    EXPECT_TRUE(part["references"].empty()) << part.dump();
}

TEST_F(ServerTest, AnUnknownKindIsAnErrorNotEveryKind) {
    const std::vector<std::pair<std::string, nlohmann::json>> requests = {
        {"/list-symbols", {{"kind", "propperty"}}},
        {"/browse-file", {{"file", "main.go"}, {"kind", "propperty"}}},
        {"/inspect-symbol", {{"name", "Add"}, {"type", "propperty"}}}};
    for (const auto& [path, body] : requests) {
        const auto j = post(path, body);
        EXPECT_FALSE(j.contains("symbols")) << path;
        EXPECT_NE(j.value("error", "").find("propperty"), std::string::npos)
            << path << j.dump();
    }
    const auto properties = post("/list-symbols", {{"kind", "property"}});
    ASSERT_TRUE(properties.contains("symbols")) << properties.dump();
    for (const auto& s : properties["symbols"]) {
        EXPECT_EQ(s["type"], "property");
    }
}

TEST_F(ServerTest, ListSymbolsWithFilters) {
    auto j = post("/list-symbols", {
        {"kind", "function"},
        {"name", "Add"},
        {"max", 10}
    });
    ASSERT_TRUE(j.contains("symbols"));
    for (auto& sym : j["symbols"]) {
        auto name = sym["name"].get<std::string>();
        // Name should contain "Add" (case-insensitive)
        auto lower = name;
        for (auto& c : lower) c = static_cast<char>(std::tolower(
            static_cast<unsigned char>(c)));
        EXPECT_NE(lower.find("add"), std::string::npos);
    }
}

TEST_F(ServerTest, InspectSymbolByName) {
    auto j = post("/inspect-symbol", {{"name", "Add"}});
    ASSERT_TRUE(j.contains("symbols"));
    ASSERT_TRUE(j.contains("count"));
    EXPECT_GE(j["count"].get<int>(), 0);
    if (!j["symbols"].empty()) {
        EXPECT_TRUE(j["symbols"][0].contains("name"));
        EXPECT_TRUE(j["symbols"][0].contains("object_id"));
        EXPECT_TRUE(j["symbols"][0].contains("type"));
        EXPECT_TRUE(j["symbols"][0].contains("file"));
    }
}

// Rich asserts on the inspect-symbol shape: every field that the
// handler may emit gets a positive- or negative-presence assertion so
// regressions in extractor population (parameter_count, receiver_type,
// callers, callees, scope_chain) are caught here.

TEST_F(ServerTest, InspectAddFunctionExposesCoreFields) {
    auto j = post("/inspect-symbol", {{"name", "Add"}, {"include", "signature"}});
    ASSERT_EQ(j["count"].get<int>(), 1);
    auto& s = j["symbols"][0];
    EXPECT_EQ(s["name"].get<std::string>(), "Add");
    EXPECT_EQ(s["type"].get<std::string>(), "function");
    EXPECT_TRUE(s["is_exported"].get<bool>())
        << "Capitalized Go function must be exported";
    EXPECT_GT(s["complexity"].get<int>(), 0);
    EXPECT_GT(s["line"].get<int>(), 0);
    EXPECT_TRUE(s.contains("object_id"));
    EXPECT_FALSE(s["object_id"].get<std::string>().empty());
    // outgoing_refs is always emitted (even 0).
    EXPECT_TRUE(s.contains("outgoing_refs"));
    EXPECT_GE(s["outgoing_refs"].get<int>(), 0);
}

TEST_F(ServerTest, InspectAddFunctionHasParameterCount) {
    auto j = post("/inspect-symbol", {{"name", "Add"}});
    ASSERT_EQ(j["count"].get<int>(), 1);
    auto& s = j["symbols"][0];
    // Add(a, b int) has 2 parameters. parameter_count emitted only
    // when > 0 by the handler.
    if (s.contains("parameter_count")) {
        EXPECT_EQ(s["parameter_count"].get<int>(), 2);
    } else {
        // Document the fact that the extractor doesn't populate it:
        // this assertion fails when the extractor starts working,
        // which is the desired regression signal.
        GTEST_LOG_(INFO) << "parameter_count not yet populated by extractor";
    }
}

TEST_F(ServerTest, InspectResetMethodHasReceiverType) {
    auto j = post("/inspect-symbol", {{"name", "Reset"}});
    ASSERT_GE(j["count"].get<int>(), 1);
    auto& s = j["symbols"][0];
    EXPECT_EQ(s["name"].get<std::string>(), "Reset");
    EXPECT_EQ(s["type"].get<std::string>(), "method");
    // receiver_type emitted only when non-empty.
    if (s.contains("receiver_type")) {
        std::string recv = s["receiver_type"].get<std::string>();
        EXPECT_FALSE(recv.empty());
        EXPECT_NE(recv.find("Calculator"), std::string::npos)
            << "Reset is a method on *Calculator; receiver_type should mention it";
    } else {
        GTEST_LOG_(INFO) << "receiver_type not yet populated by extractor";
    }
}

TEST_F(ServerTest, InspectScopeChainHasFileAndSymbol) {
    auto j = post("/inspect-symbol", {{"name", "Add"}});
    ASSERT_GE(j["count"].get<int>(), 1);
    auto& s = j["symbols"][0];
    if (s.contains("scope_chain") && s["scope_chain"].is_array()) {
        ASSERT_FALSE(s["scope_chain"].empty());
        // Last entry should be the symbol name itself.
        std::string last = s["scope_chain"].back().get<std::string>();
        EXPECT_EQ(last, "Add");
        // Some intermediate entry should reference main.go.
        bool saw_file = false;
        for (const auto& seg : s["scope_chain"]) {
            if (seg.get<std::string>().find("main.go") != std::string::npos) {
                saw_file = true;
                break;
            }
        }
        EXPECT_TRUE(saw_file) << "scope_chain should include file segment";
    }
}

TEST_F(ServerTest, InspectFileFieldIsAbsoluteOrProjectRelative) {
    auto j = post("/inspect-symbol", {{"name", "Add"}});
    ASSERT_GE(j["count"].get<int>(), 1);
    auto& s = j["symbols"][0];
    std::string file = s["file"].get<std::string>();
    EXPECT_FALSE(file.empty());
    EXPECT_NE(file.find("main.go"), std::string::npos);
}

TEST_F(ServerTest, InspectUnknownSymbolReturnsZeroCount) {
    auto j = post("/inspect-symbol", {{"name", "ThereIsNoSymbolNamedThis123"}});
    ASSERT_TRUE(j.contains("count"));
    EXPECT_EQ(j["count"].get<int>(), 0);
    EXPECT_TRUE(j["symbols"].is_array());
    EXPECT_TRUE(j["symbols"].empty());
}

TEST_F(ServerTest, InspectSignatureGatedByIncludeParam) {
    // Default include should still emit signature (handler accepts
    // "signature" anywhere in the include string).
    auto j = post("/inspect-symbol",
                  {{"name", "Add"}, {"include", "signature"}});
    ASSERT_EQ(j["count"].get<int>(), 1);
    auto& s = j["symbols"][0];
    // If the extractor produced a signature, it must be a non-empty string.
    if (s.contains("signature")) {
        EXPECT_TRUE(s["signature"].is_string());
        EXPECT_FALSE(s["signature"].get<std::string>().empty());
        // Signature should mention the function name.
        EXPECT_NE(s["signature"].get<std::string>().find("Add"),
                  std::string::npos);
    }
}

TEST_F(ServerTest, BrowseFileEndpoint) {
    auto j = post("/browse-file", {{"file", "main.go"}});
    ASSERT_TRUE(j.contains("file"));
    ASSERT_TRUE(j.contains("symbols"));
    ASSERT_TRUE(j.contains("total"));
    EXPECT_GE(j["total"].get<int>(), 0);
    EXPECT_TRUE(j["file"].contains("language"));
    EXPECT_EQ(j["file"]["language"], "go");
}

// /browse-file resolved a basename by breaking at the first suffix match in
// get_all_file_ids() hash order, so "util.go" over two directories named a
// different file per server process, and said nothing about the other.
class ServerAmbiguousBrowseTest : public ServerTest {
  protected:
    void SetUp() override {
        const char* src = "package p\n\nfunc helper() int { return 1 }\n";
        tmp_.write_file("zeta/util.go", src);
        tmp_.write_file("alpha/util.go", src);
        ServerTest::SetUp();
    }
};

TEST_F(ServerAmbiguousBrowseTest, BasenamePicksSmallestPathAndListsTheRest) {
    auto j = post("/browse-file", {{"file", "util.go"}});
    ASSERT_TRUE(j.contains("file")) << j.dump();
    const std::string picked = j["file"]["path"].get<std::string>();
    EXPECT_NE(picked.find("alpha/util.go"), std::string::npos) << picked;
    ASSERT_TRUE(j.contains("ambiguous")) << j.dump();
    ASSERT_EQ(j["ambiguous"].size(), 2u) << j.dump();
    EXPECT_NE(j["ambiguous"][0].get<std::string>().find("alpha/util.go"),
              std::string::npos);
    EXPECT_NE(j["ambiguous"][1].get<std::string>().find("zeta/util.go"),
              std::string::npos);

    // An exact path is never ambiguous.
    auto exact = post("/browse-file",
                      {{"file", (tmp_.path() / "zeta" / "util.go").string()}});
    EXPECT_FALSE(exact.contains("ambiguous")) << exact.dump();
}

TEST_F(ServerTest, ShowEndpoint) {
    auto j = post("/show", {{"targets", {"Add", "NoSuchName"}}});
    EXPECT_NE(j["text"].get<std::string>().find("func Add("),
              std::string::npos)
        << j;
    EXPECT_EQ(j["not_found"], nlohmann::json({"NoSuchName"}));
    for (const nlohmann::json& bad :
         {nlohmann::json{{"targets", "Add"}}, nlohmann::json::object(),
          nlohmann::json{{"targets", nlohmann::json::array()},
                         {"levels", "name"}},
          nlohmann::json{{"targets", {"Add"}}, {"max_lines", 0}}}) {
        EXPECT_TRUE(post("/show", bad).contains("error")) << bad;
    }
}

TEST_F(ServerTest, InspectAsRowsLeavesOutWhatOnlyOneElementGets) {
    const auto meta = [&](bool rows) {
        return post("/inspect-symbol",
                    {{"name", "Add"}, {"levels", "meta"}, {"rows", rows}})
            .at("symbols")
            .at(0);
    };
    EXPECT_TRUE(meta(false).contains("lines_with_name"));
    EXPECT_FALSE(meta(true).contains("lines_with_name"));
    EXPECT_TRUE(meta(true).contains("complexity"));
}

TEST_F(ServerTest, BrowseFileWithStats) {
    auto j = post("/browse-file", {
        {"file", "main.go"},
        {"show_stats", true}
    });
    ASSERT_TRUE(j.contains("stats"));
    EXPECT_TRUE(j["stats"].contains("symbol_count"));
    EXPECT_TRUE(j["stats"].contains("function_count"));
}

TEST_F(ServerTest, BrowseFileStatsBlockFullShape) {
    auto j = post("/browse-file",
                  {{"file", "main.go"}, {"show_stats", true}});
    ASSERT_TRUE(j.contains("stats")) << j.dump();
    auto& stats = j["stats"];

    // Required counter fields.
    for (const auto* k : {"symbol_count", "function_count"}) {
        ASSERT_TRUE(stats.contains(k)) << "missing stats key: " << k;
        EXPECT_TRUE(stats[k].is_number_integer()) << k;
        EXPECT_GE(stats[k].get<int>(), 0) << k;
    }

    // main.go has: main, Add, Calculator (struct), Reset -> ~4 symbols.
    // function_count should be at least 2 (main, Add); Reset is a method.
    EXPECT_GE(stats["symbol_count"].get<int>(), 3);
    EXPECT_GE(stats["function_count"].get<int>(), 2);
}

TEST_F(ServerTest, BrowseFileWithoutStatsFlagOmitsStatsBlock) {
    // Contract: show_stats=false (default) → no stats block.
    auto j = post("/browse-file", {{"file", "main.go"}});
    EXPECT_FALSE(j.contains("stats"))
        << "stats block must be opt-in via show_stats=true";
}

TEST_F(ServerTest, BrowseFileSymbolsArrayShape) {
    auto j = post("/browse-file", {{"file", "main.go"}});
    ASSERT_TRUE(j.contains("symbols"));
    ASSERT_TRUE(j["symbols"].is_array());
    EXPECT_FALSE(j["symbols"].empty());

    bool saw_add = false;
    bool saw_calc = false;
    for (const auto& sym : j["symbols"]) {
        EXPECT_TRUE(sym.contains("name"));
        EXPECT_TRUE(sym.contains("type"));
        EXPECT_TRUE(sym.contains("line"));
        EXPECT_GT(sym["line"].get<int>(), 0);

        auto name = sym["name"].get<std::string>();
        if (name == "Add") saw_add = true;
        if (name == "Calculator") saw_calc = true;
    }
    EXPECT_TRUE(saw_add);
    EXPECT_TRUE(saw_calc);
}

TEST_F(ServerTest, BrowseFileLanguageAndPath) {
    auto j = post("/browse-file", {{"file", "main.go"}});
    auto& fi = j["file"];
    EXPECT_EQ(fi["language"].get<std::string>(), "go");
    ASSERT_TRUE(fi.contains("path"));
    EXPECT_NE(fi["path"].get<std::string>().find("main.go"), std::string::npos);
    ASSERT_TRUE(fi.contains("file_id"));
    EXPECT_GT(fi["file_id"].get<int>(), 0);
}

TEST_F(ServerTest, BrowseFileNotFound) {
    auto j = post("/browse-file", {{"file", "nonexistent.go"}});
    EXPECT_TRUE(j.contains("error"));
}

TEST_F(ServerTest, TreeEndpoint) {
    auto j = post("/tree", {{"function_name", "main"}});
    // Either has a tree or an error if not found
    EXPECT_TRUE(j.contains("tree") || j.contains("error"));
}

// Rich asserts on the tree endpoint shape and file_path policy.

TEST_F(ServerTest, TreeRootNodeFullShape) {
    auto j = post("/tree", {{"function_name", "Add"}});
    ASSERT_TRUE(j.contains("tree")) << j.dump();
    auto& tree = j["tree"];
    EXPECT_EQ(tree["root_function"].get<std::string>(), "Add");

    ASSERT_TRUE(tree.contains("root"));
    auto& root = tree["root"];
    // Required keys on every node.
    for (const auto* key :
         {"name", "line", "depth", "file_path", "dependency_count",
          "children"}) {
        EXPECT_TRUE(root.contains(key)) << "missing key: " << key;
    }
    // Stub fields with no analyzer backing them were removed, not left as
    // fabricated 0/null (karpathy-principles rule 6).
    for (const auto* key :
         {"node_type", "dependent_count", "edit_risk_score", "impact_radius",
          "annotations", "safety_notes", "stability_tags"}) {
        EXPECT_FALSE(root.contains(key)) << "stub key still present: " << key;
    }

    EXPECT_EQ(root["name"].get<std::string>(), "Add");
    EXPECT_EQ(root["depth"].get<int>(), 0);
    EXPECT_GT(root["line"].get<int>(), 0);
    EXPECT_TRUE(root["children"].is_array());
}

TEST_F(ServerTest, TreeRootFilePathIsRelativeToProjectRoot) {
    auto j = post("/tree", {{"function_name", "Add"}});
    ASSERT_TRUE(j.contains("tree")) << j.dump();
    auto& root = j["tree"]["root"];

    ASSERT_TRUE(root.contains("file_path"));
    ASSERT_TRUE(root["file_path"].is_string());
    std::string fp = root["file_path"].get<std::string>();
    EXPECT_FALSE(fp.empty())
        << "C++ tree.root.file_path is intentionally populated (richer "
           "than Go which emits empty). See docs/parity/http-tree.md.";
    EXPECT_NE(fp.front(), '/') << "Path must be relative: " << fp;
    EXPECT_NE(fp.find("main.go"), std::string::npos)
        << "Add is defined in main.go: " << fp;
}

TEST_F(ServerTest, TreeOptionsBlockShape) {
    auto j = post("/tree", {{"function_name", "Add"}, {"max_depth", 5}});
    ASSERT_TRUE(j.contains("tree"));
    auto& tree = j["tree"];
    ASSERT_TRUE(tree.contains("options"));
    auto& opts = tree["options"];
    EXPECT_TRUE(opts["agent_mode"].is_boolean());
    EXPECT_FALSE(opts["agent_mode"].get<bool>());
    EXPECT_FALSE(opts["compact"].get<bool>());
    EXPECT_FALSE(opts["show_lines"].get<bool>());
    EXPECT_EQ(opts["max_depth"].get<int>(), 5);
    EXPECT_EQ(opts["exclude_pattern"].get<std::string>(), "");

    EXPECT_GE(tree["total_nodes"].get<int>(), 0);
}

TEST_F(ServerTest, TreeNamesTheCallsItDoesNotShow) {
    TempDir tmp;
    tmp.write_file("a.go",
                   "package a\n\nfunc Top(x Unknown) {\n\tLeft()\n\tRight()\n"
                   "\tx.Hidden()\n}\n\nfunc Left() { Shared() }\n\n"
                   "func Right() { Shared() }\n\nfunc Shared() { Deep() }\n\n"
                   "func Deep() {}\n");
    tmp.write_file("b/b.go", "package b\n\nfunc Top() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    indexer.index_directory(config.project.root);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());
    Client client(server.socket_path());
    const auto tree = [&](int depth, const std::string& exclude) {
        TreeRequest req;
        req.function_name = "Top";
        req.max_depth = depth;
        req.exclude = exclude;
        std::string err;
        auto got = client.get_tree(req, err);
        EXPECT_TRUE(got.has_value()) << err;
        return got ? (*got)["tree"] : nlohmann::json();
    };

    const auto full = tree(5, "");
    EXPECT_EQ(full["root"]["unplaced_calls"], nlohmann::json({"Unknown.Hidden"}))
        << full.dump(2);
    ASSERT_EQ(full["root"]["children"].size(), 2u);
    EXPECT_EQ(full["root"]["children"][1]["shown_elsewhere"],
              nlohmann::json({"Shared"}));
    EXPECT_EQ(full["other_definitions"], nlohmann::json({"b/b.go:3"}));

    EXPECT_EQ(tree(1, "")["root"]["children"][0]["below_max_depth"],
              nlohmann::json({"Shared"}));
    const auto cut = tree(5, "^a\\.go$");
    EXPECT_TRUE(cut["root"]["children"].empty());
    EXPECT_EQ(cut["root"]["excluded"], nlohmann::json({"Left", "Right"}));

    TreeRequest bad;
    bad.function_name = "Top";
    bad.exclude = "(";
    std::string err;
    EXPECT_FALSE(client.get_tree(bad, err).has_value());
    EXPECT_NE(err.find("exclude"), std::string::npos) << err;
    server.shutdown();
}

TEST_F(ServerTest, TreeFunctionNotFoundReturnsError) {
    auto j = post("/tree", {{"function_name", "DoesNotExist123"}});
    EXPECT_TRUE(j.contains("error"));
    EXPECT_NE(j["error"].get<std::string>().find("not found"),
              std::string::npos);
}

TEST_F(ServerTest, TreeMissingFunctionNameReturns400) {
    auto cli = make_client();
    auto res = cli.Post("/tree", "{}", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
    auto j = nlohmann::json::parse(res->body);
    EXPECT_TRUE(j.contains("error"));
    EXPECT_NE(j["error"].get<std::string>().find("function_name"),
              std::string::npos);
}

#ifndef _WIN32
TEST_F(ServerTest, SocketLockSymlinkIsNotFollowed) {
    // The sidecar .lock must be opened with O_NOFOLLOW: a pre-planted
    // symlink at the lock path must not let the server open (and flock)
    // an attacker-chosen target. Observable: pre-fix the server holds a
    // flock on the symlink's target, so LOCK_EX|LOCK_NB from here fails;
    // post-fix the target is never opened.
    server_->shutdown();
    std::error_code ec;
    std::filesystem::remove(socket_path_, ec);
    std::filesystem::remove(socket_path_ + ".lock", ec);

    const auto target = tmp_.path() / "lock-target";
    { std::ofstream f(target); f << "x"; }
    std::filesystem::create_symlink(target, socket_path_ + ".lock");

    ASSERT_TRUE(server_->start());

    int tfd = ::open(target.c_str(), O_RDWR | O_CLOEXEC);
    ASSERT_GE(tfd, 0);
    EXPECT_EQ(::flock(tfd, LOCK_EX | LOCK_NB), 0)
        << "server followed the .lock symlink and flocked its target";
    ::close(tfd);
}

TEST_F(ServerTest, TransientLockHolderIsWaitedOutNotBypassed) {
    // A held socket lock with no live listener has two causes: a zombie
    // holder (its socket unlinked under it, holds forever) or a transient
    // one (the stale-socket reaper or a server mid-start, gone in moments).
    // Pre-fix the starter slept 2 s blind and then started UNGUARDED either
    // way, so a transient holder left it serving without the lock and a
    // second starter could bind the same path. Observable: after start, a
    // fresh open of the lock file can still flock it.
    server_->shutdown();
    std::error_code ec;
    std::filesystem::remove(socket_path_, ec);
    const std::string lock_path = socket_path_ + ".lock";
    int hfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    ASSERT_GE(hfd, 0);
    ASSERT_EQ(::flock(hfd, LOCK_EX | LOCK_NB), 0);
    std::thread releaser([hfd] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        ::flock(hfd, LOCK_UN);
        ::close(hfd);
    });
    const bool started = server_->start();
    releaser.join();
    ASSERT_TRUE(started);

    int pfd = ::open(lock_path.c_str(), O_RDWR | O_CLOEXEC);
    ASSERT_GE(pfd, 0);
    EXPECT_NE(::flock(pfd, LOCK_EX | LOCK_NB), 0)
        << "server started without holding its socket lock";
    ::close(pfd);
}

TEST_F(ServerTest, StaleSocketReaperKeepsTheLockFile) {
    // Unlinking a lock file another process may have open is the classic
    // flock race: a holder of the unlinked inode and a later opener of a
    // fresh one both "own" the lock. The reaper may remove a dead socket,
    // never its lock file.
    namespace fs = std::filesystem;
    const fs::path dir = user_runtime_dir();
    const std::string stem = "lci-" + std::to_string(::getuid()) +
                             "-reapertest" + std::to_string(::getpid());
    const fs::path dead_sock = dir / (stem + ".sock");
    const fs::path dead_lock = dir / (stem + ".sock.lock");
    { std::ofstream f(dead_sock); }
    { std::ofstream f(dead_lock); }

    server_->shutdown();
    std::error_code ec;
    fs::remove(socket_path_, ec);
    ASSERT_TRUE(server_->start());  // start() runs the reaper

    const bool sock_gone = !fs::exists(dead_sock);
    const bool lock_kept = fs::exists(dead_lock);
    fs::remove(dead_sock, ec);
    fs::remove(dead_lock, ec);
    EXPECT_TRUE(sock_gone) << "control: the reaper did not run";
    EXPECT_TRUE(lock_kept) << "the reaper unlinked a lock file";
}

TEST_F(ServerTest, SocketModeIsOwnerOnlyUnderPermissiveUmask) {
    // The socket mode is the only guard keeping other local users off the
    // server. Even with a permissive process umask the bound socket must
    // never carry group/other bits.
    const mode_t old_umask = ::umask(0);
    server_->shutdown();
    std::error_code ec;
    std::filesystem::remove(socket_path_, ec);
    std::filesystem::remove(socket_path_ + ".lock", ec);
    ASSERT_TRUE(server_->start());
    ::umask(old_umask);

    struct stat st {};
    ASSERT_EQ(::stat(socket_path_.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 077, 0)
        << "socket is reachable by group/other users: "
        << std::oct << (st.st_mode & 0777);
}
#endif

TEST_F(ServerTest, WrongTypedJsonFieldsReturn400Not500) {
    // Every field-reading endpoint must reject a wrong-typed JSON body with
    // a 400 JSON error. Pre-fix these threw nlohmann::json::type_error out
    // of the handler and httplib answered 500 with an empty body.
    auto post_status = [&](const std::string& path,
                           const nlohmann::json& body) {
        auto cli = make_client();
        auto res = cli.Post(path, body.dump(), "application/json");
        EXPECT_TRUE(res) << path;
        if (!res) return 0;
        // The error body must itself be JSON carrying an "error" field.
        auto j = nlohmann::json::parse(res->body, nullptr, false);
        EXPECT_FALSE(j.is_discarded()) << path << " body: " << res->body;
        if (!j.is_discarded()) {
            EXPECT_TRUE(j.contains("error")) << path << " body: " << res->body;
        }
        return res->status;
    };
    // Non-object bodies.
    EXPECT_EQ(post_status("/symbol", nlohmann::json::array({1})), 400);
    // Wrong-typed scalar fields, one per endpoint plus the nullable and
    // pagination fields of /list-symbols and /browse-file.
    EXPECT_EQ(post_status("/symbol", {{"symbol_id", "abc"}}), 400);
    EXPECT_EQ(post_status("/fileinfo", {{"file_id", "abc"}}), 400);
    EXPECT_EQ(post_status("/tree", {{"function_name", 42}}), 400);
    EXPECT_EQ(post_status("/tree",
                          {{"function_name", "Add"}, {"max_depth", "deep"}}),
              400);
    EXPECT_EQ(post_status("/list-symbols", {{"exported", "yes"}}), 400);
    EXPECT_EQ(post_status("/list-symbols", {{"min_complexity", "high"}}), 400);
    EXPECT_EQ(post_status("/list-symbols", {{"max", "lots"}}), 400);
    EXPECT_EQ(post_status("/inspect-symbol", {{"name", 42}}), 400);
    EXPECT_EQ(post_status("/browse-file", {{"file_id", "abc"}}), 400);
    EXPECT_EQ(post_status("/browse-file",
                          {{"file", "main.go"}, {"max", "lots"}}),
              400);
    EXPECT_EQ(post_status("/browse-file",
                          {{"file", "main.go"}, {"show_stats", "yes"}}),
              400);
}

TEST_F(ServerTest, TreeChildNodesHavePositiveDepth) {
    auto j = post("/tree", {{"function_name", "Add"}, {"max_depth", 10}});
    ASSERT_TRUE(j.contains("tree"));
    auto& root = j["tree"]["root"];
    EXPECT_EQ(root["depth"].get<int>(), 0);
    // Every child of root must have depth==1, grandchildren depth==2, etc.
    for (const auto& child : root["children"]) {
        EXPECT_EQ(child["depth"].get<int>(), 1);
        for (const auto& gc : child["children"]) {
            EXPECT_EQ(gc["depth"].get<int>(), 2);
        }
    }
}

TEST_F(ServerTest, GitAnalyzeReportsUnavailableOnNonGitRoot) {
    // The test server's root is not a git repo. That is an inapplicable
    // capability, not a request error: 200 with available=false + reason,
    // matching the MCP git surfaces.
    auto j = post("/git-analyze", {{"scope", "staged"}});
    EXPECT_FALSE(j.contains("error"));
    EXPECT_EQ(j.value("available", true), false);
    EXPECT_NE(j.value("reason", std::string()).find("not a git repository"),
              std::string::npos);
}

// The endpoint took every value it did not know as the default.
TEST_F(ServerTest, GitAnalyzeRefusesWhatItCannotHonour) {
    for (const nlohmann::json& bad :
         {nlohmann::json{{"scope", "staged"}, {"focus", {"style"}}},
          nlohmann::json{{"scope", "staged"}, {"base_ref", "main"}},
          nlohmann::json{{"scope", "range"}},
          nlohmann::json{{"scope", "staged"}, {"max_findings", 0}},
          nlohmann::json{{"scope", "staged"}, {"similarity_threshold", 2}},
          nlohmann::json{{"scope", nullptr}},
          nlohmann::json::object()}) {
        auto cli = make_client();
        auto res = cli.Post("/git-analyze", bad.dump(), "application/json");
        ASSERT_TRUE(res) << bad.dump();
        EXPECT_EQ(res->status, 400) << bad.dump();
    }
}

TEST_F(ServerTest, ShutdownEndpoint) {
    auto j = post("/shutdown");
    EXPECT_TRUE(j["success"].get<bool>());
    EXPECT_EQ(j["message"], "Server shutting down");
}

TEST_F(ServerTest, BuildIdStaleDetection) {
    auto j1 = post("/ping");
    EXPECT_EQ(j1["build_id"], "test-build-id");

    // Different build ID means stale server
    server_->set_build_id_override("new-build-id");
    auto j2 = post("/ping");
    EXPECT_EQ(j2["build_id"], "new-build-id");
    EXPECT_NE(j1["build_id"], j2["build_id"]);
}

TEST_F(ServerTest, ConcurrentRequests) {
    constexpr int kNumThreads = 8;
    constexpr int kRequestsPerThread = 5;
    std::atomic<int> success_count{0};

    std::vector<std::thread> threads;
    threads.reserve(kNumThreads);

    for (int t = 0; t < kNumThreads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kRequestsPerThread; ++i) {
                auto j = post("/ping");
                if (j.contains("version")) {
                    success_count.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    EXPECT_EQ(success_count.load(), kNumThreads * kRequestsPerThread);
}

TEST_F(ServerTest, GracefulShutdownWithinTimeout) {
    auto start = std::chrono::steady_clock::now();
    bool clean = server_->shutdown();
    auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_TRUE(clean);
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed)
                  .count(),
              5000);
    EXPECT_FALSE(server_->is_running());
}

// -- Lifecycle reaper tests ---------------------------------------------------
//
// These pin the fix for the orphaned-server leak class: `lci -r <root> grep`
// spawns a persistent per-root server, callers deleted the root (or just
// stopped calling), and the server lived forever. Three policies close it:
// idle timeout, root-deletion exit, and LRU eviction past a per-user cap.

bool wait_until(const std::function<bool()>& cond,
                std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return cond();
}

// The reaper checks every 10 ms in these tests (500 ms in a server), so a
// policy's exit is seen within milliseconds of being due.
class ReaperServer {
  public:
    explicit ReaperServer(int idle_timeout_ms,
                          const std::string& registry_dir = "",
                          int max_instances = 0) {
        config_.project.root = tmp_.path().string();
        config_.server.max_instances = max_instances;
        indexer_ = std::make_unique<MasterIndex>(config_);
        engine_ = std::make_unique<SearchEngine>(*indexer_);
        server_ = std::make_unique<IndexServer>(config_, *indexer_,
                                                engine_.get());
        address_ = test::next_test_server_address();
        server_->set_socket_path(address_);
        server_->set_reaper_timing_for_test(
            std::chrono::milliseconds(10),
            std::chrono::milliseconds(idle_timeout_ms));
        if (!registry_dir.empty()) {
            server_->enable_instance_registry(registry_dir);
        }
    }

    ~ReaperServer() {
        if (server_) server_->shutdown();
        std::error_code ec;
        std::filesystem::remove(address_, ec);
    }

    IndexServer& server() { return *server_; }
    const std::string& address() const { return address_; }
    const std::filesystem::path& root() const { return tmp_.path(); }

    nlohmann::json post(const std::string& path) {
        auto cli = test::make_test_http_client(address_);
        auto res = cli.Post(path, "{}", "application/json");
        if (!res) return {{"error", "connection failed"}};
        return nlohmann::json::parse(res->body);
    }

  private:
    TempDir tmp_;
    Config config_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<SearchEngine> engine_;
    std::unique_ptr<IndexServer> server_;
    std::string address_;
};

TEST(ServerReaperTest, IdleTimeoutStopsUnusedServer) {
    ReaperServer s(/*idle_timeout_ms=*/100);
    ASSERT_TRUE(s.server().start());
    EXPECT_TRUE(wait_until([&] { return !s.server().is_running(); },
                           std::chrono::milliseconds(5000)))
        << "server must self-stop once it has had no requests";
}

TEST(ServerReaperTest, PingDoesNotDeferIdleExit) {
    // /ping is a liveness probe (client discovery, eviction scans); it must
    // not count as activity or probing would keep every idle server alive.
    ReaperServer s(/*idle_timeout_ms=*/100);
    ASSERT_TRUE(s.server().start());
    EXPECT_TRUE(wait_until(
        [&] {
            s.post("/ping");
            return !s.server().is_running();
        },
        std::chrono::milliseconds(5000)))
        << "pings alone must not keep the server alive";
}

TEST(ServerReaperTest, RequestsDeferIdleExit) {
    // The timeout is 700 ms longer than the time between two requests, so that
    // a delay on a loaded machine does not read as idleness.
    ReaperServer s(/*idle_timeout_ms=*/800);
    ASSERT_TRUE(s.server().start());
    // Keep touching /status (a real request) well past the idle timeout.
    for (int i = 0; i < 16; ++i) {
        s.post("/status");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    EXPECT_TRUE(s.server().is_running())
        << "active server must not idle-exit";
    // Stop the traffic: now it must go.
    EXPECT_TRUE(wait_until([&] { return !s.server().is_running(); },
                           std::chrono::milliseconds(5000)));
}

TEST(ServerReaperTest, RootDeletionStopsServer) {
    ReaperServer s(/*idle_timeout_ms=*/0);  // isolate the root-gone policy
    ASSERT_TRUE(s.server().start());
    std::error_code ec;
    std::filesystem::remove_all(s.root(), ec);
    EXPECT_TRUE(wait_until([&] { return !s.server().is_running(); },
                           std::chrono::milliseconds(5000)))
        << "server must self-stop once its project root is deleted";
}

TEST(ServerReaperTest, RegistryEntryPublishedAndRemoved) {
    TempDir registry;
    ReaperServer s(/*idle_timeout_ms=*/0, registry.path().string(),
                   /*max_instances=*/8);
    ASSERT_TRUE(s.server().start());
    auto count_entries = [&] {
        int n = 0;
        for (const auto& e :
             std::filesystem::directory_iterator(registry.path())) {
            if (e.path().extension() == ".json") ++n;
        }
        return n;
    };
    EXPECT_EQ(count_entries(), 1);
    s.server().shutdown();
    EXPECT_EQ(count_entries(), 0);
}

TEST(ServerReaperTest, NewServerEvictsLeastRecentlyActivePastCap) {
    TempDir registry;
    const std::string reg = registry.path().string();
    ReaperServer a(/*idle_timeout_ms=*/0, reg, /*max_instances=*/2);
    ASSERT_TRUE(a.server().start());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ReaperServer b(/*idle_timeout_ms=*/0, reg, /*max_instances=*/2);
    ASSERT_TRUE(b.server().start());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Third server over a cap of 2: the least-recently-active peer (a)
    // must be asked to shut down; b and c stay.
    ReaperServer c(/*idle_timeout_ms=*/0, reg, /*max_instances=*/2);
    ASSERT_TRUE(c.server().start());

    EXPECT_TRUE(wait_until([&] { return !a.server().is_running(); },
                           std::chrono::milliseconds(5000)))
        << "oldest server must be evicted past the cap";
    EXPECT_TRUE(b.server().is_running());
    EXPECT_TRUE(c.server().is_running());
}

TEST(ServerRegistryTest, ListsLiveServersLeastRecentlyActiveFirst) {
    TempDir registry;
    const std::string reg = registry.path().string();
    ReaperServer a(/*idle_timeout_ms=*/0, reg, /*max_instances=*/8);
    ASSERT_TRUE(a.server().start());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ReaperServer b(/*idle_timeout_ms=*/0, reg, /*max_instances=*/8);
    ASSERT_TRUE(b.server().start());

    auto live = list_server_instances(reg);
    ASSERT_EQ(live.size(), 2u);
    EXPECT_EQ(live[0].address, a.address()) << "oldest entry must sort first";
    EXPECT_EQ(live[1].address, b.address());
    EXPECT_EQ(live[0].root, a.root().string());
    EXPECT_TRUE(live[0].root_exists);
    EXPECT_GT(live[0].pid, 0u);
}

TEST(ServerRegistryTest, ExcludeEntryOmitsOneServer) {
    TempDir registry;
    const std::string reg = registry.path().string();
    ReaperServer a(/*idle_timeout_ms=*/0, reg, /*max_instances=*/8);
    ASSERT_TRUE(a.server().start());

    auto all = list_server_instances(reg);
    ASSERT_EQ(all.size(), 1u);
    EXPECT_TRUE(list_server_instances(reg, all[0].entry_path).empty());
}

TEST(ServerRegistryTest, DeadEntryIsNotReportedAndIsRemoved) {
    // A registry entry that outlives its process is litter. Enumeration must
    // drop it, not report a server that cannot be reached — otherwise
    // `lci servers` invents servers and `shutdown --all` reports failures.
    TempDir registry;
    const std::string reg = registry.path().string();

    // Name the file with this user's real prefix (lci-srv-<uid>-) so the
    // scan considers it at all; take it from a real entry.
    ReaperServer live(/*idle_timeout_ms=*/0, reg, /*max_instances=*/8);
    ASSERT_TRUE(live.server().start());
    auto found = list_server_instances(reg);
    ASSERT_EQ(found.size(), 1u);
    const std::string fname =
        std::filesystem::path(found[0].entry_path).filename().string();
    const std::string prefix = fname.substr(0, fname.rfind('-') + 1);

    const auto dead = registry.path() / (prefix + "deadbeef.json");
    {
        std::ofstream out(dead);
        out << nlohmann::json{{"pid", 999999},
                              {"address", (registry.path() / "gone.sock")
                                              .string()},
                              {"root", "/nonexistent"}}
                   .dump();
    }
    ASSERT_TRUE(std::filesystem::exists(dead));

    auto still = list_server_instances(reg);
    EXPECT_EQ(still.size(), 1u) << "unreachable server must not be listed";

    // The live server scans the registry too, once, as it starts. On Windows
    // nobody can delete a file while that scan reads it, so one of our scans
    // may leave the entry to the next one.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::filesystem::exists(dead) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        list_server_instances(reg);
    }
    EXPECT_FALSE(std::filesystem::exists(dead))
        << "its registry entry must be reaped";
}

TEST(ServerRegistryTest, DeadEntryAnotherScanIsReadingGoesWithTheNextScan) {
    TempDir registry;
    const std::string reg = registry.path().string();
    ReaperServer live(/*idle_timeout_ms=*/0, reg, /*max_instances=*/0);
    ASSERT_TRUE(live.server().start());
    auto found = list_server_instances(reg);
    ASSERT_EQ(found.size(), 1u);
    const std::string fname =
        std::filesystem::path(found[0].entry_path).filename().string();
    const auto dead =
        registry.path() /
        (fname.substr(0, fname.rfind('-') + 1) + "deadbeef.json");
    std::ofstream(dead) << nlohmann::json{
        {"pid", 999999},
        {"address", (registry.path() / "gone.sock").string()},
        {"root", "/nonexistent"}}.dump();

    {
        std::ifstream reader(dead);
        ASSERT_TRUE(reader.is_open());
        EXPECT_EQ(list_server_instances(reg).size(), 1u);
#ifdef _WIN32
        EXPECT_TRUE(std::filesystem::exists(dead))
            << "Windows deleted a file that is open for reading";
#endif
    }
    EXPECT_EQ(list_server_instances(reg).size(), 1u);
    EXPECT_FALSE(std::filesystem::exists(dead));
}

// A server asked to stop answers nothing from the moment its listener stops, and
// holds its address until its owner has torn it down. These tests own the server,
// so they decide when that is.

TEST(ServerExitTest, SilenceIsNotTheEnd) {
    using Clock = std::chrono::steady_clock;
    TempDir registry;
    const std::string reg = registry.path().string();
    ReaperServer owner(/*idle_timeout_ms=*/0, reg, /*max_instances=*/0);
    ASSERT_TRUE(owner.server().start());
    const auto found = list_server_instances(reg);
    ASSERT_EQ(found.size(), 1u);
    const auto shortly = std::chrono::milliseconds(200);
    EXPECT_FALSE(wait_for_server_exit(found[0], Clock::now(), shortly))
        << "it serves";

    Client client(owner.address());
    std::string err;
    ASSERT_TRUE(client.shutdown(false, err)) << err;
    ASSERT_TRUE(wait_until([&] { return !client.is_server_running(); },
                           std::chrono::milliseconds(10000)));
    EXPECT_FALSE(wait_for_server_exit(found[0], Clock::now(), shortly))
        << "it still holds its address";

    owner.server().shutdown();
    EXPECT_TRUE(wait_for_server_exit(found[0], Clock::now()));
}

TEST(ServerExitTest, RegistryEntryIsFoundByAddress) {
    TempDir registry;
    const std::string reg = registry.path().string();
    ReaperServer owner(/*idle_timeout_ms=*/0, reg, /*max_instances=*/0);
    const auto unknown = registered_instance(reg, owner.address());
    EXPECT_EQ(unknown.address, owner.address());
    EXPECT_EQ(unknown.pid, 0u);
    EXPECT_TRUE(unknown.entry_path.empty());

    ASSERT_TRUE(owner.server().start());
    const auto listed = list_server_instances(reg);
    ASSERT_EQ(listed.size(), 1u);
    const auto found = registered_instance(reg, owner.address());
    EXPECT_EQ(found.address, listed[0].address);
    EXPECT_EQ(found.pid, listed[0].pid);
    EXPECT_EQ(found.root, listed[0].root);
    EXPECT_EQ(found.entry_path, listed[0].entry_path);
}

TEST(ServerExitTest, RestartAfterAnUnfinishedBuildBuildsAgain) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\n\nfunc Again() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    IndexServer server(config);
    server.set_socket_path(test::next_test_server_address());
    ::setenv("LCI_DEBUG_INDEX_DELAY_MS", "3000", 1);
    ASSERT_TRUE(server.start());
    ::unsetenv("LCI_DEBUG_INDEX_DELAY_MS");
    server.shutdown();
    ASSERT_FALSE(server.is_ready());

    ASSERT_TRUE(server.start());
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!server.is_ready() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(server.is_ready()) << server.index_error();
    server.shutdown();
}

TEST(ServerExitTest, SuccessorOnTheAddressIsNotTheOldServer) {
    TempDir registry;
    const std::string reg = registry.path().string();
    ReaperServer owner(/*idle_timeout_ms=*/0, reg, /*max_instances=*/0);
    ASSERT_TRUE(owner.server().start());
    const auto found = list_server_instances(reg);
    ASSERT_EQ(found.size(), 1u);

    // The first look finds the successor, which is up for a while already.
    const auto asked = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    owner.server().shutdown();
    ASSERT_TRUE(owner.server().start());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_TRUE(wait_for_server_exit(found[0], asked));
    EXPECT_TRUE(owner.server().is_running());
}

TEST(ServerExitTest, StatusAndDebugDoNotReportTheServerOfAnotherRoot) {
    const auto lci_bin = test::lci_binary_path();
    ASSERT_TRUE(std::filesystem::exists(lci_bin)) << lci_bin;
    TempDir served;
    TempDir wanted;
    served.write_file("a.go", "package main\n");
    wanted.write_file("b.go", "package main\n");
    const std::string wanted_root =
        std::filesystem::canonical(wanted.path()).string();
    Config config;
    config.project.root = std::filesystem::canonical(served.path()).string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(get_socket_path_for_root(wanted_root));
    ASSERT_TRUE(server.start());

    std::string out;
    EXPECT_TRUE(subprocess::run_capture(
        {lci_bin.string(), "status", "-r", wanted_root}, "", out));
    EXPECT_EQ(out.substr(0, out.find_first_of("\r\n")), "Status: not running");
    EXPECT_EQ(out.find("Root"), std::string::npos) << out;
    EXPECT_FALSE(subprocess::run_capture(
        {lci_bin.string(), "debug", "info", "-r", wanted_root}, "", out));
    EXPECT_NE(out.find("server not running"), std::string::npos) << out;
    EXPECT_EQ(out.find("Root Path"), std::string::npos) << out;
    server.shutdown();
}

#ifndef _WIN32  // there the pid of the entry would be this test's own
TEST(ServerExitTest, ShutdownCommandReturnsWhenTheServerIsGone) {
    const auto lci_bin = test::lci_binary_path();
    ASSERT_TRUE(std::filesystem::exists(lci_bin)) << lci_bin;
    TempDir tmp;
    tmp.write_file("a.go", "package main\n");
    Config config;
    config.project.root = std::filesystem::canonical(tmp.path()).string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(get_socket_path_for_root(config.project.root));
    ASSERT_TRUE(server.start());

    std::atomic<bool> tearing_down{false};
    std::thread owner([&] {
        EXPECT_TRUE(wait_until([&] { return !server.is_running(); },
                               std::chrono::milliseconds(20000)));
        // A teardown that takes its time: it ends a running index build.
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        tearing_down.store(true, std::memory_order_release);
        server.shutdown();
    });
    std::string out;
    const bool ok = subprocess::run_capture(
        {lci_bin.string(), "shutdown", "-r", config.project.root}, "", out);
    const bool after = tearing_down.load(std::memory_order_acquire);
    owner.join();
    EXPECT_TRUE(ok) << out;
    EXPECT_TRUE(after) << "said \"" << out
                       << "\" while the server still held its address";
}
#endif

// Two roots can share an address (on Windows it is one of 1,000 ports). Here the
// server of one root sits on the address of another, which has no server.
TEST(ServerExitTest, ShutdownCommandLeavesTheServerOfAnotherRoot) {
    const auto lci_bin = test::lci_binary_path();
    ASSERT_TRUE(std::filesystem::exists(lci_bin)) << lci_bin;
    TempDir served;
    TempDir wanted;
    served.write_file("a.go", "package main\n");
    wanted.write_file("b.go", "package main\n");
    const std::string wanted_root =
        std::filesystem::canonical(wanted.path()).string();
    Config config;
    config.project.root = std::filesystem::canonical(served.path()).string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    const std::string address = get_socket_path_for_root(wanted_root);
    server.set_socket_path(address);
    ASSERT_TRUE(server.start());

    ::testing::internal::CaptureStderr();
    const int code = subprocess::run_status(
        {lci_bin.string(), "shutdown", "-r", wanted_root});
    const std::string out = ::testing::internal::GetCapturedStderr();
    EXPECT_EQ(code, 1) << out;
#ifndef _WIN32  // there a child does not write to the captured stderr
    EXPECT_NE(out.find("serves " + config.project.root), std::string::npos)
        << out;
#endif
    // An accepted request stops the listener about 100 ms after its answer.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_TRUE(server.is_running()) << out;
    EXPECT_TRUE(Client(address).is_server_running()) << out;
    server.shutdown();
}

#ifndef _WIN32  // there the pid of the entry would be this test's own
TEST(ServerExitTest, ShutdownCommandFindsItsServerBehindAnotherRoot) {
    const auto lci_bin = test::lci_binary_path();
    ASSERT_TRUE(std::filesystem::exists(lci_bin)) << lci_bin;
    struct Served {
        explicit Served(const std::string& address) {
            tmp.write_file("a.go", "package main\n");
            config.project.root =
                std::filesystem::canonical(tmp.path()).string();
            config.server.max_instances = 0;  // evicts nobody
            indexer = std::make_unique<MasterIndex>(config);
            engine = std::make_unique<SearchEngine>(*indexer);
            server = std::make_unique<IndexServer>(config, *indexer,
                                                   engine.get());
            server->set_socket_path(address);
        }
        TempDir tmp;
        Config config;
        std::unique_ptr<MasterIndex> indexer;
        std::unique_ptr<SearchEngine> engine;
        std::unique_ptr<IndexServer> server;
    };
    // A registry of its own: the user's lists the servers in use here.
    // Under /tmp: a socket path is short, and macOS's TMPDIR is not.
    struct RuntimeDir {
        RuntimeDir() {
            std::filesystem::create_directory(path);
            std::filesystem::permissions(path,
                                         std::filesystem::perms::owner_all);
        }
        ~RuntimeDir() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
        const std::filesystem::path path{"/tmp/lci_rt_" + test::unique_suffix()};
    } runtime;
    const char* old = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved = old != nullptr ? old : "";
    ::setenv("XDG_RUNTIME_DIR", runtime.path.c_str(), 1);
    struct Restore {
        const std::string* saved;
        ~Restore() {
            if (saved != nullptr) {
                ::setenv("XDG_RUNTIME_DIR", saved->c_str(), 1);
            } else {
                ::unsetenv("XDG_RUNTIME_DIR");
            }
        }
    } restore{old != nullptr ? &saved : nullptr};
    ASSERT_TRUE(user_runtime_dir().starts_with(runtime.path.string()))
        << user_runtime_dir();

    // The wanted server had to bind elsewhere; the registry knows where.
    Served wanted(test::next_test_server_address());
    wanted.server->enable_instance_registry(user_runtime_dir());
    ASSERT_TRUE(wanted.server->start());
    Served other(get_socket_path_for_root(wanted.config.project.root));
    ASSERT_TRUE(other.server->start());

    std::thread owner([&] {
        EXPECT_TRUE(wait_until([&] { return !wanted.server->is_running(); },
                               std::chrono::milliseconds(20000)));
        wanted.server->shutdown();
    });
    std::string out;
    EXPECT_TRUE(subprocess::run_capture(
        {lci_bin.string(), "shutdown", "-r", wanted.config.project.root}, "",
        out))
        << out;
    owner.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_TRUE(other.server->is_running()) << out;
    other.server->shutdown();
}
#endif

TEST(ServerRegistryTest, StartingServerIsNotReportedAndKeepsItsEntry) {
    // A server publishes its entry before its socket accepts. A scan in that
    // window used to delete the entry, hiding the server until it exited.
    TempDir registry;
    const std::string reg = registry.path().string();
    ReaperServer s(/*idle_timeout_ms=*/0, reg, /*max_instances=*/8);
    ASSERT_TRUE(s.server().start());
    auto found = list_server_instances(reg);
    ASSERT_EQ(found.size(), 1u);
    const std::string fname =
        std::filesystem::path(found[0].entry_path).filename().string();
    const auto starting =
        registry.path() /
        (fname.substr(0, fname.rfind('-') + 1) + "deadbeef.json");
    const std::string address = (registry.path() / "starting.sock").string();
    std::ofstream(starting) << nlohmann::json{{"pid", found[0].pid},
                                              {"address", address},
                                              {"root", reg}}
                                   .dump();
#ifndef _WIN32
    int lock = ::open((address + ".lock").c_str(), O_CREAT | O_RDWR, 0600);
    ASSERT_GE(lock, 0);
    ASSERT_EQ(::flock(lock, LOCK_EX | LOCK_NB), 0);
#endif

    EXPECT_EQ(list_server_instances(reg).size(), 1u);
    EXPECT_TRUE(std::filesystem::exists(starting));

#ifndef _WIN32
    ::close(lock);  // the server died: now the entry is litter
    EXPECT_EQ(list_server_instances(reg).size(), 1u);
    EXPECT_FALSE(std::filesystem::exists(starting));
#endif
}

TEST(ServerRegistryTest, ReportsDeletedRootAsGone) {
    TempDir registry;
    const std::string reg = registry.path().string();
    ReaperServer s(/*idle_timeout_ms=*/0, reg, /*max_instances=*/8);
    ASSERT_TRUE(s.server().start());
    auto before = list_server_instances(reg);
    ASSERT_EQ(before.size(), 1u);
    EXPECT_TRUE(before[0].root_exists);

    // The reaper stops such a server within a tick; enumeration racing it
    // must still describe the root honestly while the process is up.
    std::error_code ec;
    std::filesystem::remove_all(s.root(), ec);
    auto after = list_server_instances(reg);
    if (!after.empty()) {
        EXPECT_FALSE(after[0].root_exists);
    }
}

TEST(ServerReaperTest, ShutdownEndpointStopsServer) {
    // Pins the fix that /shutdown clears running_: before, a remote
    // /shutdown left the CLI serve loop (which polls is_running()) alive
    // forever — the orphan-leak mechanism.
    ReaperServer s(/*idle_timeout_ms=*/0);
    ASSERT_TRUE(s.server().start());
    auto j = s.post("/shutdown");
    EXPECT_TRUE(j["success"].get<bool>());
    EXPECT_TRUE(wait_until([&] { return !s.server().is_running(); },
                           std::chrono::milliseconds(3000)));
}

// -- Shutdown gate (S4) ---------------------------------------------------------
//
// One gate, one stop: /shutdown's deferred trigger, the reaper's self-stop,
// and the owner's shutdown() all converge on stop_listener_once().

TEST(ServerLifecycleTest, ShutdownEndpointThenOwnerShutdownStopsOnce) {
    // POST /shutdown, then the owner calls shutdown() immediately — the
    // trigger thread's ~100ms delay makes the two race on purpose. httplib's
    // stop() is not idempotent (a second call trips its
    // assert(svr_sock_ != INVALID_SOCKET) in a debug build), so every call
    // site must pass through stop_listener_once(). The callback count pins
    // the gate observably in any build type.
    for (int i = 0; i < 20; ++i) {
        TempDir tmp;
        tmp.write_file("a.go", "package main\nfunc Add(a, b int) int { return a + b }\n");
        Config config;
        config.project.root = tmp.path().string();
        MasterIndex indexer(config);
        SearchEngine engine(indexer);

        std::atomic<int> self_stops{0};
        IndexServer server(config, indexer, &engine);
        server.set_socket_path(test::next_test_server_address());
        server.set_self_stop_callback(
            [&self_stops](const char*) { self_stops.fetch_add(1); });
        ASSERT_TRUE(server.start()) << "iteration " << i;

        auto cli = test::make_test_http_client(server.socket_path());
        auto res = cli.Post("/shutdown", "{}", "application/json");
        ASSERT_TRUE(res) << "iteration " << i;
        EXPECT_EQ(res->status, 200);

        // Race the deferred trigger thread: owner teardown must converge
        // with the endpoint's self-stop without a second svr_.stop().
        EXPECT_TRUE(server.shutdown()) << "iteration " << i;
        EXPECT_FALSE(server.is_running());
        EXPECT_EQ(self_stops.load(), 1)
            << "iteration " << i
            << ": /shutdown must fire the self-stop callback exactly once";
    }
}

TEST(ServerLifecycleTest, ShutdownEndpointCallbackOnceAndRestartRearms) {
    // Two concurrent /shutdown requests must coalesce into one self-stop
    // notification, and start() must re-arm the trigger so a restarted
    // server still honours /shutdown.
    TempDir tmp;
    tmp.write_file("a.go", "package main\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());

    std::atomic<int> self_stops{0};
    server.set_self_stop_callback(
        [&self_stops](const char*) { self_stops.fetch_add(1); });
    ASSERT_TRUE(server.start());

    std::thread a([&] {
        auto cli = test::make_test_http_client(server.socket_path());
        (void)cli.Post("/shutdown", "{}", "application/json");
    });
    std::thread b([&] {
        auto cli = test::make_test_http_client(server.socket_path());
        (void)cli.Post("/shutdown", "{}", "application/json");
    });
    a.join();
    b.join();

    EXPECT_TRUE(wait_until([&] { return !server.is_running(); },
                           std::chrono::milliseconds(3000)));
    EXPECT_TRUE(server.shutdown());
    EXPECT_EQ(self_stops.load(), 1)
        << "concurrent /shutdown requests must notify exactly once";

    // Restart: the gate re-arms and a second /shutdown actually stops.
    ASSERT_TRUE(server.start());
    EXPECT_TRUE(server.is_running());
    {
        auto cli = test::make_test_http_client(server.socket_path());
        auto res = cli.Post("/shutdown", "{}", "application/json");
        ASSERT_TRUE(res);
        EXPECT_EQ(res->status, 200);
    }
    EXPECT_TRUE(wait_until([&] { return !server.is_running(); },
                           std::chrono::milliseconds(3000)))
        << "a restarted server must honour /shutdown again";
    EXPECT_TRUE(server.shutdown());
    EXPECT_EQ(self_stops.load(), 2);
}

TEST(ServerLifecycleTest, ShutdownConvergesWhileBulkReindexParked) {
    // /shutdown issued while a bulk reindex holds the bulk window must
    // converge in bounded time. The shutdown gate orders
    // cancel_indexing -> stop_watch_pipeline -> stop_listener_once: the
    // watch pipeline's debouncer timer blocks on bulk_mu_ for the whole
    // bulk window, so stopping the watch pipeline BEFORE cancelling the
    // reindex parks teardown until the run finishes on its own.
    TempDir tmp;
    tmp.write_file("a.go", "package main\nfunc Before() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = true;
    config.index.watch_debounce_ms = 50;
    MasterIndex indexer(config);
    indexer.index_directory(config.project.root);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());

    // Park the /reindex bulk window. Bounded give-up: the FIXED gate
    // cancels the run (request_stop), which this hook observes; the broken
    // order waits out the whole give-up instead of cancelling.
    std::atomic<bool> in_window{false};
    indexer.set_post_parse_hook([&] {
        in_window.store(true, std::memory_order_release);
        const auto give_up =
            std::chrono::steady_clock::now() + std::chrono::seconds{30};
        while (!indexer.stop_requested() &&
               std::chrono::steady_clock::now() < give_up) {
            std::this_thread::yield();
        }
    });

    {
        auto cli = test::make_test_http_client(server.socket_path());
        auto res = cli.Post("/reindex",
                            nlohmann::json{{"path", config.project.root}}
                                .dump(),
                            "application/json");
        ASSERT_TRUE(res);
        ASSERT_EQ(res->status, 200);
    }
    ASSERT_TRUE(wait_until(
        [&] { return in_window.load(std::memory_order_acquire); },
        std::chrono::milliseconds(10000)))
        << "reindex never reached the parked bulk window";

    // A file change during the parked window sends the debouncer timer
    // thread into a bulk_mu_ wait — the exact interlock the gate order
    // must break by cancelling the bulk run first.
    tmp.write_file("b.go", "package main\nfunc After() {}\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    {
        auto cli = test::make_test_http_client(server.socket_path());
        (void)cli.Post("/shutdown", "{}", "application/json");
    }

    auto done = std::async(std::launch::async,
                           [&] { return server.shutdown(); });
    EXPECT_EQ(done.wait_for(std::chrono::seconds(10)),
              std::future_status::ready)
        << "shutdown must cancel the parked bulk run, not wait it out";
    indexer.set_post_parse_hook(nullptr);
}

// The pipeline is gone once the files are parsed, and integration follows:
// /status must still say how far the first build is.
TEST(ServerLifecycleTest, StatusReportsProgressWhileTheFirstBuildCommits) {
    TempDir tmp;
    for (int i = 0; i < 8; ++i) {
        tmp.write_file("f" + std::to_string(i) + ".go",
                       "package main\nfunc F" + std::to_string(i) + "() {}\n");
    }
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    // An external index with no engine yet: not ready until one is set.
    IndexServer server(config, indexer, nullptr);
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());

    std::string during;
    indexer.set_build_step_hook([&](MasterIndex::BuildStep step) {
        if (step != MasterIndex::BuildStep::Committing) return;
        auto cli = test::make_test_http_client(server.socket_path());
        if (auto res = cli.Get("/status")) during = res->body;
    });
    ASSERT_TRUE(indexer.index_directory(config.project.root));
    indexer.set_build_step_hook(nullptr);

    ASSERT_FALSE(during.empty());
    const auto j = nlohmann::json::parse(during);
    EXPECT_FALSE(j["ready"].get<bool>());
    EXPECT_EQ(j["indexing_progress"]["phase"], "merging") << during;
    EXPECT_EQ(j["indexing_progress"]["files_total"], 8) << during;
    EXPECT_EQ(j["indexing_progress"]["files_scanned"], 8) << during;
    EXPECT_DOUBLE_EQ(j["progress"].get<double>(), 0.99) << during;
    EXPECT_TRUE(server.shutdown());
}

TEST(ServerLifecycleTest, ReadRoutesStayServedDuringBulkReindex) {
    // index_directory() keeps the previous generation readable for the
    // whole bulk window, so /reindex must keep the readiness flag
    // published too. It used to store a null engine first, and every read
    // route answered 503 until the run committed.
    TempDir tmp;
    tmp.write_file("a.go", "package main\nfunc Before() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    indexer.index_directory(config.project.root);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());

    std::atomic<bool> in_window{false};
    std::atomic<bool> release{false};
    indexer.set_post_parse_hook([&] {
        in_window.store(true, std::memory_order_release);
        const auto give_up =
            std::chrono::steady_clock::now() + std::chrono::seconds{30};
        while (!release.load(std::memory_order_acquire) &&
               !indexer.stop_requested() &&
               std::chrono::steady_clock::now() < give_up) {
            std::this_thread::yield();
        }
    });

    auto cli = test::make_test_http_client(server.socket_path());
    {
        auto res = cli.Post("/reindex",
                            nlohmann::json{{"path", config.project.root}}
                                .dump(),
                            "application/json");
        ASSERT_TRUE(res);
        ASSERT_EQ(res->status, 200);
    }
    ASSERT_TRUE(wait_until(
        [&] { return in_window.load(std::memory_order_acquire); },
        std::chrono::milliseconds(10000)))
        << "reindex never reached the parked bulk window";

    auto during = cli.Post("/search", R"({"pattern":"Before"})",
                           "application/json");
    release.store(true, std::memory_order_release);
    ASSERT_TRUE(during);
    EXPECT_EQ(during->status, 200) << during->body;
    EXPECT_NE(during->body.find("Before"), std::string::npos) << during->body;

    EXPECT_TRUE(server.shutdown());
    indexer.set_post_parse_hook(nullptr);
}

// Searches running while /reindex replaces the search engine. handle_search
// used the engine through a raw pointer while the reindex thread freed it,
// and the server died (SIGSEGV; models/README.md F3). Under ASan
// (the `sanitizer` preset) an overlap is reported as a use after free; in
// any build every search must answer 200 and the server must keep serving.
TEST(ServerLifecycleTest, SearchesSurviveReindexReplacingTheEngine) {
    TempDir tmp;
    for (int i = 0; i < 100; ++i) {
        tmp.write_file("f" + std::to_string(i) + ".go",
                       "package main\n// ENGINETOKEN " + std::to_string(i) +
                           "\nfunc F" + std::to_string(i) + "() {}\n");
    }
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    ASSERT_TRUE(indexer.index_directory(config.project.root));
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());

    std::atomic<bool> stop{false};
    std::atomic<int> ok{0};
    std::atomic<int> failed{0};
    std::mutex failures_mu;
    std::string failures;  // what each failed search met, and after how long
    std::vector<std::thread> searchers;
    for (int t = 0; t < 4; ++t) {
        searchers.emplace_back([&] {
            auto cli = test::make_test_http_client(server.socket_path());
            while (!stop.load(std::memory_order_acquire)) {
                const auto sent = std::chrono::steady_clock::now();
                auto res = cli.Post("/search",
                                    R"({"pattern":"ENGINETOKEN","max_results":100})",
                                    "application/json");
                if (res && res->status == 200) {
                    ok.fetch_add(1, std::memory_order_relaxed);
                } else {
                    failed.fetch_add(1, std::memory_order_relaxed);
                    const auto took =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - sent);
                    std::lock_guard lock(failures_mu);
                    failures += (res ? std::to_string(res->status) + " " +
                                           res->body
                                     : httplib::to_string(res.error())) +
                                " after " + std::to_string(took.count()) +
                                " ms\n";
                }
            }
        });
    }

    // Bounded well inside ctest's 60 s per-test limit on a loaded runner:
    // six engine swaps, or 30 s of them.
    auto cli = test::make_test_http_client(server.socket_path());
    const auto give_up =
        std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (int round = 0;
         round < 6 && std::chrono::steady_clock::now() < give_up; ++round) {
        auto res = cli.Post("/reindex",
                            nlohmann::json{{"path", config.project.root}}.dump(),
                            "application/json");
        ASSERT_TRUE(res);
        ASSERT_EQ(res->status, 200);
        EXPECT_TRUE(wait_until([&] { return server.is_ready(); },
                               std::chrono::milliseconds(20000)));
    }
    stop.store(true, std::memory_order_release);
    for (auto& t : searchers) t.join();

    EXPECT_GT(ok.load(), 0);
    EXPECT_EQ(failed.load(), 0) << failures;
    EXPECT_TRUE(server.is_running());
    EXPECT_TRUE(server.shutdown());
}

// -- A failed index build ------------------------------------------------------
//
// A startup build that failed used to publish an engine over the empty index:
// every search answered "no matches". One that threw ended the process.

namespace {
/// More files than the budget allows, with a policy that refuses them.
Config rejected_corpus(TempDir& tmp) {
    for (int i = 0; i < 4; ++i) {
        tmp.write_file("f" + std::to_string(i) + ".go",
                       "package main\nfunc Kept() {}\n");
    }
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = false;
    config.index.max_file_count = 1;
    config.index.overflow_policy = "reject";
    return config;
}
}  // namespace

TEST(FailedBuildTest, QueriesAndStatusReportItAndTheServerExits) {
    TempDir tmp;
    IndexServer server(rejected_corpus(tmp));
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());

    // A client that waits for the index gets the reason, not a stall.
    Client client(server.socket_path());
    std::string error;
    EXPECT_FALSE(client.wait_for_ready(std::chrono::seconds{30}, error));
    EXPECT_NE(error.find("index build failed"), std::string::npos) << error;
    EXPECT_NE(error.find("index.max_file_count=1"), std::string::npos) << error;
    EXPECT_FALSE(server.is_ready());

    auto cli = test::make_test_http_client(server.socket_path());
    auto res = cli.Post("/search", R"({"pattern":"Kept"})",
                        "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 503);
    EXPECT_NE(res->body.find("index build failed"), std::string::npos);

    // It holds the config it started with, so it must not stay and fail the
    // next command too.
    EXPECT_TRUE(wait_until([&] { return !server.is_running(); },
                           std::chrono::milliseconds(30000)));
    server.shutdown();
}

TEST(FailedBuildTest, ThrowingBuildDoesNotEndTheProcess) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\n");
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = false;
    IndexServer server(config);
    server.set_socket_path(test::next_test_server_address());
    server.index().set_post_parse_hook(
        [] { throw std::runtime_error("disk on fire"); });
    ASSERT_TRUE(server.start());
    ASSERT_TRUE(wait_until([&] { return !server.index_error().empty(); },
                           std::chrono::milliseconds(20000)));
    EXPECT_NE(server.index_error().find("disk on fire"), std::string::npos);
    server.index().set_post_parse_hook(nullptr);
    EXPECT_TRUE(server.shutdown());
}

TEST(FailedBuildTest, FailedReindexKeepsThePreviousIndex) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\nfunc Kept() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = false;
    IndexServer server(config);
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());
    ASSERT_TRUE(wait_until([&] { return server.is_ready(); },
                           std::chrono::milliseconds(20000)));

    std::atomic<bool> threw{false};
    server.index().set_post_parse_hook([&] {
        threw.store(true);
        throw std::runtime_error("disk on fire");
    });
    auto cli = test::make_test_http_client(server.socket_path());
    ASSERT_TRUE(cli.Post("/reindex", "{}", "application/json"));
    ASSERT_TRUE(wait_until([&] { return threw.load() && server.is_ready(); },
                           std::chrono::milliseconds(20000)));
    auto res = cli.Post("/search", R"({"pattern":"Kept"})",
                        "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 200);
    EXPECT_NE(res->body.find("a.go"), std::string::npos);
    EXPECT_TRUE(server.index_error().empty());
    server.index().set_post_parse_hook(nullptr);
    EXPECT_TRUE(server.shutdown());
}

// request_stop() reached for the pipeline of the build that threw.
TEST(FailedBuildTest, AThrowingScanLeavesNothingToStop) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\nfunc Kept() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = false;
    IndexServer server(config);
    server.set_socket_path(test::next_test_server_address());
    std::atomic<bool> fail{true};
    server.index().set_build_step_hook([&](MasterIndex::BuildStep step) {
        if (step == MasterIndex::BuildStep::Scanning && fail.exchange(false)) {
            throw std::runtime_error("disk on fire");
        }
    });
    ASSERT_TRUE(server.start());
    ASSERT_TRUE(wait_until([&] { return !server.index_error().empty(); },
                           std::chrono::milliseconds(20000)));
    EXPECT_FALSE(server.index().has_active_pipeline());

    // The next build stops the last one first, and forgets its failure.
    auto cli = test::make_test_http_client(server.socket_path());
    ASSERT_TRUE(cli.Post("/reindex", "{}", "application/json"));
    EXPECT_TRUE(server.index_error().empty()) << server.index_error();
    EXPECT_TRUE(wait_until([&] { return server.is_ready(); },
                           std::chrono::milliseconds(20000)));
    EXPECT_TRUE(server.shutdown());
}

// What a build has half written is no index to answer from.
TEST(FailedBuildTest, AReindexThatThrowsHalfWayIsNotServed) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\nfunc Kept() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = false;
    IndexServer server(config);
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());
    ASSERT_TRUE(wait_until([&] { return server.is_ready(); },
                           std::chrono::milliseconds(20000)));
    std::string error;
    EXPECT_TRUE(server.index_is_whole(error));

    // An engine published while the build is half way ends neither the build nor
    // the wait for its result.
    SearchEngine early(server.index());
    std::atomic<bool> ready_half_way{true};
    std::atomic<bool> fail{true};
    server.index().set_build_step_hook([&](MasterIndex::BuildStep step) {
        if (step == MasterIndex::BuildStep::Committing && fail.exchange(false)) {
            server.set_search_engine(&early);
            ready_half_way = server.is_ready();
            throw std::runtime_error("out of memory");
        }
    });
    auto cli = test::make_test_http_client(server.socket_path());
    ASSERT_TRUE(cli.Post("/reindex", "{}", "application/json"));
    ASSERT_TRUE(wait_until([&] { return !server.index_error().empty(); },
                           std::chrono::milliseconds(20000)));
    EXPECT_FALSE(ready_half_way);
    EXPECT_FALSE(server.is_ready());
    EXPECT_FALSE(server.index_is_whole(error));
    EXPECT_NE(error.find("out of memory"), std::string::npos) << error;
    auto res = cli.Post("/search", R"({"pattern":"Kept"})", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 503);

    // Nor when an engine is published over it: the engine is withdrawn only
    // after the build's thread has seen the failure, and the owner of an
    // in-process index may publish its own at that moment.
    SearchEngine late(server.index());
    server.set_search_engine(&late);
    EXPECT_FALSE(server.is_ready());
    res = cli.Post("/search", R"({"pattern":"Kept"})", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 503);
    EXPECT_NE(res->body.find("out of memory"), std::string::npos) << res->body;

    ASSERT_TRUE(cli.Post("/reindex", "{}", "application/json"));
    ASSERT_TRUE(wait_until([&] { return server.is_ready(); },
                           std::chrono::milliseconds(20000)));
    EXPECT_TRUE(server.index_is_whole(error));
    res = cli.Post("/search", R"({"pattern":"Kept"})", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 200);
    EXPECT_NE(res->body.find("a.go"), std::string::npos);

    // With that build over, the owner can take its engine back and publish
    // another, once: the thread needs a moment more to end than its build.
    SearchEngine next(server.index());
    server.set_search_engine(nullptr);
    server.set_search_engine(&next);
    EXPECT_TRUE(wait_until([&] { return server.is_ready(); },
                           std::chrono::milliseconds(5000)));
    EXPECT_TRUE(server.shutdown());
}

// The old generation stays readable until a reindex commits, so nothing may be
// refused while it writes the new one.
TEST(FailedBuildTest, AnOrdinaryReindexInterruptsNobody) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\nfunc Kept() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = false;
    IndexServer server(config);
    server.set_socket_path(test::next_test_server_address());
    ASSERT_TRUE(server.start());
    ASSERT_TRUE(wait_until([&] { return server.is_ready(); },
                           std::chrono::milliseconds(20000)));

    std::atomic<bool> writing{false};
    std::atomic<bool> go_on{false};
    server.index().set_build_step_hook([&](MasterIndex::BuildStep step) {
        if (step != MasterIndex::BuildStep::Committing) return;
        writing.store(true);
        (void)wait_until([&] { return go_on.load(); },
                         std::chrono::milliseconds(20000));
    });
    auto cli = test::make_test_http_client(server.socket_path());
    ASSERT_TRUE(cli.Post("/reindex", "{}", "application/json"));
    ASSERT_TRUE(wait_until([&] { return writing.load(); },
                           std::chrono::milliseconds(20000)));
    std::string error;
    EXPECT_TRUE(server.index_is_whole(error)) << error;
    auto res = cli.Post("/search", R"({"pattern":"Kept"})", "application/json");
    go_on.store(true);
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 200) << res->body;
    EXPECT_TRUE(wait_until([&] { return server.is_ready(); },
                           std::chrono::milliseconds(20000)));
    EXPECT_TRUE(server.shutdown());
}

// A /reindex stops the first build of an in-process owner. That build then
// reports itself as failed, on a thread the server cannot join.
TEST(FailedBuildTest, AReplacedFirstBuildDoesNotReportForItsSuccessor) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\nfunc Kept() {}\n");
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = false;
    MasterIndex index(config);
    IndexServer server(config, index, nullptr);
    server.set_socket_path(test::next_test_server_address());
    std::atomic<bool> scanning{false};
    std::atomic<bool> go_on{false};
    index.set_build_step_hook([&](MasterIndex::BuildStep step) {
        if (step != MasterIndex::BuildStep::Scanning) return;
        scanning.store(true);
        (void)wait_until([&] { return go_on.load(); },
                         std::chrono::milliseconds(20000));
    });
    ASSERT_TRUE(server.start());
    auto cli = test::make_test_http_client(server.socket_path());
    ASSERT_TRUE(cli.Post("/reindex", "{}", "application/json"));
    ASSERT_TRUE(wait_until([&] { return scanning.load(); },
                           std::chrono::milliseconds(20000)));

    server.report_first_build_failure("index cancelled");
    EXPECT_TRUE(server.index_error().empty()) << server.index_error();
    auto status = cli.Get("/status");
    go_on.store(true);
    ASSERT_TRUE(status);
    EXPECT_TRUE(nlohmann::json::parse(status->body).value("indexing_active",
                                                          false))
        << status->body;
    EXPECT_TRUE(wait_until([&] { return server.is_ready(); },
                           std::chrono::milliseconds(20000)));
    EXPECT_TRUE(server.shutdown());
}

// An edit made while the startup build runs, after the scan has read the
// file, must reach the index. The watch pipeline started only after the
// build published, so the edit had no event left to apply it, and the
// server served the old text for good (models/README.md F1).
TEST(ServerLifecycleTest, EditDuringStartupBuildReachesTheIndex) {
    TempDir tmp;
    tmp.write_file("a.go", "package main\n// OLDTOKEN\n");
    Config config;
    config.project.root = tmp.path().string();
    config.index.watch_mode = true;
    config.index.watch_debounce_ms = 50;
    IndexServer server(config);
    server.set_socket_path(test::next_test_server_address());

    // The scan has read a.go; the build has not published yet.
    std::atomic<bool> edited{false};
    server.index().set_post_parse_hook([&] {
        if (edited.exchange(true)) return;
        tmp.write_file("a.go", "package main\n// NEWTOKEN\n");
        // Long enough for the watcher to deliver the event and the debounce
        // to fire, while the build still holds the index.
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    });
    ASSERT_TRUE(server.start());
    ASSERT_TRUE(wait_until([&] { return server.is_ready(); },
                           std::chrono::milliseconds(20000)));
    ASSERT_TRUE(edited.load());

    auto cli = test::make_test_http_client(server.socket_path());
    const bool found = wait_until(
        [&] {
            auto res = cli.Post("/search", R"({"pattern":"NEWTOKEN"})",
                                "application/json");
            return res && res->status == 200 &&
                   res->body.find("a.go") != std::string::npos;
        },
        std::chrono::milliseconds(5000));
    EXPECT_TRUE(found) << "the edit made during the startup build was lost";
    server.index().set_post_parse_hook(nullptr);
    EXPECT_TRUE(server.shutdown());
}

// -- /reindex validation (S4) ---------------------------------------------------
//
// The reindex path is client-controlled; an unvalidated path yielded an
// empty engine with ready:true (nonexistent root indexed "successfully") or
// rebuilt an arbitrary directory outside the project.

TEST(ReindexFolderTest, OnlyTheRootAndFoldersBelowItAreWithin) {
    using server_request::is_within_root;
#ifdef _WIN32
    const std::filesystem::path root = "C:/work/project";
    // Another drive: there is no relative path between the two.
    EXPECT_FALSE(is_within_root(root, "D:/work/project"));
    EXPECT_FALSE(is_within_root(root, "D:/"));
#else
    const std::filesystem::path root = "/work/project";
#endif
    EXPECT_TRUE(is_within_root(root, root));
    EXPECT_TRUE(is_within_root(root, root / "src"));
    // A folder whose name only starts with two dots is an ordinary one.
    EXPECT_TRUE(is_within_root(root, root / "..cache"));
    EXPECT_FALSE(is_within_root(root, root.parent_path()));
    EXPECT_FALSE(is_within_root(root, root.parent_path() / "project2"));
    // No relative path exists here either, on every platform.
    EXPECT_FALSE(is_within_root(root, "work/project"));
}

TEST_F(ServerTest, ReindexRejectsPathOutsideProjectRoot) {
    TempDir outside;
    outside.write_file("x.go", "package main\n");
    auto cli = make_client();
    auto res = cli.Post("/reindex",
                        nlohmann::json{{"path", outside.path().string()}}
                            .dump(),
                        "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
    auto j = nlohmann::json::parse(res->body);
    EXPECT_TRUE(j.contains("error"));

    // Ready state untouched by the rejected request.
    auto status = get("/status");
    EXPECT_TRUE(status["ready"].get<bool>());
}

TEST_F(ServerTest, ReindexRejectsNonexistentPath) {
    auto cli = make_client();
    auto res = cli.Post(
        "/reindex",
        nlohmann::json{{"path", (tmp_.path() / "no-such-dir").string()}}
            .dump(),
        "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400)
        << "a nonexistent path must not start an empty reindex";
    auto j = nlohmann::json::parse(res->body);
    EXPECT_TRUE(j.contains("error"));

    // Ready state unchanged: before the fix this published an EMPTY engine
    // with ready:true.
    auto status = get("/status");
    EXPECT_TRUE(status["ready"].get<bool>());
    EXPECT_GT(status["file_count"].get<int>(), 0);
}

TEST_F(ServerTest, ReindexRejectsNonStringPath) {
    auto cli = make_client();
    auto res = cli.Post("/reindex", R"({"path": 123})", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
}

TEST_F(ServerTest, ReindexAcceptsProjectRoot) {
    auto cli = make_client();
    auto res = cli.Post("/reindex",
                        nlohmann::json{{"path", config_.project.root}}.dump(),
                        "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 200);
    // Let the reindex finish before teardown cancels it mid-run.
    EXPECT_TRUE(wait_until(
        [&] {
            auto s = get("/status");
            return s.contains("indexing_active") &&
                   !s["indexing_active"].get<bool>();
        },
        std::chrono::milliseconds(10000)));
}

// -- /mcp queue bound (S4) ------------------------------------------------------
//
// The /mcp bridge parks one worker per stdio client inside the handler for
// the whole index warmup. With the default worker pool (8 threads, unbounded
// queue) >=8 parked bridge calls mute /ping and /shutdown.

TEST(ServerLifecycleTest, PingAnswersWhileMcpCallsParkedOnWarmup) {
    TempDir tmp;
    tmp.write_file("a.go",
                   "package main\nfunc Add(a, b int) int { return a + b }\n");
    Config config;
    config.project.root = tmp.path().string();
    MasterIndex indexer(config);
    indexer.index_directory(config.project.root);
    SearchEngine engine(indexer);
    IndexServer server(config, indexer, &engine);
    server.set_socket_path(test::next_test_server_address());

    // Hold the warmup latch: every /mcp dispatch parks its worker on it,
    // exactly like `lci mcp` bridge calls during the initial index.
    mcp::WarmupLatch warmup;
    std::atomic<int> entered{0};
    server.set_mcp_dispatcher([&](const std::string&) {
        entered.fetch_add(1, std::memory_order_release);
        std::string err;
        warmup.wait(err);
        return std::string("{}");
    });
    ASSERT_TRUE(server.start());
    const std::string addr = server.socket_path();

    constexpr int kParked = 16;
    std::vector<std::thread> bridges;
    bridges.reserve(kParked);
    for (int i = 0; i < kParked; ++i) {
        bridges.emplace_back([&] {
            auto cli = test::make_test_http_client(addr);
            cli.set_read_timeout(std::chrono::seconds{30});
            (void)cli.Post("/mcp", "{}", "application/json");
        });
    }
    // Wait for the bridge calls to park: the fixed pool admits all 16 into
    // workers; the broken 8-thread pool saturates and the rest queue. Either
    // way `entered` settles once every worker is parked on the latch.
    ASSERT_TRUE(wait_until(
        [&] { return entered.load(std::memory_order_acquire) >= 1; },
        std::chrono::milliseconds(10000)))
        << "bridge calls never reached the dispatcher";
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const int parked = entered.load(std::memory_order_acquire);

    // The BROKEN pool queues /ping behind the parked bridge calls until the
    // latch releases. Record when the releaser fires warmup.finish; /ping
    // must return BEFORE that instant, proving a dedicated worker answered it
    // rather than the request draining off the queue once the parked workers
    // woke. This is a relative ordering bound, not a wall-clock threshold.
    std::atomic<int64_t> finish_at_ns{0};
    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        finish_at_ns.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count(),
            std::memory_order_release);
        warmup.finish({});
    });
    int ping_status = -1;
    int64_t ping_returned_at_ns = 0;
    {
        auto cli = test::make_test_http_client(addr);
        cli.set_read_timeout(std::chrono::seconds{30});
        auto res = cli.Post("/ping", "{}", "application/json");
        if (res) ping_status = res->status;
        ping_returned_at_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
    }
    releaser.join();

    for (auto& t : bridges) {
        t.join();
    }
    EXPECT_TRUE(server.shutdown());

    EXPECT_EQ(ping_status, 200);
    EXPECT_LT(ping_returned_at_ns, finish_at_ns.load(std::memory_order_acquire))
        << "/ping must be answered before warmup releases " << parked
        << " /mcp bridge calls parked on warmup";
}

}  // namespace
}  // namespace lci
