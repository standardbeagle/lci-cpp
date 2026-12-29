#include <lci/git/name_check.h>

#include <algorithm>
#include <cstdlib>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include <lci/core/callers_report.h>
#include <lci/git/analyzer.h>
#include <lci/indexing/master_index.h>
#include <lci/search/element_search.h>
#include <lci/search/search_engine.h>

namespace lci {
namespace git {

namespace {

/// So many names have to use a word before another one is wrong for the
/// project, where no glossary says so.
constexpr int kNamesOfAHabit = 5;

std::string joined(const std::vector<std::string>& words, size_t from,
                   size_t count) {
    std::string out;
    for (size_t i = from; i < from + count; ++i) {
        if (!out.empty()) out += ' ';
        out += words[i];
    }
    return out;
}

/// Whether the words of `term` stand side by side in `name`.
bool has_words(std::string_view name, std::string_view term) {
    return (' ' + stems_of(name) + ' ').find(' ' + stems_of(term) + ' ') !=
           std::string::npos;
}

NamingFinding finding_for(const SymbolInfo& named, NamingIssueType type) {
    NamingFinding f;
    f.new_symbol = named;
    f.issue_type = type;
    f.severity = determine_naming_severity(type);
    return f;
}

}  // namespace

NameCheck::NameCheck(const MasterIndex& index)
    : index_(index),
      symbols_(index.ref_tracker().pin()) {
    for (const FileID fid : index.get_all_file_ids()) {
        const std::string path = index.get_file_path(fid);
        if (!index.is_test_path(path)) continue;
        const Language language = get_language_from_path(path);
        if (language == Language::Unknown) continue;
        auto& counts = tests_by_case_[language];
        for (const auto& sym : symbols_->get_file_enhanced_symbols(fid)) {
            if (!is_callable(*sym)) continue;
            ++counts[static_cast<size_t>(
                detect_case_style(last_name(sym->symbol.name)))];
        }
    }
}

const ProjectDictionary& NameCheck::dictionary() {
    if (!dictionary_) dictionary_ = index_.dictionary();
    return *dictionary_;
}

std::optional<NamingFinding> NameCheck::of_case(const SymbolInfo& named) const {
    const Language language = get_language_from_path(named.file_path);
    const SymbolKind kind = symbol_type_to_kind(named.type);
    if (language == Language::Unknown || kind == SymbolKind::UnknownKind) {
        return std::nullopt;
    }
    const CaseStyle style = detect_case_style(named.name);
    if (style == CaseStyle::Unknown ||
        is_valid_case_style(language, kind, style)) {
        return std::nullopt;
    }
    if (index_.is_test_path(named.file_path)) {
        if (const auto it = tests_by_case_.find(language);
            it != tests_by_case_.end()) {
            int all = 0;
            for (const int n : it->second) all += n;
            if (all > 0 &&
                it->second[static_cast<size_t>(style)] * 10 >= all) {
                return std::nullopt;
            }
        }
    }
    const auto expected = get_expected_styles(language, kind);
    if (expected.empty()) return std::nullopt;
    std::string styles;
    for (size_t i = 0; i < expected.size(); ++i) {
        if (i > 0) styles += i == expected.size() - 1 ? " or " : ", ";
        styles += to_string(expected[i]);
    }
    NamingFinding f = finding_for(named, NamingIssueType::CaseMismatch);
    f.issue = "Uses " + std::string(to_string(style)) + " but convention is " +
              styles;
    f.suggestion = "Consider renaming to use " + styles + " style";
    return f;
}

std::vector<NamingFinding> NameCheck::of_words(const SymbolInfo& named) {
    std::vector<NamingFinding> out;
    const std::string_view name = last_name(named.name);
    std::vector<std::string> words;
    for_each_word(name, [&](std::string_view word) { words.emplace_back(word); });
    const auto self = indexed(named);

    // An element that has the project's word in its name.
    const auto add_example = [&](NamingFinding& f, const std::string& word) {
        const auto found = dictionary().find(
            word, 1, [&](const EnhancedSymbol& sym) {
                if (self && sym.id == self->id) return false;
                return has_words(last_name(sym.symbol.name), word);
            });
        if (found.empty()) return;
        f.similar_names.push_back(described(*found.front().symbol));
        f.suggestion += ", as in '" + f.similar_names.front().name + "' (" +
                        f.similar_names.front().file_path + ":" +
                        std::to_string(f.similar_names.front().line) + ")";
    };

    std::vector<bool> explained(words.size(), false);
    for (size_t count = std::min<size_t>(3, words.size()); count > 0; --count) {
        for (size_t i = 0; i + count <= words.size(); ++i) {
            const std::string text = joined(words, i, count);
            const Term* term = dictionary().term_for(text);
            if (term == nullptr || explained[i]) continue;
            std::fill_n(explained.begin() + static_cast<std::ptrdiff_t>(i),
                        count, true);
            const auto is_said = [&](const std::string& right) {
                return stems_of(text) == stems_of(right);
            };
            if (is_said(term->name) ||
                std::any_of(term->in_code.begin(), term->in_code.end(),
                            is_said)) {
                continue;
            }
            NamingFinding f = finding_for(named, NamingIssueType::SynonymSplit);
            f.description = "'" + text + "' is '" + term->name + "' here";
            f.issue = term->file + " calls this '" + term->name + "'" +
                      (term->meaning.empty() ? "" : ": " + term->meaning);
            f.suggestion = "Say '" + term->name + "'";
            add_example(f, term->name);
            // Both words in one name: a reader takes them for two things.
            if (has_words(name, term->name)) {
                f.issue_type = NamingIssueType::MixedTerms;
                f.description = "'" + text + "' and '" + term->name +
                                "' are one concept";
            }
            out.push_back(std::move(f));
        }
    }

    for (size_t i = 0; i < words.size(); ++i) {
        if (explained[i] || words[i].size() < 3) continue;
        const int uses = dictionary().named_with(words[i]) - (self ? 1 : 0);
        if (uses > 1) continue;
        const auto usual = dictionary().usual_synonyms(words[i]);
        if (usual.empty() || usual.front().elements < kNamesOfAHabit) continue;
        const std::string& word = usual.front().word;
        if (std::find(words.begin(), words.end(), word) != words.end()) continue;
        NamingFinding f = finding_for(named, NamingIssueType::SynonymSplit);
        f.description = "Names here say '" + word + "' and not '" + words[i] +
                        "'";
        f.issue = std::to_string(usual.front().elements) + " names have '" +
                  word + "', " + std::to_string(uses) + " other '" + words[i] +
                  "'";
        f.suggestion = "Say '" + word + "' if it is the same thing";
        add_example(f, word);
        out.push_back(std::move(f));
    }

    for (const auto& other : dictionary().named_the_same(name)) {
        if (self && other->id == self->id) continue;
        const SymbolInfo that = described(*other);
        // Code of another language cannot use it.
        if (!named.file_path.empty() &&
            get_language_from_path(that.file_path) !=
                get_language_from_path(named.file_path)) {
            continue;
        }
        if (!named.type.empty() && symbol_type_to_kind(that.type) !=
                                       symbol_type_to_kind(named.type)) {
            continue;
        }
        NamingFinding f = finding_for(named, NamingIssueType::SameWords);
        f.description = "'" + that.name + "' says the same";
        f.issue = "'" + that.name + "' (" + that.file_path + ":" +
                  std::to_string(that.line) + ") has the same words";
        f.suggestion = "Use it, or say what is different";
        f.similar_names.push_back(that);
        out.push_back(std::move(f));
        break;
    }
    return out;
}

std::optional<NamingFinding> NameCheck::of_search(const SymbolInfo& named) {
    constexpr size_t kShown = 3;
    const auto self = indexed(named);
    if (!self || index_.is_test_path(named.file_path)) return std::nullopt;
    const std::string question = dictionary().summary_of(*self).text;
    if (question.empty()) return std::nullopt;
    const auto results = dictionary().find(question, kShown);
    if (results.empty()) return std::nullopt;  // It says nothing to search for.
    NamingFinding f = finding_for(named, NamingIssueType::HardToFind);
    std::string names;
    for (const auto& found : results) {
        if (found.symbol->id == self->id) return std::nullopt;
        f.similar_names.push_back(described(*found.symbol));
        if (!names.empty()) names += ", ";
        names += f.similar_names.back().name;
    }
    f.description = "A search for what it does does not show it";
    f.issue = "\"" + question + "\" finds first: " + names;
    f.suggestion = "Give the name or its comment the words that tell it apart";
    return f;
}

ReferenceTracker::Snapshot::SymbolHandle NameCheck::indexed(
    const SymbolInfo& named) const {
    if (named.file_path.empty()) return {};
    const std::string& root = index_.config().project.root;
    const std::string path = normalize_rel(named.file_path, root);
    ReferenceTracker::Snapshot::SymbolHandle best;
    for (const auto& sym : symbols_->find_symbols_by_name(named.name)) {
        if (!ProjectDictionary::holds(*sym) ||
            normalize_rel(index_.get_file_path(sym->symbol.file_id), root) !=
                path) {
            continue;
        }
        const auto away = [&](const auto& s) {
            return std::abs(s->symbol.line - named.line);
        };
        if (!best || away(sym) < away(best)) best = sym;
    }
    return best;
}

SymbolInfo NameCheck::described(const EnhancedSymbol& sym) const {
    SymbolInfo out;
    out.name = sym.symbol.name;
    out.type = to_string(sym.symbol.type);
    out.file_path = normalize_rel(index_.get_file_path(sym.symbol.file_id),
                                  index_.config().project.root);
    out.line = sym.symbol.line;
    out.end_line = sym.symbol.end_line;
    return out;
}

nlohmann::json name_answer(const MasterIndex& index, const SymbolInfo& named,
                           LevelSet levels, int limit) {
    return index.read_one_generation([&] {
        NameCheck check(index);
        auto findings = check.of_words(named);
        if (auto f = check.of_case(named)) findings.push_back(std::move(*f));
        if (auto f = check.of_search(named)) findings.push_back(std::move(*f));
        nlohmann::json out = elements_for(index, last_name(named.name), {},
                                          levels, limit);
        out["name"] = named.name;
        out["findings"] = nlohmann::json::array();
        for (const auto& f : findings) {
            out["findings"].push_back(
                naming_to_json(f, index.config().project.root));
        }
        return out;
    });
}

}  // namespace git
}  // namespace lci
