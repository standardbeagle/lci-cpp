// The glossary of a project: where it is, and which terms its text has.

#include <lci/core/project_dictionary.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/ascii.h>
#include <absl/strings/match.h>

#include <lci/indexing/master_index.h>
#include <lci/indexing/pipeline_scanner.h>

namespace lci {

namespace {

std::string_view trimmed(std::string_view s) {
    return absl::StripAsciiWhitespace(s);
}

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

}  // namespace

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

}  // namespace lci
