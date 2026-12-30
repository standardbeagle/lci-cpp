#include <lci/analysis/side_effect_analyzer.h>

#include <lci/core/callers_report.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>

#include <algorithm>
#include <string>
#include <tuple>
#include <utility>

#include <absl/container/flat_hash_set.h>

#include "side_effect_internal.h"

namespace lci {

namespace {
bool is_callable(const Symbol& symbol) {
    return symbol.type == SymbolType::Function ||
           symbol.type == SymbolType::Method ||
           symbol.type == SymbolType::Constructor;
}
}  // namespace

void SideEffectAnalyzer::populate_from_index(const MasterIndex& indexer) {
    const auto& ref = indexer.ref_tracker();
    auto rt_snap = ref.pin();
    for (FileID fid : indexer.get_all_file_ids()) {
        std::string file_path = indexer.get_file_path(fid);
        for (const auto& es : rt_snap->get_file_enhanced_symbols(fid)) {
            if (!es) continue;
            if (!is_callable(es->symbol)) continue;
            // Bodiless declarations (interface method specs) have no effects
            // of their own; counting them inflated purity denominators.
            if (es->symbol.declaration_only) continue;

            uint32_t cats = side_effect::kNone;
            std::vector<std::string> reasons;
            for (const auto& callee : ref.get_callee_names(es->id)) {
                uint32_t cat = effects_of_callee(callee);
                if (cat == side_effect::kNone) continue;
                cats |= cat;
                reasons.push_back(callee_impurity_reason(callee, cat, -1));
            }

            std::string key = make_result_key(file_path, es->symbol.line,
                                              es->symbol.column);

            // If the AST pass already recorded precise local effects for this
            // function (param / receiver / global writes, throws, channel ops),
            // keep them and merely OR in the callee-name heuristic categories
            // (IO / network / database / throw the AST can't see from a bare
            // call node). Never discard AST precision by overwriting.
            if (auto it = results_.find(key); it != results_.end()) {
                it->second.categories |= cats;
                // MCP-15: the OR-ed category is impurity too; without its
                // reason the record read impure with an empty reasons list.
                it->second.impurity_reasons.insert(
                    it->second.impurity_reasons.end(), reasons.begin(),
                    reasons.end());
                uint32_t combined =
                    it->second.categories | it->second.transitive_categories;
                it->second.is_pure = (combined == side_effect::kNone);
                continue;
            }

            SideEffectInfo info;
            info.function_name = std::string(es->symbol.name);
            info.file_path = file_path;
            info.start_line = es->symbol.line;
            info.start_column = es->symbol.column;
            info.end_line = es->symbol.end_line;

            info.categories = cats;
            info.impurity_reasons = std::move(reasons);
            info.is_pure = (cats == side_effect::kNone);
            info.purity_level = info.is_pure ? PurityLevel::Pure
                                              : PurityLevel::ExternalDependency;
            info.confidence = PurityConfidence::Medium;
            info.purity_score = info.is_pure ? 1.0 : 0.0;
            info.purity_confidence_score = 0.7;

            results_[std::move(key)] = std::move(info);
        }
    }
}

namespace {
// Filters which categories propagate to callers. Mirrors Go's
// getCategoriesToPropagate under DefaultSideEffectPropagationConfig (IO,
// throws, global writes all enabled): everything propagates except the
// caller-local-only effects (closure/field writes, async, reflection).
uint32_t categories_to_propagate(uint32_t cat) {
    uint32_t result = 0;
    result |= cat & (side_effect::kParamWrite | side_effect::kReceiverWrite);
    result |= cat & (side_effect::kIO | side_effect::kNetwork |
                     side_effect::kDatabase | side_effect::kChannel);
    result |= cat & side_effect::kThrow;
    result |= cat & side_effect::kGlobalWrite;
    result |= cat & (side_effect::kUncertain | side_effect::kExternalCall |
                     side_effect::kDynamicCall);
    return result;
}
}  // namespace

void SideEffectAnalyzer::propagate_transitive(const MasterIndex& indexer) {
    const auto& ref = indexer.ref_tracker();

    // Map each callable symbol to its (already populated) local SideEffectInfo.
    absl::flat_hash_map<SymbolID, SideEffectInfo*> by_symbol;
    by_symbol.reserve(results_.size());
    auto rt_snap = ref.pin();
    // What a function literal without a name calls, the functions that it is
    // written in call too, up to the nearest one with a name.
    absl::flat_hash_map<SymbolID, std::vector<SymbolID>> owners_of;
    absl::flat_hash_map<SymbolID, std::vector<SymbolID>> literals_of;
    for (FileID fid : indexer.get_all_file_ids()) {
        std::string file_path = indexer.get_file_path(fid);
        const auto symbols = rt_snap->get_file_enhanced_symbols(fid);
        std::vector<const EnhancedSymbol*> functions;
        for (const auto& es : symbols) {
            if (!es) continue;
            std::string key = make_result_key(file_path, es->symbol.line,
                                              es->symbol.column);
            auto it = results_.find(key);
            if (it == results_.end()) continue;
            by_symbol[es->id] = &it->second;
            if (is_callable(es->symbol)) functions.push_back(es.get());
        }
        const auto start = [](const EnhancedSymbol* es) {
            return std::pair(es->symbol.line, es->symbol.column);
        };
        const auto end = [](const EnhancedSymbol* es) {
            return std::pair(es->symbol.end_line, es->symbol.end_column);
        };
        std::sort(functions.begin(), functions.end(),
                  [&](const auto* a, const auto* b) {
                      return std::tuple(start(a), end(b), a->id) <
                             std::tuple(start(b), end(a), b->id);
                  });
        std::vector<const EnhancedSymbol*> around;
        for (const EnhancedSymbol* es : functions) {
            while (!around.empty() && end(around.back()) < end(es)) {
                around.pop_back();
            }
            if (es->symbol.name.empty()) {
                for (auto outer = around.rbegin(); outer != around.rend();
                     ++outer) {
                    owners_of[es->id].push_back((*outer)->id);
                    literals_of[(*outer)->id].push_back(es->id);
                    if (!(*outer)->symbol.name.empty()) break;
                }
            }
            around.push_back(es);
        }
    }
    const auto callers_of = [&](SymbolID callee) {
        std::vector<SymbolID> callers;
        absl::flat_hash_set<SymbolID> seen;
        for (const auto& call :
             rt_snap->get_symbol_references(callee, "incoming")) {
            if (call.type != ReferenceType::Call) continue;
            const auto add = [&](SymbolID caller) {
                if (by_symbol.contains(caller) && seen.insert(caller).second) {
                    callers.push_back(caller);
                }
            };
            add(call.source_symbol);
            if (const auto owners = owners_of.find(call.source_symbol);
                owners != owners_of.end()) {
                for (SymbolID owner : owners->second) add(owner);
            }
        }
        return callers;
    };

    // Confidence decay along the call graph (Go SideEffectPropagator parity):
    // a function that directly holds a propagatable effect is a source at full
    // confidence; each hop outward toward callers multiplies confidence by
    // kConfidenceDecay, floored at kMinConfidence. Names/values mirror Go's
    // ConfidenceDecay / MinConfidence exactly for auditability.
    constexpr double kInitialConfidence = 1.0;
    constexpr double kConfidenceDecay = 0.95;
    constexpr double kMinConfidence = 0.3;

    // Seed each direct source with full confidence before the fixpoint.
    for (auto& [sid, info] : by_symbol) {
        (void)sid;
        if (categories_to_propagate(info->categories) != 0)
            info->transitive_confidence = kInitialConfidence;
    }

    // Fixpoint: push each symbol's effects upstream to its callers' transitive
    // set until nothing changes. Confidence at a caller is the best (highest,
    // i.e. shortest-hop) decayed value across incoming impure paths. Bounded
    // iterations guard against cycles. Iteration follows a sorted symbol
    // order: by_symbol is a salted hash map, and its order leaked into
    // impurity_reasons (and the iteration count itself, since updates are
    // visible within a sweep). Hitting the cap is reported, not silent.
    std::vector<SymbolID> sorted_symbols;
    sorted_symbols.reserve(by_symbol.size());
    for (const auto& [sid, info] : by_symbol) {
        (void)info;
        sorted_symbols.push_back(sid);
    }
    std::sort(sorted_symbols.begin(), sorted_symbols.end());

    constexpr int kMaxIterations = SideEffectAnalyzer::kMaxPropagationIterations;
    bool changed = true;
    int iter = 0;
    for (; changed && iter < kMaxIterations; ++iter) {
        changed = false;
        for (SymbolID sid : sorted_symbols) {
            SideEffectInfo* info = by_symbol.find(sid)->second;
            uint32_t combined = info->categories | info->transitive_categories;
            uint32_t to_propagate = categories_to_propagate(combined);
            if (to_propagate == 0) continue;
            double caller_confidence =
                std::max(kMinConfidence,
                         info->transitive_confidence * kConfidenceDecay);
            for (SymbolID caller_id : callers_of(sid)) {
                SideEffectInfo* caller = by_symbol.find(caller_id)->second;
                uint32_t old = caller->transitive_categories;
                caller->transitive_categories |= to_propagate;
                if (caller->transitive_categories != old) {
                    changed = true;
                    // Provenance: an impure verdict must carry WHY (the
                    // sinatra audit found 36/100 impure results with an
                    // access_pattern of "pure" and no reasons — propagated
                    // impurity had none). Name the callee and the effects
                    // it contributed, once per (caller, callee).
                    std::string reason = "calls impure ";
                    reason += info->function_name.empty() ? "<anon>"
                                                          : info->function_name;
                    reason += " (";
                    bool first = true;
                    for (const auto& cat : categories_to_strings(
                             to_propagate & ~old)) {
                        if (!first) reason += ",";
                        reason += cat;
                        first = false;
                    }
                    reason += ")";
                    caller->impurity_reasons.push_back(std::move(reason));
                }
                if (caller_confidence > caller->transitive_confidence) {
                    caller->transitive_confidence = caller_confidence;
                    changed = true;
                }
            }
        }
    }

    // changed == true here means the loop left the cap with work pending.
    fixpoint_truncated_ = changed;

    // Recompute the combined purity assessment (Go updatePurityAssessment).
    for (auto& [sid, info] : by_symbol) {
        (void)sid;
        uint32_t combined = info->categories | info->transitive_categories;
        info->is_pure = (combined == side_effect::kNone);
        info->unknown_calls.clear();
        if (info->is_pure) {
            info->purity_level = PurityLevel::Pure;
            info->purity_score = 1.0;
        } else {
            if (info->purity_level == PurityLevel::Pure) {
                info->purity_level = PurityLevel::ExternalDependency;
            }
            info->purity_score = 0.0;
        }
        // The parser sees no callee's body; the index knows which it has.
        std::erase_if(info->impurity_reasons, [](const std::string& reason) {
            return reason.starts_with(kUnresolvedCalls);
        });
    }

    // "No effect found" says less when a callee is not known. Name those
    // calls, and pass the doubt on to the callers.
    std::vector<SymbolID> doubted;
    for (SymbolID sid : sorted_symbols) {
        SideEffectInfo* info = by_symbol.find(sid)->second;
        if (!info->is_pure) continue;
        const auto name_unknown_calls_of = [&](SymbolID source) {
            for (const auto& call :
                 rt_snap->get_symbol_references(source, "outgoing")) {
                if (call.type != ReferenceType::Call ||
                    by_symbol.contains(call.target_symbol)) {
                    continue;
                }
                info->unknown_calls.emplace_back(
                    last_name(call.referenced_name));
            }
        };
        name_unknown_calls_of(sid);
        if (const auto literals = literals_of.find(sid);
            literals != literals_of.end()) {
            for (SymbolID literal : literals->second) {
                name_unknown_calls_of(literal);
            }
        }
        if (!info->unknown_calls.empty()) doubted.push_back(sid);
    }
    while (!doubted.empty()) {
        const SymbolID sid = doubted.back();
        doubted.pop_back();
        const std::string& function = by_symbol.find(sid)->second->function_name;
        const std::string name = function.empty() ? "<anon>" : function;
        for (SymbolID caller_id : callers_of(sid)) {
            SideEffectInfo* caller = by_symbol.find(caller_id)->second;
            if (caller_id == sid || !caller->is_pure) continue;
            if (caller->unknown_calls.empty()) doubted.push_back(caller_id);
            caller->unknown_calls.push_back(name);
        }
    }
    for (SymbolID sid : sorted_symbols) {
        SideEffectInfo* info = by_symbol.find(sid)->second;
        auto& unknown = info->unknown_calls;
        if (unknown.empty()) continue;
        std::sort(unknown.begin(), unknown.end());
        unknown.erase(std::unique(unknown.begin(), unknown.end()),
                      unknown.end());
        info->purity_score = kUnknownCallsScore;
    }
}

}  // namespace lci
