#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/mcp/handlers_analysis.h>
#include <lci/mcp/handlers_context.h>
#include <lci/mcp/handlers_core.h>
#include <lci/mcp/handlers_explore.h>
#include <lci/mcp/handlers_index.h>
#include <lci/mcp/server.h>
#include <lci/mcp/time_format.h>
#include <lci/mcp/tool_allowlist.h>

#include "portable_env.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace lci {
namespace mcp {
namespace {

// -- Helpers ------------------------------------------------------------------

/// Registers all 14 real tool definitions with null dependencies. The handler
/// lambdas capture the (null) deps and only fail at call time; registration
/// just installs the definitions — enough for server-mechanics / tools-list /
/// dispatch tests that don't drive a real index. Replaces the deleted stub
/// registrar (register_tools()/stub_handler).
void register_all_tools_nulldeps(McpServer& server) {
    register_core_handlers(server, nullptr, nullptr, nullptr);
    register_explore_handlers(server, nullptr);
    register_index_handlers(server, nullptr);
    register_analysis_handlers(server, nullptr, nullptr, nullptr, nullptr,
                               nullptr);
    register_context_handlers(server, nullptr);
}

/// Builds a JSON-RPC request string with newline-delimited framing (MCP stdio).
std::string frame_message(const nlohmann::json& msg) {
    return msg.dump() + "\n";
}

/// Builds a JSON-RPC request.
nlohmann::json make_request(const std::string& method, int id,
                            const nlohmann::json& params = nullptr) {
    nlohmann::json req;
    req["jsonrpc"] = "2.0";
    req["id"] = id;
    req["method"] = method;
    if (!params.is_null()) {
        req["params"] = params;
    }
    return req;
}

/// Parses one newline-delimited response from a string stream.
nlohmann::json parse_response(std::istream& stream) {
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) continue;
        return nlohmann::json::parse(line);
    }
    return nullptr;
}

// -- Test fixture -------------------------------------------------------------

class McpServerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        Config config;
        config.project.root = "/tmp/lci-mcp-test";
        server_ = std::make_unique<McpServer>(config);
        register_all_tools_nulldeps(*server_);
    }

    std::unique_ptr<McpServer> server_;
};

// -- Response serialization robustness ----------------------------------------
// Regression for a fuzz_get_context finding: tool responses reflect
// caller-supplied strings and source-derived text that may contain non-UTF-8
// bytes. A strict nlohmann dump throws type_error.316 on the first bad byte;
// the response helpers must serialize losslessly (U+FFFD replacement) instead.

TEST(McpResponse, LossyDumpToleratesInvalidUtf8) {
    nlohmann::json j;
    // lone 0x8A/0xFF: invalid UTF-8. Literal split so 'b' doesn't extend \xff.
    j["value"] = std::string("bad\x8a\xff" "byte");
    EXPECT_NO_THROW({ (void)lci::mcp::dump_json_lossy(j); });
    EXPECT_NO_THROW({ (void)lci::mcp::make_json_response(j); });
    EXPECT_NO_THROW(
        { (void)lci::mcp::make_error_response("op", "msg\x8a"); });
}

// -- Tool registration tests --------------------------------------------------

TEST_F(McpServerTest, RegistersAll17Tools) {
    EXPECT_EQ(server_->tool_count(), 17u);
    // Registration order follows the register_*_handlers bundle order (not a
    // single registrar), so assert distinct names (no shadow double-registration
    // under forward-iter dispatch) + presence of the boundary tools, not order.
    std::set<std::string> names;
    for (size_t i = 0; i < server_->tool_count(); ++i) {
        names.insert(server_->tool_at(i).name);
    }
    EXPECT_EQ(names.size(), 17u) << "tool names must be unique (no shadows)";
    EXPECT_TRUE(names.count("info"));
    EXPECT_TRUE(names.count("search"));
    EXPECT_TRUE(names.count("browse_file"));
    EXPECT_TRUE(names.count("get_context"));
}

TEST_F(McpServerTest, ProjectRootFromConfig) {
    EXPECT_EQ(server_->project_root(), "/tmp/lci-mcp-test");
}

TEST_F(McpServerTest, ProjectRootAutoDetect) {
    Config config;
    // Empty root triggers auto-detection
    McpServer auto_server(config);
    EXPECT_FALSE(auto_server.project_root().empty());
    EXPECT_NE(auto_server.project_root(), ".");
}

// -- Stdio transport integration test -----------------------------------------
// These tests use stringstream redirection to simulate stdio.

class McpStdioTest : public ::testing::Test {
  protected:
    void SetUp() override {
        Config config;
        config.project.root = "/tmp/lci-mcp-test";
        server_ = std::make_unique<McpServer>(config);
        register_all_tools_nulldeps(*server_);
    }

    /// Sends requests via stdin simulation and captures stdout responses.
    /// Redirects cin/cout for the duration.
    std::vector<nlohmann::json> exchange(
        const std::vector<nlohmann::json>& requests) {
        // Build the input stream
        std::string input;
        for (const auto& req : requests) {
            input += frame_message(req);
        }

        // Save and redirect cin/cout
        auto* old_cin = std::cin.rdbuf();
        auto* old_cout = std::cout.rdbuf();

        std::istringstream in_stream(input);
        std::ostringstream out_stream;

        std::cin.rdbuf(in_stream.rdbuf());
        std::cout.rdbuf(out_stream.rdbuf());

        server_->run();

        // Restore
        std::cin.rdbuf(old_cin);
        std::cout.rdbuf(old_cout);

        // Parse responses
        std::vector<nlohmann::json> responses;
        std::istringstream response_stream(out_stream.str());
        while (response_stream.good() && response_stream.peek() != EOF) {
            auto resp = parse_response(response_stream);
            if (!resp.is_null()) {
                responses.push_back(std::move(resp));
            }
        }

        return responses;
    }

    std::unique_ptr<McpServer> server_;
};

TEST_F(McpStdioTest, InitializeHandshake) {
    auto responses = exchange({
        make_request("initialize", 1,
                     {{"protocolVersion", "2024-11-05"},
                      {"capabilities", nlohmann::json::object()},
                      {"clientInfo", {{"name", "test"}, {"version", "1.0"}}}}),
    });

    ASSERT_EQ(responses.size(), 1u);
    auto& resp = responses[0];
    EXPECT_EQ(resp["id"], 1);
    EXPECT_TRUE(resp.contains("result"));
    EXPECT_EQ(resp["result"]["protocolVersion"], "2024-11-05");
    EXPECT_EQ(resp["result"]["serverInfo"]["name"], "lci");
}

TEST_F(McpStdioTest, InitializeEchoesSupportedProtocolVersion) {
    auto responses = exchange({
        make_request("initialize", 1,
                     {{"protocolVersion", "2025-06-18"},
                      {"capabilities", nlohmann::json::object()},
                      {"clientInfo", {{"name", "test"}, {"version", "1.0"}}}}),
    });

    ASSERT_EQ(responses.size(), 1u);
    EXPECT_EQ(responses[0]["result"]["protocolVersion"], "2025-06-18");
}

TEST_F(McpStdioTest, InitializeFallsBackToLatestOnUnsupportedVersion) {
    auto responses = exchange({
        make_request("initialize", 1,
                     {{"protocolVersion", "1999-01-01"},
                      {"capabilities", nlohmann::json::object()},
                      {"clientInfo", {{"name", "test"}, {"version", "1.0"}}}}),
    });

    ASSERT_EQ(responses.size(), 1u);
    EXPECT_EQ(responses[0]["result"]["protocolVersion"],
              kLatestProtocolVersion);
}

// Found by fuzz_mcp_dispatch: a request whose "method" exists but is not a
// string made request.value("method", "") throw type_error.302, which
// escaped run() and terminated the process -- one malformed line from any
// client killed the server. A type-confused request must get a JSON-RPC
// error response, and the server must keep serving.
TEST_F(McpStdioTest, TypeConfusedRequestGetsErrorAndServerSurvives) {
    nlohmann::json bad_method = {
        {"jsonrpc", "2.0"}, {"id", 1}, {"method", 2}};
    nlohmann::json bad_params = {
        {"jsonrpc", "2.0"}, {"id", 2}, {"method", "initialize"},
        {"params", 7}};
    auto responses = exchange({
        bad_method,
        bad_params,
        make_request("initialize", 3),
    });

    ASSERT_EQ(responses.size(), 3u);
    EXPECT_TRUE(responses[0].contains("error"));
    EXPECT_EQ(responses[0]["error"]["code"], -32600);
    EXPECT_TRUE(responses[1].contains("error"));
    // The valid request after the malformed ones still gets served.
    EXPECT_EQ(responses[2]["id"], 3);
    EXPECT_TRUE(responses[2].contains("result"));
}

// karpathy #3: concurrent_ok tools hold tool_mu_ shared, so two audited
// read handlers can be inside their handlers at the same time. The proof is
// a rendezvous: each handler waits (bounded) until BOTH are inside — under
// the old exclusive-only lock this rendezvous can never complete and both
// calls report "serialized".
TEST_F(McpStdioTest, ConcurrentOkToolsOverlapUnderSharedLock) {
    std::mutex m;
    std::condition_variable cv;
    int inside = 0;
    auto rendezvous_handler = [&](const nlohmann::json&) -> ToolResult {
        std::unique_lock lk(m);
        ++inside;
        cv.notify_all();
        bool both = cv.wait_for(lk, std::chrono::seconds(5),
                                [&] { return inside >= 2; });
        return {both ? "overlapped" : "serialized", !both};
    };
    ToolDefinition a;
    a.name = "shared_a";
    ToolDefinition b;
    b.name = "shared_b";
    server_->add_tool(a, rendezvous_handler, /*concurrent_ok=*/true);
    server_->add_tool(b, rendezvous_handler, /*concurrent_ok=*/true);

    std::string ra, rb;
    std::thread ta([&] {
        ra = server_->dispatch_wire(
            R"({"jsonrpc":"2.0","id":1,"method":"tools/call",)"
            R"("params":{"name":"shared_a","arguments":{}}})");
    });
    std::thread tb([&] {
        rb = server_->dispatch_wire(
            R"({"jsonrpc":"2.0","id":2,"method":"tools/call",)"
            R"("params":{"name":"shared_b","arguments":{}}})");
    });
    ta.join();
    tb.join();

    auto ja = nlohmann::json::parse(ra);
    auto jb = nlohmann::json::parse(rb);
    EXPECT_EQ(ja["result"]["content"][0]["text"], "overlapped");
    EXPECT_EQ(jb["result"]["content"][0]["text"], "overlapped");
}

// An exclusive (default) tool must NOT overlap a concurrent_ok tool: while
// the shared holder is parked inside its handler, the exclusive call queues
// on the unique lock; `entered_exclusive` stays false until the shared
// handler is released.
TEST_F(McpStdioTest, ExclusiveToolWaitsForSharedHolder) {
    std::mutex m;
    std::condition_variable cv;
    bool shared_inside = false;
    bool release_shared = false;
    std::atomic<bool> entered_exclusive{false};

    ToolDefinition s;
    s.name = "shared_hold";
    server_->add_tool(
        s,
        [&](const nlohmann::json&) -> ToolResult {
            std::unique_lock lk(m);
            shared_inside = true;
            cv.notify_all();
            cv.wait_for(lk, std::chrono::seconds(5),
                        [&] { return release_shared; });
            return {"done", false};
        },
        /*concurrent_ok=*/true);
    ToolDefinition x;
    x.name = "exclusive_probe";
    server_->add_tool(x, [&](const nlohmann::json&) -> ToolResult {
        entered_exclusive.store(true);
        return {"done", false};
    });  // exclusive by default

    std::thread ts([&] {
        server_->dispatch_wire(
            R"({"jsonrpc":"2.0","id":1,"method":"tools/call",)"
            R"("params":{"name":"shared_hold","arguments":{}}})");
    });
    {
        std::unique_lock lk(m);
        ASSERT_TRUE(cv.wait_for(lk, std::chrono::seconds(5),
                                [&] { return shared_inside; }));
    }
    std::thread tx([&] {
        server_->dispatch_wire(
            R"({"jsonrpc":"2.0","id":2,"method":"tools/call",)"
            R"("params":{"name":"exclusive_probe","arguments":{}}})");
    });
    // Give the exclusive call time to (incorrectly) slip through.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(entered_exclusive.load())
        << "exclusive tool ran while a shared holder was inside its handler";
    {
        std::lock_guard lk(m);
        release_shared = true;
    }
    cv.notify_all();
    ts.join();
    tx.join();
    EXPECT_TRUE(entered_exclusive.load());
}

// find_tool_definition must agree with dispatch: both take the FIRST
// registration of a name (dispatch uses find_if from begin). It used to
// reverse-iterate, so on a duplicate name info described a definition whose
// handler never runs.
TEST_F(McpStdioTest, DuplicateToolNameFirstRegistrationWinsEverywhere) {
    ToolDefinition first;
    first.name = "dup_tool";
    first.description = "first registration";
    ToolDefinition second;
    second.name = "dup_tool";
    second.description = "second registration";
    server_->add_tool(first, [](const nlohmann::json&) -> ToolResult {
        return {"first handler", false};
    });
    server_->add_tool(second, [](const nlohmann::json&) -> ToolResult {
        return {"second handler", false};
    });

    const auto* def = server_->find_tool_definition("dup_tool");
    ASSERT_NE(def, nullptr);
    EXPECT_EQ(def->description, "first registration");

    auto wire = server_->dispatch_wire(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call",)"
        R"("params":{"name":"dup_tool","arguments":{}}})");
    auto resp = nlohmann::json::parse(wire);
    EXPECT_EQ(resp["result"]["content"][0]["text"], "first handler");
}

// dispatch_wire peels tools/call params before its try block; a non-object
// "params" (or non-string "name") used to throw type_error out of
// dispatch_wire entirely — the stdio loop has a backstop catch, but the HTTP
// /mcp bridge does not, so the escaped throw surfaced as a 500. Both shapes
// must answer -32600 in-band.
TEST_F(McpStdioTest, DispatchWireNonObjectToolsCallParamsIsInvalidRequest) {
    auto wire = server_->dispatch_wire(
        R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":"x"})");
    ASSERT_FALSE(wire.empty());
    auto resp = nlohmann::json::parse(wire);
    EXPECT_EQ(resp["id"], 9);
    ASSERT_TRUE(resp.contains("error"));
    EXPECT_EQ(resp["error"]["code"], -32600);

    auto wire2 = server_->dispatch_wire(
        R"({"jsonrpc":"2.0","id":10,"method":"tools/call",)"
        R"("params":{"name":42}})");
    ASSERT_FALSE(wire2.empty());
    auto resp2 = nlohmann::json::parse(wire2);
    EXPECT_EQ(resp2["id"], 10);
    ASSERT_TRUE(resp2.contains("error"));
    EXPECT_EQ(resp2["error"]["code"], -32600);
}

// dispatch_wire must reject non-object "arguments" with -32602 (invalid
// params): the unknown-parameter guard in handle_tools_call only runs when
// arguments.is_object(), so a string/array used to reach the handler and
// surface as 'Internal error: type_error.306' — an internal error for a
// caller mistake. A batch (array) frame is not a valid JSON-RPC request on
// this transport and must answer -32600 with a null id, not fall through to
// 'Method not found'.
TEST_F(McpStdioTest, DispatchWireNonObjectArgumentsIsInvalidParams) {
    auto wire = server_->dispatch_wire(
        R"({"jsonrpc":"2.0","id":9,"method":"tools/call",)"
        R"("params":{"name":"info","arguments":"x"}})");
    ASSERT_FALSE(wire.empty());
    auto resp = nlohmann::json::parse(wire);
    EXPECT_EQ(resp["id"], 9);
    ASSERT_TRUE(resp.contains("error"));
    EXPECT_EQ(resp["error"]["code"], -32602);

    auto wire2 = server_->dispatch_wire(
        R"({"jsonrpc":"2.0","id":10,"method":"tools/call",)"
        R"("params":{"name":"info","arguments":[1,2]}})");
    ASSERT_FALSE(wire2.empty());
    auto resp2 = nlohmann::json::parse(wire2);
    EXPECT_EQ(resp2["id"], 10);
    ASSERT_TRUE(resp2.contains("error"));
    EXPECT_EQ(resp2["error"]["code"], -32602);
}

TEST_F(McpStdioTest, BatchArrayFrameIsInvalidRequest) {
    auto wire = server_->dispatch_wire(
        R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])");
    ASSERT_FALSE(wire.empty());
    auto resp = nlohmann::json::parse(wire);
    EXPECT_TRUE(resp["id"].is_null());
    ASSERT_TRUE(resp.contains("error"));
    EXPECT_EQ(resp["error"]["code"], -32600);

    // The stdio path (handle_request via run()) must reject the same shape.
    auto responses = exchange({
        nlohmann::json::parse(
            R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])"),
    });
    ASSERT_EQ(responses.size(), 1u);
    EXPECT_EQ(responses[0]["error"]["code"], -32600);
}

// git_analysis's registration lambda dereferenced `indexer` without the
// null guard its four sibling tools have: with a null-dep server (or before
// the index exists) the call segfaulted instead of answering unavailable.
TEST_F(McpStdioTest, GitAnalysisNullIndexerReturnsUnavailable) {
    auto wire = server_->dispatch_wire(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call",)"
        R"("params":{"name":"git_analysis","arguments":{}}})");
    ASSERT_FALSE(wire.empty());
    auto resp = nlohmann::json::parse(wire);
    ASSERT_TRUE(resp.contains("result"));
    EXPECT_FALSE(resp["result"].value("isError", false));
    auto payload = nlohmann::json::parse(
        resp["result"]["content"][0]["text"].get<std::string>());
    EXPECT_EQ(payload.value("available", true), false);
}

// -- time_format ---------------------------------------------------------------

// The UTC offset was computed via mktime() on a gmtime tm whose tm_isdst is
// 0, which is off by one hour whenever the local zone observes DST at that
// date. Pin both seasons under America/New_York.
TEST(TimeFormat, UtcOffsetRespectsDst) {
#ifdef _WIN32
    // The MSVC CRT parses TZ as "tzn[+|-]hh[dzn]", not an IANA zone name, so
    // "America/New_York" yields no DST rule there. The _mkgmtime offset path
    // in time_format.h is therefore NOT pinned on Windows by this test.
    GTEST_SKIP() << "IANA TZ names are not honoured by the MSVC CRT";
#endif
    const char* old_tz = std::getenv("TZ");
    std::string saved = old_tz ? old_tz : "";
    setenv("TZ", "America/New_York", 1);
    tzset();

    using namespace std::chrono;
    // 2026-07-15T12:00:00Z -> EDT is UTC-4.
    auto july = sys_seconds{sys_days{year{2026} / July / 15}} + hours{12};
    auto july_s = format_rfc3339_nano_local(july);
    EXPECT_NE(july_s.find("T08:00:00"), std::string::npos) << july_s;
    EXPECT_NE(july_s.find("-04:00"), std::string::npos) << july_s;

    // 2026-01-15T12:00:00Z -> EST is UTC-5.
    auto jan = sys_seconds{sys_days{year{2026} / January / 15}} + hours{12};
    auto jan_s = format_rfc3339_nano_local(jan);
    EXPECT_NE(jan_s.find("T07:00:00"), std::string::npos) << jan_s;
    EXPECT_NE(jan_s.find("-05:00"), std::string::npos) << jan_s;

    if (old_tz) {
        setenv("TZ", saved.c_str(), 1);
    } else {
        unsetenv("TZ");
    }
    tzset();
}

// -- Schema vs reader audit ------------------------------------------------------
// Every parameter advertised in a tool's inputSchema must have a reader in the
// handler's source — an advertised-but-unread parameter is a lie the client
// plans around (karpathy #6). The table maps each tool to the source files its
// handler chain reads params from; a property name must appear as a quoted
// string in at least one of them (params.value("x") / contains("x") / ["x"]).
// Aliases are exempt by design (accepted-but-undocumented, ToolDefinition doc).
TEST_F(McpServerTest, EverySchemaParameterHasAReader) {
    namespace fs = std::filesystem;
    fs::path mcp_src =
        fs::path(LCI_TESTS_SOURCE_DIR).parent_path() / "src" / "mcp";
    ASSERT_TRUE(fs::is_directory(mcp_src)) << mcp_src;

    auto read_src = [&](const char* name) {
        std::ifstream in(mcp_src / name, std::ios::binary);
        EXPECT_TRUE(in.good()) << name;
        return std::string(std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>());
    };

    // Shared helpers the handler chain calls for some params. The reader for
    // list_symbols' max/offset lives in lci/pagination.h (normalize_page),
    // outside src/mcp/ — so list_symbols also scans it. Keeps the audit honest
    // about params applied through a delegated helper.
    auto read_root = [&](const char* rel) {
        fs::path p = fs::path(LCI_TESTS_SOURCE_DIR).parent_path() / rel;
        std::ifstream in(p, std::ios::binary);
        EXPECT_TRUE(in.good()) << rel;
        return std::string(std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>());
    };
    const std::map<std::string, std::vector<const char*>> tool_helpers = {
        {"list_symbols", {"include/lci/pagination.h"}},
        {"git_analysis", {"src/git/request.cpp"}},
        {"code_insight", {"src/git/request.cpp"}},
    };
    const std::map<std::string, std::vector<const char*>> tool_sources = {
        {"info", {"handlers_core.cpp"}},
        {"search", {"handlers_search.cpp"}},
        {"get_context", {"handlers_get_context.cpp", "handlers_core.cpp"}},
        {"find_files", {"handlers_find_files.cpp", "handlers_core.cpp"}},
        {"browse_file", {"handlers_explore.cpp"}},
        {"list_symbols", {"handlers_explore.cpp"}},
        {"callers", {"handlers_explore.cpp"}},
        {"show", {"handlers_explore.cpp"}},
        {"dict", {"handlers_explore.cpp"}},
        {"inspect_symbol", {"handlers_explore.cpp"}},
        {"code_insight", {"handlers_analysis.cpp", "insight_sections.cpp",
                          "insight_model.cpp", "insight_detailed.cpp",
                          "insight_dynamic.cpp"}},
        {"context", {"handlers_context.cpp", "context_manifest_expander.cpp"}},
        {"debug_info", {"handlers_index.cpp"}},
        {"git_analysis", {"handlers_index.cpp"}},
        {"index_stats", {"handlers_index.cpp"}},
        {"semantic_annotations", {"handlers_side_effects.cpp"}},
        {"side_effects", {"handlers_side_effects.cpp"}},
    };

    // Exceptions: advertised but unread, each with a reason. Kept empty — every
    // advertised param has a reader (directly or via a shared helper that this
    // audit scans; see the read_src path resolution below).
    const std::set<std::pair<std::string, std::string>> allowlist = {};

    for (size_t i = 0; i < server_->tool_count(); ++i) {
        const auto& def = server_->tool_at(i);
        auto it = tool_sources.find(def.name);
        ASSERT_TRUE(it != tool_sources.end())
            << "tool " << def.name << " missing from the audit table";
        std::string src;
        for (const char* f : it->second) src += read_src(f);
        auto hit = tool_helpers.find(def.name);
        if (hit != tool_helpers.end())
            for (const char* h : hit->second) src += read_root(h);
        for (const auto& prop : def.properties) {
            if (allowlist.count({def.name, prop.name})) continue;
            // Reader shapes, not schema-table entries: value("x"),
            // contains("x"), find("x"), params["x"], p["x"], and the git
            // request's read_string(request, "x", ...). A bare quoted
            // name also appears in the schema definition itself, and a bare
            // ["x"] matches OUTPUT writes (ctx["line"] = ...), so neither
            // proves anything.
            const std::string& n = prop.name;
            bool read =
                src.find("value(\"" + n + "\"") != std::string::npos ||
                src.find("contains(\"" + n + "\"") != std::string::npos ||
                src.find("find(\"" + n + "\"") != std::string::npos ||
                src.find("read_string(request, \"" + n + "\"") !=
                    std::string::npos ||
                src.find("params[\"" + n + "\"]") != std::string::npos ||
                src.find("p[\"" + n + "\"]") != std::string::npos;
            EXPECT_TRUE(read)
                << "tool " << def.name << " advertises '" << prop.name
                << "' but no handler reads it — wire it or drop it from the "
                   "schema";
        }
    }
}

// get_context reads symbol+path for its auto-search workflow hint, but the
// dispatch-level unknown-parameter guard rejected both keys before the
// handler ever ran — the hint was unreachable. They are registered as
// accepted aliases so the hint can fire.
TEST_F(McpStdioTest, GetContextSymbolPathHintPassesTheGuard) {
    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "get_context"},
                      {"arguments",
                       {{"symbol", "Foo"}, {"path", "bar.go"}}}}),
    });
    ASSERT_EQ(responses.size(), 2u);
    auto text =
        responses[1]["result"]["content"][0]["text"].get<std::string>();
    EXPECT_EQ(text.find("unknown parameter"), std::string::npos) << text;
}

// docs/TOOLS.md is the human contract for every tool; its parameter tables
// drifted from the live schema (a `languages` row code_insight rejects,
// get_context knobs and the find_files/browse_file `path` aliases missing).
// Every schema property must have a row, and every row must name a key the
// tool accepts: a schema property, or an alias the unknown-parameter guard
// admits (probed through the guard itself, beside a key it always refuses,
// so the handler never runs).
TEST_F(McpStdioTest, ToolsMdParamTablesMatchTheLiveSchema) {
    const auto doc_path = std::filesystem::path(LCI_TESTS_SOURCE_DIR) / ".." /
                          "docs" / "TOOLS.md";
    std::ifstream doc(doc_path);
    ASSERT_TRUE(doc) << doc_path;
    // tool name -> keys named in the first cell of its parameter-table rows
    std::map<std::string, std::set<std::string>> documented;
    std::string section;
    for (std::string line; std::getline(doc, line);) {
        if (line.rfind("## ", 0) == 0) {
            section = line.substr(3);
            continue;
        }
        if (section.empty() || line.rfind("| `", 0) != 0) continue;
        const auto cell_end = line.find(" |", 2);
        const std::string cell = line.substr(2, cell_end - 2);
        for (size_t open = cell.find('`'); open != std::string::npos;) {
            const size_t close = cell.find('`', open + 1);
            if (close == std::string::npos) break;
            documented[section].insert(cell.substr(open + 1, close - open - 1));
            open = cell.find('`', close + 1);
        }
    }

    auto responses = exchange({make_request("initialize", 1),
                               make_request("tools/list", 2)});
    ASSERT_EQ(responses.size(), 2u);
    int next_id = 3;
    for (const auto& tool : responses[1]["result"]["tools"]) {
        const auto name = tool["name"].get<std::string>();
        ASSERT_TRUE(documented.count(name))
            << "docs/TOOLS.md has no parameter table under '## " << name << "'";
        std::set<std::string> live;
        const auto props =
            tool["inputSchema"].value("properties", nlohmann::json::object());
        for (auto it = props.begin(); it != props.end(); ++it) {
            live.insert(it.key());
        }
        for (const auto& key : live) {
            EXPECT_TRUE(documented[name].count(key))
                << name << "." << key << " is in the schema but has no row";
        }
        for (const auto& key : documented[name]) {
            if (live.count(key)) continue;
            // search validates its own arguments and skips the guard, so a
            // row the schema lacks cannot be an alias there.
            ASSERT_NE(name, "search")
                << "search." << key << " has a row but is not in the schema";
            const std::string probe = "zz_refused_probe";
            auto call = exchange(
                {make_request("initialize", 1),
                 make_request("tools/call", next_id++,
                              {{"name", name},
                               {"arguments", {{key, 1}, {probe, 1}}}})});
            ASSERT_EQ(call.size(), 2u);
            const auto text =
                call[1]["result"]["content"][0]["text"].get<std::string>();
            const auto list_begin = text.find("unknown parameter(s): ");
            const auto list_end = text.find(". Allowed:");
            ASSERT_NE(list_begin, std::string::npos) << text;
            const std::string refused =
                ", " + text.substr(list_begin + 22, list_end - list_begin - 22) +
                ",";
            EXPECT_EQ(refused.find(", " + key + ","), std::string::npos)
                << name << "." << key
                << " has a row but the tool refuses it: " << text;
        }
    }
}

TEST_F(McpStdioTest, ToolsList) {
    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/list", 2),
    });

    ASSERT_EQ(responses.size(), 2u);
    auto& tools_resp = responses[1];
    EXPECT_EQ(tools_resp["id"], 2);

    auto& tools = tools_resp["result"]["tools"];
    EXPECT_EQ(tools.size(), 17u);

    // Tools emit alphabetically by name. First tool alphabetically across the
    // 15 registered names is "browse_file".
    EXPECT_EQ(tools[0]["name"], "browse_file");
    EXPECT_TRUE(tools[0].contains("inputSchema"));

    // Verify alphabetical ordering across the whole array.
    for (size_t i = 1; i < tools.size(); ++i) {
        EXPECT_LE(tools[i - 1]["name"].get<std::string>(),
                  tools[i]["name"].get<std::string>())
            << "tools/list must be alphabetical-by-name at index " << i;
    }

    // "search" takes `pattern` or `patterns`, so it requires neither, and
    // `patterns` says how to write several.
    bool found_search = false;
    for (const auto& t : tools) {
        if (t["name"] == "search") {
            found_search = true;
            auto& schema = t["inputSchema"];
            EXPECT_FALSE(schema.contains("required"));
            const auto about = schema["properties"]["patterns"]["description"]
                                   .get<std::string>();
            EXPECT_NE(about.find("omma-separated"), std::string::npos) << about;
            EXPECT_NE(about.find("e.g."), std::string::npos) << about;
            break;
        }
    }
    EXPECT_TRUE(found_search);
}

TEST_F(McpStdioTest, ToolCallDispatchesToHandler) {
    // Dispatch a real, dependency-free tool ("info") end-to-end through the
    // stdio transport. (The stub_handler that returned a fake "not_implemented"
    // payload is gone; indexer-backed tools would fault with the null-dep test
    // wiring, so exercise the metadata handler that needs no index.)
    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "info"}, {"arguments", nlohmann::json::object()}}),
    });

    ASSERT_EQ(responses.size(), 2u);
    auto& call_resp = responses[1];
    EXPECT_EQ(call_resp["id"], 2);
    ASSERT_TRUE(call_resp.contains("result"));

    auto& content = call_resp["result"]["content"];
    ASSERT_EQ(content.size(), 1u);
    EXPECT_EQ(content[0]["type"], "text");
    EXPECT_FALSE(content[0]["text"].get<std::string>().empty());
    // Real handler -> not the old stub's not_implemented sentinel.
    EXPECT_EQ(call_resp["result"].value("isError", false), false);
}

TEST_F(McpStdioTest, HandshakeDoesNotWaitOnTheReadinessGate) {
    // The bug this pins: run_mcp indexed the whole corpus before the transport
    // read a byte, so a client that bounds its connect handshake timed out on
    // a healthy server ("lazy-connect failed for MCP lci: context deadline
    // exceeded"). initialize and tools/list describe the server, not the
    // corpus — they must answer without consulting the gate at all.
    std::atomic<int> gate_calls{0};
    server_->set_readiness_gate([&](std::string&) {
        ++gate_calls;
        return true;
    });

    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/list", 2),
        make_request("ping", 3),
    });

    ASSERT_EQ(responses.size(), 3u);
    EXPECT_TRUE(responses[0].contains("result"));
    EXPECT_TRUE(responses[1]["result"].contains("tools"));
    EXPECT_TRUE(responses[2].contains("result"));
    EXPECT_EQ(gate_calls.load(), 0)
        << "handshake must never block on index readiness";
}

TEST_F(McpStdioTest, ToolCallWaitsOnTheReadinessGate) {
    std::atomic<int> gate_calls{0};
    server_->set_readiness_gate([&](std::string&) {
        ++gate_calls;
        return true;
    });

    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "info"}, {"arguments", nlohmann::json::object()}}),
    });

    ASSERT_EQ(responses.size(), 2u);
    EXPECT_TRUE(responses[1].contains("result"));
    EXPECT_EQ(gate_calls.load(), 1)
        << "every tool call runs against a ready index";
}

TEST_F(McpStdioTest, TransportAnswersPingsWhileToolCallWaitsOnGate) {
    // The cold one-shot defect this pins: the gate used to run on the
    // transport thread with a timeout, so a slow index build turned every
    // tool call into "index unavailable" and a one-shot client (requests
    // piped, stdin closed) could never succeed. Now the gate runs on the
    // tool worker: the transport answers later frames first, and EOF still
    // drains the queued call before run() returns.
    server_->set_readiness_gate([](std::string&) {
        std::this_thread::sleep_for(std::chrono::milliseconds{150});
        return true;
    });

    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "info"},
                      {"arguments", nlohmann::json::object()}}),
        make_request("ping", 3),
    });

    ASSERT_EQ(responses.size(), 3u);
    // Position in the stream: ping (id 3) must be answered BEFORE the
    // gated tool call (id 2) — the transport did not park on the gate.
    EXPECT_EQ(responses[1]["id"], 3);
    EXPECT_TRUE(responses[1].contains("result"));
    // The tool call is answered last, after EOF, via the drain.
    EXPECT_EQ(responses[2]["id"], 2);
    ASSERT_TRUE(responses[2].contains("result"));
    EXPECT_FALSE(responses[2]["result"]["content"][0]["text"]
                     .get<std::string>()
                     .empty());
}

TEST_F(McpStdioTest, ToolCallsPastTheQueueCapAreRefused) {
    // A client that pipelines tool calls without reading results grew the
    // worker queue without bound. Past kMaxQueuedToolCalls each excess call
    // is answered at once with a queue-full error; the queued ones still
    // run. The gate parks the worker on its first call for 1 s so the
    // transport reads every in-memory frame first (microseconds each).
    std::atomic<bool> parked{false};
    server_->set_readiness_gate([&](std::string&) {
        if (!parked.exchange(true)) {
            std::this_thread::sleep_for(std::chrono::seconds{1});
        }
        return true;
    });
    const int sent = static_cast<int>(kMaxQueuedToolCalls) + 10;
    std::vector<nlohmann::json> requests{make_request("initialize", 0)};
    for (int i = 1; i <= sent; ++i) {
        requests.push_back(make_request(
            "tools/call", i,
            {{"name", "info"}, {"arguments", nlohmann::json::object()}}));
    }

    auto responses = exchange(requests);

    ASSERT_EQ(responses.size(), static_cast<size_t>(sent) + 1);
    int refused = 0;
    int answered = 0;
    for (const auto& r : responses) {
        if (r.contains("error") && r["error"].value("code", 0) == -32000) {
            ++refused;
        } else if (r.contains("result") && r["id"] != 0) {
            ++answered;
        }
    }
    // One call runs in the gate (or is still queued if the worker had not
    // popped it yet), at most the cap wait behind it.
    EXPECT_GE(refused, sent - 1 - static_cast<int>(kMaxQueuedToolCalls));
    EXPECT_LE(refused, sent - static_cast<int>(kMaxQueuedToolCalls));
    EXPECT_EQ(refused + answered, sent);
}

TEST_F(McpStdioTest, FailedReadinessGateReportsInsteadOfServingHalfIndex) {
    server_->set_readiness_gate([](std::string& error) {
        error = "index build failed";
        return false;
    });

    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "info"}, {"arguments", nlohmann::json::object()}}),
    });

    ASSERT_EQ(responses.size(), 2u);
    ASSERT_TRUE(responses[1].contains("error"));
    EXPECT_EQ(responses[1]["error"]["code"].get<int>(), -32603);
    EXPECT_NE(responses[1]["error"]["message"].get<std::string>().find(
                  "index build failed"),
              std::string::npos);
}

TEST_F(McpStdioTest, UnknownToolIsRejectedBeforeTheReadinessGate) {
    // Resolution failure is not an index problem: reporting it must not wait
    // out a long index build.
    std::atomic<int> gate_calls{0};
    server_->set_readiness_gate([&](std::string&) {
        ++gate_calls;
        return true;
    });

    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "nonexistent"},
                      {"arguments", nlohmann::json::object()}}),
    });

    ASSERT_EQ(responses.size(), 2u);
    EXPECT_EQ(responses[1]["error"]["code"].get<int>(), -32602);
    EXPECT_EQ(gate_calls.load(), 0);
}

TEST_F(McpStdioTest, ToolCallUnknownTool) {
    auto responses = exchange({
        make_request("initialize", 1),
        make_request(
            "tools/call", 2,
            {{"name", "nonexistent"},
             {"arguments", nlohmann::json::object()}}),
    });

    ASSERT_EQ(responses.size(), 2u);
    auto& call_resp = responses[1];
    EXPECT_TRUE(call_resp.contains("error"));
    EXPECT_EQ(call_resp["error"]["code"].get<int>(), -32602);
}

TEST_F(McpStdioTest, ToolCallUnknownParameterRejected) {
    // A typo'd / unsupported argument key must fail fast with a hint rather
    // than being silently ignored (karpathy #6). "info" takes only "tool".
    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "info"},
                      {"arguments", {{"toolz", "search"}}}}),
    });

    ASSERT_EQ(responses.size(), 2u);
    auto& call_resp = responses[1];
    ASSERT_TRUE(call_resp.contains("result"));
    EXPECT_TRUE(call_resp["result"]["isError"].get<bool>());
    auto text = call_resp["result"]["content"][0]["text"].get<std::string>();
    EXPECT_NE(text.find("toolz"), std::string::npos)
        << "error must name the offending parameter";
}

TEST_F(McpStdioTest, ToolCallKnownParameterAccepted) {
    // The documented parameter passes the guard unharmed.
    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "info"}, {"arguments", {{"tool", "search"}}}}),
    });

    ASSERT_EQ(responses.size(), 2u);
    auto& call_resp = responses[1];
    ASSERT_TRUE(call_resp.contains("result"));
    EXPECT_EQ(call_resp["result"].value("isError", false), false);
}

TEST_F(McpStdioTest, ToolCallAliasParameterAccepted) {
    // get_context registers legacy id-aliases (symbol_id/object_id/oid) that
    // its handler normalizes to `id`. The guard must permit them even though
    // they are not emitted in the tools/list schema. With null deps the
    // handler still runs (get_context degrades to "index not available"),
    // which is enough to prove the guard let the aliased key through.
    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "get_context"},
                      {"arguments", {{"oid", "AB"}}}}),
    });

    ASSERT_EQ(responses.size(), 2u);
    auto& call_resp = responses[1];
    ASSERT_TRUE(call_resp.contains("result"));
    auto text = call_resp["result"]["content"][0]["text"].get<std::string>();
    // Guard did NOT fire: no "unknown parameter" complaint about `oid`.
    EXPECT_EQ(text.find("unknown parameter"), std::string::npos)
        << "registered alias must bypass the unknown-parameter guard";
}

TEST_F(McpStdioTest, CodeInsightGitParametersPassTheGuard) {
    // The git modes read scope/base_ref/target_ref (git_analyze) and
    // time_window/file_pattern (git_hotspots), and the handler accepts the
    // legacy detailed_mode alias — all documented in docs/TOOLS.md. The
    // registration allowlist must let every one of them through; it silently
    // drifted and the guard rejected documented parameters.
    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/call", 2,
                     {{"name", "code_insight"},
                      {"arguments",
                       {{"mode", "git_hotspots"},
                        {"time_window", "90d"},
                        {"file_pattern", "*.cpp"},
                        {"scope", "wip"},
                        {"base_ref", "main"},
                        {"target_ref", "HEAD"},
                        {"detailed_mode", "modules"}}}}),
    });

    ASSERT_EQ(responses.size(), 2u);
    auto& call_resp = responses[1];
    ASSERT_TRUE(call_resp.contains("result"));
    auto text = call_resp["result"]["content"][0]["text"].get<std::string>();
    EXPECT_EQ(text.find("unknown parameter"), std::string::npos) << text;
}

TEST_F(McpStdioTest, ExceptionRecovery) {
    // Register a tool that throws
    Config config;
    config.project.root = "/tmp/lci-mcp-test";
    auto throwing_server = std::make_unique<McpServer>(config);

    throwing_server->add_tool(
        {"throwing_tool", "A tool that throws", {}, {}},
        [](const nlohmann::json& /*params*/) -> ToolResult {
            throw std::runtime_error("deliberate test failure");
        });

    // Save/redirect cin/cout
    auto init_req = make_request("initialize", 1);
    auto call_req = make_request(
        "tools/call", 2,
        {{"name", "throwing_tool"},
         {"arguments", nlohmann::json::object()}});

    std::string input =
        frame_message(init_req) + frame_message(call_req);

    auto* old_cin = std::cin.rdbuf();
    auto* old_cout = std::cout.rdbuf();

    std::istringstream in_stream(input);
    std::ostringstream out_stream;

    std::cin.rdbuf(in_stream.rdbuf());
    std::cout.rdbuf(out_stream.rdbuf());

    int exit_code = throwing_server->run();

    std::cin.rdbuf(old_cin);
    std::cout.rdbuf(old_cout);

    EXPECT_EQ(exit_code, 0);

    // Parse responses and verify the error was caught
    std::istringstream response_stream(out_stream.str());
    std::vector<nlohmann::json> responses;
    while (response_stream.good() && response_stream.peek() != EOF) {
        auto resp = parse_response(response_stream);
        if (!resp.is_null()) responses.push_back(std::move(resp));
    }

    ASSERT_EQ(responses.size(), 2u);
    auto& err_resp = responses[1];
    EXPECT_TRUE(err_resp["result"]["isError"].get<bool>());

    auto text =
        nlohmann::json::parse(err_resp["result"]["content"][0]["text"]
                                  .get<std::string>());
    EXPECT_EQ(text["operation"], "throwing_tool");
    EXPECT_TRUE(text["error"].get<std::string>().find(
                    "deliberate test failure") != std::string::npos);
}

TEST_F(McpStdioTest, InvalidUtf8ToolOutputDoesNotAbortRunLoop) {
    // A tool whose result text carries invalid UTF-8 must not abort the run
    // loop when the wire envelope is serialized (write_message). Pre-fix this
    // threw type_error.316 on the unwrapped std::cout dump and terminated the
    // server. Regression for the fuzz_get_context finding at the wire layer.
    Config config;
    config.project.root = "/tmp/lci-mcp-test";
    auto srv = std::make_unique<McpServer>(config);
    srv->add_tool(
        {"bad_utf8", "emits invalid utf8", {}, {}},
        [](const nlohmann::json& /*params*/) -> ToolResult {
            // Split so 'e' doesn't extend the \xff hex escape (AppleClang errors).
            return {std::string("payload\x8a\xff" "end"), false};
        });

    std::string input =
        frame_message(make_request("initialize", 1)) +
        frame_message(make_request(
            "tools/call", 2,
            {{"name", "bad_utf8"}, {"arguments", nlohmann::json::object()}}));

    auto* old_cin = std::cin.rdbuf();
    auto* old_cout = std::cout.rdbuf();
    std::istringstream in_stream(input);
    std::ostringstream out_stream;
    std::cin.rdbuf(in_stream.rdbuf());
    std::cout.rdbuf(out_stream.rdbuf());

    int exit_code = srv->run();

    std::cin.rdbuf(old_cin);
    std::cout.rdbuf(old_cout);

    EXPECT_EQ(exit_code, 0);
    // Two well-formed newline-framed responses came back (no crash, no partial
    // write); the second is the tool call with its (now U+FFFD-sanitized) text.
    std::istringstream rs(out_stream.str());
    std::vector<nlohmann::json> responses;
    while (rs.good() && rs.peek() != EOF) {
        auto r = parse_response(rs);
        if (!r.is_null()) responses.push_back(std::move(r));
    }
    ASSERT_EQ(responses.size(), 2u);
    EXPECT_TRUE(responses[1]["result"]["content"][0].contains("text"));
}

TEST_F(McpStdioTest, PingResponse) {
    auto responses = exchange({make_request("ping", 1)});

    ASSERT_EQ(responses.size(), 1u);
    EXPECT_EQ(responses[0]["id"], 1);
    EXPECT_TRUE(responses[0].contains("result"));
}

TEST_F(McpStdioTest, UnknownMethodReturnsError) {
    auto responses = exchange({make_request("nonexistent/method", 1)});

    ASSERT_EQ(responses.size(), 1u);
    EXPECT_TRUE(responses[0].contains("error"));
    EXPECT_EQ(responses[0]["error"]["code"], -32601);
}

TEST_F(McpStdioTest, AllToolSchemasValid) {
    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/list", 2),
    });

    ASSERT_EQ(responses.size(), 2u);
    auto& tools = responses[1]["result"]["tools"];

    for (const auto& tool : tools) {
        SCOPED_TRACE("Tool: " + tool["name"].get<std::string>());

        EXPECT_TRUE(tool.contains("name"));
        EXPECT_TRUE(tool.contains("description"));
        EXPECT_TRUE(tool.contains("inputSchema"));

        auto& schema = tool["inputSchema"];
        EXPECT_EQ(schema["type"], "object");
        EXPECT_TRUE(schema.contains("properties"));

        // Verify all properties have type and description
        for (auto& [key, val] : schema["properties"].items()) {
            SCOPED_TRACE("Property: " + key);
            EXPECT_TRUE(val.contains("type"));
            EXPECT_TRUE(val.contains("description"));
        }
    }
}

// -- Verify all tool names -----------------------------------------------------

TEST_F(McpStdioTest, AllToolNamesPresent) {
    auto responses = exchange({
        make_request("initialize", 1),
        make_request("tools/list", 2),
    });

    ASSERT_EQ(responses.size(), 2u);
    auto& tools = responses[1]["result"]["tools"];

    // Alphabetical-by-name emit order. The 15 tool names sorted
    // lexicographically against the C++ registration set.
    std::vector<std::string> expected = {
        "browse_file",     "callers",        "code_insight",   "context",
        "debug_info",      "dict",           "find_files",
        "get_context",
        "git_analysis",    "index_stats",    "info",
        "inspect_symbol",  "list_symbols",   "search",
        "semantic_annotations", "show",
        "side_effects",
    };

    ASSERT_EQ(tools.size(), expected.size());

    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(tools[i]["name"], expected[i]);
    }
}

// -- Session tool allowlist (lci mcp --tools) ---------------------------------

// Throws on refusal; gtest reports the escaped exception as the failure.
ToolAllowlist parse_allowlist_or_die(std::string_view spec) {
    std::string error;
    auto allowlist = ToolAllowlist::parse(spec, error);
    if (!allowlist) throw std::runtime_error(error);
    return *allowlist;
}

TEST(ToolAllowlist, ParseTrimsSortsAndDeduplicates) {
    auto allowlist = parse_allowlist_or_die(" search ,\tcallers,info,search ");
    EXPECT_EQ(allowlist.names(),
              (std::vector<std::string>{"callers", "info", "search"}));
    EXPECT_TRUE(allowlist.allows("search"));
    EXPECT_FALSE(allowlist.allows("browse_file"));
    EXPECT_FALSE(allowlist.allows(" search"));
}

TEST(ToolAllowlist, EmptyValueOrEmptyNameIsRefused) {
    for (std::string_view spec : {"", "  ", ",", "search,,info", "search,",
                                  ",search", "search, ,info"}) {
        std::string error;
        EXPECT_FALSE(ToolAllowlist::parse(spec, error).has_value())
            << "spec '" << spec << "'";
        EXPECT_NE(error.find("--tools"), std::string::npos) << error;
    }
}

TEST(ToolAllowlist, UnknownToolsErrorNamesTheUnknownAndTheAvailable) {
    auto allowlist = parse_allowlist_or_die("search,nope,bogus");
    const std::vector<std::string> available{"search", "info", "callers"};
    const auto error = allowlist.unknown_tools_error(available);
    EXPECT_NE(error.find("bogus, nope"), std::string::npos) << error;
    EXPECT_NE(error.find("callers, info, search"), std::string::npos) << error;
    EXPECT_TRUE(parse_allowlist_or_die("info,search")
                    .unknown_tools_error(available)
                    .empty());
}

TEST(ToolAllowlist, RefusedCallFrameAnswersOnlyCallsOutsideIt) {
    auto allowlist = parse_allowlist_or_die("search,info");

    auto refused = allowlist.refused_call_frame(make_request(
        "tools/call", 7, {{"name", "browse_file"}, {"arguments", {}}}));
    ASSERT_FALSE(refused.empty());
    auto frame = nlohmann::json::parse(refused);
    EXPECT_EQ(frame["id"], 7);
    EXPECT_EQ(frame["error"]["code"].get<int>(), -32602);
    EXPECT_NE(frame["error"]["message"].get<std::string>().find(
                  "\"browse_file\""),
              std::string::npos);

    // Forwarded: an allowed call, a non-call, a notification (no id), and a
    // malformed name (the server's error to give).
    EXPECT_TRUE(allowlist
                    .refused_call_frame(make_request(
                        "tools/call", 8, {{"name", "search"}}))
                    .empty());
    EXPECT_TRUE(
        allowlist.refused_call_frame(make_request("tools/list", 9)).empty());
    EXPECT_TRUE(allowlist
                    .refused_call_frame({{"jsonrpc", "2.0"},
                                         {"method", "tools/call"},
                                         {"params", {{"name", "browse_file"}}}})
                    .empty());
    EXPECT_TRUE(allowlist
                    .refused_call_frame(
                        make_request("tools/call", 10, {{"name", 42}}))
                    .empty());
}

TEST(ToolAllowlist, FilterToolsListFrameKeepsTheServersFieldOrder) {
    auto allowlist = parse_allowlist_or_die("search");
    const std::string response =
        R"({"jsonrpc":"2.0","id":2,"result":{"tools":[)"
        R"({"description":"b","inputSchema":{"type":"object","properties":{}},"name":"browse_file"},)"
        R"({"description":"s","inputSchema":{"type":"object","properties":{"pattern":{"type":"string"}},"required":["pattern"]},"name":"search"}]}})";
    EXPECT_EQ(
        allowlist.filter_tools_list_frame(response),
        R"({"jsonrpc":"2.0","id":2,"result":{"tools":[)"
        R"({"description":"s","inputSchema":{"type":"object","properties":{"pattern":{"type":"string"}},"required":["pattern"]},"name":"search"}]}})");

    // Not a tools/list result: untouched.
    const std::string pong = R"({"jsonrpc":"2.0","id":3,"result":{}})";
    EXPECT_EQ(allowlist.filter_tools_list_frame(pong), pong);
}

TEST_F(McpStdioTest, StdioToolAllowlistNarrowsToolsList) {
    server_->set_stdio_tool_allowlist(parse_allowlist_or_die("search,info"));
    auto responses = exchange({make_request("tools/list", 2)});
    ASSERT_EQ(responses.size(), 1u);
    std::vector<std::string> names;
    for (const auto& t : responses[0]["result"]["tools"]) {
        names.push_back(t["name"].get<std::string>());
        EXPECT_TRUE(t.contains("inputSchema"));
    }
    EXPECT_EQ(names, (std::vector<std::string>{"info", "search"}));
}

TEST_F(McpStdioTest, StdioToolAllowlistRefusesCallsBeforeTheGate) {
    std::atomic<int> gate_calls{0};
    server_->set_readiness_gate([&](std::string&) {
        ++gate_calls;
        return true;
    });
    server_->set_stdio_tool_allowlist(parse_allowlist_or_die("info"));
    auto responses = exchange({
        make_request("tools/call", 2,
                     {{"name", "browse_file"},
                      {"arguments", nlohmann::json::object()}}),
        make_request("tools/call", 3,
                     {{"name", "info"}, {"arguments", nlohmann::json::object()}}),
    });
    // The refusal is answered by the transport, the call by the worker, so
    // match frames by id.
    std::map<int, nlohmann::json> by_id;
    for (const auto& r : responses) by_id[r["id"].get<int>()] = r;
    ASSERT_EQ(by_id.size(), 2u);
    EXPECT_EQ(by_id[2]["error"]["code"].get<int>(), -32602);
    EXPECT_NE(by_id[2]["error"]["message"].get<std::string>().find(
                  "serves only info"),
              std::string::npos)
        << by_id[2].dump();
    EXPECT_TRUE(by_id[3].contains("result")) << by_id[3].dump();
    EXPECT_EQ(gate_calls.load(), 1) << "only the allowed call reaches the gate";
}

TEST(ToolAllowlist, CallRefusalCoversInfoAboutUnservedTools) {
    auto allowlist = parse_allowlist_or_die("info,search");
    auto info_about = [](nlohmann::json tool) {
        return nlohmann::json{{"name", "info"},
                              {"arguments", {{"tool", std::move(tool)}}}};
    };
    EXPECT_TRUE(allowlist.call_refusal({{"name", "search"}}).is_null());
    EXPECT_EQ(allowlist.call_refusal({{"name", "callers"}})["code"], -32602);

    EXPECT_TRUE(allowlist.call_refusal(info_about("search")).is_null());
    EXPECT_TRUE(allowlist.call_refusal(info_about("SEARCH")).is_null());
    EXPECT_TRUE(allowlist.call_refusal(info_about("version")).is_null());
    EXPECT_TRUE(allowlist.call_refusal(info_about("")).is_null());
    EXPECT_TRUE(
        allowlist.call_refusal({{"name", "info"}, {"arguments", {}}}).is_null());
    // A mistyped argument is the handler's error to give, not a refusal.
    EXPECT_TRUE(allowlist.call_refusal(info_about(42)).is_null());

    EXPECT_EQ(allowlist.call_refusal(info_about("browse_file"))["code"],
              -32602);
    // "files" is info's historic short name for find_files.
    EXPECT_EQ(allowlist.call_refusal(info_about("files"))["code"], -32602);
    EXPECT_TRUE(parse_allowlist_or_die("info,find_files")
                    .call_refusal(info_about("files"))
                    .is_null());
}

TEST(ToolAllowlist, NarrowCallResponseFiltersOnlyTheInfoOverview) {
    auto allowlist = parse_allowlist_or_die("info,find_files");
    const nlohmann::json overview = {
        {"available_tools",
         {"search - s", "files - f", "browse_file - b", "info [tool] - i"}},
        {"server", "x"}};
    nlohmann::json response = {
        {"result", {{"content", {{{"type", "text"},
                                  {"text", overview.dump()}}}}}}};

    auto untouched = response;
    allowlist.narrow_call_response("search", untouched);
    EXPECT_EQ(untouched, response) << "only info responses are narrowed";

    allowlist.narrow_call_response("info", response);
    auto narrowed = nlohmann::json::parse(
        response["result"]["content"][0]["text"].get<std::string>());
    EXPECT_EQ(narrowed["available_tools"],
              (nlohmann::json{"files - f", "info [tool] - i"}));
    EXPECT_EQ(narrowed["server"], "x");

    // Per-tool help carries no available_tools and passes through.
    nlohmann::json help = {
        {"result", {{"content", {{{"type", "text"},
                                  {"text", R"({"name":"search"})"}}}}}}};
    auto help_before = help;
    allowlist.narrow_call_response("info", help);
    EXPECT_EQ(help, help_before);
}

TEST_F(McpStdioTest, StdioToolAllowlistNarrowsInfo) {
    server_->set_stdio_tool_allowlist(parse_allowlist_or_die("info,search"));
    auto responses = exchange({
        make_request("tools/call", 2,
                     {{"name", "info"}, {"arguments", nlohmann::json::object()}}),
        make_request("tools/call", 3,
                     {{"name", "info"},
                      {"arguments", {{"tool", "browse_file"}}}}),
    });
    std::map<int, nlohmann::json> by_id;
    for (const auto& r : responses) by_id[r["id"].get<int>()] = r;
    ASSERT_EQ(by_id.size(), 2u);

    ASSERT_TRUE(by_id[2].contains("result")) << by_id[2].dump();
    auto overview = nlohmann::json::parse(
        by_id[2]["result"]["content"][0]["text"].get<std::string>());
    std::vector<std::string> listed;
    for (const auto& entry : overview["available_tools"]) {
        const auto text = entry.get<std::string>();
        listed.push_back(text.substr(0, text.find(' ')));
    }
    EXPECT_EQ(listed, (std::vector<std::string>{"search", "info"}));

    EXPECT_EQ(by_id[3]["error"]["code"].get<int>(), -32602) << by_id[3].dump();
}

// dispatch_wire answers OTHER sessions bridged through this process's /mcp
// endpoint; the host's own --tools must not narrow them.
TEST_F(McpStdioTest, StdioToolAllowlistLeavesDispatchWireUnfiltered) {
    server_->set_stdio_tool_allowlist(parse_allowlist_or_die("search"));
    auto listed = nlohmann::json::parse(
        server_->dispatch_wire(make_request("tools/list", 2).dump()));
    EXPECT_EQ(listed["result"]["tools"].size(), server_->tool_count());

    auto called = nlohmann::json::parse(server_->dispatch_wire(
        make_request("tools/call", 3,
                     {{"name", "info"}, {"arguments", nlohmann::json::object()}})
            .dump()));
    EXPECT_TRUE(called.contains("result")) << called.dump();
}

}  // namespace
}  // namespace mcp
}  // namespace lci
