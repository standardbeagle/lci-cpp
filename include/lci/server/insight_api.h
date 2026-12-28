#pragma once

// JSON renderers for the index server's integration routes, `POST /summary`
// and `POST /modules` — the third-party-client view of the code_insight data
// model (include/lci/mcp/insight_model.h). The contract these functions
// produce is documented, field by field, at the top of docs/INTEGRATION.md;
// change the two together.
//
// Field names are camelCase (the shape third-party clients code against);
// the older routes keep their snake_case keys.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace lci {

class MasterIndex;

namespace insight_api {

/// Directory-grouping depth bounds shared by both routes.
inline constexpr int kMinDepth = 1;
inline constexpr int kMaxDepth = 16;
inline constexpr int kDefaultSummaryDepth = 1;
inline constexpr int kDefaultModulesDepth = 2;
inline constexpr int kDefaultSummaryModules = 20;
inline constexpr int kMaxSummaryModules = 500;

struct SummaryRequest {
    std::string path;               // subtree, root-relative or absolute
    int depth{kDefaultSummaryDepth};
    int max_modules{kDefaultSummaryModules};
    nlohmann::json attributes;      // null = shipping scope
};

struct ModulesRequest {
    std::string path;
    int depth{kDefaultModulesDepth};
    bool imports{true};
    bool calls{true};
    nlohmann::json attributes;
};

/// Decoders: false + `error` is a client error (HTTP 400).
bool decode_summary_request(const nlohmann::json& body, SummaryRequest& out,
                            std::string& error);
bool decode_modules_request(const nlohmann::json& body, ModulesRequest& out,
                            std::string& error);

/// One route's answer: an HTTP status plus its JSON body. 200 carries the
/// documented shape (with `available:false` + `reason` when the question has
/// no answer for this subtree); 400 carries {"error": ...}.
struct Reply {
    int status{200};
    nlohmann::json body;
};

Reply build_summary(MasterIndex& indexer, const SummaryRequest& req);
Reply build_modules(MasterIndex& indexer, const ModulesRequest& req);

// -- Pure helpers (exposed for tests) ------------------------------------------

/// Normalizes a requested subtree to a '/'-separated path relative to
/// `project_root` ("" = the root itself). Absolute paths must lie under the
/// root; relative paths must not escape it. Lexical only — the subtree is
/// matched against index paths, not the disk.
bool normalize_subtree(std::string_view requested, std::string_view project_root,
                       std::string& rel, std::string& error);

/// True when root-relative `rel` is `subtree` or lies below it.
bool in_subtree(std::string_view rel, std::string_view subtree);

/// The module a root-relative DIRECTORY belongs to: `subtree` plus the first
/// `depth` directory segments below it; "." for the root itself. A directory
/// shallower than `depth` is its own module.
std::string module_path_for_dir(std::string_view dir, std::string_view subtree,
                                int depth);

}  // namespace insight_api
}  // namespace lci
