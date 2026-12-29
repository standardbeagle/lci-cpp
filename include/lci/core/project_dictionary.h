#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include <lci/core/reference_tracker.h>
#include <lci/core/semantic_annotator.h>
#include <lci/semantic/synonym_table.h>
#include <lci/symbol.h>

namespace lci {

class MasterIndex;

/// What an element is filed under, by who says so. Nothing worked out by lci
/// ever stands among the author's.
struct ElementTags {
    /// From an `@lci:` comment or the annotation manifest.
    std::vector<std::string> author;
    /// The rest is computed: the words of its name and of the names around it,
    /// the folder it is in, what kinds of effects its calls have,
    /// its group in the call graph.
    std::vector<std::string> words;
    std::string module;
    std::vector<std::string> effects;
    /// The word that the functions calling each other around it share.
    std::string cluster;
};

/// One sentence on what an element is for.
struct ElementSummary {
    enum class From { None, Comment, Author };
    std::string text;
    From from{From::None};
};

/// One concept of the project under the name the project gives it.
struct Term {
    std::string name;
    std::string meaning;               // Empty unless the glossary has it.
    std::vector<std::string> in_code;  // The names that code has for it.
    std::vector<std::string> avoid;    // Words the glossary says not to use.
    std::string file;                  // The glossary; empty when from names.

    /// Whether `word` is right for it: its name or one in the code.
    bool is_called(std::string_view word) const;
};

struct FoundElement {
    ReferenceTracker::Snapshot::SymbolHandle symbol;
    double score{};
    /// The words of the question that it answers to, as they were asked.
    std::vector<std::string> matched;
};

/// The words of a project: the terms of its glossary, and every element by
/// its name, the names around it, its tags and its doc comment. Made from one
/// generation of the index and never changed; MasterIndex::dictionary() hands
/// out the current one.
class ProjectDictionary {
  public:
    explicit ProjectDictionary(const MasterIndex& index);

    /// Whether it is one of the elements that `find` and the counts know:
    /// everything with a name but locals, modules and namespaces.
    static bool holds(const EnhancedSymbol& sym);

    ElementTags tags_of(const EnhancedSymbol& sym) const;
    ElementSummary summary_of(const EnhancedSymbol& sym) const;
    /// What the author calls the element in `@lci:name`; mostly empty.
    std::string_view author_name_of(const EnhancedSymbol& sym) const;

    /// Elements for a question in plain words, best first. A word stands for
    /// its glossary term too, and for what the project's comments use it for.
    /// Only elements that `wanted` accepts, when it is given.
    using Wanted = std::function<bool(const EnhancedSymbol&)>;
    std::vector<FoundElement> find(std::string_view question, size_t limit,
                                   const Wanted& wanted = {}) const;

    const std::vector<Term>& terms() const { return terms_; }
    /// The glossary's term for a word: its own name, one in the code or one
    /// to avoid.
    const Term* term_for(std::string_view word) const;

    struct OtherWord {
        std::string word;
        int elements{};
    };
    /// Words that names use where comments say `word`, most telling first,
    /// with how many elements do so.
    std::vector<OtherWord> names_for(std::string_view word,
                                     size_t limit) const;
    /// Words of lci's own list of synonyms that names here have, with how many
    /// elements: a guess, for a word that this project does not use.
    std::vector<OtherWord> usual_synonyms(std::string_view word) const;
    /// Functions and types whose names have the same words as `name` in other
    /// forms or another order: `OpenFile` for `file_opened`. Two words or more.
    std::vector<ReferenceTracker::Snapshot::SymbolHandle> named_the_same(
        std::string_view name) const;
    /// How many elements have the word in their name.
    int named_with(std::string_view word) const;

    size_t memory_bytes() const;

  private:
    using WordId = uint32_t;
    enum Field : uint8_t { kName, kTag, kParent, kSummary, kDoc, kPath };
    static constexpr int kFields = 6;

    struct Posting {
        uint32_t element;
        float weight;
        uint8_t fields;  // Bit per Field.
    };
    struct Element {
        ReferenceTracker::Snapshot::SymbolHandle symbol;
        float prior;
        uint32_t first_name_word;  // Into name_words_.
        uint32_t name_word_count;
    };
    /// A stem that stands for a word of the question, and how well.
    struct Meaning {
        WordId word;
        float weight;
    };

    const SemanticAnnotation* annotation_of(const EnhancedSymbol& sym) const;
    void read_glossary(const MasterIndex& index);
    void add_elements(const MasterIndex& index);
    std::vector<Meaning> meanings_of(const std::string& word) const;
    /// The question in the words it has, and once more for each other name of
    /// a glossary term that it says in several words.
    struct Reading {
        std::vector<std::string> words;
        float weight;
    };
    std::vector<Reading> readings_of(std::string_view question) const;
    std::vector<Meaning> named_where_comments_say(WordId word,
                                                  size_t limit) const;

    /// The group of each function in the call graph, by symbol. Made when the
    /// first tags are asked for: a search has no use for it.
    const absl::flat_hash_map<SymbolID, std::string>& clusters() const;

    std::shared_ptr<const ReferenceTracker::Snapshot> symbols_;
    SemanticAnnotator annotator_;
    std::string root_;
    absl::flat_hash_map<FileID, std::string> modules_;
    SynonymTable synonyms_;
    std::vector<Term> terms_;
    absl::flat_hash_map<std::string, size_t> term_by_stem_;

    absl::flat_hash_map<std::string, WordId> word_ids_;  // By stem.
    std::vector<std::string> spelled_;  // The first spelling of each stem.
    std::vector<std::vector<Posting>> postings_;
    std::vector<int> name_counts_;  // Elements with the stem in their name.
    std::vector<Element> elements_;
    std::vector<WordId> name_words_;
    mutable std::once_flag clusters_made_;
    mutable absl::flat_hash_map<SymbolID, std::string> clusters_;
};

/// A doc comment as text: without its comment marks, XML tags and directives.
/// Paragraphs stay apart by a line break.
std::string plain_doc(std::string_view comment);
/// The first sentence of such a text.
std::string_view first_sentence(std::string_view text);

/// The stems of the words of a name or a text, with a space between them.
std::string stems_of(std::string_view text);

/// Calls `take` with each word of a name or a text, in lower case:
/// `readJSONFile` is read, json, file.
template <typename Take>
void for_each_word(std::string_view text, Take&& take) {
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    // Bytes of other alphabets belong to words.
    const auto other = [](char c) { return (c & 0x80) != 0; };
    std::string word;
    const auto flush = [&] {
        if (!word.empty()) take(std::string_view(word));
        word.clear();
    };
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (!lower(c) && !upper(c) && !digit(c) && !other(c)) {
            flush();
            continue;
        }
        const char before = i > 0 ? text[i - 1] : ' ';
        const char after = i + 1 < text.size() ? text[i + 1] : ' ';
        if (upper(c) && (lower(before) || digit(before) ||
                         (upper(before) && lower(after)))) {
            flush();
        }
        word.push_back(upper(c) ? static_cast<char>(c + 32) : c);
    }
    flush();
}

}  // namespace lci
