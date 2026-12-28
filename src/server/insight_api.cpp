#include <lci/server/insight_api.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <tuple>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include <lci/analysis/codebase_intelligence.h>
#include <lci/analysis/entry_signatures.h>
#include <lci/core/file_content_store.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>
#include <lci/mcp/insight_model.h>
#include <lci/symbol.h>

namespace lci {
namespace insight_api {

namespace {

using mcp::insight::AttributeScope;
using mcp::insight::GatheredCorpus;

std::string slashes(std::string_view s) {
    std::string out(s);
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

std::string trimmed_root(std::string_view project_root) {
    std::string root = slashes(project_root);
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    return root;
}

/// Index path -> root-relative '/' path. A path outside the root is returned
/// with separators normalized (it can never match a subtree).
std::string rel_of(std::string_view path, std::string_view root) {
    std::string p = slashes(path);
    if (!root.empty() && p.size() > root.size() &&
        p.compare(0, root.size(), root) == 0 && p[root.size()] == '/') {
        return p.substr(root.size() + 1);
    }
    return p;
}

std::string dir_of(std::string_view rel) {
    auto slash = rel.rfind('/');
    if (slash == std::string_view::npos) return "";
    return std::string(rel.substr(0, slash));
}

std::string display_path(const std::string& rel) {
    return rel.empty() ? "." : rel;
}

std::string module_name(const std::string& module_path) {
    if (module_path == ".") return "(root)";
    auto slash = module_path.rfind('/');
    return slash == std::string::npos ? module_path
                                      : module_path.substr(slash + 1);
}

FileID file_id_of(const FileSymbolData& f) {
    return f.symbols.empty() ? FileID{} : f.symbols.front()->symbol.file_id;
}

Reply bad_request(std::string message) {
    Reply r;
    r.status = 400;
    r.body = nlohmann::json{{"error", std::move(message)}};
    return r;
}

bool decode_int(const nlohmann::json& body, const char* key, int lo, int hi,
                int& out, std::string& error) {
    auto it = body.find(key);
    if (it == body.end() || it->is_null()) return true;
    if (!it->is_number_integer()) {
        error = std::string(key) + " must be an integer";
        return false;
    }
    long long v = it->get<long long>();
    if (v < lo || v > hi) {
        error = std::string(key) + " must be from " + std::to_string(lo) +
                " to " + std::to_string(hi) + ", got " + std::to_string(v);
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

bool decode_common(const nlohmann::json& body, std::string& path,
                   nlohmann::json& attributes, std::string& error) {
    if (!body.is_null() && !body.is_object()) {
        error = "request body must be a JSON object";
        return false;
    }
    if (body.is_null()) return true;
    auto it = body.find("path");
    if (it != body.end() && !it->is_null()) {
        if (!it->is_string()) {
            error = "path must be a string";
            return false;
        }
        path = it->get<std::string>();
    }
    auto at = body.find("attributes");
    if (at != body.end()) attributes = *at;
    return true;
}

/// Everything both routes need before they diverge: the normalized subtree,
/// the attribute scope, and the analyzed corpus under it.
struct Prepared {
    std::string root;     // project root, '/' separators, no trailing '/'
    std::string subtree;  // root-relative, "" = root
    AttributeScope scope;
    GatheredCorpus corpus;
    int indexed_files{};  // every indexed file under the subtree
};

bool prepare(MasterIndex& indexer, const std::string& path,
             const nlohmann::json& attributes, Prepared& p,
             std::string& error) {
    p.root = trimmed_root(indexer.config().project.root);
    if (!normalize_subtree(path, p.root, p.subtree, error)) return false;
    nlohmann::json params = nlohmann::json::object();
    if (!attributes.is_null()) params["attributes"] = attributes;
    if (!mcp::insight::parse_attribute_scope(params, indexer.attr_registry(),
                                             p.scope, error)) {
        return false;
    }
    const std::string subtree = p.subtree;
    const std::string root = p.root;
    auto under = [&](std::string_view index_path) {
        return in_subtree(rel_of(index_path, root), subtree);
    };
    p.corpus = mcp::insight::gather_file_symbol_data(indexer, p.scope, under);
    for (auto fid : indexer.get_all_file_ids()) {
        auto ip = indexer.get_file_path(fid);
        if (!ip.empty() && under(ip)) ++p.indexed_files;
    }
    // Deterministic file order for everything downstream (the index's own
    // id order is stable, but path order is the documented one).
    std::sort(p.corpus.analyzed.begin(), p.corpus.analyzed.end(),
              [](const FileSymbolData& a, const FileSymbolData& b) {
                  return a.path < b.path;
              });
    return true;
}

nlohmann::json excluded_json(const GatheredCorpus& corpus,
                             const PathAttrRegistry& registry) {
    std::vector<std::pair<std::string, int>> rows;
    for (size_t i = 0; i < corpus.excluded.size(); ++i) {
        if (corpus.excluded[i].files == 0) continue;
        rows.emplace_back(std::string(registry.name(static_cast<PathAttrId>(i))),
                          corpus.excluded[i].files);
    }
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& [name, files] : rows) {
        arr.push_back({{"attribute", name}, {"files", files}});
    }
    return arr;
}

nlohmann::json unavailable(const Prepared& p, const PathAttrRegistry& registry) {
    nlohmann::json body;
    body["available"] = false;
    body["root"] = p.root;
    body["path"] = display_path(p.subtree);
    body["attributes"] = p.scope.label;
    std::string where = p.subtree.empty() ? "the project root"
                                          : "'" + p.subtree + "'";
    if (p.indexed_files == 0) {
        body["reason"] = "no indexed files under " + where;
    } else if (p.corpus.excluded_total() > 0) {
        body["reason"] = "no analyzable source files under " + where + " (" +
                         std::to_string(p.corpus.excluded_total()) +
                         " excluded by attributes '" + p.scope.label + "')";
    } else {
        body["reason"] = "no files with symbols under " + where;
    }
    body["excluded"] = excluded_json(p.corpus, registry);
    return body;
}

bool is_key_symbol_type(SymbolType t) {
    switch (t) {
        case SymbolType::Function:
        case SymbolType::Method:
        case SymbolType::Class:
        case SymbolType::Struct:
        case SymbolType::Interface:
        case SymbolType::Type:
        case SymbolType::Enum:
        case SymbolType::Record:
            return true;
        default:
            return false;
    }
}

/// Per-module aggregation shared by /summary's modules[] and /modules' nodes.
struct ModuleAgg {
    std::string path;  // "." for the root
    int files{};
    int symbols{};
    int64_t loc{};
    std::map<std::string, int> languages;  // ordered: deterministic ties
    std::vector<const EnhancedSymbol*> members;

    std::string dominant_language() const {
        std::string best;
        int best_n = 0;
        for (const auto& [name, n] : languages) {
            if (n > best_n) {
                best = name;
                best_n = n;
            }
        }
        return best;
    }
};

int64_t line_count(MasterIndex& indexer, const FileSymbolData& f) {
    int n = indexer.file_content_store().get_line_count(file_id_of(f));
    return n > 0 ? n : 0;
}

/// Groups the analyzed files into modules. `module_of_file` receives the
/// module path of each file, parallel to corpus.analyzed.
std::vector<ModuleAgg> group_modules(MasterIndex& indexer, const Prepared& p,
                                     int depth,
                                     std::vector<std::string>* module_of_file) {
    std::map<std::string, ModuleAgg> by_path;
    if (module_of_file) module_of_file->clear();
    for (const auto& f : p.corpus.analyzed) {
        std::string rel = rel_of(f.path, p.root);
        std::string mod = module_path_for_dir(dir_of(rel), p.subtree, depth);
        auto& agg = by_path[mod];
        agg.path = mod;
        ++agg.files;
        agg.symbols += static_cast<int>(f.symbols.size());
        agg.loc += line_count(indexer, f);
        LangId id = language_info_for_path(f.path).language;
        if (id != LangId::Unknown) ++agg.languages[std::string(to_string(id))];
        for (const auto* s : f.symbols) agg.members.push_back(s);
        if (module_of_file) module_of_file->push_back(mod);
    }
    std::vector<ModuleAgg> out;
    out.reserve(by_path.size());
    for (auto& [_, agg] : by_path) out.push_back(std::move(agg));
    return out;  // sorted by path (std::map order)
}

std::vector<std::string> key_symbols(const ModuleAgg& m, size_t n) {
    struct Cand {
        const EnhancedSymbol* sym;
        double score;
    };
    std::vector<Cand> cands;
    for (const auto* s : m.members) {
        if (!is_key_symbol_type(s->symbol.type)) continue;
        cands.push_back(
            {s, CodebaseIntelligenceEngine::calculate_importance_score(*s)});
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.sym->is_exported != b.sym->is_exported) return a.sym->is_exported;
        return a.sym->symbol.name < b.sym->symbol.name;
    });
    std::vector<std::string> names;
    for (const auto& c : cands) {
        if (names.size() >= n) break;
        if (std::find(names.begin(), names.end(), c.sym->symbol.name) !=
            names.end())
            continue;
        names.push_back(c.sym->symbol.name);
    }
    return names;
}

std::string module_summary(const ModuleAgg& m) {
    // "9 cpp files, 210 symbols; key: A, B" for a one-language module;
    // "4 files (cpp, go, python, rust), 6 symbols; ..." when mixed, so a
    // dominant-language tie never reads as "4 cpp files".
    std::ostringstream s;
    if (m.languages.size() == 1) {
        s << m.files << " " << m.languages.begin()->first << " file"
          << (m.files == 1 ? "" : "s");
    } else {
        s << m.files << " file" << (m.files == 1 ? "" : "s");
        if (!m.languages.empty()) {
            std::vector<std::pair<std::string, int>> langs(m.languages.begin(),
                                                           m.languages.end());
            std::stable_sort(langs.begin(), langs.end(),
                             [](const auto& a, const auto& b) {
                                 return a.second > b.second;
                             });
            s << " (";
            for (size_t i = 0; i < langs.size(); ++i)
                s << (i ? ", " : "") << langs[i].first;
            s << ")";
        }
    }
    s << ", " << m.symbols << " symbol" << (m.symbols == 1 ? "" : "s");
    auto keys = key_symbols(m, 3);
    if (!keys.empty()) {
        s << "; key: ";
        for (size_t i = 0; i < keys.size(); ++i) s << (i ? ", " : "") << keys[i];
    }
    return s.str();
}

/// "path:line" (possibly absolute) -> root-relative path + line.
void split_location(const std::string& location, const std::string& root,
                    std::string& path, int& line) {
    line = 0;
    std::string loc = location;
    auto colon = loc.rfind(':');
    if (colon != std::string::npos && colon + 1 < loc.size() &&
        std::all_of(loc.begin() + static_cast<long>(colon) + 1, loc.end(),
                    [](unsigned char c) { return std::isdigit(c) != 0; })) {
        line = std::stoi(loc.substr(colon + 1));
        loc.resize(colon);
    }
    path = rel_of(loc, root);
}

std::string plural(int64_t n, const char* word) {
    return std::to_string(n) + " " + word + (n == 1 ? "" : "s");
}

}  // namespace

// -- Pure helpers -------------------------------------------------------------

bool normalize_subtree(std::string_view requested,
                       std::string_view project_root, std::string& rel,
                       std::string& error) {
    rel.clear();
    std::string p = slashes(requested);
    std::string root = trimmed_root(project_root);
    const bool absolute =
        (!p.empty() && p.front() == '/') ||
        (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) &&
         p[1] == ':');
    if (absolute) {
        std::string q = p;
        while (q.size() > 1 && q.back() == '/') q.pop_back();
        if (q == root) {
            p.clear();
        } else if (!root.empty() && q.size() > root.size() &&
                   q.compare(0, root.size(), root) == 0 &&
                   (q[root.size()] == '/' || root == "/")) {
            p = q.substr(root == "/" ? 1 : root.size() + 1);
        } else {
            error = "path is outside the project root";
            return false;
        }
    }
    std::vector<std::string> segs;
    size_t start = 0;
    while (start <= p.size()) {
        size_t end = p.find('/', start);
        if (end == std::string::npos) end = p.size();
        std::string seg = p.substr(start, end - start);
        if (seg == "..") {
            error = "path must not contain '..'";
            return false;
        }
        if (!seg.empty() && seg != ".") segs.push_back(std::move(seg));
        start = end + 1;
    }
    for (const auto& s : segs) {
        if (!rel.empty()) rel += '/';
        rel += s;
    }
    return true;
}

bool in_subtree(std::string_view rel, std::string_view subtree) {
    if (subtree.empty()) return true;
    if (rel.size() < subtree.size()) return false;
    if (rel.compare(0, subtree.size(), subtree) != 0) return false;
    return rel.size() == subtree.size() || rel[subtree.size()] == '/';
}

std::string module_path_for_dir(std::string_view dir, std::string_view subtree,
                                int depth) {
    std::string_view below = dir;
    if (!subtree.empty() && in_subtree(dir, subtree)) {
        below.remove_prefix(subtree.size());
        while (!below.empty() && below.front() == '/') below.remove_prefix(1);
    }
    std::string out(subtree);
    int taken = 0;
    size_t start = 0;
    while (taken < depth && start < below.size()) {
        size_t end = below.find('/', start);
        if (end == std::string_view::npos) end = below.size();
        if (!out.empty()) out += '/';
        out.append(below.substr(start, end - start));
        ++taken;
        start = end + 1;
    }
    return out.empty() ? "." : out;
}

// -- Decoders -----------------------------------------------------------------

bool decode_summary_request(const nlohmann::json& body, SummaryRequest& out,
                            std::string& error) {
    if (!decode_common(body, out.path, out.attributes, error)) return false;
    if (body.is_null()) return true;
    return decode_int(body, "depth", kMinDepth, kMaxDepth, out.depth, error) &&
           decode_int(body, "maxModules", 1, kMaxSummaryModules,
                      out.max_modules, error);
}

bool decode_modules_request(const nlohmann::json& body, ModulesRequest& out,
                            std::string& error) {
    if (!decode_common(body, out.path, out.attributes, error)) return false;
    if (body.is_null()) return true;
    if (!decode_int(body, "depth", kMinDepth, kMaxDepth, out.depth, error))
        return false;
    auto it = body.find("kinds");
    if (it != body.end() && !it->is_null()) {
        if (!it->is_array() || it->empty()) {
            error = "kinds must be a non-empty list of \"import\" and/or "
                    "\"call\"";
            return false;
        }
        out.imports = false;
        out.calls = false;
        for (const auto& k : *it) {
            if (k.is_string() && k.get<std::string>() == "import") {
                out.imports = true;
            } else if (k.is_string() && k.get<std::string>() == "call") {
                out.calls = true;
            } else {
                error = "unknown edge kind " + k.dump() +
                        " (expected \"import\" or \"call\")";
                return false;
            }
        }
    }
    return true;
}

// -- POST /summary ------------------------------------------------------------

Reply build_summary(MasterIndex& indexer, const SummaryRequest& req) {
    Prepared p;
    std::string error;
    if (!prepare(indexer, req.path, req.attributes, p, error))
        return bad_request(error);
    const auto& registry = indexer.attr_registry();
    Reply reply;
    if (p.corpus.analyzed.empty()) {
        reply.body = unavailable(p, registry);
        return reply;
    }

    const auto& files = p.corpus.analyzed;
    int symbols = 0;
    int64_t loc = 0;
    for (const auto& f : files) {
        symbols += static_cast<int>(f.symbols.size());
        loc += line_count(indexer, f);
    }
    std::vector<std::string> file_paths;  // census dirs/depth are not emitted
    auto census = mcp::insight::compute_summary_census(
        files, file_paths, p.root, p.indexed_files, symbols,
        [&indexer](const FileSymbolData& f) { return line_count(indexer, f); });

    // Entry points: the same engine pass and display ranking code_insight
    // uses. The HTTP server has no SemanticAnnotator (it lives in the MCP
    // runtime), so @lci:entry comments are not consulted here; config pins
    // and framework signatures are.
    CodebaseIntelligenceParams ci;
    ci.mode = "overview";
    ci.include.entry_points = true;
    {
        auto hints = analysis::resolve_entry_hints(
            indexer.config().insight, indexer.config().project.root, nullptr);
        ci.entry_point_pins = std::move(hints.pins);
        ci.entry_point_confidence = std::move(hints.confidence);
    }
    CodebaseIntelligenceEngine engine(&registry);
    auto result = engine.analyze(ci, files, static_cast<int>(files.size()),
                                 symbols);
    nlohmann::json entry_points = nlohmann::json::array();
    std::string confidence = ci.entry_point_confidence;
    std::vector<std::string> entry_names;
    if (result.ok() && result.response.entry_points) {
        auto ranked =
            mcp::insight::rank_entry_points(*result.response.entry_points);
        confidence = ranked.confidence;
        auto add = [&](const EntryPointDef* e, const char* kind) {
            std::string path;
            int line = 0;
            split_location(e->location, p.root, path, line);
            entry_points.push_back({{"name", e->name},
                                    {"path", path},
                                    {"line", line},
                                    {"kind", kind}});
            if (entry_names.size() < 3 &&
                std::find(entry_names.begin(), entry_names.end(), e->name) ==
                    entry_names.end())
                entry_names.push_back(e->name);
        };
        for (size_t i = 0;
             i < std::min(ranked.apis.size(), mcp::insight::kShownApiEntryPoints);
             ++i)
            add(ranked.apis[i], "api");
        for (size_t i = 0; i < std::min(ranked.mains.size(),
                                        mcp::insight::kShownBinaryEntryPoints);
             ++i)
            add(ranked.mains[i], "main");
    }

    auto modules = group_modules(indexer, p, req.depth, nullptr);
    const int module_count = static_cast<int>(modules.size());
    std::stable_sort(modules.begin(), modules.end(),
                     [](const ModuleAgg& a, const ModuleAgg& b) {
                         if (a.files != b.files) return a.files > b.files;
                         return a.path < b.path;
                     });
    if (modules.size() > static_cast<size_t>(req.max_modules))
        modules.resize(static_cast<size_t>(req.max_modules));
    nlohmann::json modules_json = nlohmann::json::array();
    for (const auto& m : modules) {
        modules_json.push_back({{"path", m.path},
                                {"name", module_name(m.path)},
                                {"language", m.dominant_language()},
                                {"files", m.files},
                                {"symbols", m.symbols},
                                {"loc", m.loc},
                                {"summary", module_summary(m)}});
    }

    nlohmann::json languages = nlohmann::json::array();
    for (const auto& l : census.languages) {
        languages.push_back(
            {{"name", l.name}, {"files", l.files}, {"loc", l.loc}});
    }

    // Prose: one paragraph a person (or a model's context window) can read
    // without the numbers above. Built only from the fields above.
    std::ostringstream text;
    {
        std::string root_name = p.root;
        auto slash = root_name.rfind('/');
        if (slash != std::string::npos && slash + 1 < root_name.size())
            root_name = root_name.substr(slash + 1);
        text << (p.subtree.empty() ? root_name
                                   : p.subtree + " (in " + root_name + ")")
             << ": " << plural(static_cast<int64_t>(files.size()), "file")
             << ", " << plural(symbols, "symbol") << ", "
             << plural(loc, "line") << ".";
        if (!census.languages.empty()) {
            text << " Languages: ";
            size_t shown = std::min<size_t>(census.languages.size(), 4);
            for (size_t i = 0; i < shown; ++i) {
                const auto& l = census.languages[i];
                text << (i ? ", " : "") << l.name << " ("
                     << plural(l.files, "file") << ")";
            }
            if (census.languages.size() > shown)
                text << " and " << (census.languages.size() - shown)
                     << " more";
            text << ".";
        }
        if (module_count > 1) {
            text << " " << module_count << " modules; largest: ";
            size_t shown = std::min<size_t>(modules.size(), 3);
            for (size_t i = 0; i < shown; ++i) {
                text << (i ? ", " : "") << modules[i].path << " ("
                     << plural(modules[i].files, "file") << ")";
            }
            text << ".";
        }
        if (!entry_names.empty()) {
            text << " Entry points (" << confidence << "): ";
            for (size_t i = 0; i < entry_names.size(); ++i)
                text << (i ? ", " : "") << entry_names[i];
            text << ".";
        }
        if (p.corpus.excluded_total() > 0) {
            text << " " << plural(p.corpus.excluded_total(), "file")
                 << " outside the '" << p.scope.label
                 << "' attributes not analyzed.";
        }
    }

    auto& b = reply.body;
    b["available"] = true;
    b["root"] = p.root;
    b["path"] = display_path(p.subtree);
    b["attributes"] = p.scope.label;
    b["files"] = static_cast<int>(files.size());
    b["indexedFiles"] = p.indexed_files;
    b["symbols"] = symbols;
    b["loc"] = loc;
    b["languages"] = std::move(languages);
    b["entryPointConfidence"] = confidence;
    b["entryPoints"] = std::move(entry_points);
    b["modules"] = std::move(modules_json);
    b["moduleCount"] = module_count;
    b["excluded"] = excluded_json(p.corpus, registry);
    b["text"] = text.str();
    return reply;
}

// -- POST /modules ------------------------------------------------------------

Reply build_modules(MasterIndex& indexer, const ModulesRequest& req) {
    Prepared p;
    std::string error;
    if (!prepare(indexer, req.path, req.attributes, p, error))
        return bad_request(error);
    Reply reply;
    if (p.corpus.analyzed.empty()) {
        reply.body = unavailable(p, indexer.attr_registry());
        return reply;
    }

    std::vector<std::string> module_of_file;
    auto modules = group_modules(indexer, p, req.depth, &module_of_file);

    // (from, to, kind) -> weight; std::map keeps the documented order.
    std::map<std::tuple<std::string, std::string, std::string>, int64_t> edges;

    if (req.imports) {
        // Package = a file's directory relative to the root ("(root)" for
        // root-level files); regroup to this request's modules.
        for (const auto& e : mcp::insight::compute_import_edges(
                 indexer, p.corpus.analyzed, p.root)) {
            auto pkg_dir = [](const std::string& pkg) {
                return pkg == "(root)" ? std::string() : slashes(pkg);
            };
            std::string from_dir = pkg_dir(e.from);
            std::string to_dir = pkg_dir(e.to);
            if (!in_subtree(from_dir, p.subtree) ||
                !in_subtree(to_dir, p.subtree))
                continue;
            std::string from = module_path_for_dir(from_dir, p.subtree, req.depth);
            std::string to = module_path_for_dir(to_dir, p.subtree, req.depth);
            if (from == to) continue;
            edges[{from, to, "import"}] += e.weight;
        }
    }

    if (req.calls) {
        absl::flat_hash_map<FileID, const std::string*> module_by_file;
        for (size_t i = 0; i < p.corpus.analyzed.size(); ++i) {
            module_by_file[file_id_of(p.corpus.analyzed[i])] = &module_of_file[i];
        }
        auto& ref = indexer.ref_tracker();
        auto rt_snap = ref.pin();
        for (size_t i = 0; i < p.corpus.analyzed.size(); ++i) {
            const std::string& from = module_of_file[i];
            for (const auto* sym : p.corpus.analyzed[i].symbols) {
                for (SymbolID callee : ref.get_callee_symbols(sym->id)) {
                    auto target = rt_snap->get_enhanced_symbol(callee);
                    if (!target) continue;
                    auto it = module_by_file.find(target->symbol.file_id);
                    if (it == module_by_file.end()) continue;  // out of scope
                    if (*it->second == from) continue;
                    edges[{from, *it->second, "call"}] += 1;
                }
            }
        }
    }

    nlohmann::json nodes = nlohmann::json::array();
    for (const auto& m : modules) {
        nodes.push_back({{"id", m.path},
                         {"path", m.path},
                         {"name", module_name(m.path)},
                         {"language", m.dominant_language()},
                         {"files", m.files},
                         {"symbols", m.symbols},
                         {"loc", m.loc}});
    }
    nlohmann::json edges_json = nlohmann::json::array();
    for (const auto& [key, weight] : edges) {
        edges_json.push_back({{"from", std::get<0>(key)},
                              {"to", std::get<1>(key)},
                              {"kind", std::get<2>(key)},
                              {"weight", weight}});
    }
    nlohmann::json kinds = nlohmann::json::array();
    if (req.imports) kinds.push_back("import");
    if (req.calls) kinds.push_back("call");

    auto& b = reply.body;
    b["available"] = true;
    b["root"] = p.root;
    b["path"] = display_path(p.subtree);
    b["attributes"] = p.scope.label;
    b["depth"] = req.depth;
    b["kinds"] = std::move(kinds);
    b["nodes"] = std::move(nodes);
    b["edges"] = std::move(edges_json);
    return reply;
}

}  // namespace insight_api
}  // namespace lci
