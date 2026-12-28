#include <lci/core/changed_functions.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

#include <lci/core/file_content_store.h>
#include <lci/core/file_outline.h>
#include <lci/core/line_endings.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>
#include <lci/indexing/pipeline_types.h>
#include <lci/search/search_engine.h>  // relative_to_root

namespace lci {
namespace {

struct Function {
    std::string_view body;
    std::string signature;
    int line{};
    int lines{};
};
/// Overloads share a name.
using FunctionsByName = std::map<std::string, std::vector<Function>>;

/// `content` must outlive the answer, which views it.
FunctionsByName functions_of(const MasterIndex& index, FileID id,
                             const FileContent* content) {
    FunctionsByName out;
    if (content == nullptr) return out;
    const auto snap = index.ref_tracker().pin();
    const auto& starts = content->line_offsets;
    const std::string_view text = content->view();
    for (const auto& sym : snap->get_file_enhanced_symbols(id)) {
        const Symbol& s = sym->symbol;
        if ((s.type != SymbolType::Function && s.type != SymbolType::Method &&
             s.type != SymbolType::Constructor) ||
            s.name.empty() || s.line < 1 ||
            static_cast<size_t>(s.line) > starts.size()) {
            continue;
        }
        const int last = std::max(s.line, s.end_line);
        const size_t from = starts[static_cast<size_t>(s.line) - 1];
        const size_t to = static_cast<size_t>(last) < starts.size()
                              ? starts[static_cast<size_t>(last)]
                              : text.size();
        std::string name = sym->receiver_type.empty()
                               ? s.name
                               : sym->receiver_type + "." + s.name;
        std::string_view body = text.substr(from, to - from);
        while (body.ends_with('\n') || body.ends_with('\r')) {
            body.remove_suffix(1);
        }
        out[std::move(name)].push_back(
            {body, sym->signature, s.line, last - s.line + 1});
    }
    for (auto& [name, all] : out) {
        std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) {
            return a.line < b.line;
        });
    }
    return out;
}

/// Takes the functions with the same body out of both lists.
void drop_equal(std::vector<Function>& before, std::vector<Function>& after) {
    std::erase_if(before, [&](const Function& old) {
        const auto same =
            std::find_if(after.begin(), after.end(), [&](const Function& now) {
                return same_lines(now.body, old.body);
            });
        if (same == after.end()) return false;
        after.erase(same);
        return true;
    });
}

/// Takes the function that `now` was out of `before`: the overload with its
/// signature, else the first of those that no other in `after` claims.
std::optional<Function> take_older(std::vector<Function>& before,
                                   const Function& now,
                                   const std::vector<Function>& after) {
    const auto has = [](const std::vector<Function>& all, const Function& f) {
        return std::any_of(all.begin(), all.end(), [&](const Function& other) {
            return other.signature == f.signature;
        });
    };
    auto older = std::find_if(
        before.begin(), before.end(),
        [&](const Function& old) { return old.signature == now.signature; });
    if (older == before.end()) {
        older = std::find_if(before.begin(), before.end(),
                             [&](const Function& old) { return !has(after, old); });
    }
    if (older == before.end()) return std::nullopt;
    Function found = std::move(*older);
    before.erase(older);
    return found;
}

/// The lines of the file that are in none of the functions, without the
/// empty ones: those between two functions move with them.
std::string outside_of(const FunctionsByName& functions,
                       const FileContent& content) {
    const auto& starts = content.line_offsets;
    std::vector<char> inside(starts.size());
    for (const auto& [name, all] : functions) {
        for (const Function& f : all) {
            const auto from = static_cast<size_t>(f.line) - 1;
            const size_t to =
                std::min(from + static_cast<size_t>(f.lines), inside.size());
            for (size_t i = from; i < to; ++i) inside[i] = 1;
        }
    }
    const std::string_view text = content.view();
    std::string out;
    for (size_t i = 0; i < starts.size(); ++i) {
        if (inside[i]) continue;
        const size_t end = i + 1 < starts.size() ? starts[i + 1] : text.size();
        std::string_view line = text.substr(starts[i], end - starts[i]);
        while (line.ends_with('\n') || line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        if (!line.empty()) out.append(line).push_back('\n');
    }
    return out;
}

/// Why the index cannot say which functions the file has; empty when it can,
/// and for a file of a language that it knows no functions of.
std::string unknown_functions(const MasterIndex& index, FileID id,
                              const FileContent* content) {
    if (id == FileID{0}) return {};
    if (content == nullptr) return "not_in_memory";
    if (!index.ref_tracker().pin()->get_file_enhanced_symbols(id).empty()) {
        return {};
    }
    const std::string_view reason = find_file_gaps(index, id).symbols_unknown;
    return reason == to_string(ParseSkipReason::UnsupportedGrammar)
               ? std::string()
               : std::string(reason);
}

}  // namespace

ChangedFunctions changed_functions(const MasterIndex& before,
                                   const MasterIndex& after,
                                   const std::vector<std::string>& submodules) {
    using Kind = ChangedFunction::Kind;
    ChangedFunctions out;
    const auto files_before = before.load_snapshot();
    const auto files_after = after.load_snapshot();
    std::set<std::string_view> paths;
    for (const auto& [path, id] : files_before->file_map) paths.insert(path);
    for (const auto& [path, id] : files_after->file_map) paths.insert(path);

    for (const std::string_view path : paths) {
        const auto held = [&](const MasterIndex& index, const auto& files) {
            const auto it = files->file_map.find(path);
            const FileID id = it == files->file_map.end() ? FileID{0}
                                                          : it->second;
            return std::pair(id, index.file_content_store().get_file(id));
        };
        const auto [old_id, old_content] = held(before, files_before);
        const auto [new_id, new_content] = held(after, files_after);
        if (old_content && new_content &&
            same_lines(old_content->view(), new_content->view())) {
            continue;
        }
        const std::string file(
            relative_to_root(path, after.config().project.root));
        const auto submodule = std::find_if(
            submodules.begin(), submodules.end(), [&](const std::string& dir) {
                return file.size() > dir.size() && file.starts_with(dir) &&
                       file[dir.size()] == '/';
            });
        if (submodule != submodules.end()) {
            if (out.not_compared.empty() ||
                out.not_compared.back().file != *submodule) {
                out.not_compared.push_back({*submodule, "submodule"});
            }
            continue;
        }
        std::string unknown =
            unknown_functions(before, old_id, old_content.get());
        if (unknown.empty()) {
            unknown = unknown_functions(after, new_id, new_content.get());
        }
        if (!unknown.empty()) {
            out.not_compared.push_back({file, std::move(unknown)});
            continue;
        }
        const size_t found = out.functions.size();
        auto old_functions = functions_of(before, old_id, old_content.get());
        auto new_functions = functions_of(after, new_id, new_content.get());
        const bool differs_outside =
            old_content && new_content &&
            outside_of(old_functions, *old_content) !=
                outside_of(new_functions, *new_content);
        for (auto& [name, now] : new_functions) {
            auto& old = old_functions[name];
            drop_equal(old, now);
            for (const Function& f : now) {
                const auto older = take_older(old, f, now);
                out.functions.push_back({older ? Kind::Changed : Kind::Added,
                                         file, name, f.line,
                                         older ? older->lines : 0, f.lines});
            }
        }
        for (const auto& [name, old] : old_functions) {
            for (const Function& gone : old) {
                out.functions.push_back(
                    {Kind::Removed, file, name, gone.line, gone.lines, 0});
            }
        }
        if (differs_outside || out.functions.size() == found) {
            out.other_files.push_back(file);
        }
        std::sort(out.functions.begin() + static_cast<long>(found),
                  out.functions.end(), [](const auto& a, const auto& b) {
                      return std::tie(a.line, a.name, a.kind) <
                             std::tie(b.line, b.name, b.kind);
                  });
    }
    return out;
}

}  // namespace lci
