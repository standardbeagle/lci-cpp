#include <lci/mcp/handlers_context.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include <lci/core/portable.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/context_manifest_expander.h>
#include <lci/mcp/context_manifest_json.h>
#include <lci/mcp/context_manifest_loader.h>

namespace lci {
namespace mcp {

// -- Internal helpers ---------------------------------------------------------

namespace {

/// Resolves a manifest path against the project root and confines it there.
/// Returns the resolved absolute path, or empty when the input (absolute
/// path, `..` traversal, symlink) lands outside the project root — callers
/// answer with an error, never touch the filesystem outside the root.
std::string resolve_manifest_path(const std::string& relative_path,
                                   const std::string& project_root) {
    namespace fs = std::filesystem;
    if (relative_path.empty()) return {};

    std::error_code ec;
    auto root = fs::weakly_canonical(
        project_root.empty() ? fs::path(".") : fs::path(project_root), ec);
    if (ec || root.empty()) return {};

    fs::path candidate(relative_path);
    if (!candidate.is_absolute()) candidate = root / candidate;
    // weakly_canonical resolves `..`, `.`, and existing symlinks without
    // requiring the file to exist yet (save creates it).
    auto resolved = fs::weakly_canonical(candidate, ec);
    if (ec) return {};

    // Containment: resolved must equal root or live beneath it.
    auto root_str = root.generic_string();
    auto resolved_str = resolved.generic_string();
    if (resolved_str.size() <= root_str.size() ||
        resolved_str.compare(0, root_str.size(), root_str) != 0 ||
        resolved_str[root_str.size()] != '/') {
        return {};
    }
    return resolved.string();
}

/// Saves a manifest to a file atomically, through a fresh exclusive temp file
/// (see portable::write_file_atomically: a predictable `<path>.tmp` opened
/// with ofstream followed a planted symlink and overwrote its target).
std::string save_manifest_to_file(const ContextManifest& manifest,
                                   const std::string& file_path) {
    namespace fs = std::filesystem;

    auto dir = fs::path(file_path).parent_path();
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        return "failed to create directory: " + ec.message();
    }

    auto data = manifest_to_json(manifest);
    // Lossy dump: ref notes / tasks / file paths are caller- and
    // source-derived text that may hold non-UTF-8 bytes (e.g. 0x8A latin-1);
    // the strict default handler throws type_error.316 and fails the whole
    // save. Same rationale as dump_json_lossy (response.cpp), with indent.
    auto json_str = data.dump(2, ' ', /*ensure_ascii=*/false,
                              nlohmann::json::error_handler_t::replace);

    return portable::write_file_atomically(file_path, json_str, 0644);
}

/// Loads a manifest from a file. Fatal for top-level/parse problems; a
/// per-ref selector of the wrong type is isolated into `invalid_out` (the load
/// path) so it does not abort the whole manifest. Returns a fatal error only
/// when nothing at all could be parsed.
std::string load_manifest_from_file(const std::string& file_path,
                                    ContextManifest& out,
                                    std::vector<UnresolvedRef>& invalid_out) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
        return "file not found: " + file_path;
    }

    std::string content((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());

    nlohmann::json j;
    try {
        j = nlohmann::json::parse(content);
    } catch (const nlohmann::json::parse_error& e) {
        return std::string("invalid manifest JSON: ") + e.what();
    }

    auto err = manifest_from_json(j, out, invalid_out);
    if (!err.empty()) return err;
    if (out.refs.empty() && invalid_out.empty()) {
        return "manifest must have at least one reference";
    }
    return {};
}

/// Append-oriented loader: refuses any manifest it cannot round-trip losslessly
/// (a top-level parse problem, or any ref the shared parser isolated as
/// invalid). The caller's merge-and-overwrite path would otherwise silently
/// erase the isolated refs, so this contract is stricter than the three-arg
/// loader's per-ref isolation used on the load path. `validate_manifest` still
/// catches refs that survived parse but carry no honoured selector.
std::string load_manifest_from_file(const std::string& file_path,
                                    ContextManifest& out) {
    std::vector<UnresolvedRef> invalid;
    auto err = load_manifest_from_file(file_path, out, invalid);
    if (!err.empty()) return err;
    if (!invalid.empty()) {
        return "contains " + std::to_string(invalid.size()) +
               " unparseable reference(s) that an append would silently drop";
    }
    return validate_manifest(out);
}

/// The save-side refusal for an in-root target, or empty when it may be
/// written. Containment alone still let a save replace source or git state:
/// `.git/config` gained caller-chosen JSON and `main.go` was destroyed. A
/// save may create a new file or replace an existing manifest, nothing else.
std::string manifest_save_refusal(const std::string& full_path,
                                  const std::string& project_root) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto root = fs::weakly_canonical(
        project_root.empty() ? fs::path(".") : fs::path(project_root), ec);
    for (const auto& part : fs::path(full_path).lexically_relative(root)) {
        if (part == ".git") return "refusing to write under a .git directory";
    }
    if (fs::exists(full_path, ec) && !ec) {
        // The per-ref-tolerant loader: a manifest with a stale ref is still a
        // manifest a plain save may replace.
        ContextManifest existing;
        std::vector<UnresolvedRef> invalid;
        auto load_err = load_manifest_from_file(full_path, existing, invalid);
        if (!load_err.empty()) {
            return "refusing to replace an existing file that is not a "
                   "manifest: " + load_err;
        }
    }
    return {};
}

/// Filters refs by role inclusion/exclusion lists.
std::vector<ContextRef> filter_refs_by_role(
    const std::vector<ContextRef>& refs,
    const std::vector<std::string>& include,
    const std::vector<std::string>& exclude) {
    if (include.empty() && exclude.empty()) return refs;

    absl::flat_hash_set<std::string> include_set(include.begin(),
                                                  include.end());
    absl::flat_hash_set<std::string> exclude_set(exclude.begin(),
                                                  exclude.end());

    std::vector<ContextRef> filtered;
    filtered.reserve(refs.size());

    for (const auto& ref : refs) {
        if (!exclude.empty() && exclude_set.contains(ref.role)) continue;
        if (!include.empty() && !include_set.contains(ref.role)) continue;
        filtered.push_back(ref);
    }

    return filtered;
}

/// Parses a format string to FormatType.
FormatType parse_format(const std::string& fmt) {
    if (fmt == "signatures") return FormatType::Signatures;
    if (fmt == "outline") return FormatType::Outline;
    return FormatType::Full;
}

// -- Save handler -------------------------------------------------------------

ToolResult handle_context_save(const nlohmann::json& params,
                               MasterIndex& indexer,
                               const std::string& project_root) {
    // Extract refs
    if (!params.contains("refs") || !params["refs"].is_array() ||
        params["refs"].empty()) {
        return make_error_response(
            "context",
            "must provide 'refs' with at least one reference");
    }

    auto to_file = params.value("to_file", "");
    auto to_string_flag = params.value("to_string", false);

    if (to_file.empty() && !to_string_flag) {
        return make_error_response(
            "context",
            "must provide either 'to_file' or set 'to_string' to true");
    }

    // Build manifest. The save tool's input schema is {task, refs:[{f,s,l,
    // role,n,x}], ...} on the params object — the `refs` argument array is
    // the canonical input shape, distinct from a stored manifest body (which
    // uses the Go-shape `r` key and is parsed by manifest_from_json on load).
    // Parse the refs argument directly; ref keys are Go-shape compact
    // f/s/l{s,e}/n with verbose start/end/note tolerated for input ergonomics.
    ContextManifest manifest;
    manifest.task = params.value("task", "");
    manifest.project_root = project_root;
    // Parse each ref with explicit type checks. The refs argument is the
    // save tool's compact input shape {f, s, l{s,e}, role, n, x} (verbose
    // start/end/note tolerated for input ergonomics, like the load path).
    // A present-but-wrong-typed selector must fail the whole save with a
    // ref-indexed message rather than throw out of the handler: an append
    // that fails must leave the existing manifest file untouched, and an
    // uncaught nlohmann type_error would surface as a generic "Internal
    // error" (or abort the unit call) instead of an explicit rejection. A
    // selector-less ref (verbose-only, bare, or an all-empty ref) carries no
    // honoured f/s/l and is caught below by validate_manifest.
    const std::string prefix = "invalid manifest: ref[";
    for (size_t i = 0; i < params["refs"].size(); ++i) {
        const auto& rj = params["refs"][i];
        const std::string where = prefix + std::to_string(i) + "]";
        if (!rj.is_object()) {
            return make_error_response("context", where + " must be an object");
        }
        ContextRef r;
        auto read_str = [&](const char* k, std::string& dst) -> bool {
            if (!rj.contains(k)) return true;
            if (!rj[k].is_string()) {
                return false;
            }
            dst = rj[k].get<std::string>();
            return true;
        };
        if (!read_str("f", r.file) || !read_str("s", r.symbol) ||
            !read_str("role", r.role)) {
            return make_error_response(
                "context", where + " selector must be a string");
        }
        // note: compact `n` preferred, verbose `note` as input fallback
        // (matches the load-only aliasing in manifest_from_json).
        std::string note;
        if (!read_str("n", note) ||
            (note.empty() && !read_str("note", note))) {
            return make_error_response(
                "context", where + " note must be a string");
        }
        r.note = note;
        if (rj.contains("l")) {
            if (!rj["l"].is_object()) {
                return make_error_response(
                    "context", where + " line range must be an object");
            }
            const auto& lj = rj["l"];
            auto read_int = [&](const char* k, const char* vk,
                                int& dst) -> bool {
                const char* use = lj.contains(k) ? k
                              : (lj.contains(vk) ? vk : nullptr);
                if (!use) return true;
                if (!lj[use].is_number_integer()) return false;
                dst = lj[use].get<int>();
                return true;
            };
            LineRange lr;
            if (!read_int("s", "start", lr.start) ||
                !read_int("e", "end", lr.end)) {
                return make_error_response(
                    "context",
                    where + " line range bounds must be integers");
            }
            r.line_range = lr;
            r.has_line_range = true;
        }
        if (rj.contains("x") && rj["x"].is_array()) {
            for (const auto& x : rj["x"]) {
                if (x.is_string()) {
                    r.expansions.push_back(x.get<std::string>());
                }
            }
        }
        manifest.refs.push_back(std::move(r));
    }

    auto val_err = validate_manifest(manifest);
    if (!val_err.empty()) {
        return make_error_response("context", "invalid manifest: " + val_err);
    }

    // What the code is now, so that a load can tell which of it is still the
    // same. A ref that names no code yet is saved without.
    ExpansionEngine engine(indexer);
    for (ContextRef& ref : manifest.refs) {
        if (ref.symbol.empty() && !ref.has_line_range) continue;
        const auto now =
            engine.hydrate_reference(ref, FormatType::Full, project_root);
        if (now.error.empty() && now.reason == RefResolution::Resolved) {
            ref.body_hash = body_hash(now.ref.source);
        }
    }

    std::string save_path;
    if (!to_file.empty()) {
        save_path = resolve_manifest_path(to_file, project_root);
        if (save_path.empty()) {
            return make_error_response(
                "context",
                "'to_file' must resolve inside the project root: " + to_file);
        }
    }

    // Handle append mode
    bool append = params.value("append", false);
    if (append && !save_path.empty()) {
        ContextManifest existing;
        std::error_code ec;
        if (std::filesystem::exists(save_path, ec) && !ec) {
            // The file exists but cannot be parsed/validated: refuse the
            // append instead of silently overwriting the manifest with only
            // the new refs (a corrupt manifest is a user problem to surface,
            // not to destroy).
            auto load_err = load_manifest_from_file(save_path, existing);
            if (!load_err.empty()) {
                return make_error_response(
                    "context",
                    "cannot append: existing manifest is unreadable: " +
                        load_err);
            }
            // Merge: prepend existing refs
            existing.refs.insert(existing.refs.end(),
                                 manifest.refs.begin(),
                                 manifest.refs.end());
            if (manifest.task.empty()) {
                manifest.task = existing.task;
            }
            manifest.refs = std::move(existing.refs);
        }
        // A missing file is fine for append — it behaves like a fresh save.
    }

    auto stats = compute_manifest_stats(manifest);

    if (!save_path.empty()) {
        auto refusal = manifest_save_refusal(save_path, project_root);
        if (!refusal.empty()) {
            return make_error_response("context", refusal + ": " + to_file);
        }
        auto save_err = save_manifest_to_file(manifest, save_path);
        if (!save_err.empty()) {
            return make_error_response("context",
                                       "failed to save manifest: " + save_err);
        }

        nlohmann::json response;
        response["saved"] = to_file;
        response["stats"] = {{"ref_count", stats.ref_count},
                             {"file_count", stats.file_count},
                             {"total_lines", stats.total_lines}};
        response["ref_count"] = stats.ref_count;
        response["file_count"] = stats.file_count;
        return make_json_response(response);
    }

    // Return as string
    auto manifest_json = manifest_to_json(manifest);
    nlohmann::json response;
    // Lossy for the same reason as save_manifest_to_file: strict dump throws
    // type_error.316 on non-UTF-8 input bytes and fails the whole call.
    response["manifest"] =
        manifest_json.dump(2, ' ', /*ensure_ascii=*/false,
                           nlohmann::json::error_handler_t::replace);
    response["stats"] = {{"ref_count", stats.ref_count},
                         {"file_count", stats.file_count},
                         {"total_lines", stats.total_lines}};
    response["ref_count"] = stats.ref_count;
    response["file_count"] = stats.file_count;
    return make_json_response(response);
}

// -- Load handler -------------------------------------------------------------

ToolResult handle_context_load(const nlohmann::json& params,
                               MasterIndex& indexer,
                               const std::string& project_root,
                               const SideEffectAnalyzer* analyzer) {
    auto from_file = params.value("from_file", "");
    auto from_string = params.value("from_string", "");

    if (from_file.empty() && from_string.empty()) {
        return make_error_response(
            "context",
            "must provide either 'from_file' or 'from_string'");
    }

    auto format_str = params.value("format", "full");
    auto format = parse_format(format_str);

    // Load manifest. A per-ref selector of the wrong type is isolated into
    // invalid_refs (reported unresolved, reason invalid_ref) rather than
    // aborting the whole load; only top-level problems are fatal.
    ContextManifest manifest;
    std::vector<UnresolvedRef> invalid_refs;
    if (!from_file.empty()) {
        auto full_path = resolve_manifest_path(from_file, project_root);
        if (full_path.empty()) {
            return make_error_response(
                "context",
                "'from_file' must resolve inside the project root: " +
                    from_file);
        }
        auto err = load_manifest_from_file(full_path, manifest, invalid_refs);
        if (!err.empty()) {
            return make_error_response(
                "context", "failed to load manifest from file: " + err);
        }
    } else {
        nlohmann::json j;
        try {
            j = nlohmann::json::parse(from_string);
        } catch (const nlohmann::json::parse_error& e) {
            return make_error_response(
                "context",
                std::string("failed to parse manifest string: ") + e.what());
        }
        auto err = manifest_from_json(j, manifest, invalid_refs);
        if (!err.empty()) {
            return make_error_response(
                "context", "invalid manifest string: " + err);
        }
    }

    // Version gate: a well-formed manifest whose schema version is neither
    // empty (default 1.0) nor "1.0" cannot be hydrated. Report every stored
    // ref as structured unresolved with reason unsupported_version (original
    // selectors and roles preserved) rather than a bare prose error, and keep
    // a legacy warning for continuity.
    if (!manifest.version.empty() && manifest.version != "1.0") {
        HydratedContext fail;
        fail.task = manifest.task;
        for (const auto& r : manifest.refs) {
            UnresolvedRef u;
            u.file = r.file;
            u.symbol = r.symbol;
            u.role = r.role;
            u.note = r.note;
            u.lines = r.line_range;
            u.has_line_range = r.has_line_range;
            u.reason = RefResolution::UnsupportedVersion;
            fail.unresolved.push_back(std::move(u));
        }
        for (auto& u : invalid_refs) {
            u.reason = RefResolution::UnsupportedVersion;
            fail.unresolved.push_back(std::move(u));
        }
        fail.stats.unresolved_count = static_cast<int>(fail.unresolved.size());
        fail.warnings.push_back(
            "unsupported manifest version '" + manifest.version +
            "' (supported: 1.0)");
        return make_json_response(hydrated_context_to_json(fail));
    }

    // Check index availability
    if (indexer.is_indexing()) {
        return make_unavailable_response(
        "context", "index not available: indexing in progress", "retry shortly; the server is still starting or indexing");
    }

    // Parse filter/exclude
    std::vector<std::string> filter_roles;
    std::vector<std::string> exclude_roles;
    if (params.contains("filter") && params["filter"].is_array()) {
        for (const auto& f : params["filter"]) {
            if (f.is_string()) filter_roles.push_back(f.get<std::string>());
        }
    }
    if (params.contains("exclude") && params["exclude"].is_array()) {
        for (const auto& e : params["exclude"]) {
            if (e.is_string()) exclude_roles.push_back(e.get<std::string>());
        }
    }

    manifest.refs =
        filter_refs_by_role(manifest.refs, filter_roles, exclude_roles);

    return hydrate_manifest(manifest, std::move(invalid_refs), format,
                            params.value("max_tokens", 0), indexer,
                            project_root, analyzer);
}

}  // namespace

// -- handle_context -----------------------------------------------------------

ToolResult handle_context(const nlohmann::json& params,
                          MasterIndex& indexer,
                          const std::string& project_root,
                          const SideEffectAnalyzer* analyzer) {
    auto operation = params.value("operation", "");

    if (operation == "save") {
        return handle_context_save(params, indexer, project_root);
    }
    if (operation == "load") {
        return handle_context_load(params, indexer, project_root, analyzer);
    }

    return make_error_response(
        "context",
        "invalid operation: " + operation + " (must be 'save' or 'load')");
}

// -- register_context_handlers ------------------------------------------------

void register_context_handlers(McpServer& server, MasterIndex* indexer,
                               const SideEffectAnalyzer* analyzer) {
    // Registers the "context" tool (definition + real handler) — the sole
    // registration of this tool now that the stub registrar is gone.
    auto root = server.project_root();

    // Build context tool definition. The `refs` property has a complex
    // nested-object items schema for Go parity (jsonschema-go emits the full
    // ref struct schema with f/l/note/role/s/x fields). All other properties
    // are flat. Per-property key order inside refs.items.properties is
    // alphabetical (matches Go map iteration).
    ToolDefinition ctx_def;
    ctx_def.name = "context";
    ctx_def.description =
        "🎯 Capture and hydrate code context manifests for efficient agent "
        "handoff. Save compact symbol references (2-5KB manifest), load to "
        "get instant full context with source code + call graphs. "
        "Eliminates redundant exploration across agent sessions. "
        "Operations: 'save' to create manifest, 'load' to hydrate. See "
        "'info context'.";

    ctx_def.properties = {
        {"operation", "string",
         "Operation: 'save' to create manifest, 'load' to hydrate context",
         "", {}},
        {"refs", "array", "Code references to save (for 'save' operation)",
         "", {}},  // items_schema_override set below
        {"task", "string", "Task description/directive (free-form text)", "",
         {}},
        {"to_file", "string",
         "Write manifest to file path (relative to project root)", "", {}},
        {"to_string", "boolean",
         "Return manifest as JSON string instead of writing to file", "",
         {}},
        {"append", "boolean", "Append to existing manifest (default: false)",
         "", {}},
        {"from_file", "string",
         "Load manifest from file path (for 'load' operation)", "", {}},
        {"from_string", "string",
         "Load manifest from inline JSON string", "", {}},
        {"format", "string",
         "Output format: 'full' (default), 'signatures', 'outline'", "", {}},
        {"filter", "array",
         "Only include these roles (e.g., ['modify', 'contract'])",
         "string", {}},
        {"exclude", "array", "Exclude these roles", "string", {}},
        {"max_tokens", "integer",
         "Approximate token limit for hydrated context (0 = no limit)", "",
         {}},
    };

    // Set the nested-object items schema for `refs`. Property keys inside
    // items.properties emit alphabetically; per-property keys emit type
    // then description (matches Go jsonschema-go Property struct order).
    // Use ordered_json so insertion order is preserved on dump.
    nlohmann::ordered_json refs_items;
    refs_items["properties"] = nlohmann::ordered_json::object();
    {
        auto& props = refs_items["properties"];

        nlohmann::ordered_json f;
        f["type"] = "string";
        f["description"] = "File path (required)";
        props["f"] = std::move(f);

        nlohmann::ordered_json l;
        l["properties"] = nlohmann::ordered_json::object();
        {
            nlohmann::ordered_json end_p;
            end_p["type"] = "integer";
            end_p["description"] = "End line (1-indexed)";
            l["properties"]["e"] = std::move(end_p);

            nlohmann::ordered_json start_p;
            start_p["type"] = "integer";
            start_p["description"] = "Start line (1-indexed)";
            l["properties"]["s"] = std::move(start_p);
        }
        l["type"] = "object";
        l["description"] = "Line range {s, e} (optional)";
        props["l"] = std::move(l);

        nlohmann::ordered_json note;
        note["type"] = "string";
        note["description"] = "Architect annotation (free-form text)";
        props["n"] = std::move(note);

        nlohmann::ordered_json role;
        role["type"] = "string";
        role["description"] =
            "Semantic role: 'modify', 'contract', 'pattern', 'boundary'";
        props["role"] = std::move(role);

        nlohmann::ordered_json s;
        s["type"] = "string";
        s["description"] = "Symbol name (optional)";
        props["s"] = std::move(s);

        nlohmann::ordered_json x;
        x["type"] = "array";
        x["description"] =
            "Expansion directives: 'callers', 'callees:2' (with purity "
            "info), 'implementations', 'tests', etc.";
        x["items"] = nlohmann::ordered_json::object();
        x["items"]["type"] = "string";
        props["x"] = std::move(x);
    }
    refs_items["required"] = nlohmann::ordered_json::array();
    refs_items["required"].push_back("f");
    refs_items["type"] = "object";
    // Find refs property and attach the override. Convert ordered_json to
    // nlohmann::json for storage; serialization back through ordered_json
    // in build_input_schema_ordered() preserves the order via dump+parse.
    for (auto& prop : ctx_def.properties) {
        if (prop.name == "refs") {
            prop.items_schema_override =
                nlohmann::json::parse(refs_items.dump());
            break;
        }
    }

    ctx_def.required = {"operation"};

    server.add_tool(
        std::move(ctx_def),
        [indexer, root, analyzer](const nlohmann::json& p) -> ToolResult {
            if (!indexer) {
                return make_unavailable_response("context", "index not available",
                                                 "retry shortly; the server is still starting or indexing");
            }
            return handle_context(p, *indexer, root, analyzer);
        }
        // exclusive (default): save/append write manifest files (read-modify-
        // write on append); not a read-only tool.
    );
}

}  // namespace mcp
}  // namespace lci
