#include <lci/core/element_levels.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <ctime>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <absl/container/flat_hash_set.h>
#include <absl/strings/ascii.h>

#include <lci/core/subprocess.h>
#include <lci/core/symbol_source.h>
#include <lci/idcodec.h>
#include <lci/search/search_engine.h>

namespace lci {

bool is_callable(const EnhancedSymbol& sym) {
    return sym.symbol.type == SymbolType::Function ||
           sym.symbol.type == SymbolType::Method ||
           sym.symbol.type == SymbolType::Constructor;
}

bool is_type(SymbolType type) {
    switch (type) {
        case SymbolType::Class:
        case SymbolType::Interface:
        case SymbolType::Type:
        case SymbolType::Struct:
        case SymbolType::Enum:
        case SymbolType::Record:
        case SymbolType::Trait:
        case SymbolType::Delegate:
            return true;
        default:
            return false;
    }
}

std::string_view to_string(Level level) {
    switch (level) {
        case Level::Tags: return "tags";
        case Level::Name: return "name";
        case Level::Signature: return "signature";
        case Level::Summary: return "summary";
        case Level::Body: return "body";
        case Level::Parent: return "parent";
        case Level::Related: return "related";
        case Level::Meta: return "meta";
    }
    return "";
}

std::optional<LevelSet> parse_levels(std::string_view list,
                                     std::string& error) {
    struct Older {
        std::string_view word;
        LevelSet levels;
    };
    static constexpr Older kOlder[] = {
        {"ids", {}},  // The id always comes.
        {"doc", {Level::Summary}},
        {"scope", {Level::Parent}},
        {"callers", {Level::Related}},
        {"callees", {Level::Related}},
        {"type_hierarchy", {Level::Related}},
        {"refs", {Level::Meta}},
        {"flags", {Level::Meta}},
        {"annotations", {Level::Tags}},
        {"all",
         {Level::Tags, Level::Name, Level::Signature, Level::Summary,
          Level::Parent, Level::Related, Level::Meta}},
    };
    LevelSet out;
    while (!list.empty()) {
        const size_t comma = list.find(',');
        const std::string word = absl::AsciiStrToLower(
            absl::StripAsciiWhitespace(list.substr(0, comma)));
        list.remove_prefix(comma == std::string_view::npos ? list.size()
                                                           : comma + 1);
        if (word.empty()) continue;
        bool known = false;
        for (int i = 0; i < kLevelCount; ++i) {
            const auto level = static_cast<Level>(i);
            if (word != to_string(level)) continue;
            out.add(level);
            known = true;
        }
        for (const Older& older : kOlder) {
            if (word != older.word) continue;
            out.add(older.levels);
            known = true;
        }
        if (!known) {
            error = "unknown level '" + word +
                    "'; there are tags, name, signature, summary, body, "
                    "parent, related, meta, and all for every one but body";
            return std::nullopt;
        }
    }
    return out;
}

std::optional<LevelSet> asked_levels(const std::string& levels,
                                     const std::string& include,
                                     std::string& error) {
    if (!levels.empty()) return parse_levels(levels, error);
    if (include.empty()) return kDefaultLevels;
    auto out = parse_levels(include, error);
    if (out) out->add(Level::Name);
    return out;
}

ElementLevels::ElementLevels(const MasterIndex& index,
                             const ReferenceTracker::Snapshot& snap,
                             int max_body_lines)
    : index_(index),
      max_body_lines_(max_body_lines),
      snap_(snap),
      unattributed_(snap,
                    [&index](FileID fid) {
                        return std::string(index.get_file_path(fid));
                    }),
      shared_names_(snap,
                    [&index](FileID fid) {
                        return std::string(index.get_file_path(fid));
                    }),
      lines_with_name_(index) {}

void ElementLevels::name(nlohmann::json& out, const EnhancedSymbol& sym,
                         std::string_view path) {
    out["name"] = sym.symbol.name;
    out["type"] = to_string(sym.symbol.type);
    if (!path.empty()) out["file"] = path;
    out["line"] = sym.symbol.line;
    declaration(out, sym);
}

void ElementLevels::declaration(nlohmann::json& out,
                                const EnhancedSymbol& sym) {
    if (sym.symbol.declaration_only) out["declaration"] = true;
}

void ElementLevels::id(nlohmann::json& out, const EnhancedSymbol& sym) {
    out["object_id"] = encode_symbol_id(sym.id);
}

void ElementLevels::signature(nlohmann::json& out, const EnhancedSymbol& sym) {
    if (!sym.signature.empty()) out["signature"] = sym.signature;
}

void ElementLevels::declaration_line(nlohmann::json& out,
                                     const EnhancedSymbol& sym) {
    if (sym.signature.empty()) return;
    const size_t end = sym.signature.find('\n');
    out["signature"] = end == std::string::npos
                           ? sym.signature
                           : sym.signature.substr(0, end) + " …";
}

void ElementLevels::doc(nlohmann::json& out, const EnhancedSymbol& sym) {
    if (!sym.doc_comment.empty()) out["doc_comment"] = sym.doc_comment;
}

void ElementLevels::row(nlohmann::json& out, const EnhancedSymbol& sym,
                        std::string_view path) {
    name(out, sym, path);
    id(out, sym);
    out["is_exported"] = sym.is_exported;
    if (sym.complexity > 0) out["complexity"] = sym.complexity;
    parameter_count(out, sym);
    receiver(out, sym);
    if (sym.incoming_ref_count != 0) {
        out["incoming_refs"] = sym.incoming_ref_count;
    }
    if (sym.outgoing_ref_count != 0) {
        out["outgoing_refs"] = sym.outgoing_ref_count;
    }
}

void ElementLevels::extent(nlohmann::json& out, const EnhancedSymbol& sym) {
    if (sym.symbol.end_line <= sym.symbol.line) return;
    out["end_line"] = sym.symbol.end_line;
    out["lines_of_code"] = sym.symbol.end_line - sym.symbol.line + 1;
}

void ElementLevels::parameter_count(nlohmann::json& out,
                                    const EnhancedSymbol& sym) {
    if (sym.parameter_count > 0) {
        out["parameter_count"] = static_cast<int>(sym.parameter_count);
    }
}

void ElementLevels::receiver(nlohmann::json& out, const EnhancedSymbol& sym) {
    if (!sym.receiver_type.empty()) out["receiver_type"] = sym.receiver_type;
}

void ElementLevels::scope_chain(nlohmann::json& out,
                                const EnhancedSymbol& sym) {
    if (sym.scope_chain.empty()) return;
    nlohmann::json chain = nlohmann::json::array();
    for (const auto& scope : sym.scope_chain) chain.push_back(scope.name);
    out["scope_chain"] = std::move(chain);
}

void ElementLevels::caller_names(nlohmann::json& out,
                                 const EnhancedSymbol& sym,
                                 const char* field) const {
    out[field] = snap_.get_caller_names(sym.id);
}

void ElementLevels::callee_names(nlohmann::json& out,
                                 const EnhancedSymbol& sym) const {
    out["callees"] = snap_.get_callee_names(sym.id);
}

void ElementLevels::shared_name(nlohmann::json& out,
                                const EnhancedSymbol& sym) {
    add_shared_name(out, shared_names_.count(sym));
}

void ElementLevels::type_hierarchy(nlohmann::json& out,
                                   const EnhancedSymbol& sym,
                                   bool empty_lists) const {
    const auto rels = snap_.get_type_relationships(sym.id);
    if (!rels.has_relationships()) return;
    nlohmann::json hierarchy;
    auto add = [&](const char* field, const std::vector<SymbolID>& ids) {
        if (ids.empty() && !empty_lists) return;
        nlohmann::json names = nlohmann::json::array();
        for (const SymbolID id : ids) {
            if (auto s = snap_.get_enhanced_symbol(id)) {
                names.push_back(s->symbol.name);
            }
        }
        hierarchy[field] = std::move(names);
    };
    add("implements", rels.implements);
    add("implemented_by", rels.implemented_by);
    add("extends", rels.extends);
    add("extended_by", rels.extended_by);
    out["type_hierarchy"] = std::move(hierarchy);
}

UnattributedCalls ElementLevels::unattributed_calls(
    nlohmann::json& out, const EnhancedSymbol& sym) {
    if (!is_callable(sym)) return {};
    const UnattributedCalls calls = unattributed_.count(sym);
    // Dynamic: the receiver's type is unknown (interface, virtual, duck).
    // Unresolved: a bare name whose target is not in the index.
    if (calls.dynamic > 0) {
        out["dynamic_callers"] = calls.dynamic;
        out["dynamic_certainty"] = calls.probable ? "probable" : "possible";
    }
    if (calls.unresolved > 0) out["unresolved_callers"] = calls.unresolved;
    return calls;
}

void ElementLevels::lines_with_name(nlohmann::json& out,
                                    const EnhancedSymbol& sym) {
    const auto& held = lines_with_name_.of(sym.symbol.name);
    out["lines_with_name"] = held.count;
    if (held.more) out["lines_with_name_more"] = true;
}

const ProjectDictionary& ElementLevels::dictionary() {
    if (!dictionary_) dictionary_ = index_.dictionary();
    return *dictionary_;
}

std::string ElementLevels::path_of(const EnhancedSymbol& sym) const {
    return std::string(relative_to_root(index_.get_file_path(sym.symbol.file_id),
                                        index_.config().project.root));
}

void ElementLevels::write(nlohmann::json& out, const EnhancedSymbol& sym,
                          std::string_view path, LevelSet levels,
                          Detail detail) {
    id(out, sym);
    for (int i = 0; i < kLevelCount; ++i) {
        const auto level = static_cast<Level>(i);
        if (levels.has(level)) {
            write_level(out, sym, path, level, detail);
            continue;
        }
        nlohmann::json rest = nlohmann::json::object();
        write_level(rest, sym, path, level,
                    level == Level::Meta || level == Level::Body
                        ? Detail::Estimate
                        : detail);
        // Without the braces: the fields join those of the element.
        const size_t size =
            rest.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
                .size();
        costs_[static_cast<size_t>(i)] += size - std::min<size_t>(size, 2);
    }
}

void ElementLevels::write_costs(nlohmann::json& answer) const {
    nlohmann::json costs = nlohmann::json::object();
    for (int i = 0; i < kLevelCount; ++i) {
        const size_t cost = costs_[static_cast<size_t>(i)];
        if (cost == 0) continue;
        costs[std::string(to_string(static_cast<Level>(i)))] = cost;
    }
    if (!costs.empty()) answer["costs"] = std::move(costs);
}

void ElementLevels::write_level(nlohmann::json& out, const EnhancedSymbol& sym,
                                std::string_view path, Level level,
                                Detail detail) {
    switch (level) {
        case Level::Tags: tags(out, sym); break;
        case Level::Name:
            name(out, sym, path);
            if (const auto said = dictionary().author_name_of(sym);
                !said.empty()) {
                out["author_name"] = said;
            }
            break;
        case Level::Signature:
            if (detail == Detail::Row) {
                declaration_line(out, sym);
            } else {
                signature(out, sym);
                types_in_signature(out, sym);
            }
            break;
        case Level::Summary: summary(out, sym); break;
        case Level::Body: body(out, sym, detail); break;
        case Level::Parent: parent(out, sym); break;
        case Level::Related: related(out, sym); break;
        case Level::Meta: meta(out, sym, detail); break;
    }
}

void ElementLevels::tags(nlohmann::json& out, const EnhancedSymbol& sym) {
    const ElementTags tags = dictionary().tags_of(sym);
    nlohmann::json computed = nlohmann::json::object();
    if (!tags.words.empty()) computed["words"] = tags.words;
    if (!tags.module.empty()) computed["module"] = tags.module;
    if (!tags.effects.empty()) computed["effects"] = tags.effects;
    if (!tags.cluster.empty()) computed["cluster"] = tags.cluster;
    nlohmann::json all = {{"computed", std::move(computed)}};
    if (!tags.author.empty()) all["author"] = tags.author;
    out["tags"] = std::move(all);
}

void ElementLevels::types_in_signature(nlohmann::json& out,
                                       const EnhancedSymbol& sym) {
    // A name that several types have says nothing about which one is meant.
    constexpr size_t kMostPlaces = 3;
    const std::string_view text = sym.signature;
    absl::flat_hash_set<std::string_view> seen{last_name(sym.symbol.name)};
    nlohmann::json types = nlohmann::json::array();
    const auto in_name = [](char c) {
        return absl::ascii_isalnum(c) || c == '_' || (c & 0x80) != 0;
    };
    for (size_t i = 0; i < text.size();) {
        if (!in_name(text[i])) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < text.size() && in_name(text[i])) ++i;
        const std::string_view word = text.substr(start, i - start);
        if (!seen.insert(word).second) continue;
        std::vector<ReferenceTracker::Snapshot::SymbolHandle> found;
        for (const auto& s : snap_.find_symbols_by_name(std::string(word))) {
            if (is_type(s->symbol.type)) found.push_back(s);
        }
        if (found.size() > kMostPlaces) continue;
        for (const auto& s : found) {
            types.push_back({{"name", s->symbol.name},
                             {"file", path_of(*s)},
                             {"line", s->symbol.line}});
        }
    }
    if (!types.empty()) out["signature_types"] = std::move(types);
}

void ElementLevels::summary(nlohmann::json& out, const EnhancedSymbol& sym) {
    const ElementSummary found = dictionary().summary_of(sym);
    switch (found.from) {
        case ElementSummary::From::None:
            out["summary"] = {{"from", "none"}};
            break;
        case ElementSummary::From::Comment:
            out["summary"] = {{"from", "comment"}, {"text", found.text}};
            break;
        case ElementSummary::From::Author:
            out["summary"] = {{"from", "author"}, {"text", found.text}};
            break;
    }
}

void ElementLevels::body(nlohmann::json& out, const EnhancedSymbol& sym,
                         Detail detail) {
    ElementSource source = element_source(index_, sym, max_body_lines_,
                                          detail != Detail::Estimate);
    out["body"] = std::move(source.text);
    if (source.lines_left_out > 0) {
        out["body_lines_left_out"] = source.lines_left_out;
    }
    if (source.stale) out["body_stale"] = true;
}

ReferenceTracker::Snapshot::SymbolHandle ElementLevels::parent_of(
    const EnhancedSymbol& sym) const {
    // The smallest symbol around it. Languages that define a method outside
    // of its class only have the class by name.
    ReferenceTracker::Snapshot::SymbolHandle best;
    for (const auto& s : snap_.get_file_enhanced_symbols(sym.symbol.file_id)) {
        const Symbol& around = s->symbol;
        if (s->id == sym.id || around.is_local ||
            around.end_line <= around.line || around.line > sym.symbol.line ||
            around.end_line < sym.symbol.end_line ||
            (around.line == sym.symbol.line &&
             around.end_line == sym.symbol.end_line)) {
            continue;
        }
        if (!best || around.line > best->symbol.line) best = s;
    }
    if (best || sym.receiver_type.empty()) return best;
    const auto named = snap_.find_symbols_by_name(sym.receiver_type);
    return named.size() == 1 ? named.front()
                             : ReferenceTracker::Snapshot::SymbolHandle{};
}

void ElementLevels::parent(nlohmann::json& out, const EnhancedSymbol& sym) {
    scope_chain(out, sym);
    const auto around = parent_of(sym);
    if (!around) return;
    nlohmann::json p;
    id(p, *around);
    name(p, *around, path_of(*around));
    summary(p, *around);
    out["parent"] = std::move(p);
}

void ElementLevels::related(nlohmann::json& out, const EnhancedSymbol& sym) {
    caller_names(out, sym);
    shared_name(out, sym);
    callee_names(out, sym);
    type_hierarchy(out, sym, /*empty_lists=*/false);

    const auto files = index_.load_snapshot();
    const auto& registry = index_.attr_registry();
    std::vector<std::string> tests;
    std::vector<std::string> types;
    for (const SymbolID caller : snap_.get_caller_symbols(sym.id)) {
        const auto s = snap_.get_enhanced_symbol(caller);
        if (s && (s->symbol.test_scaffold ||
                  registry.name(files->attr_of(s->symbol.file_id)) == "test")) {
            tests.push_back(s->symbol.name);
        }
    }
    for (const SymbolID target :
         snap_.get_outgoing_target_symbols(sym.id)) {
        const auto s = snap_.get_enhanced_symbol(target);
        if (s && is_type(s->symbol.type)) types.push_back(s->symbol.name);
    }
    const auto add = [&](const char* field, std::vector<std::string>& names) {
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        if (!names.empty()) out[field] = names;
    };
    add("tests", tests);
    add("types", types);
}

void ElementLevels::meta(nlohmann::json& out, const EnhancedSymbol& sym,
                         Detail detail) {
    extent(out, sym);
    out["is_exported"] = sym.is_exported;
    out["complexity"] = sym.complexity;
    out["incoming_refs"] = sym.incoming_ref_count;
    out["outgoing_refs"] = sym.outgoing_ref_count;
    if (detail != Detail::Estimate) shared_name(out, sym);
    parameter_count(out, sym);
    receiver(out, sym);
    nlohmann::json flags = nlohmann::json::array();
    if (sym.is_async_func()) flags.push_back("async");
    if (sym.is_generator_func()) flags.push_back("generator");
    if (sym.is_method_func()) flags.push_back("method");
    if (sym.is_variadic_func()) flags.push_back("variadic");
    if (!flags.empty()) out["function_flags"] = std::move(flags);
    flags = nlohmann::json::array();
    if (sym.is_const()) flags.push_back("const");
    if (sym.is_static()) flags.push_back("static");
    if (sym.is_pointer()) flags.push_back("pointer");
    if (sym.is_array()) flags.push_back("array");
    if (sym.is_channel()) flags.push_back("channel");
    if (sym.is_interface()) flags.push_back("interface");
    if (!flags.empty()) out["variable_flags"] = std::move(flags);
    if (is_callable(sym) && detail != Detail::Estimate) {
        const UnattributedCalls calls = unattributed_calls(out, sym);
        if (calls.dynamic + calls.unresolved > 0) {
            out["refs_note"] =
                "incoming_refs is a lower bound: " +
                std::to_string(calls.dynamic) + " dynamic-dispatch and " +
                std::to_string(calls.unresolved) +
                " unresolved same-name call site(s) are not in the "
                "static graph";
        }
        if (const int calls_out = snap_.count_dynamic_calls_out(sym.id);
            calls_out > 0) {
            out["dynamic_calls_out"] = calls_out;
        }
    }
    if (detail != Detail::Full) return;
    lines_with_name(out, sym);
    last_change(out, sym);
}

void ElementLevels::last_change(nlohmann::json& out,
                                const EnhancedSymbol& sym) {
    // One call of git each, and it reads the history of the file.
    constexpr int kMostCalls = 5;
    if (!index_.is_of_the_disk() || asked_git_ >= kMostCalls) return;
    ++asked_git_;
    const int last = std::max(sym.symbol.line, sym.symbol.end_line);
    std::string blame;
    if (!subprocess::run_capture(
            {"git", "blame", "--porcelain", "-L",
             std::to_string(sym.symbol.line) + "," + std::to_string(last),
             "--", path_of(sym)},
            index_.config().project.root, blame,
            {std::chrono::seconds(3), std::size_t{8} << 20})) {
        return;  // Not in git, or too much history: no date is said.
    }
    // `<commit> <line> <line> [<count>]` opens a block; its first one is
    // followed by `committer-time <seconds>`.
    std::string_view commit;
    std::string_view newest;
    int64_t newest_at = 0;
    for (std::string_view rest = blame; !rest.empty();) {
        const size_t end = rest.find('\n');
        const std::string_view line = rest.substr(0, end);
        rest.remove_prefix(end == std::string_view::npos ? rest.size()
                                                         : end + 1);
        constexpr std::string_view kTime = "committer-time ";
        if (line.starts_with(kTime)) {
            int64_t at = 0;
            std::from_chars(line.data() + kTime.size(),
                            line.data() + line.size(), at);
            if (at > newest_at) {
                newest_at = at;
                newest = commit;
            }
        } else if (line.size() > 41 && line[40] == ' ' &&
                   line.substr(0, 40).find_first_not_of("0123456789abcdef") ==
                       std::string_view::npos) {
            commit = line.substr(0, 40);
        }
    }
    if (newest.empty()) return;
    if (newest.find_first_not_of('0') == std::string_view::npos) {
        out["last_change"] = {{"uncommitted", true}};
        return;
    }
    const auto seconds = static_cast<std::time_t>(newest_at);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char date[16];
    std::strftime(date, sizeof date, "%Y-%m-%d", &utc);
    out["last_change"] = {{"commit", newest.substr(0, 10)}, {"date", date}};
}

nlohmann::json levels_of(const MasterIndex& index,
                         const std::vector<std::string>& targets,
                         LevelSet asked, int max_lines, const std::string& at) {
    return index.read_one_generation([&] {
        const auto snap = index.ref_tracker().pin();
        const NamedElements named = elements_named(index, targets, at);
        ElementLevels levels(index, *snap, max_lines);
        nlohmann::json rows = nlohmann::json::array();
        for (const auto& sym : named.elements) {
            const std::string path(
                relative_to_root(index.get_file_path(sym->symbol.file_id),
                                 index.config().project.root));
            nlohmann::json row;
            levels.write(row, *sym, path, asked, ElementLevels::Detail::Full);
            rows.push_back(std::move(row));
        }
        nlohmann::json out{{"symbols", std::move(rows)},
                           {"not_found", named.not_found}};
        if (!named.why.empty()) out["text"] = named.why;
        levels.write_costs(out);
        return out;
    });
}

}  // namespace lci
