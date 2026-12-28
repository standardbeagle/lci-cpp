#include <lci/core/element_levels.h>

#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <lci/idcodec.h>

namespace lci {

bool is_callable(const EnhancedSymbol& sym) {
    return sym.symbol.type == SymbolType::Function ||
           sym.symbol.type == SymbolType::Method ||
           sym.symbol.type == SymbolType::Constructor;
}

ElementLevels::ElementLevels(const MasterIndex& index,
                             const ReferenceTracker::Snapshot& snap)
    : index_(index),
      snap_(snap),
      unattributed_(snap,
                    [&index](FileID fid) {
                        return std::string(index.get_file_path(fid));
                    }),
      lines_with_name_(index) {}

void ElementLevels::name(nlohmann::json& out, const EnhancedSymbol& sym,
                         std::string_view path) {
    out["name"] = sym.symbol.name;
    out["type"] = to_string(sym.symbol.type);
    if (!path.empty()) out["file"] = path;
    out["line"] = sym.symbol.line;
}

void ElementLevels::id(nlohmann::json& out, const EnhancedSymbol& sym) {
    out["object_id"] = encode_symbol_id(sym.id);
}

void ElementLevels::signature(nlohmann::json& out, const EnhancedSymbol& sym) {
    if (!sym.signature.empty()) out["signature"] = sym.signature;
}

void ElementLevels::declaration_line(nlohmann::json& out,
                                     const EnhancedSymbol& sym) {
    if (sym.signature.empty()) return;
    const size_t end = sym.signature.find('\n');
    out["signature"] = end == std::string::npos
                           ? sym.signature
                           : sym.signature.substr(0, end) + " …";
}

void ElementLevels::doc(nlohmann::json& out, const EnhancedSymbol& sym) {
    if (!sym.doc_comment.empty()) out["doc_comment"] = sym.doc_comment;
}

void ElementLevels::row(nlohmann::json& out, const EnhancedSymbol& sym,
                        std::string_view path) {
    name(out, sym, path);
    id(out, sym);
    out["is_exported"] = sym.is_exported;
    if (sym.complexity > 0) out["complexity"] = sym.complexity;
    parameter_count(out, sym);
    receiver(out, sym);
    if (sym.incoming_ref_count != 0) {
        out["incoming_refs"] = sym.incoming_ref_count;
    }
    if (sym.outgoing_ref_count != 0) {
        out["outgoing_refs"] = sym.outgoing_ref_count;
    }
}

void ElementLevels::extent(nlohmann::json& out, const EnhancedSymbol& sym) {
    if (sym.symbol.end_line <= sym.symbol.line) return;
    out["end_line"] = sym.symbol.end_line;
    out["lines_of_code"] = sym.symbol.end_line - sym.symbol.line + 1;
}

void ElementLevels::parameter_count(nlohmann::json& out,
                                    const EnhancedSymbol& sym) {
    if (sym.parameter_count > 0) {
        out["parameter_count"] = static_cast<int>(sym.parameter_count);
    }
}

void ElementLevels::receiver(nlohmann::json& out, const EnhancedSymbol& sym) {
    if (!sym.receiver_type.empty()) out["receiver_type"] = sym.receiver_type;
}

void ElementLevels::scope_chain(nlohmann::json& out,
                                const EnhancedSymbol& sym) {
    if (sym.scope_chain.empty()) return;
    nlohmann::json chain = nlohmann::json::array();
    for (const auto& scope : sym.scope_chain) chain.push_back(scope.name);
    out["scope_chain"] = std::move(chain);
}

void ElementLevels::caller_names(nlohmann::json& out,
                                 const EnhancedSymbol& sym,
                                 const char* field) const {
    out[field] = index_.ref_tracker().get_caller_names(sym.id);
}

void ElementLevels::callee_names(nlohmann::json& out,
                                 const EnhancedSymbol& sym) const {
    out["callees"] = index_.ref_tracker().get_callee_names(sym.id);
}

void ElementLevels::type_hierarchy(nlohmann::json& out,
                                   const EnhancedSymbol& sym,
                                   bool empty_lists) const {
    const auto rels = index_.ref_tracker().get_type_relationships(sym.id);
    if (!rels.has_relationships()) return;
    nlohmann::json hierarchy;
    auto add = [&](const char* field, const std::vector<SymbolID>& ids) {
        if (ids.empty() && !empty_lists) return;
        nlohmann::json names = nlohmann::json::array();
        for (const SymbolID id : ids) {
            if (auto s = snap_.get_enhanced_symbol(id)) {
                names.push_back(s->symbol.name);
            }
        }
        hierarchy[field] = std::move(names);
    };
    add("implements", rels.implements);
    add("implemented_by", rels.implemented_by);
    add("extends", rels.extends);
    add("extended_by", rels.extended_by);
    out["type_hierarchy"] = std::move(hierarchy);
}

UnattributedCalls ElementLevels::unattributed_calls(
    nlohmann::json& out, const EnhancedSymbol& sym) {
    if (!is_callable(sym)) return {};
    const UnattributedCalls calls = unattributed_.count(sym);
    // Dynamic: the receiver's type is unknown (interface, virtual, duck).
    // Unresolved: a bare name whose target is not in the index.
    if (calls.dynamic > 0) {
        out["dynamic_callers"] = calls.dynamic;
        out["dynamic_certainty"] = calls.probable ? "probable" : "possible";
    }
    if (calls.unresolved > 0) out["unresolved_callers"] = calls.unresolved;
    return calls;
}

void ElementLevels::lines_with_name(nlohmann::json& out,
                                    const EnhancedSymbol& sym) {
    const auto& held = lines_with_name_.of(sym.symbol.name);
    out["lines_with_name"] = held.count;
    if (held.more) out["lines_with_name_more"] = true;
}

}  // namespace lci
