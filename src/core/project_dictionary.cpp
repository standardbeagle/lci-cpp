#include <lci/core/project_dictionary.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

#include <absl/container/flat_hash_set.h>
#include <absl/strings/ascii.h>
#include <absl/strings/match.h>

#include <lci/analysis/call_graph.h>
#include <lci/analysis/side_effect_analyzer.h>
#include <lci/core/callers_report.h>
#include <lci/core/element_levels.h>
#include <lci/indexing/master_index.h>
#include <lci/indexing/pipeline_scanner.h>
#include <lci/search/search_engine.h>
#include <lci/semantic/stemmer.h>

namespace lci {

namespace {

/// Words that say nothing about what is asked for.
bool is_filler(std::string_view word) {
    static const absl::flat_hash_set<std::string_view> words = {
        "a",    "an",   "and",  "are",   "as",    "at",   "be",   "by",
        "do",   "does", "for",  "from",  "has",   "have", "how",  "if",
        "in",   "into", "is",   "it",    "its",   "no",   "not",  "of",
        "on",   "or",   "so",   "than",  "that",  "the",  "their", "them",
        "then", "there", "these", "they", "this",  "to",   "was",  "were",
        "what", "when", "where", "which", "who",   "will", "with", "you",
        "your", "we",   "i",    "s",     "t"};
    return words.contains(word);
}

std::string_view trimmed(std::string_view s) {
    return absl::StripAsciiWhitespace(s);
}

/// One line of a comment without its marks.
std::string_view without_marks(std::string_view line) {
    line = trimmed(line);
    for (std::string_view mark : {"/**", "/*!", "/*", "///", "//!", "//",
                                  "\"\"\"", "'''"}) {
        if (line.starts_with(mark)) {
            line.remove_prefix(mark.size());
            break;
        }
    }
    for (std::string_view mark : {"*/", "\"\"\"", "'''"}) {
        if (line.ends_with(mark)) line.remove_suffix(mark.size());
    }
    while (line.starts_with('*') || line.starts_with('#')) {
        line.remove_prefix(1);
    }
    return trimmed(line);
}

/// `<see cref="X"/>` says X, any other XML tag nothing.
void append_without_tags(std::string& out, std::string_view line) {
    for (size_t i = 0; i < line.size(); ++i) {
        const bool opens = line[i] == '<' && i + 1 < line.size() &&
                           (absl::ascii_isalpha(line[i + 1]) ||
                            line[i + 1] == '/');
        const size_t end = opens ? line.find('>', i) : std::string_view::npos;
        if (end == std::string_view::npos) {
            out.push_back(line[i]);
            continue;
        }
        const std::string_view tag = line.substr(i, end - i);
        for (std::string_view names : {"cref=\"", "name=\"", "langword=\""}) {
            const size_t at = tag.find(names);
            if (at == std::string_view::npos || !tag.ends_with('/')) continue;
            const std::string_view value = tag.substr(at + names.size());
            out.append(value.substr(0, value.find('"')));
            break;
        }
        i = end;
    }
}

struct FieldRule {
    float weight;
    float usual_words;  // A field with more says less with each.
};
constexpr std::array<FieldRule, 6> kFieldRules{{
    {3.0F, 3.0F},   // kName
    {3.0F, 3.0F},   // kTag
    {1.6F, 4.0F},   // kParent
    {1.6F, 12.0F},  // kSummary
    {0.8F, 40.0F},  // kDoc
    {0.8F, 3.0F},   // kPath
}};

float prior_of(const EnhancedSymbol& sym, bool in_test) {
    float prior = 1.0F;
    switch (sym.symbol.type) {
        case SymbolType::Variable:
        case SymbolType::Constant:
        case SymbolType::Field:
        case SymbolType::Property:
        case SymbolType::EnumMember:
            prior = 0.75F;
            break;
        default:
            break;
    }
    if (in_test) prior *= 0.5F;
    // More used is more likely meant, but never enough to beat a better name.
    return prior * (1.0F + 0.02F * std::log2(1.0F + static_cast<float>(
                                                 sym.incoming_ref_count)));
}

bool is_a_scope_with_a_name(const ScopeInfo& scope) {
    return scope.type != ScopeType::Folder && scope.type != ScopeType::File &&
           scope.type != ScopeType::Block;
}

/// Calls `take` with the name of each scope around an element, and of the type
/// it is a method of where the language writes it outside of that type.
template <typename Take>
void for_each_name_around(const EnhancedSymbol& sym, Take&& take) {
    const std::string_view own = last_name(sym.symbol.name);
    std::string_view type = sym.receiver_type;
    // C++ keeps the parameters: `add(int a, int b)`.
    const auto name_of = [](const ScopeInfo& scope) {
        return last_name(
            std::string_view(scope.name).substr(0, scope.name.find('(')));
    };
    // The chain goes on inside a function, to its parameters. A constructor
    // has the name of its type: the last one of that name is the element.
    size_t end = sym.scope_chain.size();
    for (size_t i = end; i > 0; --i) {
        if (name_of(sym.scope_chain[i - 1]) == own) {
            end = i - 1;
            break;
        }
    }
    for (size_t i = 0; i < end; ++i) {
        if (!is_a_scope_with_a_name(sym.scope_chain[i])) continue;
        const std::string_view name = name_of(sym.scope_chain[i]);
        if (name == type) type = {};
        take(name);
    }
    if (!type.empty()) take(type);
}

std::string stem_of(std::string_view word) { return porter2_stem(word); }

void split_list(std::string_view list, std::vector<std::string>& out) {
    while (!list.empty()) {
        const size_t comma = list.find(',');
        std::string_view item = trimmed(list.substr(0, comma));
        while (!item.empty() && (item.back() == '.' || item.back() == '`' ||
                                 item.back() == '*' || item.back() == '_' ||
                                 item.back() == '"')) {
            item.remove_suffix(1);
        }
        while (!item.empty() && (item.front() == '`' || item.front() == '*' ||
                                 item.front() == '_' || item.front() == '"')) {
            item.remove_prefix(1);
        }
        if (!item.empty()) out.emplace_back(item);
        if (comma == std::string_view::npos) break;
        list.remove_prefix(comma + 1);
    }
}

/// The names in "`agent` (`internal/agentmsg`), also in protocol names": what
/// stands in backticks, and not in brackets, where the places are.
std::vector<std::string> code_names_in(std::string_view text) {
    std::vector<std::string> names;
    int brackets = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '(') ++brackets;
        if (text[i] == ')' && brackets > 0) --brackets;
        if (text[i] != '`') continue;
        const size_t end = text.find('`', i + 1);
        if (end == std::string_view::npos) break;
        if (brackets == 0 && end > i + 1) {
            names.emplace_back(text.substr(i + 1, end - i - 1));
        }
        i = end;
    }
    return names;
}

/// The terms of a glossary: `**Term**: meaning` or `### Term`, with the text
/// up to the next one as the meaning, `_Avoid_: word, word` for the names not
/// to use, and "In the code: `name`" for the names that code has for it.
std::vector<Term> terms_in(std::string_view text, const std::string& file) {
    std::vector<Term> terms;
    bool in_term = false;
    bool in_text = false;  // The line before is a term or its meaning.
    while (!text.empty()) {
        const bool goes_on = std::exchange(in_text, false);
        const size_t end = text.find('\n');
        std::string_view line = trimmed(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size()
                                                         : end + 1);
        std::string_view item = line;
        if (item.starts_with("- ") || item.starts_with("* ")) {
            item.remove_prefix(2);
        }
        std::string_view bare = item;
        while (!bare.empty() && (bare.front() == '_' || bare.front() == '*')) {
            bare.remove_prefix(1);
        }
        if (absl::EqualsIgnoreCase(bare.substr(0, 5), "avoid") && in_term) {
            const size_t colon = bare.find(':');
            if (colon != std::string_view::npos) {
                std::string_view list = trimmed(bare.substr(colon + 1));
                while (list.starts_with('_') || list.starts_with('*')) {
                    list.remove_prefix(1);
                }
                split_list(list, terms.back().avoid);
            }
            continue;
        }
        constexpr std::string_view kInTheCode = "in the code";
        if (in_term && absl::StartsWithIgnoreCase(bare, kInTheCode)) {
            const std::string_view rest = bare.substr(kInTheCode.size());
            const size_t after = rest.find_first_not_of("_*");
            auto names = code_names_in(rest);
            if (!names.empty() && rest[after] == ':') {
                std::move(names.begin(), names.end(),
                          std::back_inserter(terms.back().in_code));
                continue;
            }
        }
        const size_t bold =
            item.starts_with("**") ? item.find("**", 2) : std::string_view::npos;
        if (bold != std::string_view::npos && bold > 2) {
            std::string_view name = item.substr(2, bold - 2);
            std::string_view rest = trimmed(item.substr(bold + 2));
            bool defines = rest.empty() || name.ends_with(':');
            if (name.ends_with(':')) name.remove_suffix(1);
            for (std::string_view dash : {":", "\xE2\x80\x94", "\xE2\x80\x93",
                                          "-"}) {
                if (rest.starts_with(dash)) {
                    rest = trimmed(rest.substr(dash.size()));
                    defines = true;
                    break;
                }
            }
            // A meaning may go on with a bold word at the start of a line.
            const bool is_text =
                goes_on && !defines && item.size() == line.size();
            if (!is_text) {
                Term term;
                term.name = trimmed(name);
                term.meaning = rest;
                term.file = file;
                terms.push_back(std::move(term));
                in_term = true;
                in_text = true;
                continue;
            }
        }
        if (line.starts_with('#')) {
            // A line of nothing but the marks is a divider.
            const size_t name = line.find_first_not_of('#');
            in_term = line.starts_with("###") && name != std::string_view::npos;
            if (in_term) {
                Term term;
                term.name = trimmed(line.substr(name));
                term.file = file;
                terms.push_back(std::move(term));
            }
            continue;
        }
        if (in_term && !line.empty()) {
            std::string& meaning = terms.back().meaning;
            if (!meaning.empty()) meaning += ' ';
            meaning += line;
            in_text = true;
        }
    }
    // A heading with nothing under it is a chapter.
    std::erase_if(terms, [](const Term& term) {
        return term.name.empty() ||
               (term.meaning.empty() && term.in_code.empty() &&
                term.avoid.empty());
    });
    return terms;
}

/// The glossaries of a project, from its root and `docs/`, as paths from the
/// root. In the order of their claim to a word: the root's come first.
std::vector<std::string> glossaries_of(const std::filesystem::path& root) {
    std::vector<std::string> out;
    for (const std::string folder : {"", "docs/"}) {
        const auto first = static_cast<std::ptrdiff_t>(out.size());
        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator(root / folder, ec);
             !ec && it != std::filesystem::directory_iterator();
             it.increment(ec)) {
            const std::string name = it->path().filename().generic_string();
            const std::string lower = absl::AsciiStrToLower(name);
            if (lower == "glossary.md" || lower == "domain-dictionary.md" ||
                lower == "ubiquitous-language.md" ||
                (folder.empty() && name == "CONTEXT.md")) {
                out.push_back(folder + name);
            }
        }
        std::sort(out.begin() + first, out.end());
    }
    return out;
}

constexpr float kOwnWord = 1.0F;
constexpr float kGlossary = 0.9F;
constexpr float kComments = 0.35F;
constexpr float kBuiltIn = 0.4F;

/// How much the words to avoid for `term` count when `asked` is said. Who asks
/// by a right name means them less often than who says one of them.
float avoided_weight(const Term& term, std::string_view asked) {
    return term.is_called(asked) ? kComments : kGlossary;
}

}  // namespace

std::string stems_of(std::string_view text) {
    std::string out;
    for_each_word(text, [&](std::string_view word) {
        if (!out.empty()) out += ' ';
        out += stem_of(word);
    });
    return out;
}

std::string plain_doc(std::string_view comment) {
    std::string out;
    bool new_paragraph = false;
    while (!comment.empty()) {
        const size_t end = comment.find('\n');
        const std::string_view line = without_marks(comment.substr(0, end));
        comment.remove_prefix(end == std::string_view::npos ? comment.size()
                                                            : end + 1);
        if (line.empty()) {
            new_paragraph = !out.empty();
            continue;
        }
        if (line.starts_with("@lci:")) continue;
        // `@param x` and `:param x:` start a paragraph of their own.
        if (line.starts_with('@') || line.starts_with(":param") ||
            line.starts_with("<param") || line.starts_with("<returns")) {
            new_paragraph = !out.empty();
        }
        std::string text;
        append_without_tags(text, line);
        const std::string_view words = trimmed(text);
        if (words.empty()) continue;
        if (!out.empty()) out += new_paragraph ? '\n' : ' ';
        new_paragraph = false;
        out += words;
    }
    return out;
}

std::string_view first_sentence(std::string_view text) {
    constexpr size_t kLongest = 300;
    text = text.substr(0, text.find('\n'));
    for (size_t i = 0; i + 1 < text.size(); ++i) {
        if ((text[i] != '.' && text[i] != '!' && text[i] != '?') ||
            text[i + 1] != ' ') {
            continue;
        }
        // "e.g. this", "i.e. that": the sentence goes on.
        if (i >= 2 && text[i] == '.' && text[i - 2] == '.') continue;
        if (i + 2 < text.size() && absl::ascii_islower(text[i + 2])) continue;
        text = text.substr(0, i + 1);
        break;
    }
    if (text.size() > kLongest) {
        size_t cut = text.rfind(' ', kLongest);
        if (cut == std::string_view::npos) cut = kLongest;
        while (cut > 0 && (text[cut] & 0xC0) == 0x80) --cut;
        text = text.substr(0, cut);
    }
    return text;
}

bool Term::is_called(std::string_view word) const {
    const std::string stems = stems_of(word);
    return stems_of(name) == stems ||
           std::any_of(in_code.begin(), in_code.end(),
                       [&](const auto& other) { return stems_of(other) == stems; });
}

ProjectDictionary::ProjectDictionary(const MasterIndex& index)
    : symbols_(index.ref_tracker().pin()),
      root_(index.config().project.root),
      synonyms_(index.config().synonyms) {
    annotator_.populate_from_index(index);
    std::string ignored;  // The MCP warmup reports a broken manifest.
    annotator_.load_project_manifest(index, &ignored);
    read_glossary(index);
    add_elements(index);
}

const SemanticAnnotation* ProjectDictionary::annotation_of(
    const EnhancedSymbol& sym) const {
    return annotator_.get_annotation(
        sym.symbol.file_id,
        SemanticAnnotator::annotation_key(sym.symbol.file_id, sym.symbol.line,
                                          sym.symbol.column));
}

void ProjectDictionary::read_glossary(const MasterIndex& index) {
    constexpr std::uintmax_t kLargest = 1U << 20U;
    // Another commit's index has only what its files say, and those are the
    // indexed ones.
    if (!index.is_of_the_disk()) return;
    for (const std::string& name : glossaries_of(root_)) {
        const auto path = std::filesystem::path(root_) / name;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) ||
            !path_admissible_for_index(path, root_,
                                       index.config().index.follow_symlinks)) {
            continue;
        }
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || size > kLargest) continue;
        std::ifstream in(path, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        for (Term& term : terms_in(text, name)) {
            const size_t at = terms_.size();
            // The first one to claim a word has it.
            term_by_stem_.try_emplace(stems_of(term.name), at);
            for (const auto& word : term.in_code) {
                term_by_stem_.try_emplace(stems_of(word), at);
            }
            for (const auto& word : term.avoid) {
                term_by_stem_.try_emplace(stems_of(word), at);
            }
            terms_.push_back(std::move(term));
        }
    }
}

void ProjectDictionary::add_elements(const MasterIndex& index) {
    // The same words come again and again: stem each spelling once.
    absl::flat_hash_map<std::string, WordId> by_spelling;
    const auto id_of = [&](std::string_view word) {
        if (auto it = by_spelling.find(word); it != by_spelling.end()) {
            return it->second;
        }
        const auto [it, is_new] = word_ids_.try_emplace(
            stem_of(word), static_cast<WordId>(spelled_.size()));
        if (is_new) {
            spelled_.emplace_back(word);
            postings_.emplace_back();
            name_counts_.push_back(0);
        }
        by_spelling.emplace(word, it->second);
        return it->second;
    };

    struct Count {
        WordId word;
        uint8_t field;
    };
    std::vector<Count> counts;
    const auto files = index.load_snapshot();
    const auto& registry = index.attr_registry();
    auto ids = index.get_all_file_ids();
    std::sort(ids.begin(), ids.end());
    for (const FileID fid : ids) {
        const std::string full = index.get_file_path(fid);
        const std::string_view path = relative_to_root(full, root_);
        const size_t slash = path.rfind('/');
        const std::string_view base =
            path.substr(slash == std::string_view::npos ? 0 : slash + 1);
        const std::string_view file_stem = base.substr(0, base.find('.'));
        std::string_view module;
        if (slash != std::string_view::npos) {
            module = path.substr(0, slash);
            module = module.substr(module.rfind('/') + 1);
        }
        const bool test_file = registry.name(files->attr_of(fid)) == "test";

        const auto symbols = symbols_->get_file_enhanced_symbols(fid);
        if (!symbols.empty()) modules_.emplace(fid, module);
        for (const auto& sym : symbols) {
            if (!holds(*sym)) continue;
            counts.clear();
            const auto add = [&](Field field, std::string_view text) {
                for_each_word(text, [&](std::string_view word) {
                    if (field != kName && is_filler(word)) return;
                    counts.push_back({id_of(word), field});
                });
            };
            add(kName, last_name(sym->symbol.name));
            Element element{sym, prior_of(*sym, test_file ||
                                                    sym->symbol.test_scaffold),
                            static_cast<uint32_t>(name_words_.size()),
                            static_cast<uint32_t>(counts.size())};
            for (const Count& c : counts) name_words_.push_back(c.word);

            if (const auto* said = annotation_of(*sym)) {
                add(kTag, said->name);
                for (const auto& label : said->labels) add(kTag, label);
                add(kTag, said->category);
                for (const auto& [key, value] : said->tags) add(kTag, value);
                add(kSummary, said->desc);
            }
            for_each_name_around(*sym, [&](std::string_view name) {
                add(kParent, name);
            });
            add(kPath, module);
            add(kPath, file_stem);
            if (!sym->doc_comment.empty()) {
                const std::string doc = plain_doc(sym->doc_comment);
                const std::string_view first = first_sentence(doc);
                add(kSummary, first);
                add(kDoc, std::string_view(doc).substr(first.size()));
            }

            const auto at = static_cast<uint32_t>(elements_.size());
            elements_.push_back(std::move(element));
            std::array<int, kFields> lengths{};
            for (const Count& c : counts) ++lengths[c.field];
            std::sort(counts.begin(), counts.end(),
                      [](const Count& a, const Count& b) {
                          if (a.word != b.word) return a.word < b.word;
                          return a.field < b.field;
                      });
            for (size_t i = 0; i < counts.size();) {
                Posting posting{at, 0.0F, 0};
                const WordId word = counts[i].word;
                while (i < counts.size() && counts[i].word == word) {
                    const uint8_t field = counts[i].field;
                    int times = 0;
                    for (; i < counts.size() && counts[i].word == word &&
                           counts[i].field == field;
                         ++i) {
                        ++times;
                    }
                    const FieldRule& rule = kFieldRules[field];
                    const auto tf = static_cast<float>(times);
                    const float length =
                        0.5F + 0.5F * static_cast<float>(lengths[field]) /
                                   rule.usual_words;
                    posting.weight += rule.weight * 2.0F * tf / (tf + length);
                    posting.fields |= static_cast<uint8_t>(1U << field);
                }
                if ((posting.fields & (1U << kName)) != 0) ++name_counts_[word];
                postings_[word].push_back(posting);
            }
        }
    }
}

const Term* ProjectDictionary::term_for(std::string_view word) const {
    const auto it = term_by_stem_.find(stems_of(word));
    return it == term_by_stem_.end() ? nullptr : &terms_[it->second];
}

std::vector<ReferenceTracker::Snapshot::SymbolHandle>
ProjectDictionary::named_the_same(std::string_view name) const {
    const auto letters = [](std::string_view text) {
        std::string out;
        for_each_word(text, [&](std::string_view word) { out += word; });
        return out;
    };
    std::vector<WordId> words;
    bool known = true;
    for_each_word(name, [&](std::string_view word) {
        const auto it = word_ids_.find(stem_of(word));
        known = known && it != word_ids_.end();
        if (known) words.push_back(it->second);
    });
    std::vector<ReferenceTracker::Snapshot::SymbolHandle> out;
    if (!known || words.size() < 2) return out;
    std::sort(words.begin(), words.end());
    const std::string spelled = letters(name);
    const WordId rarest = *std::min_element(
        words.begin(), words.end(), [this](WordId a, WordId b) {
            return postings_[a].size() < postings_[b].size();
        });
    std::vector<WordId> others;
    for (const Posting& p : postings_[rarest]) {
        if ((p.fields & (1U << kName)) == 0) continue;
        const Element& e = elements_[p.element];
        if (e.name_word_count != words.size() ||
            (!is_callable(*e.symbol) && !is_type(e.symbol->symbol.type))) {
            continue;
        }
        const auto first = name_words_.begin() + e.first_name_word;
        others.assign(first, first + e.name_word_count);
        std::sort(others.begin(), others.end());
        // The same letters are the same name in another case.
        if (others == words &&
            letters(last_name(e.symbol->symbol.name)) != spelled) {
            out.push_back(e.symbol);
        }
    }
    return out;
}

int ProjectDictionary::named_with(std::string_view word) const {
    const auto it = word_ids_.find(stem_of(absl::AsciiStrToLower(word)));
    return it == word_ids_.end() ? 0 : name_counts_[it->second];
}

std::vector<ProjectDictionary::Meaning>
ProjectDictionary::named_where_comments_say(WordId word, size_t limit) const {
    // Elements whose comment has the word and whose name does not: which
    // words do their names have more often than names in general?
    constexpr uint8_t kInComment = (1U << kSummary) | (1U << kDoc);
    absl::flat_hash_map<WordId, int> together;
    int commented = 0;
    for (const Posting& p : postings_[word]) {
        if ((p.fields & kInComment) == 0 || (p.fields & (1U << kName)) != 0) {
            continue;
        }
        ++commented;
        const Element& e = elements_[p.element];
        for (uint32_t i = 0; i < e.name_word_count; ++i) {
            ++together[name_words_[e.first_name_word + i]];
        }
    }
    struct Candidate {
        WordId word;
        double lift;
        int count;
    };
    std::vector<Candidate> candidates;
    const auto all = static_cast<double>(elements_.size());
    for (const auto& [other, count] : together) {
        if (count < 3 || spelled_[other].size() < 3 ||
            is_filler(spelled_[other])) {
            continue;
        }
        const double lift = (static_cast<double>(count) / commented) /
                            (static_cast<double>(name_counts_[other]) / all);
        if (lift < 4.0) continue;
        candidates.push_back({other, lift * std::log2(1.0 + count), count});
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) {
                  if (a.lift != b.lift) return a.lift > b.lift;
                  return a.word < b.word;
              });
    if (candidates.size() > limit) candidates.resize(limit);
    std::vector<Meaning> out;
    for (const Candidate& c : candidates) {
        out.push_back({c.word, static_cast<float>(c.count)});
    }
    return out;
}

std::vector<ProjectDictionary::OtherWord> ProjectDictionary::names_for(
    std::string_view word, size_t limit) const {
    std::vector<OtherWord> out;
    const auto it = word_ids_.find(stem_of(absl::AsciiStrToLower(word)));
    if (it == word_ids_.end()) return out;
    for (const Meaning& m : named_where_comments_say(it->second, limit)) {
        out.push_back({spelled_[m.word], static_cast<int>(m.weight)});
    }
    return out;
}

std::vector<ProjectDictionary::OtherWord> ProjectDictionary::usual_synonyms(
    std::string_view word) const {
    std::vector<OtherWord> out;
    for (const auto& other : synonyms_.synonyms_of(absl::AsciiStrToLower(word))) {
        if (const int n = named_with(other); n > 0) out.push_back({other, n});
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        if (a.elements != b.elements) return a.elements > b.elements;
        return a.word < b.word;
    });
    return out;
}

std::vector<ProjectDictionary::Meaning> ProjectDictionary::meanings_of(
    const std::string& word) const {
    std::vector<Meaning> out;
    const auto add = [&](std::string_view stem, float weight) {
        const auto it = word_ids_.find(stem);
        if (it == word_ids_.end()) return;
        for (const Meaning& m : out) {
            if (m.word == it->second) return;
        }
        out.push_back({it->second, weight});
    };
    const std::string stem = stem_of(word);
    add(stem, kOwnWord);
    if (const Term* term = term_for(word)) {
        for_each_word(term->name, [&](std::string_view w) {
            add(stem_of(w), kGlossary);
        });
        for (const auto& other : term->in_code) {
            for_each_word(other, [&](std::string_view w) {
                add(stem_of(w), kGlossary);
            });
        }
        const float avoided = avoided_weight(*term, word);
        for (const auto& other : term->avoid) {
            for_each_word(other, [&](std::string_view w) {
                add(stem_of(w), avoided);
            });
        }
    }
    if (const auto it = word_ids_.find(stem); it != word_ids_.end()) {
        for (const Meaning& m : named_where_comments_say(it->second, 3)) {
            add(stem_of(spelled_[m.word]), kComments);
        }
    }
    // lci's own list knows nothing of this project: only for a word that no
    // name here has.
    if (named_with(word) == 0) {
        for (const auto& other : synonyms_.synonyms_of(word)) {
            add(stem_of(other), kBuiltIn);
        }
    }
    return out;
}

std::vector<ProjectDictionary::Reading> ProjectDictionary::readings_of(
    std::string_view question) const {
    constexpr size_t kMostWords = 32;
    constexpr size_t kLongestPhrase = 4;
    constexpr size_t kMostReadings = 8;
    std::vector<std::string> said;
    for_each_word(question, [&](std::string_view word) {
        if (said.size() < kMostWords) said.emplace_back(word);
    });
    std::vector<Reading> out;
    const auto read = [&](const std::vector<std::string>& all, float weight) {
        Reading reading{{}, weight};
        for (const bool fillers : {false, true}) {
            if (!reading.words.empty()) break;  // Only fillers were asked for.
            for (const auto& word : all) {
                if (is_filler(word) == fillers &&
                    reading.words.size() < kMostWords &&
                    std::find(reading.words.begin(), reading.words.end(),
                              word) == reading.words.end()) {
                    reading.words.push_back(word);
                }
            }
        }
        if (!reading.words.empty()) out.push_back(std::move(reading));
    };
    read(said, kOwnWord);
    if (term_by_stem_.empty()) return out;
    // A phrase of the glossary, said with the other names of its term. One
    // word alone is in `meanings_of`.
    for (size_t from = 0; from < said.size(); ++from) {
        std::string phrase = said[from];
        for (size_t to = from + 1;
             to < said.size() && to - from < kLongestPhrase; ++to) {
            phrase += ' ';
            phrase += said[to];
            const Term* term = term_for(phrase);
            if (term == nullptr) continue;
            const std::string key = stems_of(phrase);
            const auto say = [&](const std::string& name, float weight) {
                if (out.size() >= kMostReadings || stems_of(name) == key) return;
                std::vector<std::string> other(said.begin(),
                                               said.begin() + from);
                for_each_word(name, [&](std::string_view word) {
                    other.emplace_back(word);
                });
                other.insert(other.end(), said.begin() + to + 1, said.end());
                read(other, weight);
            };
            say(term->name, kGlossary);
            for (const auto& name : term->in_code) say(name, kGlossary);
            for (const auto& name : term->avoid) {
                if (term->is_called(name)) continue;
                say(name, avoided_weight(*term, phrase));
            }
        }
    }
    return out;
}

std::vector<FoundElement> ProjectDictionary::find(std::string_view question,
                                                  size_t limit,
                                                  const Wanted& wanted) const {
    if (elements_.empty()) return {};
    const std::vector<Reading> readings = readings_of(question);

    struct Score {
        float sum{};
        float best_of_word{};
        int word{-1};
        float covered{};
        uint32_t matched{};
    };
    struct Ranked {
        uint32_t element;
        float score;
        uint32_t matched;
        uint32_t reading;
    };
    // Of an element that several readings find, the best counts.
    absl::flat_hash_map<uint32_t, Ranked> best_of;
    absl::flat_hash_map<uint32_t, Score> scores;
    const auto all = static_cast<double>(elements_.size());
    for (uint32_t r = 0; r < readings.size(); ++r) {
        const auto& words = readings[r].words;
        scores.clear();
        float whole = 0.0F;
        for (size_t w = 0; w < words.size(); ++w) {
            const auto meanings = meanings_of(words[w]);
            // How telling the word is: by its own spread, or as an unknown word.
            size_t spread = 0;
            for (const Meaning& m : meanings) {
                if (m.weight == kOwnWord) spread = postings_[m.word].size();
            }
            const auto telling = static_cast<float>(
                std::log(1.0 + (all - static_cast<double>(spread) + 0.5) /
                                   (static_cast<double>(spread) + 0.5)));
            whole += telling;
            for (const Meaning& m : meanings) {
                const auto& postings = postings_[m.word];
                const auto rarity = static_cast<float>(
                    std::log(1.0 +
                             (all - static_cast<double>(postings.size()) + 0.5) /
                                 (static_cast<double>(postings.size()) + 0.5)));
                for (const Posting& p : postings) {
                    const float points =
                        m.weight * p.weight * std::min(rarity, telling);
                    Score& s = scores[p.element];
                    if (s.word != static_cast<int>(w)) {
                        s.word = static_cast<int>(w);
                        s.best_of_word = 0.0F;
                        s.covered += telling * m.weight;
                        s.matched |= 1U << w;
                    }
                    if (points > s.best_of_word) {
                        s.sum += points - s.best_of_word;
                        s.best_of_word = points;
                    }
                }
            }
        }

        for (const auto& [element, s] : scores) {
            const float share = s.covered / whole;
            const Ranked found{element,
                               readings[r].weight * s.sum * share * share *
                                   elements_[element].prior,
                               s.matched, r};
            const auto [it, is_new] = best_of.try_emplace(element, found);
            if (!is_new && found.score > it->second.score) it->second = found;
        }
    }
    std::vector<Ranked> ranked;
    ranked.reserve(best_of.size());
    for (const auto& [element, found] : best_of) ranked.push_back(found);
    // A heap with the best on top: only as many are sorted, and shown to
    // `wanted`, as the answer needs.
    const auto worse = [](const Ranked& a, const Ranked& b) {
        if (a.score != b.score) return a.score < b.score;
        return a.element > b.element;
    };
    std::make_heap(ranked.begin(), ranked.end(), worse);
    std::vector<FoundElement> out;
    out.reserve(std::min(limit, ranked.size()));
    while (out.size() < limit && !ranked.empty()) {
        std::pop_heap(ranked.begin(), ranked.end(), worse);
        const Ranked best = ranked.back();
        ranked.pop_back();
        const auto& symbol = elements_[best.element].symbol;
        if (wanted && !wanted(*symbol)) continue;
        FoundElement found{symbol, best.score, {}};
        const auto& words = readings[best.reading].words;
        for (size_t w = 0; w < words.size(); ++w) {
            if ((best.matched & (1U << w)) != 0) {
                found.matched.push_back(words[w]);
            }
        }
        out.push_back(std::move(found));
    }
    return out;
}

bool ProjectDictionary::holds(const EnhancedSymbol& sym) {
    return !sym.symbol.is_local && !sym.symbol.name.empty() &&
           sym.symbol.type != SymbolType::Module &&
           sym.symbol.type != SymbolType::Namespace;
}

ElementTags ProjectDictionary::tags_of(const EnhancedSymbol& sym) const {
    ElementTags tags;
    if (const auto* said = annotation_of(sym)) {
        tags.author = said->labels;
        if (!said->category.empty()) tags.author.push_back(said->category);
        std::vector<std::string> pairs;
        for (const auto& [key, value] : said->tags) {
            pairs.push_back(key + "=" + value);
        }
        std::sort(pairs.begin(), pairs.end());
        tags.author.insert(tags.author.end(), pairs.begin(), pairs.end());
    }
    const auto add = [&](std::string_view name) {
        for_each_word(name, [&](std::string_view word) {
            if (std::find(tags.words.begin(), tags.words.end(), word) ==
                tags.words.end()) {
                tags.words.emplace_back(word);
            }
        });
    };
    add(last_name(sym.symbol.name));
    for_each_name_around(sym, add);
    if (auto it = modules_.find(sym.symbol.file_id); it != modules_.end()) {
        tags.module = it->second;
    }
    uint32_t effects = 0;
    for (const Reference& ref : symbols_->get_symbol_references(
             sym.id, "outgoing")) {
        if (ref.type == ReferenceType::Call) {
            effects |= effects_of_callee(ref.referenced_name);
        }
    }
    tags.effects = categories_to_strings(effects);
    if (auto it = clusters().find(sym.id); it != clusters().end()) {
        tags.cluster = it->second;
    }
    return tags;
}

const absl::flat_hash_map<SymbolID, std::string>& ProjectDictionary::clusters()
    const {
    std::call_once(clusters_made_, [this] {
        std::vector<SymbolID> functions;
        absl::flat_hash_map<SymbolID, uint32_t> element_of;
        for (uint32_t i = 0; i < elements_.size(); ++i) {
            if (!is_callable(*elements_[i].symbol)) continue;
            functions.push_back(elements_[i].symbol->id);
            element_of.emplace(elements_[i].symbol->id, i);
        }
        analysis::CallGraph graph;
        graph.build(functions, [this](SymbolID id) {
            std::vector<SymbolID> callees;
            for (const Reference& ref :
                 symbols_->get_symbol_references(id, "outgoing")) {
                if (ref.type == ReferenceType::Call && ref.target_symbol != 0) {
                    callees.push_back(ref.target_symbol);
                }
            }
            return callees;
        });
        double modularity = 0;
        const std::vector<int> group_of = graph.louvain_communities(modularity);
        absl::flat_hash_map<int, std::vector<uint32_t>> groups;
        for (int i = 0; i < graph.node_count(); ++i) {
            groups[group_of[static_cast<size_t>(i)]].push_back(
                element_of[graph.id_at(i)]);
        }
        for (const auto& [group, members] : groups) {
            if (members.size() < 3) continue;
            absl::flat_hash_map<WordId, int> counts;
            for (const uint32_t at : members) {
                const Element& e = elements_[at];
                for (uint32_t i = 0; i < e.name_word_count; ++i) {
                    ++counts[name_words_[e.first_name_word + i]];
                }
            }
            // The word most of them share and few others have.
            double best = 0;
            WordId label = 0;
            for (const auto& [word, count] : counts) {
                if (count < 2 || spelled_[word].size() < 3) continue;
                const double points =
                    count * std::log(static_cast<double>(elements_.size()) /
                                     name_counts_[word]);
                if (points > best || (points == best && word < label)) {
                    best = points;
                    label = word;
                }
            }
            if (best <= 0) continue;
            for (const uint32_t at : members) {
                clusters_.emplace(elements_[at].symbol->id, spelled_[label]);
            }
        }
    });
    return clusters_;
}

ElementSummary ProjectDictionary::summary_of(const EnhancedSymbol& sym) const {
    ElementSummary out;
    if (!sym.doc_comment.empty()) {
        out.text = first_sentence(plain_doc(sym.doc_comment));
        if (!out.text.empty()) {
            out.from = ElementSummary::From::Comment;
            return out;
        }
    }
    if (const auto* said = annotation_of(sym); said && !said->desc.empty()) {
        out.text = said->desc;
        out.from = ElementSummary::From::Author;
    }
    return out;
}

std::string_view ProjectDictionary::author_name_of(
    const EnhancedSymbol& sym) const {
    const auto* said = annotation_of(sym);
    return said ? std::string_view(said->name) : std::string_view();
}

size_t ProjectDictionary::memory_bytes() const {
    size_t bytes = elements_.capacity() * sizeof(Element) +
                   name_words_.capacity() * sizeof(WordId);
    for (const auto& list : postings_) {
        bytes += list.capacity() * sizeof(Posting);
    }
    for (const auto& [stem, id] : word_ids_) {
        bytes += sizeof(stem) + stem.capacity() + sizeof(id);
    }
    return bytes;
}

}  // namespace lci
