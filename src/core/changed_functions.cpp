#include <lci/core/changed_functions.h>

#include <algorithm>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

#include <lci/core/file_content_store.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>  // relative_to_root

namespace lci {
namespace {

struct Function {
    std::string_view body;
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
        out[std::move(name)].push_back({body, s.line, last - s.line + 1});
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
                return now.body == old.body;
            });
        if (same == after.end()) return false;
        after.erase(same);
        return true;
    });
}

}  // namespace

ChangedFunctions changed_functions(const MasterIndex& before,
                                   const MasterIndex& after) {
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
            old_content->view() == new_content->view()) {
            continue;
        }
        const std::string file(
            relative_to_root(path, after.config().project.root));
        const size_t found = out.functions.size();
        auto old_functions = functions_of(before, old_id, old_content.get());
        auto new_functions = functions_of(after, new_id, new_content.get());
        for (auto& [name, now] : new_functions) {
            auto& old = old_functions[name];
            drop_equal(old, now);
            const size_t both = std::min(old.size(), now.size());
            for (size_t i = 0; i < now.size(); ++i) {
                out.functions.push_back(
                    {i < both ? Kind::Changed : Kind::Added, file, name,
                     now[i].line, i < both ? old[i].lines : 0, now[i].lines});
            }
            old.erase(old.begin(), old.begin() + static_cast<long>(both));
        }
        for (const auto& [name, old] : old_functions) {
            for (const Function& gone : old) {
                out.functions.push_back(
                    {Kind::Removed, file, name, gone.line, gone.lines, 0});
            }
        }
        if (out.functions.size() == found) {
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
