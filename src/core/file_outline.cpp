#include <lci/core/file_outline.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/ascii.h>

#include <tree_sitter/api.h>

#include <lci/core/file_content_store.h>
#include <lci/core/symbol_filter.h>
#include <lci/core/trigram.h>
#include <lci/indexing/master_index.h>
#include <lci/indexing/pipeline_types.h>
#include <lci/parser/parser_pool.h>
#include <lci/parser/svelte_script.h>

namespace lci {

namespace {

/// Every key ends in a (line, column, name) tiebreaker, so the order is total
/// and the same on every run.
void sort_enhanced_symbols(
    std::vector<const EnhancedSymbol*>& symbols,
    std::string_view sort_by) {
    auto tiebreak = [](const EnhancedSymbol* a, const EnhancedSymbol* b) {
        if (a->symbol.line != b->symbol.line)
            return a->symbol.line < b->symbol.line;
        if (a->symbol.column != b->symbol.column)
            return a->symbol.column < b->symbol.column;
        return a->symbol.name < b->symbol.name;
    };
    const std::string low = absl::AsciiStrToLower(sort_by);
    if (low == "name") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const EnhancedSymbol* a, const EnhancedSymbol* b) {
                      if (a->symbol.name != b->symbol.name)
                          return a->symbol.name < b->symbol.name;
                      return tiebreak(a, b);
                  });
    } else if (low == "type") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const EnhancedSymbol* a, const EnhancedSymbol* b) {
                      auto at = to_string(a->symbol.type);
                      auto bt = to_string(b->symbol.type);
                      if (at != bt) return at < bt;
                      return tiebreak(a, b);
                  });
    } else if (low == "complexity") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const EnhancedSymbol* a, const EnhancedSymbol* b) {
                      if (a->complexity != b->complexity)
                          return a->complexity > b->complexity;
                      return tiebreak(a, b);
                  });
    } else if (low == "refs") {
        std::sort(symbols.begin(), symbols.end(),
                  [&](const EnhancedSymbol* a, const EnhancedSymbol* b) {
                      if (a->incoming_ref_count != b->incoming_ref_count)
                          return a->incoming_ref_count >
                                 b->incoming_ref_count;
                      return tiebreak(a, b);
                  });
    } else {
        // Default: sort by line (tiebreak covers column + name).
        std::sort(symbols.begin(), symbols.end(), tiebreak);
    }
}

}  // namespace

FileOutline build_file_outline(
    const std::vector<ReferenceTracker::Snapshot::SymbolHandle>& file_symbols,
    const FileOutlineQuery& query) {
    FileOutline out;
    out.symbols.reserve(file_symbols.size());
    for (const auto& sym : file_symbols) {
        if (!sym) continue;
        if (!kind_matches(sym->symbol.type, query.kinds)) continue;
        if (query.exported.has_value() &&
            *query.exported != sym->is_exported) {
            continue;
        }
        if (sym->symbol.is_local && !query.include_locals) {
            ++out.locals_left_out;
            continue;
        }
        out.symbols.push_back(sym.get());
    }
    sort_enhanced_symbols(out.symbols, query.sort);
    return out;
}

FileOutlineStats file_outline_stats(
    const std::vector<ReferenceTracker::Snapshot::SymbolHandle>& file_symbols) {
    FileOutlineStats out;
    out.symbols = static_cast<int>(file_symbols.size());
    int total_complexity = 0;
    int with_complexity = 0;
    for (const auto& sym : file_symbols) {
        if (!sym) continue;
        if (sym->is_exported) ++out.exported;
        switch (sym->symbol.type) {
            case SymbolType::Function:
            case SymbolType::Method:
                ++out.functions;
                if (sym->complexity > 0) {
                    total_complexity += sym->complexity;
                    ++with_complexity;
                    out.max_complexity =
                        std::max(out.max_complexity, sym->complexity);
                }
                break;
            case SymbolType::Type:
            case SymbolType::Struct:
            case SymbolType::Interface:
            case SymbolType::Class:
            case SymbolType::Enum:
                ++out.types;
                break;
            default:
                break;
        }
    }
    if (with_complexity > 0) {
        out.avg_complexity =
            static_cast<double>(total_complexity) / with_complexity;
    }
    return out;
}

namespace {

TSNode child_by_field(TSNode node, std::string_view field) {
    return ts_node_child_by_field_name(node, field.data(),
                                       static_cast<uint32_t>(field.size()));
}

/// `class Edge;`; in `class Edge* edge;` it is part of a declaration.
bool is_forward_class(TSNode node) {
    const std::string_view type = ts_node_type(node);
    if (type != "class_specifier" && type != "struct_specifier") return false;
    const std::string_view parent = ts_node_type(ts_node_parent(node));
    return ts_node_is_null(child_by_field(node, "body")) &&
           (parent == "translation_unit" || parent == "declaration_list" ||
            parent == "linkage_specification" || parent.starts_with("preproc_"));
}

std::string extension_of(const MasterIndex& index, FileID file_id) {
    return std::filesystem::path(index.get_file_path(file_id))
        .extension()
        .string();
}

/// The text of an indexed file, also after the store let it go.
class FileText {
  public:
    FileText(const MasterIndex& index, FileID file_id)
        : held_(index.file_content_store().get_file(file_id)) {
        if (!held_) {
            reloaded_ =
                index.reload_evicted_content(*index.load_snapshot(), file_id);
        }
    }
    std::string_view view() const { return held_ ? held_->view() : reloaded_; }

  private:
    decltype(std::declval<const MasterIndex&>().file_content_store().get_file(
        FileID{})) held_;
    std::string reloaded_;
};

/// Why the indexer did not parse a text of this size and shape, or empty.
std::string_view refused_by_parser(const MasterIndex& index,
                                   std::string_view content) {
    const int64_t limit = index.config().index.max_parse_file_size;
    if (limit > 0 && static_cast<int64_t>(content.size()) > limit) {
        return to_string(ParseSkipReason::Oversize);
    }
    if (is_trigram_hostile(content)) {
        return to_string(ParseSkipReason::MinifiedBundle);
    }
    return {};
}

/// A Svelte file is read by the grammar of its script.
bool has_grammar(std::string_view extension) {
    parser::Language language{};
    return extension == ".svelte" ||
           parser::language_from_extension(extension, language);
}

bool has_forward_classes(parser::Language language) {
    return language == parser::Language::Cpp ||
           language == parser::Language::C;
}

int count_forward_classes(TSNode root) {
    int found = 0;
    std::vector<TSNode> open = {root};
    while (!open.empty()) {
        const TSNode node = open.back();
        open.pop_back();
        if (std::string_view(ts_node_type(node)) == "compound_statement")
            continue;
        if (is_forward_class(node)) ++found;
        const uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            open.push_back(ts_node_named_child(node, i));
        }
    }
    return found;
}

void find_unread_parts(TSNode root, FileGaps& gaps) {
    std::vector<TSNode> open = {root};
    while (!open.empty()) {
        const TSNode node = open.back();
        open.pop_back();
        if (!ts_node_has_error(node)) continue;
        if (ts_node_is_error(node) || ts_node_is_missing(node)) {
            const int line = static_cast<int>(ts_node_start_point(node).row) + 1;
            if (gaps.unread_parts++ == 0 || line < gaps.first_unread_line)
                gaps.first_unread_line = line;
            continue;
        }
        const uint32_t count = ts_node_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            open.push_back(ts_node_child(node, i));
        }
    }
}

}  // namespace

FileGaps find_text_gaps(std::string_view content, std::string_view extension) {
    FileGaps gaps;
    std::string script;
    if (extension == ".svelte") {
        extension =
            parser::mask_svelte_script(content, script).typescript ? ".ts"
                                                                   : ".js";
        content = script;
    }
    parser::Language language{};
    if (!parser::language_from_extension(extension, language)) {
        gaps.symbols_unknown = to_string(ParseSkipReason::UnsupportedGrammar);
        return gaps;
    }
    parser::PooledParser ts_parser(language);
    if (!ts_parser) return gaps;
    parser::UniqueTree tree(
        ts_parser_parse_string(ts_parser.get(), nullptr, content.data(),
                               static_cast<uint32_t>(content.size())));
    if (!tree) return gaps;
    const TSNode root = ts_tree_root_node(tree.get());
    if (has_forward_classes(language)) {
        gaps.declarations_without_body = count_forward_classes(root);
    }
    find_unread_parts(root, gaps);
    return gaps;
}

FileGaps find_file_gaps(const MasterIndex& index, FileID file_id) {
    const std::string extension = extension_of(index, file_id);
    FileGaps gaps;
    if (!has_grammar(extension)) {
        gaps.symbols_unknown = to_string(ParseSkipReason::UnsupportedGrammar);
    } else {
        const FileText text(index, file_id);
        gaps.symbols_unknown = refused_by_parser(index, text.view());
        if (gaps.symbols_unknown.empty())
            gaps = find_text_gaps(text.view(), extension);
    }
    if (!index.ref_tracker().pin()->get_file_enhanced_symbols(file_id).empty())
        gaps.symbols_unknown = {};
    return gaps;
}

void add_file_gaps(nlohmann::json& answer, const FileGaps& gaps) {
    if (!gaps.symbols_unknown.empty())
        answer["symbols_unknown"] = gaps.symbols_unknown;
    if (gaps.declarations_without_body > 0)
        answer["declarations_without_body"] = gaps.declarations_without_body;
    if (gaps.unread_parts > 0) {
        answer["unread_parts"] = gaps.unread_parts;
        answer["first_unread_line"] = gaps.first_unread_line;
    }
}

}  // namespace lci
