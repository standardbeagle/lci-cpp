#include <lci/core/changed_functions.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>

#include <lci/core/file_content_store.h>
#include <lci/core/file_outline.h>
#include <lci/core/line_endings.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>
#include <lci/indexing/pipeline_scanner.h>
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
            s.is_prototype() || s.name.empty() || s.line < 1 ||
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

/// Which of `before` each of `after` was, null for a new one; takes those out
/// of `before`. Overloads first find the one with their signature, so that
/// only what is left over counts as the same function with a new signature.
std::vector<std::optional<Function>> take_older(
    std::vector<Function>& before, const std::vector<Function>& after) {
    std::vector<std::optional<Function>> older(after.size());
    for (const bool same_signature : {true, false}) {
        for (size_t i = 0; i < after.size(); ++i) {
            if (older[i]) continue;
            const auto it = std::find_if(
                before.begin(), before.end(), [&](const Function& old) {
                    return !same_signature ||
                           old.signature == after[i].signature;
                });
            if (it == before.end()) continue;
            older[i] = std::move(*it);
            before.erase(it);
        }
    }
    return older;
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

struct Elsewhere {
    std::string path;  // relative to the root
    std::string_view reason;
};

/// Where the files on the disk go on to what no commit of this repository
/// has as files: another repository, or what is behind a symbolic link.
/// `file` is relative to `root`.
std::optional<Elsewhere> outside_of_commits(const std::filesystem::path& root,
                                            std::string_view file) {
    for (size_t end = file.find('/');; end = file.find('/', end + 1)) {
        const std::string part(file.substr(0, end));
        std::error_code ec;
        if (std::filesystem::is_symlink(root / part, ec)) {
            return Elsewhere{part, "symlink"};
        }
        if (end == file.npos) return std::nullopt;
        if (std::filesystem::exists(root / part / ".git", ec)) {
            return Elsewhere{part, "submodule"};
        }
    }
}

/// Whether the index holds the text that the file has on the disk now. A file
/// that is gone, or that the index would no longer take, has none.
bool is_up_to_date(const MasterIndex& index, const FileSnapshot& files,
                   FileID id, const FileContent& held) {
    return same_lines(held.view(), index.reload_evicted_content(files, id));
}

/// The files on the disk that belong in the index and are not in it yet.
std::vector<FileTask> missing_files(const MasterIndex& index,
                                    const FileSnapshot& files) {
    const Config& config = index.config();
    const FileScanner scanner(config);
    // "reject" leaves no file out for the budget: it gives no index at all.
    ScanResult scan = scanner.scan(config.index.overflow_policy != "reject");
    std::erase_if(scan.tasks, [&](const FileTask& task) {
        return task.size <= 0 || files.file_map.contains(task.path);
    });
    scanner.leave_out_binary_content(scan);
    return std::move(scan.tasks);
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
    // The watcher updates the index only some time after a file is written.
    const std::vector<FileTask> missing =
        after.is_of_the_disk() ? missing_files(after, *files_after)
                               : std::vector<FileTask>{};
    std::set<std::string_view> not_yet_held;
    for (const FileTask& task : missing) not_yet_held.insert(task.path);
    paths.insert(not_yet_held.begin(), not_yet_held.end());

    for (const std::string_view path : paths) {
        const auto held = [&](const MasterIndex& index, const auto& files) {
            const auto it = files->file_map.find(path);
            const FileID id = it == files->file_map.end() ? FileID{0}
                                                          : it->second;
            return std::pair(id, index.file_content_store().get_file(id));
        };
        const auto [old_id, old_content] = held(before, files_before);
        const auto [new_id, new_content] = held(after, files_after);
        const bool up_to_date =
            !after.is_of_the_disk() ||
            (new_content
                 ? is_up_to_date(after, *files_after, new_id, *new_content)
                 : !not_yet_held.contains(path));
        if (up_to_date && old_content && new_content &&
            same_lines(old_content->view(), new_content->view())) {
            continue;
        }
        const std::string file(
            relative_to_root(path, after.config().project.root));
        if (old_id == FileID{0} && after.is_of_the_disk()) {
            if (const auto elsewhere =
                    outside_of_commits(after.config().project.root, file)) {
                if (out.not_compared.empty() ||
                    out.not_compared.back().file != elsewhere->path) {
                    out.not_compared.push_back(
                        {elsewhere->path, std::string(elsewhere->reason)});
                }
                continue;
            }
        }
        if (!up_to_date) {
            out.not_compared.push_back({file, "not_up_to_date"});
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
            const auto all_older = take_older(old, now);
            for (size_t i = 0; i < now.size(); ++i) {
                const Function& f = now[i];
                const auto& older = all_older[i];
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
