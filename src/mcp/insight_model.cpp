#include <lci/mcp/insight_model.h>

#include <algorithm>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>

namespace lci {
namespace mcp {
namespace insight {

namespace {

// First path segment of a repo-relative path — the directory a reader would
// name ("benchmarks", "tests"). Root-level files report "." so they are never
// silently dropped from the enumeration.
std::string top_dir_of(std::string_view path, std::string_view root) {
    std::string_view rel = path;
    if (!root.empty() && rel.rfind(root, 0) == 0) {
        rel.remove_prefix(root.size());
        while (!rel.empty() && rel.front() == '/') rel.remove_prefix(1);
    }
    auto slash = rel.find('/');
    if (slash == std::string_view::npos) return ".";
    return std::string(rel.substr(0, slash));
}

}  // namespace

// -- Attribute scope ----------------------------------------------------------

bool parse_attribute_scope(const nlohmann::json& params,
                           const PathAttrRegistry& registry,
                           AttributeScope& out, std::string& error) {
    out.allowed.assign(static_cast<size_t>(registry.size()), false);

    auto allow_named = [&](const std::string& name) {
        PathAttrId id{};
        if (!registry.find(name, id)) {
            std::string known;
            for (int i = 0; i < registry.size(); ++i) {
                if (!known.empty()) known += ", ";
                known += std::string(registry.name(static_cast<PathAttrId>(i)));
            }
            error = "unknown attribute '" + name + "' (this project has: " +
                    known + ")";
            return false;
        }
        out.allowed[static_cast<size_t>(id)] = true;
        return true;
    };

    if (!params.is_object()) {
        for (PathAttrId id : registry.with_capability(Capability::Analysis)) {
            out.allowed[static_cast<size_t>(id)] = true;
        }
        out.label = "shipping";
        return true;
    }
    auto it = params.find("attributes");
    if (it == params.end() || it->is_null()) {
        for (PathAttrId id : registry.with_capability(Capability::Analysis)) {
            out.allowed[static_cast<size_t>(id)] = true;
        }
        out.label = "shipping";
        return true;
    }
    if (it->is_string()) {
        std::string value = it->get<std::string>();
        if (value == "shipping") {
            for (PathAttrId id :
                 registry.with_capability(Capability::Analysis)) {
                out.allowed[static_cast<size_t>(id)] = true;
            }
            out.label = "shipping";
            return true;
        }
        if (value == "all") {
            out.allowed.assign(out.allowed.size(), true);
            out.label = "all";
            return true;
        }
        if (!allow_named(value)) return false;
        out.label = value;
        return true;
    }
    if (it->is_array()) {
        std::vector<std::string> names;
        for (const auto& entry : *it) {
            if (!entry.is_string()) {
                error = "attributes list entries must be attribute names";
                return false;
            }
            names.push_back(entry.get<std::string>());
        }
        if (names.empty()) {
            error = "attributes list is empty; omit it for shipping code";
            return false;
        }
        for (const auto& n : names) {
            if (!allow_named(n)) return false;
        }
        out.label.clear();
        for (const auto& n : names) {
            if (!out.label.empty()) out.label += ",";
            out.label += n;
        }
        return true;
    }
    error = "attributes must be \"shipping\", \"all\", an attribute name, or "
            "a list of attribute names";
    return false;
}

std::vector<IndexedFile> indexed_files_by_path(const MasterIndex& indexer) {
    std::vector<IndexedFile> files;
    for (auto fid : indexer.get_all_file_ids()) {
        auto path = indexer.get_file_path(fid);
        if (path.empty()) continue;
        files.push_back({std::move(path), fid});
    }
    std::sort(files.begin(), files.end(),
              [](const IndexedFile& a, const IndexedFile& b) {
                  return a.path < b.path;
              });
    return files;
}

GatheredCorpus gather_file_symbol_data(
    MasterIndex& indexer, const AttributeScope& scope,
    const std::function<bool(std::string_view)>& include_path) {
    GatheredCorpus corpus;
    const auto& registry = indexer.attr_registry();
    corpus.excluded.resize(static_cast<size_t>(registry.size()));
    const std::string& root = indexer.config().project.root;
    auto& ref = indexer.ref_tracker();
    auto rt_snap = ref.pin();
    auto file_snap = indexer.load_snapshot();
    for (auto& [path, fid] : indexed_files_by_path(indexer)) {
        auto syms = rt_snap->get_file_enhanced_symbols(fid);
        if (syms.empty()) continue;
        if (include_path && !include_path(path)) continue;
        PathAttrId attr = file_snap->attr_of(fid);
        if (!scope.allows(attr)) {
            auto& bucket = corpus.excluded[static_cast<size_t>(attr)];
            ++bucket.files;
            ++bucket.dirs[top_dir_of(path, root)];
            continue;
        }
        FileSymbolData fsd;
        fsd.path = std::move(path);
        fsd.owner = rt_snap;
        fsd.symbols.reserve(syms.size());
        for (const auto& sym : syms) {
            // The function is counted where its body is.
            if (!sym->symbol.is_prototype()) fsd.symbols.push_back(sym.get());
        }
        if (fsd.symbols.empty()) continue;
        corpus.analyzed.push_back(std::move(fsd));
    }
    return corpus;
}

// -- SUMMARY census -----------------------------------------------------------

SummaryCensus compute_summary_census(
    const std::vector<FileSymbolData>& files,
    const std::vector<std::string>& file_paths, std::string_view project_root,
    int file_count, int symbol_count,
    const std::function<int64_t(const FileSymbolData&)>& loc_of) {
    SummaryCensus c;
    c.file_count = file_count;
    c.analyzed = static_cast<int>(files.size());
    c.symbol_count = symbol_count;

    absl::flat_hash_set<std::string> dirs;
    // D4 census parity: dirs/depth walk the FULL indexed path set (not just
    // symbol-bearing files) and count root + every ancestor directory — the
    // same census build_structure reports, so SUMMARY dirs= and STRUCTURE
    // dirs= agree. The old parent-dir-only count over symbol-bearing files
    // understated (chi: 18 vs 21).
    for (const auto& path : file_paths) {
        if (path.empty()) continue;
        std::string rel = path;
        if (!project_root.empty() && rel.rfind(project_root, 0) == 0) {
            rel = rel.substr(project_root.size());
            while (!rel.empty() && rel.front() == '/') rel.erase(0, 1);
        }
        int depth = 0;
        for (char ch : rel) if (ch == '/') ++depth;
        if (depth > c.depth) c.depth = depth;
        dirs.insert(".");
        for (size_t pos = rel.find('/'); pos != std::string::npos;
             pos = rel.find('/', pos + 1)) {
            dirs.insert(rel.substr(0, pos));
        }
    }
    c.dirs = static_cast<int>(dirs.size());

    // Language name comes from the centralized extension table
    // (language_map.h); files with no canonical language are not counted.
    absl::flat_hash_map<std::string, LanguageCount> langs;
    for (const auto& f : files) {
        LangId id = language_info_for_path(f.path).language;
        if (id == LangId::Unknown) continue;
        std::string name(to_string(id));
        auto& lc = langs[name];
        lc.name = name;
        ++lc.files;
        if (loc_of) lc.loc += loc_of(f);
    }
    c.languages.reserve(langs.size());
    for (auto& [name, lc] : langs) c.languages.push_back(std::move(lc));
    std::sort(c.languages.begin(), c.languages.end(),
              [](const LanguageCount& a, const LanguageCount& b) {
                  if (a.files != b.files) return a.files > b.files;
                  return a.name < b.name;
              });
    return c;
}

// -- ENTRY POINTS ranking -----------------------------------------------------

RankedEntryPoints rank_entry_points(const EntryPointsList& ep) {
    RankedEntryPoints r;
    r.confidence = ep.confidence;
    // The public surface (exported api, library-aware ranked) leads; main()
    // binaries move to a separate list so demo/example mains stop eating the
    // api slots (a library's front door is its exports).
    for (const auto& e : ep.main_functions) {
        // Certification-round exclusions: a Go internal/ package can never
        // be an external entry point, and a bodiless declaration (an
        // abstract method / interface stub, location line == end) is a
        // duplicate of its concrete implementation.
        if (e.type != "main" &&
            (e.location.find("/internal/") != std::string::npos ||
             e.location.rfind("internal/", 0) == 0))
            continue;
        (e.type == "main" ? r.mains : r.apis).push_back(&e);
    }
    // Trivially-named exports (a bare `Add`, `Get`, `Run` — C# minimal-API
    // lambdas and interface boilerplate) tell an agent nothing about the
    // codebase's front door; keep them but seat distinctive names first.
    auto is_trivial_name = [](const std::string& n) {
        static const absl::flat_hash_set<std::string> kTrivial = {
            "add",    "get",   "set",    "run",   "new",    "do",
            "open",   "close", "read",   "write", "init",   "start",
            "stop",   "create", "delete", "update", "list",  "find",
            "save",   "load",  "send",   "call",  "next",   "parse",
            "check",  "make",  "map",    "ok",    "handle", "exec",
            "apply",  "index", "count",  "main",  "equals", "tostring",
            "gethashcode", "string", "error", "invoke", "invokeasync"};
        // One- and two-character names (HTML helpers `H`, `U`) say even less.
        if (n.size() <= 2) return true;
        std::string low;
        low.reserve(n.size());
        for (char ch : n) low += static_cast<char>(std::tolower(
            static_cast<unsigned char>(ch)));
        return kTrivial.contains(low);
    };
    // Pinned entries (annotated / framework signature) are authoritative:
    // they keep their seats even when trivially named (guzzle's get/post
    // verbs ARE its front door).
    std::stable_partition(r.apis.begin(), r.apis.end(),
                          [&](const EntryPointDef* e) {
                              return e->pinned || !is_trivial_name(e->name);
                          });
    return r;
}

}  // namespace insight
}  // namespace mcp
}  // namespace lci
