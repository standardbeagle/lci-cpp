#include <gtest/gtest.h>

#include <lci/cli/mcp_bridge.h>
#include <lci/config.h>
#include <lci/core/poll.h>
#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>
#include <lci/server/client.h>
#include <lci/server/server.h>

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "test_socket.h"
#include "unique_temp.h"

#ifndef _WIN32
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace lci {
namespace {

// -- Temp directory helper (matches server_test.cpp pattern) ------------------

class TempDir {
  public:
    TempDir() {
        path_ = test::unique_temp_dir("lci_client_test_");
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

// -- Test fixture using real server -------------------------------------------

class ClientTest : public ::testing::Test {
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

        server_ = std::make_unique<IndexServer>(
            config_, *indexer_, search_engine_.get());

        socket_path_ = test::next_test_server_address();
        server_->set_socket_path(socket_path_);
        server_->set_build_id_override("test-build-id");

        ASSERT_TRUE(server_->start());

        client_ = std::make_unique<Client>(socket_path_);
        client_->set_timeout(std::chrono::milliseconds{5000});
    }

    void TearDown() override {
        client_.reset();
        if (server_ && server_->is_running()) {
            server_->shutdown();
        }
        std::error_code ec;
        std::filesystem::remove(socket_path_, ec);
    }

    TempDir tmp_;
    Config config_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<SearchEngine> search_engine_;
    std::unique_ptr<IndexServer> server_;
    std::unique_ptr<Client> client_;
    std::string socket_path_;
};

// -- Connection tests ---------------------------------------------------------

TEST(ClientConnectionTest, ConnectToNonexistentSocket) {
    Client cli("/tmp/lci_nonexistent_socket_path.sock");
    std::string err;
    auto resp = cli.ping(err);
    EXPECT_FALSE(resp.has_value());
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("failed to connect"), std::string::npos);
}

TEST(ClientConnectionTest, IsServerRunningReturnsFalse) {
    Client cli("/tmp/lci_nonexistent_socket_path.sock");
    EXPECT_FALSE(cli.is_server_running());
}

// -- Ping tests ---------------------------------------------------------------

TEST_F(ClientTest, Ping) {
    std::string err;
    auto resp = client_->ping(err);
    ASSERT_TRUE(resp.has_value()) << err;
    EXPECT_EQ(resp->build_id_value, "test-build-id");
    EXPECT_FALSE(resp->version.empty());
    EXPECT_GE(resp->uptime_seconds, 0.0);
}

TEST_F(ClientTest, IsServerRunning) {
    EXPECT_TRUE(client_->is_server_running());
}

// -- Status tests -------------------------------------------------------------

TEST_F(ClientTest, GetStatus) {
    std::string err;
    auto status = client_->get_status(err);
    ASSERT_TRUE(status.has_value()) << err;
    EXPECT_TRUE(status->ready);
    EXPECT_GT(status->file_count, 0);
    EXPECT_GE(status->symbol_count, 0);
    EXPECT_FALSE(status->indexing_active);
}

// -- Search tests -------------------------------------------------------------

TEST_F(ClientTest, Search) {
    std::string err;
    auto j = client_->search("Add", 10, false, false, err);
    ASSERT_TRUE(j.has_value()) << err;
    EXPECT_TRUE(j->contains("results"));
    EXPECT_FALSE((*j)["results"].empty());
}

TEST_F(ClientTest, SearchEmptyPattern) {
    std::string err;
    auto j = client_->search("", 10, false, false, err);
    EXPECT_FALSE(j.has_value());
    EXPECT_FALSE(err.empty());
}

// -- Definition tests ---------------------------------------------------------

TEST_F(ClientTest, GetDefinition) {
    std::string err;
    auto defs = client_->get_definition("Add", 10, err);
    ASSERT_TRUE(defs.has_value()) << err;
    ASSERT_FALSE(defs->definitions.empty());
    EXPECT_EQ(defs->definitions[0].name, "Add");
    EXPECT_EQ(defs->total, static_cast<int>(defs->definitions.size()));
}

// -- References tests ---------------------------------------------------------

TEST_F(ClientTest, GetReferences) {
    std::string err;
    auto refs = client_->get_references("Add", 10, err);
    ASSERT_TRUE(refs.has_value()) << err;
}

// -- Stats tests --------------------------------------------------------------

TEST_F(ClientTest, GetStats) {
    std::string err;
    auto stats = client_->get_stats(err);
    ASSERT_TRUE(stats.has_value()) << err;
    EXPECT_GT(stats->file_count, 0);
    EXPECT_GE(stats->uptime_seconds, 0.0);
}

// -- Tree tests ---------------------------------------------------------------

TEST_F(ClientTest, GetTree) {
    std::string err;
    TreeRequest req;
    req.function_name = "main";
    auto j = client_->get_tree(req, err);
    // Either succeeds with a tree or the function was not found
    EXPECT_TRUE(j.has_value() || !err.empty());
}

// -- WaitForReady tests -------------------------------------------------------

// What happens at once is seen at once: the first waits are milliseconds, not
// the longest one.
TEST(PollUntilTest, FirstWaitsAreShort) {
    int calls = 0;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(poll_until([&] { return ++calls == 4; },
                           std::chrono::seconds(30), std::chrono::seconds(10)));
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::seconds(5));
}

TEST(PollUntilTest, GivesUpAtTheDeadlineAfterALastLook) {
    int calls = 0;
    EXPECT_FALSE(poll_until([&] { ++calls; return false; },
                            std::chrono::milliseconds(20),
                            std::chrono::milliseconds(5)));
    EXPECT_GE(calls, 2);
}

TEST(PollUntilTest, LooksOnceWhenNoTimeIsLeft) {
    EXPECT_TRUE(poll_until([] { return true; }, std::chrono::milliseconds(-1),
                           std::chrono::milliseconds(5)));
}

TEST_F(ClientTest, WaitForReadySuccess) {
    std::string err;
    bool ready = client_->wait_for_ready(
        std::chrono::milliseconds{5000}, err);
    EXPECT_TRUE(ready) << err;
}

TEST_F(ClientTest, WaitForReadyTimeout) {
    // Shut down the server first so it will never become ready
    server_->shutdown();

    Client cli("/tmp/lci_nonexistent_wait_test.sock");
    cli.set_timeout(std::chrono::milliseconds{500});
    std::string err;
    auto start = std::chrono::steady_clock::now();
    bool ready = cli.wait_for_ready(std::chrono::milliseconds{300}, err);
    auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_FALSE(ready);
    EXPECT_NE(err.find("timeout"), std::string::npos);
    EXPECT_GE(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
        250);
}

// -- WaitForReady stall-signal tests -------------------------------------------
//
// During a long initial index the server reports file_count=0 and progress=0.0
// until ready (handle_status); the only counters that move live in the
// indexing_progress block. These tests pin the discrimination both ways:
// an advancing files_scanned is forward progress (no stall abort), and a
// frozen files_scanned is a stall (abort with a stall error).

class FakeStatusServer {
  public:
    // Serves /status; reports ready after `ready_after_polls` polls. While not
    // ready, files_scanned advances per poll iff `scan_advances`.
    FakeStatusServer(int ready_after_polls, bool scan_advances)
        : addr_(test::next_test_server_address()) {
        svr_.Get("/status", [this, ready_after_polls, scan_advances](
                                const httplib::Request&,
                                httplib::Response& res) {
            const int n = polls_.fetch_add(1) + 1;
            const bool ready = n > ready_after_polls;
            nlohmann::json ip{{"phase", ready ? "idle" : "scanning"},
                              {"files_scanned", scan_advances ? n * 10 : 7},
                              {"files_total", 0},
                              {"percent_complete", 0},
                              {"elapsed_ms", n * 100}};
            nlohmann::json j{{"ready", ready},
                             {"file_count", ready ? 42 : 0},
                             {"symbol_count", 0},
                             {"indexing_active", !ready},
                             {"progress", ready ? 1.0 : 0.0},
                             {"indexing_progress", std::move(ip)}};
            res.set_content(j.dump(), "application/json");
        });
#ifdef _WIN32
        auto colon = addr_.rfind(':');
        const int port = std::stoi(addr_.substr(colon + 1));
        thread_ = std::thread([this, port] {
            svr_.bind_to_port("127.0.0.1", port);
            svr_.listen_after_bind();
        });
#else
        svr_.set_address_family(AF_UNIX);
        thread_ = std::thread([this] {
            svr_.bind_to_port(addr_, 80);
            svr_.listen_after_bind();
        });
#endif
        while (!svr_.is_running()) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
    }

    ~FakeStatusServer() {
        svr_.stop();
        thread_.join();
        std::error_code ec;
        std::filesystem::remove(addr_, ec);
    }

    const std::string& address() const { return addr_; }

  private:
    std::string addr_;
    httplib::Server svr_;
    std::thread thread_;
    std::atomic<int> polls_{0};
};

TEST(ClientWaitForReadyStallTest, ScanProgressAloneDefersStallAbort) {
    // 8 polls at ~100ms each outlive the 300ms stall window; only
    // files_scanned advances until then. Must NOT be declared a stall.
    FakeStatusServer server(8, /*scan_advances=*/true);
    Client cli(server.address());
    cli.set_timeout(std::chrono::milliseconds{1000});

    std::string err;
    EXPECT_TRUE(cli.wait_for_ready(std::chrono::milliseconds{300}, err))
        << err;
}

TEST(ClientWaitForReadyStallTest, FrozenScanCountIsAStall) {
    FakeStatusServer server(1000000, /*scan_advances=*/false);
    Client cli(server.address());
    cli.set_timeout(std::chrono::milliseconds{1000});

    std::string err;
    EXPECT_FALSE(cli.wait_for_ready(std::chrono::milliseconds{300}, err));
    EXPECT_NE(err.find("stalled"), std::string::npos) << err;
}

// -- Shutdown tests -----------------------------------------------------------

TEST_F(ClientTest, Shutdown) {
    std::string err;
    bool ok = client_->shutdown(false, err);
    EXPECT_TRUE(ok) << err;
}

// -- Reindex tests ------------------------------------------------------------

TEST(ClientReindexConnectionTest, ReindexConnectionFailure) {
    Client cli("/tmp/lci_nonexistent_reindex_test.sock");
    std::string err;
    bool ok = cli.reindex("/some/path", err);
    EXPECT_FALSE(ok);
    EXPECT_NE(err.find("failed to connect"), std::string::npos);
}

// -- ListSymbols tests --------------------------------------------------------

TEST_F(ClientTest, ListSymbols) {
    std::string err;
    ListSymbolsRequest req;
    req.kind = "function";
    auto j = client_->list_symbols(req, err);
    ASSERT_TRUE(j.has_value()) << err;
    EXPECT_TRUE(j->contains("symbols"));
    EXPECT_TRUE(j->contains("total"));
}

// -- InspectSymbol tests ------------------------------------------------------

TEST_F(ClientTest, InspectSymbol) {
    std::string err;
    InspectSymbolRequest req;
    req.name = "Add";
    auto j = client_->inspect_symbol(req, err);
    ASSERT_TRUE(j.has_value()) << err;
    EXPECT_TRUE(j->contains("symbols"));
    EXPECT_TRUE(j->contains("count"));
}

// -- BrowseFile tests ---------------------------------------------------------

TEST_F(ClientTest, BrowseFile) {
    std::string err;
    BrowseFileRequest req;
    req.file = "main.go";
    auto j = client_->browse_file(req, err);
    ASSERT_TRUE(j.has_value()) << err;
    EXPECT_TRUE(j->contains("file"));
    EXPECT_TRUE(j->contains("symbols"));
}

TEST_F(ClientTest, Show) {
    std::string err;
    auto j = client_->show({"Add"}, 200, "", err);
    ASSERT_TRUE(j.has_value()) << err;
    EXPECT_NE((*j)["text"].get<std::string>().find("main.go:"),
              std::string::npos)
        << *j;
}

TEST_F(ClientTest, BrowseFileNotFound) {
    std::string err;
    BrowseFileRequest req;
    req.file = "nonexistent.go";
    auto j = client_->browse_file(req, err);
    EXPECT_FALSE(j.has_value());
    EXPECT_FALSE(err.empty());
}

// -- GitAnalyze tests ---------------------------------------------------------

TEST(ClientGitAnalyzeConnectionTest, GitAnalyzeConnectionFailure) {
    Client cli("/tmp/lci_nonexistent_git_test.sock");
    std::string err;
    GitAnalyzeRequest req;
    req.scope = "staged";
    auto j = cli.git_analyze(req, err);
    EXPECT_FALSE(j.has_value());
    EXPECT_NE(err.find("failed to connect"), std::string::npos);
}

// -- Timeout tests ------------------------------------------------------------

TEST_F(ClientTest, TimeoutLongEnoughLetsRequestSucceed) {
    client_->set_timeout(std::chrono::seconds{30});
    std::string err;
    auto resp = client_->ping(err);
    ASSERT_TRUE(resp.has_value()) << err;
}

// A real short deadline against a live server only measures machine load, so
// the short side runs against a server that accepts and then never answers.
TEST(ClientTimeoutTest, ShortTimeoutFailsAgainstServerThatNeverAnswers) {
    const std::string address = test::next_test_server_address();
    httplib::Server stalled;
    std::mutex release_mu;
    std::condition_variable release_cv;
    bool released = false;
    stalled.Post("/ping", [&](const httplib::Request&, httplib::Response&) {
        std::unique_lock lock(release_mu);
        release_cv.wait(lock, [&] { return released; });
    });
#ifdef _WIN32
    const auto colon = address.rfind(':');
    ASSERT_TRUE(stalled.bind_to_port(address.substr(0, colon),
                                     std::stoi(address.substr(colon + 1))));
#else
    stalled.set_address_family(AF_UNIX);
    ASSERT_TRUE(stalled.bind_to_port(address, 80));
#endif
    std::thread server_thread([&] { stalled.listen_after_bind(); });
    stalled.wait_until_ready();

    Client client(address);
    client.set_timeout(std::chrono::milliseconds{100});
    std::string err;
    const auto start = std::chrono::steady_clock::now();
    const auto resp = client.ping(err);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    {
        std::lock_guard lock(release_mu);
        released = true;
    }
    release_cv.notify_all();
    stalled.stop();
    server_thread.join();
#ifndef _WIN32
    std::error_code ec;
    std::filesystem::remove(address, ec);
#endif

    EXPECT_FALSE(resp.has_value());
    EXPECT_FALSE(err.empty());
    // Well under the client's 30 s default, which is what an ignored
    // set_timeout would wait; generous so a loaded box cannot fail it.
    EXPECT_LT(elapsed, std::chrono::seconds{10});
}

// -- GetSymbol tests ----------------------------------------------------------

TEST(ClientGetSymbolConnectionTest, GetSymbolConnectionFailure) {
    Client cli("/tmp/lci_nonexistent_symbol_test.sock");
    std::string err;
    auto j = cli.get_symbol(1, err);
    EXPECT_FALSE(j.has_value());
    EXPECT_NE(err.find("failed to connect"), std::string::npos);
}

// -- GetFileInfo tests --------------------------------------------------------

TEST(ClientGetFileInfoConnectionTest, GetFileInfoConnectionFailure) {
    Client cli("/tmp/lci_nonexistent_fileinfo_test.sock");
    std::string err;
    auto j = cli.get_file_info(1, err);
    EXPECT_FALSE(j.has_value());
    EXPECT_NE(err.find("failed to connect"), std::string::npos);
}

// -- MCP bridge link tests ----------------------------------------------------
//
// The bridge outlives its server (idle exit, eviction, RSS cap, shutdown,
// upgrade). The link must find or start another one, and must not send a frame
// twice that a server may already have run.

/// An index server that answers POST /mcp with a fixed body.
class McpHost {
  public:
    explicit McpHost(std::string answer) {
        tmp_.write_file("a.go", "package main\nfunc Add() {}\n");
        config_.project.root = tmp_.path().string();
        config_.index.watch_mode = false;
        indexer_ = std::make_unique<MasterIndex>(config_);
        indexer_->index_directory(config_.project.root);
        engine_ = std::make_unique<SearchEngine>(*indexer_);
        server_ =
            std::make_unique<IndexServer>(config_, *indexer_, engine_.get());
        server_->set_socket_path(test::next_test_server_address());
        server_->set_mcp_dispatcher(
            [answer = std::move(answer)](const std::string&) {
                return answer;
            });
    }
    bool start() { return server_->start(); }
    void stop() { server_->shutdown(); }
    std::string address() const { return server_->socket_path(); }

  private:
    TempDir tmp_;
    Config config_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<SearchEngine> engine_;
    std::unique_ptr<IndexServer> server_;
};

TEST(McpBridgeLinkTest, FrameReachesANewServerAfterTheFirstExits) {
    McpHost first("\"first\"");
    McpHost second("\"second\"");
    ASSERT_TRUE(first.start());

    int reconnects = 0;
    cli::BridgeLink link(std::make_shared<Client>(first.address()),
                         [&](std::string&) {
                             ++reconnects;
                             EXPECT_TRUE(second.start());
                             return std::make_shared<Client>(second.address());
                         });

    std::string response, error;
    EXPECT_EQ(link.dispatch("{}", response, error), 200) << error;
    EXPECT_EQ(response, "\"first\"");
    EXPECT_EQ(reconnects, 0);

    first.stop();
    EXPECT_EQ(link.dispatch("{}", response, error), 200) << error;
    EXPECT_EQ(response, "\"second\"");
    EXPECT_EQ(reconnects, 1);

    // The link keeps the new server: later frames need no reconnect.
    EXPECT_EQ(link.dispatch("{}", response, error), 200) << error;
    EXPECT_EQ(reconnects, 1);
    second.stop();
}

TEST(McpBridgeLinkTest, BothLanesShareOneReconnect) {
    McpHost host("\"ok\"");
    ASSERT_TRUE(host.start());
    std::atomic<int> reconnects{0};
    cli::BridgeLink link(
        std::make_shared<Client>(test::next_test_server_address()),
        [&](std::string&) {
            reconnects.fetch_add(1);
            // Long enough for the other lane to fail and wait its turn.
            std::this_thread::sleep_for(std::chrono::milliseconds{200});
            return std::make_shared<Client>(host.address());
        });

    std::vector<int> statuses(2, 0);
    std::vector<std::thread> lanes;
    for (int i = 0; i < 2; ++i) {
        lanes.emplace_back([&, i] {
            std::string response, error;
            statuses[static_cast<size_t>(i)] =
                link.dispatch("{}", response, error);
        });
    }
    for (auto& lane : lanes) lane.join();
    EXPECT_EQ(statuses[0], 200);
    EXPECT_EQ(statuses[1], 200);
    EXPECT_EQ(reconnects.load(), 1);
    host.stop();
}

TEST(McpBridgeLinkTest, FailedReconnectReportsItsReasonAndIsTriedAgain) {
    int reconnects = 0;
    cli::BridgeLink link(
        std::make_shared<Client>(test::next_test_server_address()),
        [&](std::string& error) -> std::shared_ptr<Client> {
            ++reconnects;
            error = "server process did not start listening within 30s";
            return nullptr;
        });
    std::string response, error;
    EXPECT_EQ(link.dispatch("{}", response, error), Client::kMcpUnreachable);
    EXPECT_NE(error.find("did not start listening"), std::string::npos);
    link.dispatch("{}", response, error);
    EXPECT_EQ(reconnects, 2);
}

TEST(McpBridgeLinkTest, LaneThatWaitedSharesAFailedReconnect) {
    // One attempt answers both lanes only if the second sent its frame while
    // the first was reconnecting. Nothing outside the link can see that
    // moment, so a trial whose overlap the scheduler spoiled (two attempts)
    // is repeated. Without the sharing every trial makes two.
    int attempts = 0;
    for (int trial = 0; trial < 10 && attempts != 1; ++trial) {
        std::mutex mu;
        std::condition_variable cv;
        bool reconnecting = false;
        std::atomic<int> reconnects{0};
        cli::BridgeLink link(
            std::make_shared<Client>(test::next_test_server_address()),
            [&](std::string& error) -> std::shared_ptr<Client> {
                reconnects.fetch_add(1);
                {
                    std::lock_guard lock(mu);
                    reconnecting = true;
                }
                cv.notify_all();
                std::this_thread::sleep_for(std::chrono::milliseconds{300});
                error = "no server";
                return nullptr;
            });
        std::string first_error, second_error;
        std::thread first([&] {
            std::string response;
            link.dispatch("{}", response, first_error);
        });
        {
            std::unique_lock lock(mu);
            cv.wait(lock, [&] { return reconnecting; });
        }
        std::string response;
        link.dispatch("{}", response, second_error);
        first.join();
        EXPECT_EQ(first_error, "no server");
        EXPECT_EQ(second_error, "no server");
        attempts = reconnects.load();
    }
    EXPECT_EQ(attempts, 1);
}

TEST(McpBridgeLinkTest, ThrowingReconnectFailsTheFrameOnly) {
    cli::BridgeLink link(
        std::make_shared<Client>(test::next_test_server_address()),
        [](std::string&) -> std::shared_ptr<Client> {
            throw std::runtime_error("no private runtime directory");
        });
    std::string response, error;
    EXPECT_EQ(link.dispatch("{}", response, error), Client::kMcpUnreachable);
    EXPECT_NE(error.find("no private runtime directory"), std::string::npos);
}

TEST(McpBridgeLinkTest, NotificationStartsNoServer) {
    int reconnects = 0;
    cli::BridgeLink link(
        std::make_shared<Client>(test::next_test_server_address()),
        [&](std::string&) -> std::shared_ptr<Client> {
            ++reconnects;
            return nullptr;
        });
    link.notify(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    EXPECT_EQ(reconnects, 0);
}

#ifndef _WIN32
TEST(McpBridgeLinkTest, FrameLostAfterDeliveryIsNotSentAgain) {
    // A server that takes the connection and dies: it may have run the frame.
    const std::string address = test::next_test_server_address();
    const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    ASSERT_LT(address.size(), sizeof(addr.sun_path));
    address.copy(addr.sun_path, address.size());
    ASSERT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&addr),
                     sizeof(addr)),
              0);
    ASSERT_EQ(::listen(listener, 1), 0);
    std::thread server([listener] {
        const int conn = ::accept(listener, nullptr, nullptr);
        if (conn < 0) return;
        char buf[256];
        (void)!::read(conn, buf, sizeof(buf));
        ::close(conn);
    });

    int reconnects = 0;
    cli::BridgeLink link(std::make_shared<Client>(address),
                         [&](std::string&) -> std::shared_ptr<Client> {
                             ++reconnects;
                             return nullptr;
                         });
    std::string response, error;
    EXPECT_EQ(link.dispatch("{}", response, error), Client::kMcpLost);
    EXPECT_NE(error.find("lost the connection"), std::string::npos);
    EXPECT_EQ(reconnects, 0);

    server.join();
    ::close(listener);
    ::unlink(address.c_str());
}

volatile sig_atomic_t g_sigpipes = 0;

// Counts SIGPIPE while it lives. Without it an httplib::Server made earlier in
// this process would have the signal ignored and hide it from the test.
class SigpipeCounter {
  public:
    SigpipeCounter() {
        g_sigpipes = 0;
        struct sigaction count {};
        count.sa_handler = [](int) { g_sigpipes = g_sigpipes + 1; };
        sigemptyset(&count.sa_mask);
        ::sigaction(SIGPIPE, &count, &before_);
    }
    ~SigpipeCounter() { ::sigaction(SIGPIPE, &before_, nullptr); }
    SigpipeCounter(const SigpipeCounter&) = delete;
    SigpipeCounter& operator=(const SigpipeCounter&) = delete;
    int count() const { return g_sigpipes; }

  private:
    struct sigaction before_ {};
};

TEST(McpBridgeLinkTest, ServerThatClosesDuringASendRaisesNoSigpipe) {
    const std::string address = test::next_test_server_address();
    const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    ASSERT_LT(address.size(), sizeof(addr.sun_path));
    address.copy(addr.sun_path, address.size());
    ASSERT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&addr),
                     sizeof(addr)),
              0);
    ASSERT_EQ(::listen(listener, 1), 0);
    std::thread server([listener] {
        const int conn = ::accept(listener, nullptr, nullptr);
        if (conn < 0) return;
        // httplib sends a large body only after "100 Continue". Closing before
        // that would lose the answer, not the send.
        std::string head;
        char buf[1024];
        while (head.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = ::read(conn, buf, sizeof(buf));
            if (n <= 0) break;
            head.append(buf, static_cast<size_t>(n));
        }
        constexpr std::string_view kGoOn = "HTTP/1.1 100 Continue\r\n\r\n";
        (void)!::write(conn, kGoOn.data(), kGoOn.size());
        ::close(conn);
    });

    // Far more than a socket buffer holds: with nobody reading, some send of
    // the body has to meet the closed connection.
    const std::string frame(16 * 1024 * 1024, ' ');
    SigpipeCounter sigpipes;
    Client client(address);
    std::string response, error;
    EXPECT_EQ(client.mcp_dispatch(frame, response, error), Client::kMcpLost);
    EXPECT_EQ(sigpipes.count(), 0);

    server.join();
    ::close(listener);
    ::unlink(address.c_str());
}
#endif

}  // namespace
}  // namespace lci
