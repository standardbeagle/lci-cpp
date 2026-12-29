#include <lci/core/semantic_annotator.h>
#include <lci/core/file_content_store.h>
#include <lci/core/portable.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>
#include <lci/language_map.h>
#include <lci/search/search_engine.h>
#include <lci/symbol.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

#include <absl/strings/ascii.h>
#include <nlohmann/json.hpp>
#include <re2/re2.h>

namespace lci {

// ---------------------------------------------------------------------------
// SemanticAnnotator
// ---------------------------------------------------------------------------

namespace {
// Helper: build a quiet RE2 (no stderr spam if the pattern is ever bad).
std::unique_ptr<RE2> mk(const char* pat) {
    RE2::Options opts(RE2::Quiet);
    opts.set_log_errors(false);
    return std::make_unique<RE2>(pat, opts);
}

bool path_matches_manifest_target(std::string_view full_path,
                                  std::string_view rel_path,
                                  std::string_view target) {
    if (target.empty()) return true;
    if (full_path == target || rel_path == target) return true;
    if (full_path.size() > target.size() &&
        full_path.substr(full_path.size() - target.size()) == target) {
        return true;
    }
    if (rel_path.size() > target.size() &&
        rel_path.substr(rel_path.size() - target.size()) == target) {
        return true;
    }
    return false;
}

std::vector<std::string> json_string_array(const nlohmann::json& j) {
    std::vector<std::string> out;
    if (!j.is_array()) return out;
    out.reserve(j.size());
    for (const auto& item : j) {
        if (item.is_string()) out.push_back(item.get<std::string>());
    }
    return out;
}

absl::flat_hash_map<std::string, std::string> json_string_map(
    const nlohmann::json& j) {
    absl::flat_hash_map<std::string, std::string> out;
    if (!j.is_object()) return out;
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (it.value().is_string()) {
            out[it.key()] = it.value().get<std::string>();
        } else if (it.value().is_number_integer()) {
            out[it.key()] = std::to_string(it.value().get<int64_t>());
        } else if (it.value().is_number_float()) {
            out[it.key()] = std::to_string(it.value().get<double>());
        } else if (it.value().is_boolean()) {
            out[it.key()] = it.value().get<bool>() ? "true" : "false";
        }
    }
    return out;
}

// Returns the byte offset of the first `@lci:` marker that sits inside a
// COMMENT token on `line`, or npos when every occurrence is inside a string /
// char literal or ordinary code. ANA-3: without this the annotator scanned raw
// text, so `const char* s = "@lci:labels[x]";` minted a real label and seeded
// the side-effect propagator / entry_signatures' confidence=annotated.
//
// Classification reuses the single shared whole-line predicate
// `lci::line_is_comment_only` (so `#` is a comment only where the language
// says so, and a C/C++ preprocessor line is never a comment) and then scans
// left-to-right for a `//`/`/*`/`#` opener that lies before the marker while
// honouring string/char literals and same-line block closers. This mirrors the
// column-aware rule the CLI/`--comments-only` path uses; the annotator lives
// in core and cannot include the CLI-layer ast_filters header.
size_t first_marker_in_comment(std::string_view line, LangId lang) {
    constexpr std::string_view kMarker = "@lci:";
    if (line.find(kMarker) == std::string_view::npos) {
        return std::string_view::npos;
    }

    // A line whose trimmed form is entirely comment body makes every column
    // (including any marker) a comment byte.
    if (line_is_comment_only(line, lang)) return line.find(kMarker);

    // Collect the [start,end) comment ranges introduced on THIS line, then
    // return the first marker that falls inside one. Ranges, not a single
    // opener: a line can hold a marker in a string literal AND a real marker in
    // a trailing comment (`const char* s = "@lci:x"; // @lci:labels[real]`).
    // The first marker must not decide the answer.
    auto marker_in = [&](size_t start, size_t end) -> size_t {
        size_t p = line.find(kMarker);
        while (p != std::string_view::npos) {
            if (p >= start && p < end) return p;
            p = line.find(kMarker, p + 1);
        }
        return std::string_view::npos;
    };

    enum class State { Code, SingleQuote, DoubleQuote, BlockComment };
    State state = State::Code;
    size_t i = 0;
    while (i < line.size()) {
        const char c = line[i];
        switch (state) {
            case State::Code: {
                // Inline `// ...`: comment runs to end of line.
                if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') {
                    return marker_in(i, line.size());
                }
                // `#` opens a comment only where the language says so. Ask the
                // shared predicate on the tail: `#include` in C/C++ is code,
                // `# note` in Python is comment.
                if (c == '#') {
                    if (line_is_comment_only(line.substr(i), lang)) {
                        return marker_in(i, line.size());
                    }
                    ++i;
                    continue;
                }
                // `/* ...`: comment from `i` until a same-line `*/` (or EOL).
                if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') {
                    const size_t close = line.find("*/", i + 2);
                    if (close == std::string_view::npos) {
                        return marker_in(i, line.size());
                    }
                    const size_t hit = marker_in(i, close + 2);
                    if (hit != std::string_view::npos) return hit;
                    i = close + 2;
                    continue;
                }
                if (c == '\'') { state = State::SingleQuote; ++i; continue; }
                if (c == '"') { state = State::DoubleQuote; ++i; continue; }
                ++i;
                break;
            }
            case State::SingleQuote: {
                if (c == '\\' && i + 1 < line.size()) { i += 2; continue; }
                if (c == '\'') { state = State::Code; ++i; continue; }
                ++i;
                break;
            }
            case State::DoubleQuote: {
                if (c == '\\' && i + 1 < line.size()) { i += 2; continue; }
                if (c == '"') { state = State::Code; ++i; continue; }
                ++i;
                break;
            }
            case State::BlockComment: {
                if (c == '*' && i + 1 < line.size() && line[i + 1] == '/') {
                    state = State::Code;
                    i += 2;
                    continue;
                }
                ++i;
                break;
            }
        }
    }
    return std::string_view::npos;
}

// Returns true when the marker at `marker` sits inside a string/char literal
// on `line`. Used to reject a `*`-continuation false positive like
// `*p = "@lci:labels[x]";`, whose marker is DATA even though the line opens
// with `*` the way a block-comment continuation does.
bool marker_in_string_literal(std::string_view line, size_t marker, LangId lang) {
    enum class State { Code, SingleQuote, DoubleQuote };
    State state = State::Code;
    size_t i = 0;
    while (i < line.size()) {
        const char c = line[i];
        switch (state) {
            case State::Code: {
                if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') {
                    return false;  // comment tail; marker past here is comment
                }
                if (c == '#') {
                    // A '#include' line is code; a Python '# ...' is comment.
                    if (line_is_comment_only(line.substr(i), lang)) return false;
                    ++i;
                    continue;
                }
                if (c == '\'') { state = State::SingleQuote; ++i; continue; }
                if (c == '"') { state = State::DoubleQuote; ++i; continue; }
                ++i;
                break;
            }
            case State::SingleQuote: {
                if (c == '\\' && i + 1 < line.size()) { i += 2; continue; }
                if (c == '\'') { state = State::Code; ++i; continue; }
                if (i == marker) return true;
                ++i;
                break;
            }
            case State::DoubleQuote: {
                if (c == '\\' && i + 1 < line.size()) { i += 2; continue; }
                if (c == '"') { state = State::Code; ++i; continue; }
                if (i == marker) return true;
                ++i;
                break;
            }
        }
    }
    return false;
}

bool line_has_annotation(LangId lang, std::string_view trimmed) {
    // A block-comment continuation (" * @lci:...") is handled by
    // first_marker_in_comment only when the opener is on the same line, which
    // it is not; the whole-line predicate also declines it. Accept it when the
    // line is a continuation inside a C-style block comment: the trimmed form
    // starts with '*' and the annotator's block-boundary walk has already
    // established the line sits in a contiguous comment block. `*/` alone is
    // never an annotation, and a marker that is actually INSIDE a string on
    // such a line (`*p = "@lci:labels[x]";`) is DATA, not a continuation.
    const size_t marker = first_marker_in_comment(trimmed, lang);
    if (marker != std::string_view::npos) {
        return true;
    }
    if (!trimmed.empty() && trimmed.front() == '*' &&
        trimmed.substr(0, 2) != "*/") {
        const size_t cont = trimmed.find("@lci:");
        if (cont != std::string_view::npos &&
            !marker_in_string_literal(trimmed, cont, lang)) {
            return true;
        }
    }
    return false;
}
}  // namespace

SemanticAnnotator::Patterns SemanticAnnotator::make_patterns() {
    Patterns p;
    // Text up to the end of the comment. Brackets around it are optional.
    p.name               = mk(R"(@lci:name(?:\[([^\]]+)\]|[ \t]+(.+)))");
    p.desc               = mk(R"(@lci:desc(?:\[([^\]]+)\]|[ \t]+(.+)))");
    p.labels             = mk(R"(@lci:labels?\[([^\]]+)\])");
    p.category           = mk(R"(@lci:category\[([^\]]+)\])");
    p.tags               = mk(R"(@lci:tags?\[([^\]]+)\])");
    p.deps               = mk(R"(@lci:deps?\[([^\]]+)\])");
    p.provides           = mk(R"(@lci:provides?\[([^\]]+)\])");
    p.metrics            = mk(R"(@lci:metrics?\[([^\]]+)\])");
    p.attr               = mk(R"(@lci:attr(?:ibutes?)?\[([^\]]+)\])");
    p.exclude            = mk(R"(@lci:exclude\[([^\]]+)\])");
    p.loop_weight        = mk(R"(@lci:loop-weight\[([0-9.]+)\])");
    p.loop_bounded       = mk(R"(@lci:loop-bounded\[([0-9]+)\])");
    p.call_frequency     = mk(R"(@lci:call-frequency\[([^\]]+)\])");
    p.propagation_weight = mk(R"(@lci:propagation-weight\[([0-9.]+)\])");
    return p;
}

SemanticAnnotator::SemanticAnnotator() : patterns_(make_patterns()) {}

void SemanticAnnotator::extract_annotations(
    FileID file_id, std::string_view file_path, std::string_view content,
    const std::vector<Symbol>& symbols) {
    if (content.find("@lci:") == std::string_view::npos) return;

    // Split content into lines
    std::vector<std::string_view> lines;
    size_t start = 0;
    while (start < content.size()) {
        size_t end = content.find('\n', start);
        if (end == std::string_view::npos) {
            lines.push_back(content.substr(start));
            break;
        }
        lines.push_back(content.substr(start, end - start));
        start = end + 1;
    }

    // ANA-3: annotations are only valid inside real comments. The language of
    // the file is needed to classify a line's columns (a `#` is a comment only
    // in Python/Ruby/PHP, never in a C/C++ preprocessor line).
    const LangId lang = language_info_for_path(file_path).language;

    for (const auto& symbol : symbols) {
        auto* annotation =
            extract_symbol_annotation(file_id, symbol, lang, lines);
        if (annotation) {
            SymbolID sym_id =
                annotation_key(file_id, symbol.line, symbol.column);

            annotation->file_id = file_id;
            annotation->symbol_id = sym_id;

            // Build the AnnotatedSymbol once and clone into each per-key
            // index. Move into annotations_ at the end so the file/symbol map
            // takes ownership of the annotation body.
            AnnotatedSymbol entry{
                file_id, sym_id, symbol.name, symbol.line,
                *annotation, std::string(file_path)};

            // Index by labels
            for (const auto& label : annotation->labels) {
                label_index_[label].push_back(entry);
            }
            // Index by category (single-valued, optional).
            if (!annotation->category.empty()) {
                category_index_[annotation->category].push_back(entry);
            }

            annotations_[file_id][sym_id] = std::move(*annotation);
        }
    }
}

void SemanticAnnotator::add_annotation(FileID file_id, SymbolID symbol_id,
                                       const std::string& symbol_name,
                                       int line,
                                       const std::string& file_path,
                                       SemanticAnnotation annotation) {
    annotation.file_id = file_id;
    annotation.symbol_id = symbol_id;
    if (annotation.start_line == 0) annotation.start_line = line;
    if (annotation.end_line == 0) annotation.end_line = line;

    // The new one takes the place of the one held, in the indexes too.
    if (const auto* held = get_annotation(file_id, symbol_id)) {
        const auto drop = [&](auto& by_word, const std::string& word) {
            const auto it = by_word.find(word);
            if (it == by_word.end()) return;
            std::erase_if(it->second, [&](const AnnotatedSymbol& s) {
                return s.file_id == file_id && s.symbol_id == symbol_id;
            });
            if (it->second.empty()) by_word.erase(it);
        };
        for (const auto& label : held->labels) drop(label_index_, label);
        drop(category_index_, held->category);
    }

    AnnotatedSymbol entry{
        file_id, symbol_id, symbol_name, line, annotation, file_path};

    for (const auto& label : annotation.labels) {
        label_index_[label].push_back(entry);
    }
    if (!annotation.category.empty()) {
        category_index_[annotation.category].push_back(entry);
    }
    annotations_[file_id][symbol_id] = std::move(annotation);
}

const SemanticAnnotation* SemanticAnnotator::get_annotation(
    FileID file_id, SymbolID symbol_id) const {
    auto file_it = annotations_.find(file_id);
    if (file_it == annotations_.end()) return nullptr;
    auto sym_it = file_it->second.find(symbol_id);
    if (sym_it == file_it->second.end()) return nullptr;
    return &sym_it->second;
}

std::vector<const AnnotatedSymbol*> SemanticAnnotator::get_symbols_by_label(
    std::string_view label) const {
    std::vector<const AnnotatedSymbol*> result;
    auto it = label_index_.find(std::string(label));
    if (it != label_index_.end()) {
        result.reserve(it->second.size());
        for (const auto& sym : it->second) {
            result.push_back(&sym);
        }
    }
    return result;
}

std::vector<const AnnotatedSymbol*> SemanticAnnotator::get_symbols_by_category(
    std::string_view category) const {
    std::vector<const AnnotatedSymbol*> result;
    auto it = category_index_.find(std::string(category));
    if (it != category_index_.end()) {
        result.reserve(it->second.size());
        for (const auto& sym : it->second) {
            result.push_back(&sym);
        }
    }
    return result;
}

int SemanticAnnotator::populate_from_index(const MasterIndex& index) {
    // Walk every indexed file. For each: pull file content + enhanced symbols
    // from the content store + reference tracker, lower EnhancedSymbol* into
    // a vector<Symbol> (extract_annotations's expected shape), then call the
    // existing extraction path. This is the per-MCP-session annotator
    // population step — without it the tool sees only externally seeded
    // labels and category queries return empty.
    int processed = 0;
    const auto& content_store = index.file_content_store();
    const auto files = index.load_snapshot();
    const auto& ref = index.ref_tracker();
    auto rt_snap = ref.pin();

    std::vector<Symbol> file_symbols;  // reused across files (Karpathy: no
                                       // per-file allocator)
    for (FileID fid : index.find_candidate_files("@lci:", false)) {
        const auto held = content_store.get_file(fid);
        std::string on_disk;
        // A large repository lets go of the contents of its files.
        if (!held) on_disk = index.reload_evicted_content(*files, fid);
        const std::string_view content = held ? held->view() : on_disk;
        if (content.empty()) continue;
        auto enhanced = rt_snap->get_file_enhanced_symbols(fid);
        if (enhanced.empty()) continue;

        file_symbols.clear();
        file_symbols.reserve(enhanced.size());
        for (const auto& es : enhanced) {
            if (es) file_symbols.push_back(es->symbol);
        }
        if (file_symbols.empty()) continue;

        std::string path = index.get_file_path(fid);
        extract_annotations(fid, path, content, file_symbols);
        ++processed;
    }
    return processed;
}

int SemanticAnnotator::load_manifest(const MasterIndex& index,
                                     const std::string& path,
                                     std::string* error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(path, ec)) return 0;

    if (fs::is_directory(path, ec)) {
        std::vector<fs::path> files;
        for (const auto& entry : fs::directory_iterator(path, ec)) {
            if (ec) break;
            // error_code: a link that loops must not throw out of the warmup.
            std::error_code entry_ec;
            if (!entry.is_regular_file(entry_ec)) continue;
            if (entry.path().extension() == ".json") files.push_back(entry.path());
        }
        std::sort(files.begin(), files.end());
        int total = 0;
        for (const auto& file : files) {
            total += load_manifest(index, file.string(), error);
        }
        return total;
    }

    std::ifstream in(path);
    if (!in) {
        if (error) *error = "failed to open annotation manifest: " + path;
        return 0;
    }

    nlohmann::json root;
    try {
        in >> root;
    } catch (const std::exception& e) {
        if (error) *error = "failed to parse annotation manifest " + path +
                            ": " + e.what();
        return 0;
    }

    const nlohmann::json* entries = nullptr;
    if (root.is_array()) {
        entries = &root;
    } else if (root.contains("annotations") && root["annotations"].is_array()) {
        entries = &root["annotations"];
    }
    if (entries == nullptr) {
        if (error) {
            *error = "annotation manifest must be an array or contain "
                     "'annotations': " + path;
        }
        return 0;
    }

    const std::string& project_root = index.config().project.root;
    auto rt_snap = index.ref_tracker().pin();
    int resolved = 0;

    for (const auto& item : *entries) {
        if (!item.is_object()) continue;
        std::string file = item.value("file", "");
        if (file.empty()) file = item.value("path", "");
        std::string symbol = item.value("symbol", "");
        if (symbol.empty()) symbol = item.value("name", "");
        int line = item.value("line", 0);

        ReferenceTracker::Snapshot::SymbolHandle match;
        std::string match_path;
        for (FileID fid : index.get_all_file_ids()) {
            std::string full_path = index.get_file_path(fid);
            std::string rel_path(relative_to_root(full_path, project_root));
            if (!path_matches_manifest_target(full_path, rel_path, file)) {
                continue;
            }
            for (const auto& es : rt_snap->get_file_enhanced_symbols(fid)) {
                if (!es) continue;
                bool symbol_ok = symbol.empty() ||
                                 es->symbol.name == symbol ||
                                 (!es->receiver_type.empty() &&
                                  es->receiver_type + "." + es->symbol.name ==
                                      symbol);
                bool line_ok = line <= 0 || es->symbol.line == line ||
                               (es->symbol.line <= line &&
                                es->symbol.end_line >= line);
                if (symbol_ok && line_ok) {
                    match = es;
                    match_path = full_path;
                    break;
                }
            }
            if (match) break;
        }
        if (!match) continue;

        SemanticAnnotation ann;
        ann.labels = json_string_array(item.value("labels", nlohmann::json::array()));
        if (ann.labels.empty()) {
            ann.labels = json_string_array(item.value("label", nlohmann::json::array()));
        }
        ann.name = item.value("display_name", "");
        ann.desc = item.value("desc", "");
        ann.category = item.value("category", "");
        ann.tags = json_string_map(item.value("tags", nlohmann::json::object()));
        ann.excludes = json_string_array(item.value("exclude", nlohmann::json::array()));
        if (ann.excludes.empty()) {
            ann.excludes = json_string_array(item.value("excludes", nlohmann::json::array()));
        }
        ann.provides = json_string_array(item.value("provides", nlohmann::json::array()));
        ann.metrics = json_string_map(item.value("metrics", nlohmann::json::object()));
        ann.attributes = json_string_map(item.value("attributes", nlohmann::json::object()));
        ann.raw_text = item.dump();
        ann.confidence = item.value("confidence", 1.0);
        ann.start_line = line > 0 ? line : match->symbol.line;
        ann.end_line = ann.start_line;
        if (item.contains("call_frequency") && item["call_frequency"].is_string()) {
            ann.call_frequency = item["call_frequency"].get<std::string>();
            ann.has_memory_hints = true;
        }
        if (item.contains("loop_bounded") && item["loop_bounded"].is_number_integer()) {
            ann.loop_bounded = item["loop_bounded"].get<int>();
            ann.has_memory_hints = true;
        }
        if (item.contains("loop_weight") && item["loop_weight"].is_number()) {
            ann.loop_weight = item["loop_weight"].get<double>();
            ann.has_memory_hints = true;
        }
        if (item.contains("propagation_weight") &&
            item["propagation_weight"].is_number()) {
            ann.propagation_weight =
                std::clamp(item["propagation_weight"].get<double>(), 0.0, 1.0);
            ann.has_memory_hints = true;
        }

        bool has_content = !ann.name.empty() || !ann.desc.empty() ||
                           !ann.labels.empty() || !ann.category.empty() ||
                           !ann.tags.empty() || !ann.metrics.empty() ||
                           !ann.attributes.empty() || !ann.excludes.empty() ||
                           !ann.provides.empty() || ann.has_memory_hints;
        if (!has_content) continue;

        const SymbolID key =
            annotation_key(match->symbol.file_id, match->symbol.line,
                           match->symbol.column);
        // What the comment in the code says and the manifest does not.
        if (const auto* held = get_annotation(match->symbol.file_id, key)) {
            if (ann.name.empty()) ann.name = held->name;
            if (ann.desc.empty()) ann.desc = held->desc;
            if (ann.labels.empty()) ann.labels = held->labels;
            if (ann.category.empty()) ann.category = held->category;
            if (ann.excludes.empty()) ann.excludes = held->excludes;
            if (ann.tags.empty()) ann.tags = held->tags;
            if (ann.provides.empty()) ann.provides = held->provides;
            if (ann.metrics.empty()) ann.metrics = held->metrics;
            if (ann.attributes.empty()) ann.attributes = held->attributes;
            if (!ann.has_memory_hints) {
                ann.loop_weight = held->loop_weight;
                ann.loop_bounded = held->loop_bounded;
                ann.call_frequency = held->call_frequency;
                ann.propagation_weight = held->propagation_weight;
                ann.has_memory_hints = held->has_memory_hints;
            }
        }
        add_annotation(match->symbol.file_id, key, match->symbol.name,
                       match->symbol.line, match_path, std::move(ann));
        ++resolved;
    }
    return resolved;
}

int SemanticAnnotator::load_project_manifest(const MasterIndex& index,
                                             std::string* error) {
    namespace fs = std::filesystem;
    fs::path root(index.config().project.root);
    int total = 0;
    total += load_manifest(index, (root / ".lci" / "annotations").string(),
                           error);
    total += load_manifest(index, (root / ".lci" / "annotations.json").string(),
                           error);
    total += load_manifest(index, (root / ".lci-annotations.json").string(),
                           error);
    total += load_manifest(index, (root / "lci-annotations.json").string(),
                           error);
    return total;
}

bool SemanticAnnotator::is_excluded(FileID file_id, SymbolID symbol_id,
                                    std::string_view analysis_type) const {
    auto* ann = get_annotation(file_id, symbol_id);
    if (!ann || ann->excludes.empty()) return false;

    std::string lower_type(analysis_type);
    std::transform(lower_type.begin(), lower_type.end(), lower_type.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    for (const auto& exclude : ann->excludes) {
        std::string lower_exclude = exclude;
        std::transform(lower_exclude.begin(), lower_exclude.end(),
                       lower_exclude.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (lower_exclude == "all" || lower_exclude == lower_type) return true;
    }
    return false;
}

int SemanticAnnotator::total_annotations() const {
    int count = 0;
    for (const auto& [_, file_anns] : annotations_) {
        count += static_cast<int>(file_anns.size());
    }
    return count;
}

int SemanticAnnotator::unique_labels() const {
    return static_cast<int>(label_index_.size());
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

bool SemanticAnnotator::is_annotation_line(std::string_view line,
                                           LangId lang) const {
    return line_has_annotation(lang, line);
}

SemanticAnnotation* SemanticAnnotator::extract_symbol_annotation(
    FileID /*file_id*/, const Symbol& symbol, LangId lang,
    const std::vector<std::string_view>& lines) {

    int start_search = std::max(0, symbol.line - 10);
    int end_search = symbol.line - 1;

    std::vector<std::string_view> annotation_lines;
    std::string raw_text;

    // Scan UPWARD from just above the symbol and stop at the first CODE line
    // (a non-blank line that is not a comment). Only the contiguous comment
    // block immediately preceding the symbol belongs to it — otherwise an
    // annotation bleeds onto every later symbol within the window (two
    // adjacent bare functions shared one @lci:exclude, over-suppressing).
    auto is_comment_or_blank = [](std::string_view t) {
        if (t.empty()) return true;
        return t.rfind("//", 0) == 0 || t.rfind("/*", 0) == 0 ||
               t.front() == '*' || t.front() == '#' ||
               t.rfind("--", 0) == 0 || t.front() == ';';
    };
    // An attribute, annotation or decorator on a line of its own. `@Inject
    // Foo foo;` is a declaration, and `[a, b] = pair;` a statement.
    auto is_attribute = [](std::string_view t) {
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t' ||
                              t.back() == '\r')) {
            t.remove_suffix(1);
        }
        if (t.size() < 2) return false;
        if (t.front() == '[') return t.back() == ']';
        return t.front() == '@' && t.back() != ';' && t.back() != '{' &&
               t.back() != '}';
    };
    // end_search (symbol.line - 1) is the symbol's OWN declaration line in the
    // 0-indexed `lines`; start scanning from the line just above it.
    for (int i = end_search - 1; i >= start_search &&
                                 i < static_cast<int>(lines.size()); --i) {
        auto line = lines[static_cast<size_t>(i)];
        auto trimmed = line;
        while (!trimmed.empty() &&
               (trimmed.front() == ' ' || trimmed.front() == '\t')) {
            trimmed.remove_prefix(1);
        }
        if (is_annotation_line(trimmed, lang)) {
            annotation_lines.push_back(trimmed);
        } else if (annotation_lines.empty() && is_attribute(trimmed)) {
            continue;  // `[Fact]` and `@Override` belong to the symbol below
        } else if (!is_comment_or_blank(trimmed)) {
            break;  // reached the previous symbol / code — boundary
        }
    }
    std::reverse(annotation_lines.begin(), annotation_lines.end());
    for (auto l : annotation_lines) {
        raw_text.append(l);
        raw_text.push_back('\n');
    }

    if (annotation_lines.empty()) return nullptr;

    // Use thread-local storage for the annotation being built
    thread_local SemanticAnnotation annotation;
    annotation = SemanticAnnotation{};
    annotation.raw_text = raw_text;
    annotation.start_line = start_search;
    annotation.end_line = end_search;
    annotation.confidence = 1.0;

    for (auto line : annotation_lines) {
        parse_annotation_line(line, annotation);
    }

    // Only return if we found content
    bool has_content = !annotation.name.empty() || !annotation.desc.empty() ||
                       !annotation.labels.empty() ||
                       !annotation.category.empty() ||
                       !annotation.tags.empty() ||
                       !annotation.metrics.empty() ||
                       !annotation.attributes.empty() ||
                       !annotation.excludes.empty() ||
                       annotation.has_memory_hints;

    if (!has_content) return nullptr;
    return &annotation;
}

namespace {

/// The text of `@lci:name` or `@lci:desc` on a line, if it has one. The first
/// one above an element counts.
void parse_text(re2::StringPiece line, const RE2& pattern, std::string& out) {
    std::string in_brackets;
    std::string to_line_end;
    if (!out.empty() ||
        !RE2::PartialMatch(line, pattern, &in_brackets, &to_line_end)) {
        return;
    }
    std::string_view text = in_brackets.empty() ? to_line_end : in_brackets;
    // Another annotation on the line, or the end of the comment.
    text = text.substr(0, std::min(text.find("@lci:"), text.find("*/")));
    out = absl::StripAsciiWhitespace(text);
}

}  // namespace

void SemanticAnnotator::parse_annotation_line(std::string_view line,
                                              SemanticAnnotation& ann) {
    // RE2 operates directly on StringPiece — no std::string copy of `line`.
    // Each capture lands in a stack-local std::string (smallest necessary
    // owning buffer for the captured tag).
    re2::StringPiece sp(line.data(), line.size());
    std::string cap;

    parse_text(sp, *patterns_.name, ann.name);
    parse_text(sp, *patterns_.desc, ann.desc);

    // Labels
    if (RE2::PartialMatch(sp, *patterns_.labels, &cap)) {
        auto labels = parse_comma_separated(cap);
        ann.labels.insert(ann.labels.end(), labels.begin(), labels.end());
    }

    // Category
    if (RE2::PartialMatch(sp, *patterns_.category, &cap)) {
        ann.category = cap;
        // Trim
        while (!ann.category.empty() && ann.category.front() == ' ')
            ann.category.erase(ann.category.begin());
        while (!ann.category.empty() && ann.category.back() == ' ')
            ann.category.pop_back();
    }

    // Tags
    if (RE2::PartialMatch(sp, *patterns_.tags, &cap)) {
        auto tags = parse_key_value_pairs(cap);
        for (auto& [k, v] : tags) ann.tags[k] = v;
    }

    // Provides
    if (RE2::PartialMatch(sp, *patterns_.provides, &cap)) {
        auto provides = parse_comma_separated(cap);
        ann.provides.insert(ann.provides.end(), provides.begin(),
                            provides.end());
    }

    // Metrics
    if (RE2::PartialMatch(sp, *patterns_.metrics, &cap)) {
        auto metrics = parse_key_value_pairs(cap);
        for (auto& [k, v] : metrics) ann.metrics[k] = v;
    }

    // Attributes
    if (RE2::PartialMatch(sp, *patterns_.attr, &cap)) {
        auto attrs = parse_key_value_pairs(cap);
        for (auto& [k, v] : attrs) ann.attributes[k] = v;
    }

    // Excludes
    if (RE2::PartialMatch(sp, *patterns_.exclude, &cap)) {
        auto excludes = parse_comma_separated(cap);
        ann.excludes.insert(ann.excludes.end(), excludes.begin(),
                            excludes.end());
    }

    // Memory hints
    parse_memory_hints(line, ann);
}

void SemanticAnnotator::parse_memory_hints(std::string_view line,
                                           SemanticAnnotation& ann) {
    re2::StringPiece sp(line.data(), line.size());
    std::string cap;

    if (RE2::PartialMatch(sp, *patterns_.loop_weight, &cap)) {
        // portable::parse_double, not std::from_chars: libc++ (macOS) leaves
        // the floating-point from_chars overload deleted.
        double weight = 0;
        if (portable::parse_double(cap, weight)) {
            ann.loop_weight = weight;
            ann.has_memory_hints = true;
        }
    }

    if (RE2::PartialMatch(sp, *patterns_.loop_bounded, &cap)) {
        int bounded = 0;
        auto [ptr, ec] = std::from_chars(cap.data(), cap.data() + cap.size(),
                                         bounded);
        if (ec == std::errc{}) {
            ann.loop_bounded = bounded;
            ann.has_memory_hints = true;
        }
    }

    if (RE2::PartialMatch(sp, *patterns_.call_frequency, &cap)) {
        std::string freq = cap;
        while (!freq.empty() && freq.front() == ' ') freq.erase(freq.begin());
        while (!freq.empty() && freq.back() == ' ') freq.pop_back();
        if (is_valid_call_frequency(freq)) {
            ann.call_frequency = freq;
            ann.has_memory_hints = true;
        }
    }

    if (RE2::PartialMatch(sp, *patterns_.propagation_weight, &cap)) {
        double weight = 0;
        if (portable::parse_double(cap, weight)) {
            ann.propagation_weight = std::clamp(weight, 0.0, 1.0);
            ann.has_memory_hints = true;
        }
    }
}

std::vector<std::string> SemanticAnnotator::parse_comma_separated(
    std::string_view input) const {
    std::vector<std::string> result;
    size_t start = 0;
    while (start < input.size()) {
        size_t end = input.find(',', start);
        if (end == std::string_view::npos) end = input.size();
        auto part = input.substr(start, end - start);
        while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
        while (!part.empty() && part.back() == ' ') part.remove_suffix(1);
        if (!part.empty()) result.emplace_back(part);
        start = end + 1;
    }
    return result;
}

absl::flat_hash_map<std::string, std::string>
SemanticAnnotator::parse_key_value_pairs(std::string_view input) const {
    absl::flat_hash_map<std::string, std::string> result;
    auto parts = parse_comma_separated(input);
    for (const auto& pair : parts) {
        auto eq = pair.find('=');
        if (eq != std::string::npos) {
            auto key = pair.substr(0, eq);
            auto value = pair.substr(eq + 1);
            while (!key.empty() && key.back() == ' ') key.pop_back();
            while (!value.empty() && value.front() == ' ')
                value.erase(value.begin());
            result[key] = value;
        }
    }
    return result;
}

bool SemanticAnnotator::is_valid_call_frequency(std::string_view freq) {
    static const absl::flat_hash_map<std::string, bool> valid = {
        {"hot-path", true},
        {"once-per-file", true},
        {"once-per-request", true},
        {"once-per-session", true},
        {"startup-only", true},
        {"cli-output", true},
        {"test-only", true},
        {"rare", true},
    };
    return valid.contains(std::string(freq));
}

}  // namespace lci
