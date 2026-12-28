// Integration routes for third-party clients: POST /summary, POST /modules,
// and the api_version / routes feature-detection fields on /ping and
// /status. The shapes asserted here are the contract at the top of
// docs/INTEGRATION.md — change the two together.

#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>
#include <lci/server/insight_api.h>
#include <lci/server/server.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "test_socket.h"
#include "unique_temp.h"

namespace lci {
namespace {

// -- Pure helpers -------------------------------------------------------------

TEST(InsightApiHelpers, NormalizeSubtreeAcceptsRelativeAndAbsolute) {
    std::string rel, err;
    ASSERT_TRUE(insight_api::normalize_subtree("", "/p/root", rel, err));
    EXPECT_EQ(rel, "");
    ASSERT_TRUE(insight_api::normalize_subtree(".", "/p/root", rel, err));
    EXPECT_EQ(rel, "");
    ASSERT_TRUE(insight_api::normalize_subtree("./pkg//api/", "/p/root", rel,
                                               err));
    EXPECT_EQ(rel, "pkg/api");
    ASSERT_TRUE(insight_api::normalize_subtree("/p/root/pkg", "/p/root/", rel,
                                               err));
    EXPECT_EQ(rel, "pkg");
    ASSERT_TRUE(insight_api::normalize_subtree("/p/root", "/p/root", rel, err));
    EXPECT_EQ(rel, "");
    ASSERT_TRUE(insight_api::normalize_subtree("pkg\\api", "/p/root", rel, err));
    EXPECT_EQ(rel, "pkg/api");
}

TEST(InsightApiHelpers, NormalizeSubtreeRejectsEscapes) {
    std::string rel, err;
    EXPECT_FALSE(insight_api::normalize_subtree("../other", "/p/root", rel, err));
    EXPECT_FALSE(insight_api::normalize_subtree("pkg/../..", "/p/root", rel, err));
    EXPECT_FALSE(insight_api::normalize_subtree("/p/rootx/a", "/p/root", rel, err));
    EXPECT_FALSE(insight_api::normalize_subtree("/elsewhere", "/p/root", rel, err));
    EXPECT_FALSE(err.empty());
}

TEST(InsightApiHelpers, InSubtreeMatchesWholeSegments) {
    EXPECT_TRUE(insight_api::in_subtree("a/b.go", ""));
    EXPECT_TRUE(insight_api::in_subtree("pkg", "pkg"));
    EXPECT_TRUE(insight_api::in_subtree("pkg/a.go", "pkg"));
    EXPECT_FALSE(insight_api::in_subtree("pkgx/a.go", "pkg"));
    EXPECT_FALSE(insight_api::in_subtree("a.go", "pkg"));
}

TEST(InsightApiHelpers, ModulePathTruncatesBelowSubtree) {
    using insight_api::module_path_for_dir;
    EXPECT_EQ(module_path_for_dir("", "", 2), ".");
    EXPECT_EQ(module_path_for_dir("pkg", "", 2), "pkg");
    EXPECT_EQ(module_path_for_dir("pkg/api/v1", "", 2), "pkg/api");
    EXPECT_EQ(module_path_for_dir("pkg/api/v1", "", 1), "pkg");
    EXPECT_EQ(module_path_for_dir("pkg/api/v1", "pkg", 1), "pkg/api");
    EXPECT_EQ(module_path_for_dir("pkg", "pkg", 3), "pkg");
}

TEST(InsightApiHelpers, DecodersRejectBadInput) {
    std::string err;
    insight_api::ModulesRequest m;
    EXPECT_FALSE(insight_api::decode_modules_request(
        {{"kinds", {"import", "inherit"}}}, m, err));
    EXPECT_FALSE(insight_api::decode_modules_request(
        {{"kinds", nlohmann::json::array()}}, m, err));
    EXPECT_FALSE(insight_api::decode_modules_request({{"depth", 0}}, m, err));
    EXPECT_FALSE(insight_api::decode_modules_request({{"depth", 17}}, m, err));
    EXPECT_FALSE(insight_api::decode_modules_request({{"depth", "2"}}, m, err));
    EXPECT_FALSE(insight_api::decode_modules_request({{"path", 3}}, m, err));
    EXPECT_FALSE(insight_api::decode_modules_request(nlohmann::json::array(),
                                                     m, err));
    insight_api::ModulesRequest ok;
    ASSERT_TRUE(insight_api::decode_modules_request(
        {{"kinds", {"call"}}, {"depth", 3}}, ok, err))
        << err;
    EXPECT_FALSE(ok.imports);
    EXPECT_TRUE(ok.calls);
    EXPECT_EQ(ok.depth, 3);

    insight_api::SummaryRequest s;
    EXPECT_FALSE(insight_api::decode_summary_request({{"maxModules", 0}}, s,
                                                     err));
    insight_api::SummaryRequest defaults;
    ASSERT_TRUE(insight_api::decode_summary_request(nlohmann::json::object(),
                                                    defaults, err));
    EXPECT_EQ(defaults.depth, insight_api::kDefaultSummaryDepth);
    EXPECT_EQ(defaults.max_modules, insight_api::kDefaultSummaryModules);
}

// -- Live server over a multi-package Go project -------------------------------

class InsightApiServerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        root_ = test::unique_temp_dir("lci_insight_api_");
        write("go.mod", "module example.com/app\n\ngo 1.21\n");
        write("main.go", R"(package main

import "example.com/app/pkg/api"

func main() {
	api.Serve()
}
)");
        write("pkg/api/server.go", R"(package api

import "example.com/app/pkg/store"

// Serve starts the API.
func Serve() {
	store.Open()
	store.Lookup("k")
}

func NewRouter() int {
	return 1
}
)");
        write("pkg/store/store.go", R"(package store

import "example.com/app/internal/util"

func Open() {
	util.Helper()
}

func Lookup(key string) string {
	return key
}
)");
        write("pkg/store/store_test.go", R"(package store

import "testing"

func TestLookup(t *testing.T) {
	_ = Lookup("x")
}
)");
        write("internal/util/util.go", R"(package util

func Helper() int {
	return 1
}
)");
        write("docs/readme.md", "# notes\n");

        config_.project.root = root_.string();
        config_.project.name = "app";
        indexer_ = std::make_unique<MasterIndex>(config_);
        indexer_->index_directory(config_.project.root);
        engine_ = std::make_unique<SearchEngine>(*indexer_);
        server_ = std::make_unique<IndexServer>(config_, *indexer_,
                                                engine_.get());
        address_ = test::next_test_server_address();
        server_->set_socket_path(address_);
        ASSERT_TRUE(server_->start());
    }

    void TearDown() override {
        if (server_ && server_->is_running()) server_->shutdown();
        std::error_code ec;
        std::filesystem::remove(address_, ec);
        std::filesystem::remove_all(root_, ec);
    }

    void write(const std::string& rel, const std::string& content) {
        auto full = root_ / rel;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream(full) << content;
    }

    struct Http {
        int status{};
        nlohmann::json body;
    };

    Http post_raw(const std::string& path, const std::string& body) {
        auto cli = test::make_test_http_client(address_);
        auto res = cli.Post(path, body, "application/json");
        if (!res) return {0, {{"error", "connection failed"}}};
        Http h;
        h.status = res->status;
        try {
            h.body = nlohmann::json::parse(res->body);
        } catch (...) {
            h.body = {{"raw", res->body}};
        }
        return h;
    }
    Http post(const std::string& path, const nlohmann::json& body) {
        return post_raw(path, body.dump());
    }

    static std::set<std::string> node_ids(const nlohmann::json& reply) {
        std::set<std::string> ids;
        for (const auto& n : reply["nodes"]) ids.insert(n["id"].get<std::string>());
        return ids;
    }
    static bool has_edge(const nlohmann::json& reply, const std::string& from,
                         const std::string& to, const std::string& kind) {
        for (const auto& e : reply["edges"]) {
            if (e["from"] == from && e["to"] == to && e["kind"] == kind)
                return true;
        }
        return false;
    }

    std::filesystem::path root_;
    Config config_;
    std::unique_ptr<MasterIndex> indexer_;
    std::unique_ptr<SearchEngine> engine_;
    std::unique_ptr<IndexServer> server_;
    std::string address_;
};

TEST_F(InsightApiServerTest, PingAndStatusAdvertiseApiVersionAndRoutes) {
    auto ping = post("/ping", nlohmann::json::object());
    ASSERT_EQ(ping.status, 200);
    EXPECT_EQ(ping.body["api_version"], kHttpApiVersion);

    auto status = post("/status", nlohmann::json::object());
    ASSERT_EQ(status.status, 200);
    EXPECT_EQ(status.body["api_version"], kHttpApiVersion);
    ASSERT_TRUE(status.body["routes"].is_array());
    std::vector<std::string> routes =
        status.body["routes"].get<std::vector<std::string>>();
    EXPECT_TRUE(std::is_sorted(routes.begin(), routes.end()));
    EXPECT_NE(std::find(routes.begin(), routes.end(), "/summary"), routes.end());
    EXPECT_NE(std::find(routes.begin(), routes.end(), "/modules"), routes.end());
}

// Every advertised route is registered: an unregistered one would answer
// 404, so a client that trusted `routes` would call into nothing. The body
// is deliberately invalid JSON so no route does real work (/shutdown and
// /reindex included: both reject or ignore a malformed body before acting
// — /shutdown is sent last for that reason).
TEST_F(InsightApiServerTest, StatusRoutesAreAllRegistered) {
    std::vector<std::string> routes(kHttpRoutes.begin(), kHttpRoutes.end());
    routes.erase(std::remove(routes.begin(), routes.end(), "/shutdown"),
                 routes.end());
    routes.erase(std::remove(routes.begin(), routes.end(), "/reindex"),
                 routes.end());
    for (const auto& r : routes) {
        auto cli = test::make_test_http_client(address_);
        auto res = cli.Post(r, "{\"__probe\":", "application/json");
        ASSERT_TRUE(res) << r;
        EXPECT_NE(res->status, 404) << r << " is advertised but not registered";
    }
}

// The other direction: a route added to register_handlers alone would be
// invisible to a client that reads `routes`.
TEST(HttpRoutesTest, EveryRegisteredPostRouteIsAdvertised) {
    const auto source = std::filesystem::path(__FILE__).parent_path()
                            .parent_path() / "src" / "server" / "server.cpp";
    std::ifstream in(source, std::ios::binary);
    ASSERT_TRUE(in.good()) << source;
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    const std::string call = "svr_.Post(\"";
    std::set<std::string> registered;
    for (size_t at = text.find(call); at != std::string::npos;
         at = text.find(call, at)) {
        at += call.size();
        registered.insert(text.substr(at, text.find('"', at) - at));
    }
    EXPECT_EQ(registered,
              std::set<std::string>(kHttpRoutes.begin(), kHttpRoutes.end()));
}

TEST_F(InsightApiServerTest, SummaryShape) {
    auto r = post("/summary", nlohmann::json::object());
    ASSERT_EQ(r.status, 200) << r.body.dump();
    const auto& b = r.body;
    EXPECT_TRUE(b["available"].get<bool>());
    EXPECT_FALSE(b.contains("reason"));
    EXPECT_EQ(b["path"], ".");
    EXPECT_EQ(b["attributes"], "shipping");
    // 4 shipping Go files; store_test.go is a `test` file, docs/readme.md
    // carries no symbols.
    EXPECT_EQ(b["files"], 4);
    EXPECT_GE(b["indexedFiles"].get<int>(), 5);
    EXPECT_GT(b["symbols"].get<int>(), 0);
    EXPECT_GT(b["loc"].get<int>(), 0);
    ASSERT_EQ(b["languages"].size(), 1u);
    EXPECT_EQ(b["languages"][0]["name"], "go");
    EXPECT_EQ(b["languages"][0]["files"], 4);
    EXPECT_EQ(b["languages"][0]["loc"], b["loc"]);
    ASSERT_TRUE(b["entryPoints"].is_array());
    for (const auto& e : b["entryPoints"]) {
        EXPECT_TRUE(e["name"].is_string());
        EXPECT_TRUE(e["path"].is_string());
        EXPECT_FALSE(e["path"].get<std::string>().empty());
        EXPECT_NE(e["path"].get<std::string>().front(), '/')
            << "entry point paths are root-relative";
        EXPECT_TRUE(e["line"].is_number_integer());
        EXPECT_TRUE(e["kind"] == "api" || e["kind"] == "main");
    }
    bool saw_main = false;
    for (const auto& e : b["entryPoints"]) {
        if (e["kind"] == "main") {
            saw_main = true;
            EXPECT_EQ(e["path"], "main.go");
        }
    }
    EXPECT_TRUE(saw_main) << b["entryPoints"].dump();
    EXPECT_TRUE(b["entryPointConfidence"].is_string());
    // depth 1: ".", "internal", "pkg"; pkg has the most files.
    ASSERT_TRUE(b["modules"].is_array());
    EXPECT_EQ(b["moduleCount"], 3);
    ASSERT_EQ(b["modules"].size(), 3u);
    EXPECT_EQ(b["modules"][0]["path"], "pkg");
    EXPECT_EQ(b["modules"][0]["files"], 2);
    for (const auto& m : b["modules"]) {
        EXPECT_TRUE(m["summary"].is_string());
        EXPECT_FALSE(m["summary"].get<std::string>().empty());
        EXPECT_TRUE(m["symbols"].is_number_integer());
        EXPECT_TRUE(m["loc"].is_number_integer());
    }
    ASSERT_TRUE(b["excluded"].is_array());
    ASSERT_EQ(b["excluded"].size(), 1u);
    EXPECT_EQ(b["excluded"][0]["attribute"], "test");
    EXPECT_EQ(b["excluded"][0]["files"], 1);
    ASSERT_TRUE(b["text"].is_string());
    EXPECT_NE(b["text"].get<std::string>().find("4 files"), std::string::npos)
        << b["text"];
}

TEST_F(InsightApiServerTest, SummaryEmptyBodyMeansDefaults) {
    auto empty = post_raw("/summary", "");
    auto obj = post("/summary", nlohmann::json::object());
    ASSERT_EQ(empty.status, 200);
    EXPECT_EQ(empty.body, obj.body);
}

TEST_F(InsightApiServerTest, SummarySubtreeAndAttributes) {
    auto r = post("/summary", {{"path", "pkg"}});
    ASSERT_EQ(r.status, 200);
    EXPECT_EQ(r.body["path"], "pkg");
    EXPECT_EQ(r.body["files"], 2);
    for (const auto& m : r.body["modules"]) {
        auto p = m["path"].get<std::string>();
        EXPECT_EQ(p.rfind("pkg/", 0), 0u) << p;
    }

    auto abs = post("/summary", {{"path", (root_ / "pkg").string()}});
    ASSERT_EQ(abs.status, 200);
    EXPECT_EQ(abs.body, r.body);

    auto all = post("/summary", {{"attributes", "all"}});
    ASSERT_EQ(all.status, 200);
    EXPECT_EQ(all.body["files"], 5);
    EXPECT_EQ(all.body["attributes"], "all");
    EXPECT_TRUE(all.body["excluded"].empty());

    auto bad_attr = post("/summary", {{"attributes", "no-such-attr"}});
    EXPECT_EQ(bad_attr.status, 400);
    EXPECT_TRUE(bad_attr.body.contains("error"));
}

TEST_F(InsightApiServerTest, NotApplicableIsAvailableFalse) {
    for (const char* route : {"/summary", "/modules"}) {
        // A directory with files but no symbols.
        auto docs = post(route, {{"path", "docs"}});
        ASSERT_EQ(docs.status, 200) << route;
        EXPECT_FALSE(docs.body["available"].get<bool>()) << route;
        EXPECT_TRUE(docs.body["reason"].is_string()) << route;
        // A path nothing was indexed under.
        auto none = post(route, {{"path", "nope"}});
        ASSERT_EQ(none.status, 200) << route;
        EXPECT_FALSE(none.body["available"].get<bool>()) << route;
        EXPECT_NE(none.body["reason"].get<std::string>().find("no indexed files"),
                  std::string::npos)
            << none.body.dump();
    }
}

TEST_F(InsightApiServerTest, BadRequestsAre400) {
    for (const char* route : {"/summary", "/modules"}) {
        EXPECT_EQ(post_raw(route, "{not json").status, 400) << route;
        EXPECT_EQ(post(route, {{"path", "../etc"}}).status, 400) << route;
        EXPECT_EQ(post(route, {{"path", "/definitely/elsewhere"}}).status, 400)
            << route;
        EXPECT_EQ(post(route, {{"depth", 0}}).status, 400) << route;
        auto r = post(route, nlohmann::json::array());
        EXPECT_EQ(r.status, 400) << route;
        EXPECT_TRUE(r.body.contains("error")) << route;
    }
    EXPECT_EQ(post("/modules", {{"kinds", {"inherit"}}}).status, 400);
}

TEST_F(InsightApiServerTest, ModulesGraphShape) {
    auto r = post("/modules", nlohmann::json::object());
    ASSERT_EQ(r.status, 200) << r.body.dump();
    const auto& b = r.body;
    EXPECT_TRUE(b["available"].get<bool>());
    EXPECT_EQ(b["depth"], 2);
    EXPECT_EQ(b["kinds"], nlohmann::json({"import", "call"}));
    EXPECT_EQ(node_ids(b), (std::set<std::string>{".", "internal/util",
                                                  "pkg/api", "pkg/store"}));
    for (const auto& n : b["nodes"]) {
        EXPECT_EQ(n["id"], n["path"]);
        EXPECT_EQ(n["language"], "go");
        EXPECT_GE(n["files"].get<int>(), 1);
        EXPECT_GT(n["loc"].get<int>(), 0);
    }
    EXPECT_EQ(b["nodes"][0]["name"], "(root)");
    // Resolved Go imports (module path stripped through go.mod).
    EXPECT_TRUE(has_edge(b, ".", "pkg/api", "import")) << b["edges"].dump();
    EXPECT_TRUE(has_edge(b, "pkg/api", "pkg/store", "import"));
    EXPECT_TRUE(has_edge(b, "pkg/store", "internal/util", "import"));
    EXPECT_TRUE(has_edge(b, "pkg/api", "pkg/store", "call")) << b["edges"].dump();
    for (const auto& e : b["edges"]) {
        EXPECT_NE(e["from"], e["to"]) << "self-loops are not edges";
        EXPECT_GE(e["weight"].get<int>(), 1);
        auto ids = node_ids(b);
        EXPECT_TRUE(ids.count(e["from"].get<std::string>()));
        EXPECT_TRUE(ids.count(e["to"].get<std::string>()));
    }
    // Documented order: nodes by path, edges by (from, to, kind).
    std::vector<std::string> paths;
    for (const auto& n : b["nodes"]) paths.push_back(n["path"]);
    EXPECT_TRUE(std::is_sorted(paths.begin(), paths.end()));
    std::vector<std::tuple<std::string, std::string, std::string>> keys;
    for (const auto& e : b["edges"]) keys.emplace_back(e["from"], e["to"], e["kind"]);
    EXPECT_TRUE(std::is_sorted(keys.begin(), keys.end()));
}

TEST_F(InsightApiServerTest, ModulesKindsDepthAndSubtree) {
    auto imports = post("/modules", {{"kinds", {"import"}}});
    ASSERT_EQ(imports.status, 200);
    EXPECT_EQ(imports.body["kinds"], nlohmann::json({"import"}));
    for (const auto& e : imports.body["edges"]) EXPECT_EQ(e["kind"], "import");

    auto calls = post("/modules", {{"kinds", {"call"}}});
    ASSERT_EQ(calls.status, 200);
    for (const auto& e : calls.body["edges"]) EXPECT_EQ(e["kind"], "call");

    // depth 1 folds pkg/api and pkg/store into pkg: their mutual edges
    // become self-loops and disappear.
    auto shallow = post("/modules", {{"depth", 1}});
    ASSERT_EQ(shallow.status, 200);
    EXPECT_EQ(node_ids(shallow.body),
              (std::set<std::string>{".", "internal", "pkg"}));
    EXPECT_TRUE(has_edge(shallow.body, ".", "pkg", "import"));
    EXPECT_TRUE(has_edge(shallow.body, "pkg", "internal", "import"));

    auto sub = post("/modules", {{"path", "pkg"}, {"depth", 1}});
    ASSERT_EQ(sub.status, 200);
    EXPECT_EQ(sub.body["path"], "pkg");
    EXPECT_EQ(node_ids(sub.body),
              (std::set<std::string>{"pkg/api", "pkg/store"}));
    // Edges leaving the subtree (store -> internal/util) are dropped.
    for (const auto& e : sub.body["edges"]) {
        EXPECT_EQ(e["to"].get<std::string>().rfind("pkg/", 0), 0u);
    }
    EXPECT_TRUE(has_edge(sub.body, "pkg/api", "pkg/store", "import"));
}

TEST_F(InsightApiServerTest, RepliesAreDeterministicWithinAProcess) {
    // Cross-process determinism (abseil's per-process hash salt) is pinned
    // by the http/summary and http/modules goldens, which run a fresh
    // server binary each time.
    auto a = post("/modules", nlohmann::json::object());
    auto b = post("/modules", nlohmann::json::object());
    EXPECT_EQ(a.body.dump(), b.body.dump());
    auto s1 = post("/summary", nlohmann::json::object());
    auto s2 = post("/summary", nlohmann::json::object());
    EXPECT_EQ(s1.body.dump(), s2.body.dump());
}

}  // namespace
}  // namespace lci
