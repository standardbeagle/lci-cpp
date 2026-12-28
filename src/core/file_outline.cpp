#include <lci/core/file_outline.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <absl/strings/ascii.h>

#include <tree_sitter/api.h>

#include <lci/core/file_content_store.h>
#include <lci/core/symbol_filter.h>
#include <lci/indexing/master_index.h>
#include <lci/parser/parser.h>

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

/// `*Find(int)` declares a function, `(*done)(int)` a variable that holds one.
bool declares_function(TSNode declarator) {
    while (!ts_node_is_null(declarator)) {
        const std::string_view type = ts_node_type(declarator);
        TSNode inner = child_by_field(declarator, "declarator");
        if (type == "function_declarator") {
            return ts_node_is_null(inner) ||
                   std::string_view(ts_node_type(inner)) !=
                       "parenthesized_declarator";
        }
        if (type == "reference_declarator" && ts_node_is_null(inner) &&
            ts_node_named_child_count(declarator) > 0) {
            inner = ts_node_named_child(declarator, 0);
        }
        declarator = inner;
    }
    return false;
}

int declarations_without_body_at(TSNode node) {
    const std::string_view type = ts_node_type(node);
    if (type == "function_signature") return 1;
    if (type == "method_signature") {
        const TSNode parent = ts_node_parent(node);
        return !ts_node_is_null(parent) &&
               std::string_view(ts_node_type(parent)) == "class_body";
    }
    if (type == "class_specifier" || type == "struct_specifier") {
        // `class Edge;`; in `class Edge* edge;` it is part of a declaration.
        const std::string_view parent = ts_node_type(ts_node_parent(node));
        return ts_node_is_null(child_by_field(node, "body")) &&
               (parent == "translation_unit" || parent == "declaration_list" ||
                parent == "linkage_specification" ||
                parent.starts_with("preproc_"));
    }
    if (type != "declaration" && type != "field_declaration") return 0;
    int found = 0;
    const uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        const char* field = ts_node_field_name_for_child(node, i);
        if (field != nullptr && std::string_view(field) == "declarator" &&
            declares_function(ts_node_child(node, i))) {
            ++found;
        }
    }
    return found;
}

}  // namespace

int count_declarations_without_body(std::string_view content,
                                    std::string_view extension) {
    parser::Language language{};
    if (!parser::language_from_extension(extension, language) ||
        (language != parser::Language::Cpp && language != parser::Language::C &&
         language != parser::Language::TypeScript &&
         language != parser::Language::Tsx)) {
        return 0;
    }
    auto ts_parser = parser::make_parser(language);
    if (!ts_parser) return 0;
    parser::UniqueTree tree(
        ts_parser_parse_string(ts_parser.get(), nullptr, content.data(),
                               static_cast<uint32_t>(content.size())));
    if (!tree) return 0;

    int found = 0;
    std::vector<TSNode> open = {ts_tree_root_node(tree.get())};
    while (!open.empty()) {
        const TSNode node = open.back();
        open.pop_back();
        const std::string_view type = ts_node_type(node);
        // `Foo bar(x);` in a body is a variable more often than a prototype.
        if (type == "compound_statement" || type == "statement_block") continue;
        found += declarations_without_body_at(node);
        const uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            open.push_back(ts_node_named_child(node, i));
        }
    }
    return found;
}

int count_declarations_without_body(const MasterIndex& index, FileID file_id) {
    const std::string path = index.get_file_path(file_id);
    const std::string extension =
        std::filesystem::path(path).extension().string();
    if (const auto held = index.file_content_store().get_file(file_id)) {
        return count_declarations_without_body(held->view(), extension);
    }
    std::ifstream in(path, std::ios::binary);
    const std::string content{std::istreambuf_iterator<char>(in), {}};
    return count_declarations_without_body(content, extension);
}

}  // namespace lci
