#include <lci/core/symbol_source.h>

#include <algorithm>
#include <charconv>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <nlohmann/json.hpp>

#include <lci/core/callers_report.h>  // last_name
#include <lci/core/file_outline.h>
#include <lci/core/symbol_filter.h>
#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>  // relative_to_root

namespace lci {

void attach_source_excerpt(nlohmann::json& answer, const EnhancedSymbol& sym,
                           const MasterIndex& index) {
    static constexpr int kMaxExcerptLines = 12;

    const int start_line = std::max(1, sym.symbol.line);
    int end_line = sym.symbol.end_line > 0 ? sym.symbol.end_line : start_line;
    if (end_line < start_line) end_line = start_line;
    const int capped_end =
        std::min(end_line, start_line + kMaxExcerptLines - 1);

    auto fc = index.file_content_store().get_file(sym.symbol.file_id);
    if (!fc) return;

    nlohmann::json lines = nlohmann::json::array();
    lines.get_ref<nlohmann::json::array_t&>().reserve(
        static_cast<size_t>(capped_end - start_line + 1));
    for (int line = start_line; line <= capped_end; ++line) {
        auto ref = index.file_content_store().get_line(sym.symbol.file_id,
                                                      line - 1);
        auto text = index.file_content_store().get_string(ref);
        lines.push_back({{"line", line}, {"text", std::string(text)}});
    }
    if (lines.empty()) return;

    answer["source_excerpt"] =
        nlohmann::json{{"start_line", start_line},
                       {"end_line", capped_end},
                       {"truncated", capped_end < end_line},
                       {"lines", std::move(lines)}};
    answer["source_hint"] =
        "source_excerpt is extracted from the indexed source. Use it for "
        "nearby code, initializer, and short body questions; read the file "
        "only if you need lines outside this excerpt.";
}

namespace {

using SymbolHandle = ReferenceTracker::Snapshot::SymbolHandle;

/// Lines of a file, counted from 1, both ends included.
struct LineSpan {
    int first{};
    int last{};

    int size() const { return last - first + 1; }
    bool holds(const LineSpan& other) const {
        return first <= other.first && other.last <= last;
    }
    bool touches(const LineSpan& other) const {
        return first <= other.last && other.first <= last;
    }
};

/// The text of an indexed file. It owns the bytes that its lines view.
class SourceFile {
  public:
    /// Without `compare_with_disk` the disk is read only for contents that the
    /// index let go of, and the file is never `stale`.
    SourceFile(const MasterIndex& index, FileID id,
               bool compare_with_disk = true)
        : path_(relative_to_root(index.get_file_path(id),
                                 index.config().project.root)),
          held_(index.file_content_store().get_file(id)),
          on_disk_(held_ && !compare_with_disk
                       ? std::string{}
                       : index.reload_evicted_content(*index.load_snapshot(),
                                                      id)) {
        std::string_view rest = held_ ? held_->view() : on_disk_;
        stale_ = held_ && compare_with_disk && index.is_of_the_disk() &&
                 held_->view() != on_disk_;
        while (!rest.empty()) {
            const size_t end = rest.find('\n');
            std::string_view line = rest.substr(0, end);
            if (line.ends_with('\r')) line.remove_suffix(1);
            lines_.push_back(line);
            if (end == std::string_view::npos) break;
            rest.remove_prefix(end + 1);
        }
    }
    SourceFile(const SourceFile&) = delete;
    SourceFile& operator=(const SourceFile&) = delete;

    const std::string& path() const { return path_; }
    int line_count() const { return static_cast<int>(lines_.size()); }
    std::string_view line(int number) const {
        return lines_[static_cast<size_t>(number - 1)];
    }
    /// The file on disk is no longer the one that was indexed.
    bool stale() const { return stale_; }
    /// The same, seen from one symbol. The index of a large repository lets go
    /// of file contents, and then only the disk has the text: it is the one
    /// that was indexed if the symbol is still where it was.
    bool stale_at(const Symbol& symbol, LineSpan span) const {
        if (held_) return stale_;
        for (int n = span.first; n <= std::min(span.last, line_count()); ++n) {
            if (line(n).find(last_name(symbol.name)) != std::string_view::npos)
                return false;
        }
        return true;
    }

  private:
    std::string path_;
    std::shared_ptr<FileContent> held_;
    std::string on_disk_;
    std::vector<std::string_view> lines_;
    bool stale_{};
};

std::string_view trimmed(std::string_view s) {
    const size_t first = s.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

/// The first line of the block comment that ends line `last`, or 0 when there
/// is more than that comment on its lines.
int first_line_of_block_comment(const SourceFile& file, int last) {
    std::string_view text = trimmed(file.line(last));
    text.remove_suffix(2);
    for (int n = last;; text = trimmed(file.line(--n))) {
        if (text.find("*/") != std::string_view::npos) return 0;
        if (text.starts_with("/*")) return n;
        if (n == 1 || text.find("/*") != std::string_view::npos) return 0;
    }
}

/// The first line of the comments, attributes and decorators right above
/// `line`, or `line` itself.
int first_line_with_comment(const SourceFile& file, int line) {
    const std::string_view path = file.path();
    const std::string_view ext = path.substr(std::min(path.rfind('.'), path.size()));
    const bool hash_comments = ext == ".py" || ext == ".rb" || ext == ".php";
    const bool bracket_attributes = ext == ".cs";
    int first = line;
    while (first > 1) {
        const std::string_view above = trimmed(file.line(first - 1));
        const bool line_comment = above.starts_with("//") ||
                                  (hash_comments && above.starts_with("#"));
        if (!line_comment && above.ends_with("*/")) {
            const int open = first_line_of_block_comment(file, first - 1);
            if (open == 0) break;
            first = open;
            continue;
        }
        const bool belongs =
            line_comment || above.starts_with("#[") ||
            above.starts_with("@") || above.starts_with("template<") ||
            above.starts_with("template <") ||
            (bracket_attributes && above.starts_with("["));
        if (!belongs) break;
        --first;
    }
    return first;
}

LineSpan span_of(const SourceFile& file, const Symbol& symbol) {
    const int line = std::clamp(symbol.line, 1, std::max(1, file.line_count()));
    return {first_line_with_comment(file, line),
            std::clamp(symbol.end_line, line, std::max(line, file.line_count()))};
}

std::string to_text(LineSpan span) {
    return std::to_string(span.first) + "-" + std::to_string(span.last);
}

std::string described(const EnhancedSymbol& sym) {
    std::string out(to_string(sym.symbol.type));
    out += ' ';
    if (!sym.receiver_type.empty() &&
        sym.symbol.name.find("::") == std::string::npos) {
        out += sym.receiver_type + ".";
    }
    return out + sym.symbol.name;
}

bool is_code_with_body(const EnhancedSymbol& sym) {
    switch (sym.symbol.type) {
        case SymbolType::Function:
        case SymbolType::Method:
        case SymbolType::Constructor:
        case SymbolType::Operator:
        case SymbolType::Indexer:
        case SymbolType::Property:
            return !sym.symbol.is_local;
        default:
            return false;
    }
}

class SourceAnswer {
  public:
    SourceAnswer(const MasterIndex& index, int max_lines, const std::string& at)
        : index_(index),
          root_(index.config().project.root),
          symbols_(index.ref_tracker().pin()),
          max_lines_(std::max(1, max_lines)),
          at_(at) {}

    /// Collects the elements instead of printing their code.
    void only_elements() { elements_.emplace(); }
    std::vector<SymbolHandle> take_elements() && {
        return std::move(*elements_);
    }
    void add_all(const std::vector<std::string>& targets) {
        for (std::string_view list : targets) {
            while (true) {
                const size_t comma = list.find(',');
                add(list.substr(0, comma));
                if (comma == std::string_view::npos) break;
                list.remove_prefix(comma + 1);
            }
        }
    }
    void add(std::string_view target);
    ShownSource take() && { return std::move(out_); }

  private:
    void add_range(std::string_view asked_file, LineSpan asked,
                   std::string_view target);
    void add_symbols(std::string_view asked_file, std::string_view name,
                     std::string_view target);
    std::vector<SymbolHandle> matches(std::string_view asked_file,
                                      std::string_view name) const;
    std::string nothing_named(std::string_view asked_file,
                              std::string_view name) const;

    void print(const SourceFile& file, LineSpan span);
    void print_head(const SourceFile& file, const EnhancedSymbol& sym,
                    LineSpan span);
    void print_outline(const SourceFile& file, const EnhancedSymbol& sym,
                       LineSpan rest);
    void note(const std::string& text) { out_.text += "... " + text + "\n"; }
    void note_stale(const SourceFile& file, bool stale) {
        if (stale) {
            note(file.path() + " has changed since it was indexed; this may "
                 "not be its code now. Ask again in a moment, or read it");
        }
    }
    void miss(std::string_view target, const std::string& why) {
        out_.text += why + "\n";
        out_.not_found.emplace_back(target);
    }
    std::string path_of(FileID id) const {
        return std::string(relative_to_root(index_.get_file_path(id), root_));
    }

    /// `lci <verb>` for one thing in the version of the code shown here.
    std::string command(const char* verb, const std::string& target) const {
        return std::string("lci ") + verb +
               (at_.empty() ? "" : " --at " + shell_quoted(at_)) + " " +
               shell_quoted(target);
    }
    std::string show_lines_command(const SourceFile& file, LineSpan span) const {
        return command("show", file.path() + ":" + to_text(span));
    }
    std::string no_such_file(std::string_view asked) const {
        return at_.empty() ? why_not_indexed(root_, std::string(asked))
                           : not_in_commit(asked, at_);
    }

    const MasterIndex& index_;
    std::string root_;
    std::shared_ptr<const ReferenceTracker::Snapshot> symbols_;
    int max_lines_;
    std::string at_;
    std::optional<std::vector<SymbolHandle>> elements_;
    ShownSource out_;
};

/// `120` or `120-180`.
std::optional<LineSpan> parse_lines(std::string_view s) {
    LineSpan out;
    const char* end = s.data() + s.size();
    auto [next, error] = std::from_chars(s.data(), end, out.first);
    if (error != std::errc{}) return std::nullopt;
    if (next == end) {
        out.last = out.first;
        return out;
    }
    if (*next != '-') return std::nullopt;
    auto [stop, last_error] = std::from_chars(next + 1, end, out.last);
    if (last_error != std::errc{} || stop != end) return std::nullopt;
    return out;
}

/// The colon between file and name. `::` belongs to the name, and the one of
/// `C:/src` to the file. One with nothing before it names no file.
size_t file_colon(std::string_view target) {
    for (size_t i = target.size(); i-- > 1;) {
        if (target[i] != ':') continue;
        if (target[i - 1] == ':') {
            --i;
            continue;
        }
        const bool drive = i == 1 && target.substr(2).starts_with('/');
        return drive ? std::string_view::npos : i;
    }
    return std::string_view::npos;
}

void SourceAnswer::add(std::string_view target) {
    target = trimmed(target);
    if (target.empty()) return;
    ++out_.asked;
    if (!out_.text.empty()) out_.text += '\n';
    std::string spelled(target);
    // The index holds every path with '/', on Windows too.
    std::replace(spelled.begin(), spelled.end(), '\\', '/');
    const size_t colon = file_colon(spelled);
    if (colon == std::string::npos) return add_symbols({}, spelled, target);
    const auto file = std::string_view(spelled).substr(0, colon);
    const auto part = std::string_view(spelled).substr(colon + 1);
    if (const auto lines = parse_lines(part)) {
        return add_range(file, *lines, target);
    }
    add_symbols(file, part, target);
}

void SourceAnswer::print(const SourceFile& file, LineSpan span) {
    for (int n = span.first; n <= std::min(span.last, file.line_count()); ++n) {
        out_.text += file.line(n);
        out_.text += '\n';
    }
}

void SourceAnswer::add_range(std::string_view asked_file, LineSpan asked,
                             std::string_view target) {
    const auto choice = find_indexed_file(index_, asked_file,
                                          /*wildcards=*/false);
    if (!choice) {
        return miss(target, no_such_file(asked_file));
    }
    const SourceFile file(index_, choice->id);
    if (asked.first < 1 || asked.last < asked.first ||
        asked.first > file.line_count()) {
        return miss(target, "no lines " + to_text(asked) + " in " +
                                file.path() + ": it has " +
                                std::to_string(file.line_count()) + " lines");
    }
    const int end = std::min(asked.last, file.line_count());
    asked.last = end;
    if (elements_) {
        std::vector<std::pair<LineSpan, SymbolHandle>> on_them;
        for (auto& sym : symbols_->get_file_enhanced_symbols(choice->id)) {
            if (!is_code_with_body(*sym)) continue;
            const LineSpan span = span_of(file, sym->symbol);
            if (span.touches(asked)) on_them.emplace_back(span, sym);
        }
        if (on_them.empty()) {
            return miss(target, "no function in " + file.path() + ":" +
                                    to_text(asked));
        }
        for (const auto& [span, sym] : on_them) {
            const bool has_another_inside = std::any_of(
                on_them.begin(), on_them.end(), [&](const auto& other) {
                    return other.first.size() < span.size() &&
                           span.holds(other.first);
                });
            if (!has_another_inside) elements_->push_back(sym);
        }
        return;
    }
    if (asked.size() > max_lines_) asked.last = asked.first + max_lines_ - 1;

    // The functions that the lines touch, the longest first: one that does
    // not fit leaves its place to those inside it.
    struct Touched {
        const EnhancedSymbol* sym;
        LineSpan span;
    };
    std::vector<Touched> touched;
    const auto file_symbols = symbols_->get_file_enhanced_symbols(choice->id);
    for (const auto& sym : file_symbols) {
        if (!sym || !is_code_with_body(*sym)) continue;
        const LineSpan span = span_of(file, sym->symbol);
        if (span.touches(asked)) touched.push_back({sym.get(), span});
    }
    std::sort(touched.begin(), touched.end(),
              [](const Touched& a, const Touched& b) {
                  return std::make_tuple(-a.span.size(), a.span.first,
                                         a.sym->id) <
                         std::make_tuple(-b.span.size(), b.span.first,
                                         b.sym->id);
              });
    LineSpan shown = asked;
    std::vector<const Touched*> whole;
    std::vector<const Touched*> cut;
    for (const Touched& t : touched) {
        if (shown.holds(t.span)) {
            const bool inside_another =
                std::any_of(whole.begin(), whole.end(), [&](const Touched* w) {
                    return w->span.holds(t.span);
                });
            if (!inside_another) whole.push_back(&t);
            continue;
        }
        const LineSpan wider{std::min(shown.first, t.span.first),
                             std::max(shown.last, t.span.last)};
        if (wider.size() <= max_lines_) {
            shown = wider;
            whole.push_back(&t);
        } else {
            cut.push_back(&t);
        }
    }

    std::sort(whole.begin(), whole.end(),
              [](const Touched* a, const Touched* b) {
                  return a->span.first < b->span.first;
              });
    out_.text += file.path() + ":" + to_text(shown);
    for (size_t i = 0; i < whole.size() && i < 5; ++i) {
        out_.text += (i == 0 ? " " : ", ") + described(*whole[i]->sym);
    }
    if (whole.size() > 5) {
        out_.text += " and " + std::to_string(whole.size() - 5) + " more";
    }
    out_.text += '\n';
    note_stale(file, file.stale() ||
                         std::any_of(whole.begin(), whole.end(),
                                     [&](const Touched* t) {
                                         return file.stale_at(t->sym->symbol,
                                                              t->span);
                                     }));
    if (choice->ambiguous_total > 1) {
        note(std::to_string(choice->ambiguous_total) +
             " files end in this path; this is the first. Give more of the "
             "path for another");
    }
    print(file, shown);
    if (shown.last < end) {
        note("lines " + to_text({shown.last + 1, end}) + " not shown: " +
             show_lines_command(
                 file, {shown.last + 1, std::min(end, shown.last + max_lines_)}));
    }
    for (const Touched* t : cut) {
        note("part of " + described(*t->sym) + ", lines " + to_text(t->span) +
             ": " + show_lines_command(file, t->span) + " --max-lines " +
             std::to_string(t->span.size()));
    }
}

/// True for the names of `sym` that `name` can stand for: its own, and that
/// behind the type or module it is in (`Type.Name`, `Type::Name`).
bool goes_by(const EnhancedSymbol& sym, std::string_view name) {
    if (name.empty()) return false;  // As closures are called in the index.
    if (sym.symbol.name == name) return true;
    const std::string_view own = last_name(name);
    if (last_name(sym.symbol.name) != own) return false;
    if (own.size() == name.size()) return true;
    std::string_view owner = name.substr(0, name.size() - own.size());
    owner.remove_suffix(owner.ends_with("::") ? 2 : 1);
    if (owner.empty()) return false;
    owner = last_name(owner);
    if (sym.receiver_type == owner) return true;
    std::string_view of_name = sym.symbol.name;
    of_name.remove_suffix(own.size());
    if (of_name.ends_with("::")) of_name.remove_suffix(2);
    if (last_name(of_name) == owner) return true;
    return std::any_of(sym.scope_chain.begin(), sym.scope_chain.end(),
                       [&](const ScopeInfo& s) { return s.name == owner; });
}

std::vector<SymbolHandle> SourceAnswer::matches(std::string_view asked_file,
                                                std::string_view name) const {
    auto found = symbols_->find_symbols_by_name(name);
    if (last_name(name).size() != name.size()) {
        for (auto& sym : symbols_->find_symbols_by_name(last_name(name))) {
            found.push_back(std::move(sym));
        }
    }
    std::erase_if(found, [&](const SymbolHandle& sym) {
        return !goes_by(*sym, name);
    });
    if (!asked_file.empty()) {
        const bool exact = std::any_of(
            found.begin(), found.end(), [&](const SymbolHandle& sym) {
                return is_the_path(index_.get_file_path(sym->symbol.file_id),
                                   root_, asked_file);
            });
        std::erase_if(found, [&](const SymbolHandle& sym) {
            const std::string path = index_.get_file_path(sym->symbol.file_id);
            if (exact) return !is_the_path(path, root_, asked_file);
            return !path_matches_glob(path, asked_file) &&
                   !path_matches_glob(relative_to_root(path, root_),
                                      asked_file);
        });
    }
    // What a reader of the name means first: code and types, then data, then
    // declarations whose body is elsewhere, then locals.
    auto rank = [](const Symbol& s) {
        if (s.is_local) return 3;
        if (s.declaration_only) return 2;
        switch (s.type) {
            case SymbolType::Variable:
            case SymbolType::Constant:
            case SymbolType::Field:
            case SymbolType::EnumMember:
                return 1;
            default:
                return 0;
        }
    };
    std::vector<std::tuple<int, std::string, int, SymbolID, SymbolHandle>> order;
    order.reserve(found.size());
    for (auto& sym : found) {
        order.emplace_back(rank(sym->symbol),
                           index_.get_file_path(sym->symbol.file_id),
                           sym->symbol.line, sym->id, sym);
    }
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
        return std::tie(std::get<0>(a), std::get<1>(a), std::get<2>(a),
                        std::get<3>(a)) <
               std::tie(std::get<0>(b), std::get<1>(b), std::get<2>(b),
                        std::get<3>(b));
    });
    found.clear();
    for (auto& entry : order) {
        SymbolHandle& sym = std::get<4>(entry);
        if (found.empty() || found.back()->id != sym->id) {
            found.push_back(std::move(sym));
        }
    }
    return found;
}

std::string SourceAnswer::nothing_named(std::string_view asked_file,
                                        std::string_view name) const {
    const std::string shown(name);
    if (asked_file.empty()) {
        if (const auto file = find_indexed_file(index_, name, false)) {
            const std::string path(relative_to_root(file->path, root_));
            return path + " is a file. Its functions: " +
                   command("browse", path) + "; its lines: " +
                   command("show", path + ":1-" + std::to_string(max_lines_));
        }
        return "no symbol named " + shown +
               " in the index. As text: " + command("search", shown);
    }
    const auto file = find_indexed_file(index_, asked_file, false);
    if (!file) return no_such_file(asked_file);
    const std::string path(relative_to_root(file->path, root_));
    const FileGaps gaps = find_file_gaps(index_, file->id);
    if (!gaps.symbols_unknown.empty()) {
        return "the symbols of " + path + " are unknown (" +
               std::string(gaps.symbols_unknown) +
               "): ask for its lines, as in " + shell_quoted(path + ":1-200");
    }
    return "no symbol named " + shown + " in " + path +
           ". What it has: " + command("browse", path);
}

void SourceAnswer::add_symbols(std::string_view asked_file,
                               std::string_view name,
                               std::string_view target) {
    auto found = matches(asked_file, name);
    if (found.empty()) return miss(target, nothing_named(asked_file, name));

    int locals = 0;
    if (!found.front()->symbol.is_local) {
        locals = static_cast<int>(
            std::erase_if(found, [](const SymbolHandle& sym) {
                return sym->symbol.is_local;
            }));
    }
    if (elements_) {
        elements_->insert(elements_->end(), found.begin(), found.end());
        return;
    }

    int left = max_lines_;
    struct Shown {
        FileID file;
        LineSpan span;
    };
    std::vector<Shown> whole;
    std::vector<std::string> listed;
    std::string unreadable;
    for (const SymbolHandle& sym : found) {
        const SourceFile file(index_, sym->symbol.file_id);
        if (file.line_count() == 0) {
            unreadable = file.path() + " was indexed with " + described(*sym) +
                         ", but cannot be read now";
            continue;
        }
        const LineSpan span = span_of(file, sym->symbol);
        // A constructor inside the class of the same name is already there.
        if (std::any_of(whole.begin(), whole.end(), [&](const Shown& s) {
                return s.file == sym->symbol.file_id && s.span.holds(span);
            })) {
            continue;
        }
        const bool first = left == max_lines_;
        if (span.size() > left && !first) {
            listed.push_back(file.path() + ":" + to_text(span) + " " +
                             described(*sym));
            continue;
        }
        if (!first) out_.text += '\n';
        out_.text += file.path() + ":" + to_text(span) + " " +
                     described(*sym) + "\n";
        note_stale(file, file.stale_at(sym->symbol, span));
        if (span.size() > left) {
            print_head(file, *sym, span);
            left = 0;
            continue;
        }
        print(file, span);
        whole.push_back({sym->symbol.file_id, span});
        left -= span.size();
    }
    if (!unreadable.empty()) {
        if (left == max_lines_) return miss(target, unreadable);
        note(unreadable);
    }
    if (!listed.empty()) {
        constexpr size_t kMostListed = 20;
        note(std::to_string(listed.size()) + " more named " +
             std::string(name) + ", not shown; lci show takes each of these:");
        for (size_t i = 0; i < std::min(listed.size(), kMostListed); ++i) {
            out_.text += "  " + listed[i] + "\n";
        }
        if (listed.size() > kMostListed) {
            note("and " + std::to_string(listed.size() - kMostListed) +
                 " more" +
                 (at_.empty() ? ": lci def " + shell_quoted(last_name(name))
                              : std::string()));
        }
    }
    if (locals > 0) {
        note(std::to_string(locals) + " local variable" +
             (locals == 1 ? "" : "s") + " of this name left out");
    }
}

void SourceAnswer::print_head(const SourceFile& file, const EnhancedSymbol& sym,
                              LineSpan span) {
    const LineSpan head{span.first,
                        span.first + std::max(1, max_lines_ / 4) - 1};
    const LineSpan rest{head.last + 1, span.last};
    print(file, head);
    note("lines " + to_text(rest) + " not shown. In them:");
    print_outline(file, sym, rest);
    note("next: " +
         show_lines_command(
             file, {rest.first, std::min(rest.last, head.last + max_lines_)}) +
         "; all: " + show_lines_command(file, span) + " --max-lines " +
         std::to_string(span.size()));
}

void SourceAnswer::print_outline(const SourceFile& file,
                                 const EnhancedSymbol& sym, LineSpan rest) {
    constexpr int kMostEntries = 60;
    int entries = 0;
    auto entry = [&](const std::string& text) {
        if (++entries <= kMostEntries) out_.text += "  " + text + "\n";
    };

    const auto file_symbols =
        symbols_->get_file_enhanced_symbols(sym.symbol.file_id);
    int covered = 0;
    for (const EnhancedSymbol* inner :
         build_file_outline(file_symbols, {}).symbols) {
        const LineSpan span = span_of(file, inner->symbol);
        if (inner->id == sym.id || !rest.holds(span)) continue;
        if (span.last <= covered) continue;  // inside the one before
        covered = span.last;
        entry(to_text(span) + " " + described(*inner));
    }

    if (entries == 0) {
        // A long function has no symbols inside: the lines that open a block
        // at its outermost level stand for them.
        auto indent = [&](int n) {
            const size_t at = file.line(n).find_first_not_of(" \t");
            return at == std::string_view::npos ? -1 : static_cast<int>(at);
        };
        int base = -1;
        for (int n = rest.first; n < rest.last; ++n) {
            const int here = indent(n);
            if (here >= 0 && (base < 0 || here < base)) base = here;
        }
        for (int n = rest.first; n < rest.last; ++n) {
            if (indent(n) != base) continue;
            int next = n + 1;
            while (next < rest.last && indent(next) < 0) ++next;
            const std::string_view text = trimmed(file.line(n));
            const bool has_word =
                text.find_first_not_of("{}()[];,") != std::string_view::npos;
            if (indent(next) > base && has_word) {
                entry(std::to_string(n) + "\t" + std::string(text));
            }
        }
    }
    if (entries > kMostEntries) {
        note("and " + std::to_string(entries - kMostEntries) + " more");
    }
}

}  // namespace

std::string shell_quoted(std::string_view s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}

ElementSource element_source(const MasterIndex& index,
                             const EnhancedSymbol& sym, int max_lines,
                             bool compare_with_disk) {
    ElementSource out;
    const SourceFile file(index, sym.symbol.file_id, compare_with_disk);
    if (file.line_count() == 0) return out;
    const LineSpan span = span_of(file, sym.symbol);
    out.stale = file.stale_at(sym.symbol, span);
    const int last = std::min(span.last, span.first + max_lines - 1);
    for (int n = span.first; n <= last; ++n) {
        out.text += file.line(n);
        out.text += '\n';
    }
    out.lines_left_out = span.last - last;
    return out;
}

ShownSource show_source(const MasterIndex& index,
                        const std::vector<std::string>& targets,
                        int max_lines, const std::string& at) {
    return index.read_one_generation([&] {
        SourceAnswer answer(index, max_lines, at);
        answer.add_all(targets);
        return std::move(answer).take();
    });
}

NamedElements elements_named(const MasterIndex& index,
                             const std::vector<std::string>& targets,
                             const std::string& at) {
    SourceAnswer answer(index, kShowMaxLines, at);
    answer.only_elements();
    answer.add_all(targets);
    NamedElements out;
    // Two targets can name the same one.
    absl::flat_hash_set<SymbolID> seen;
    for (SymbolHandle& sym : std::move(answer).take_elements()) {
        if (seen.insert(sym->id).second) out.elements.push_back(std::move(sym));
    }
    ShownSource told = std::move(answer).take();
    out.not_found = std::move(told.not_found);
    out.why = std::move(told.text);
    out.asked = told.asked;
    return out;
}

}  // namespace lci
