#include <lci/analysis/side_effect_analyzer.h>

#include <lci/core/callers_report.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>

#include <algorithm>
#include <cctype>
#include <string>
#include <tuple>
#include <utility>

#include <absl/container/flat_hash_set.h>

namespace lci {

// ---------------------------------------------------------------------------
// Free functions
// ---------------------------------------------------------------------------

std::vector<std::string> categories_to_strings(uint32_t cat) {
    std::vector<std::string> result;
    if (cat == side_effect::kNone) return result;
    if (cat & side_effect::kParamWrite) result.emplace_back("param_write");
    if (cat & side_effect::kReceiverWrite) result.emplace_back("receiver_write");
    if (cat & side_effect::kGlobalWrite) result.emplace_back("global_write");
    if (cat & side_effect::kClosureWrite) result.emplace_back("closure_write");
    if (cat & side_effect::kIO) result.emplace_back("io");
    if (cat & side_effect::kDatabase) result.emplace_back("database");
    if (cat & side_effect::kNetwork) result.emplace_back("network");
    if (cat & side_effect::kThrow) result.emplace_back("throw");
    if (cat & side_effect::kChannel) result.emplace_back("channel");
    if (cat & side_effect::kExternalCall) result.emplace_back("external_call");
    if (cat & side_effect::kDynamicCall) result.emplace_back("dynamic_call");
    if (cat & side_effect::kUncertain) result.emplace_back("uncertain");
    return result;
}

AccessPatternType classify_access_sequence(std::string_view seq) {
    if (seq.empty()) return AccessPatternType::Pure;

    bool has_read = seq.find('R') != std::string_view::npos;
    bool has_write = seq.find('W') != std::string_view::npos;

    if (!has_write) return AccessPatternType::Pure;
    if (!has_read) return AccessPatternType::WriteOnly;

    auto first_w = seq.find('W');
    auto first_r = seq.find('R');
    auto last_w = seq.rfind('W');
    auto last_r = seq.rfind('R');

    if (last_r < first_w) return AccessPatternType::ReadThenWrite;
    if (last_w < first_r) return AccessPatternType::WriteThenRead;

    return AccessPatternType::Interleaved;
}

PurityLevel compute_purity_level(uint32_t categories, bool has_unresolved) {
    if (categories == side_effect::kNone) {
        return has_unresolved ? PurityLevel::InternallyPure : PurityLevel::Pure;
    }
    if (categories & (side_effect::kIO | side_effect::kNetwork |
                      side_effect::kDatabase | side_effect::kExternalCall |
                      side_effect::kDynamicCall)) {
        return PurityLevel::ExternalDependency;
    }
    if (categories & side_effect::kGlobalWrite) {
        return PurityLevel::ModuleGlobal;
    }
    if (categories & side_effect::kReceiverWrite) {
        return PurityLevel::ObjectState;
    }
    if (categories & side_effect::kParamWrite) {
        return PurityLevel::ObjectState;
    }
    return PurityLevel::InternallyPure;
}

// Forward-decl: anonymous-namespace classifier defined later in file. Used by
// end_function so the AST pass classifies its own unresolved callees — kIO
// must not depend on the index-merge path running (pocketbase Bootstrap
// scored pure while calling os.MkdirAll).
namespace {
uint32_t classify_callee_category(std::string_view callee);

// results_ key: file:line:column. The column distinguishes functions that
// share a start line (minified JS / one-liners). The AST pass supplies the
// real start column via unified_extractor's begin_function(node start.column
// + 1), and the index pass (populate_from_index / propagate_transitive) keys
// on the same es->symbol.column, so the two passes MERGE on one exact key
// rather than falling back to a line-only or column-0 key. Callers that
// genuinely lack column information (none in the production wiring) still pass
// 0; error_handling joins through get_result(symbol.column), never a hand-built
// :0 key, so an indented or same-line function is never silently missed.
/// purity_score of a function without a found effect that calls something
/// whose effects are not known.
constexpr double kUnknownCallsScore = 0.8;

constexpr std::string_view kUnresolvedCalls = "unresolved call(s): ";

std::string make_result_key(std::string_view file, int line, int column) {
    std::string key(file);
    key += ':';
    key += std::to_string(line);
    key += ':';
    key += std::to_string(column);
    return key;
}

// MCP-15: one reason string naming the callee and the categories it
// contributed. Shared by end_function and populate_from_index so the
// AST-local and index-merge paths describe the same effect identically.
// `line < 0` omits the site (the index path has only callee names).
std::string callee_impurity_reason(std::string_view callee, uint32_t cat,
                                   int line) {
    std::string reason = "calls ";
    reason += callee;
    reason += " (";
    bool first = true;
    for (const auto& category : categories_to_strings(cat)) {
        if (!first) reason += ",";
        reason += category;
        first = false;
    }
    reason += ")";
    if (line >= 0) reason += " at line " + std::to_string(line);
    return reason;
}

/// Calls on the files of the `os` package of Go and the `os` module of Python
/// whose name alone says nothing: `create`, `remove` and `stat` are also what
/// in-memory code calls its functions.
bool is_os_file_call(const UnresolvedCallInfo& call) {
    if (call.qualifier != "os") return false;
    static constexpr std::string_view names[] = {
        // Go
        "Chdir", "Chtimes", "CopyFS", "Create", "CreateTemp", "DirFS", "Link",
        "Lstat", "MkdirTemp", "Readlink", "Remove", "Rename", "Stat",
        // Python
        "chdir", "link", "listdir", "lstat", "makedirs", "readlink", "remove",
        "removedirs", "rename", "renames", "replace", "scandir", "stat",
        "utime", "walk"};
    return std::find(std::begin(names), std::end(names),
                     std::string_view(call.function_name)) != std::end(names);
}
}  // namespace


void SideEffectAnalyzer::begin_function(std::string_view name,
                                        std::string_view file,
                                        int start_line, int end_line,
                                        int start_column,
                                        int enclosing_frame) {
    current_func_storage_ = FunctionAnalysisContext{};
    current_func_storage_.enclosing_frame = enclosing_frame;
    in_inner_signature_ = false;
    if (enclosing_frame < 0) frames_.clear();
    frames_.push_back(NameFrame{enclosing_frame, {}});
    root_frame_ = frame_ = static_cast<int>(frames_.size()) - 1;
    current_func_storage_.name = std::string(name);
    current_func_storage_.file = std::string(file);
    current_func_storage_.start_line = start_line;
    current_func_storage_.start_column = start_column;
    current_func_storage_.end_line = end_line;
    current_func_ = &current_func_storage_;
}

SideEffectInfo SideEffectAnalyzer::end_function() {
    if (!current_func_) return {};

    auto& ctx = *current_func_;
    SideEffectInfo info{};
    info.error_handling.catch_count = static_cast<int>(ctx.catch_sites.size());
    if (ctx.enclosing_frame >= 0) {
        // The enclosing function has already reported these.
        ctx.catch_sites.clear();
        ctx.error_findings.clear();
        ctx.work_ops.clear();
        ctx.resource_acquires.clear();
        ctx.resource_releases.clear();
    }

    info.function_name = ctx.name;
    info.file_path = ctx.file;
    info.start_line = ctx.start_line;
    info.end_line = ctx.end_line;

    info.categories = ctx.side_effects;
    info.external_calls = ctx.external_calls;
    info.unresolved_calls = ctx.unresolved_calls;
    info.throw_sites = ctx.throw_sites;
    info.impurity_reasons = ctx.impurity_reasons;

    // Analyze access patterns
    info.access_pattern = analyze_access_pattern(ctx.accesses);
    info.has_access_pattern = true;

    // Error handling info
    bool can_throw = !ctx.throw_sites.empty() ||
                     (ctx.side_effects & side_effect::kThrow) != 0;
    info.error_handling.can_throw = can_throw;
    info.error_handling.returns_error = ctx.returns_error;
    info.error_handling.exception_neutral =
        ctx.defer_count == 0 && ctx.try_finally_count == 0 && !can_throw;
    info.error_handling.exception_safe =
        ctx.defer_count > 0 || ctx.try_finally_count > 0;
    info.error_handling.defer_count = ctx.defer_count;
    info.error_handling.try_finally_count = ctx.try_finally_count;
    info.error_handling.throw_count = static_cast<int>(ctx.throw_sites.size());
    info.error_handling.error_return_lines = ctx.error_return_lines;
    info.has_error_handling = true;

    // Swallow findings: dropped errors recorded inline + catch-site
    // classification, sorted by line (karpathy #4: deterministic).
    info.error_findings = ctx.error_findings;
    for (const auto& site : ctx.catch_sites) {
        classify_catch_site(site, info.function_name, info.error_findings);
    }
    // NOTE: the sort lives after classify_work_pairing below — undo-cost
    // findings land in this same vector and must share the ordering
    // (karpathy #4: sort before emit).

    // Resource pairing findings.
    info.resource_acquires = ctx.resource_acquires;
    info.resource_releases = ctx.resource_releases;
    std::vector<int> throw_lines;
    throw_lines.reserve(ctx.throw_sites.size());
    for (const auto& ts : ctx.throw_sites) throw_lines.push_back(ts.line);
    classify_resource_pairing(ctx.resource_acquires, ctx.resource_releases,
                              throw_lines, ctx.returns_value,
                              info.resource_findings);

    // Undo cost: what an error here would leave half-done. Emitted into
    // error_findings (they are error-handling defects, not leaks) and sorted
    // with the rest below.
    info.work_ops = ctx.work_ops;
    classify_work_pairing(ctx.work_ops, throw_lines, !ctx.catch_sites.empty(),
                          ctx.side_effects, info.error_findings);

    // Developer overrides last: a directive names the rule and the line the
    // report printed, so it is matched against the finished findings.
    if (!suppressions_.empty()) {
        auto drop = [&](std::vector<EhFinding>& v) {
            info.suppressed_findings += static_cast<int>(
                std::erase_if(v, [&](const EhFinding& f) {
                    return suppressions_.suppresses(f.line, to_string(f.signal));
                }));
        };
        drop(info.error_findings);
        drop(info.resource_findings);
    }

    // Every error-handling finding is in now; one total order over the lot.
    std::sort(info.error_findings.begin(), info.error_findings.end(),
              [](const EhFinding& a, const EhFinding& b) {
                  if (a.line != b.line) return a.line < b.line;
                  return a.signal < b.signal;
              });

    // Extract parameter writes. A base identifier that is not in
    // ctx.parameters has no known position -- that happens when the write
    // reaches the parameter through an alias or a construct the extractor
    // did not tie back to the signature. It used to fall through as index 0,
    // which reads as a confident claim that the FIRST parameter was mutated.
    // kUnknownParameterIndex says "unknown" instead, and such a write is
    // deliberately kept out of mutated_parameters below (the mutation is
    // real, its position is not known).
    absl::flat_hash_map<int, bool> param_index_set;
    for (const auto& access : ctx.accesses) {
        if (access.type == AccessType::Write &&
            access.target_type == AccessTarget::Parameter) {
            int idx = kUnknownParameterIndex;
            auto it = ctx.parameters.find(access.base_identifier);
            if (it != ctx.parameters.end()) idx = it->second;

            info.parameter_writes.push_back(ParameterWriteInfo{
                access.base_identifier, idx, access.line, access.column,
                access.field_path, false});
            if (idx != kUnknownParameterIndex) param_index_set[idx] = true;
        }
    }

    // Extract global writes. Mirrors the closure handling in
    // populate_purity_classification: nothing else fills this vector, so
    // purity_classification.mutated_globals was always empty however many
    // globals a function wrote. is_package stays false -- the extractor does
    // not distinguish package-level from file-level globals.
    for (const auto& access : ctx.accesses) {
        if (access.type == AccessType::Write &&
            access.target_type == AccessTarget::Global) {
            info.global_writes.push_back(GlobalWriteInfo{
                access.base_identifier, access.line, access.column,
                access.field_path, false});
        }
    }

    // Classify unresolved callees by name here, not only in the index merge:
    // the heuristic (print/open/mkdir/...) is the only visibility the AST
    // pass has into external calls, and skipping it left filesystem-heavy
    // functions scoring pure on the unit path. Emit a reason per impure
    // callee (MCP-15): a kIO/kNetwork/kDatabase/... bit set here otherwise
    // reached the surface with an empty impurity_reasons, so include_reasons
    // rendered no `reasons` for an impure result.
    for (const auto& uc : ctx.unresolved_calls) {
        uint32_t cat = classify_callee_category(uc.function_name);
        if (cat == side_effect::kNone && is_os_file_call(uc)) {
            cat = side_effect::kIO;
        }
        if (cat == side_effect::kNone) continue;
        info.categories |= cat;
        info.impurity_reasons.push_back(
            callee_impurity_reason(uc.function_name, cat, uc.line));
    }

    // Conservative "impure because unresolved": a function with no classified
    // effect but calls the AST could not resolve is NOT claimed pure
    // (compute_purity_score marks it impure at score 0.8). That verdict used
    // to carry no reason at all, so include_reasons showed an impure result
    // with no `reasons`. Name what makes it unprovable.
    if (info.categories == side_effect::kNone &&
        !info.unresolved_calls.empty()) {
        std::string reason(kUnresolvedCalls);
        for (size_t i = 0; i < info.unresolved_calls.size(); ++i) {
            if (i != 0) reason += ",";
            reason += info.unresolved_calls[i].function_name.empty()
                          ? "<anon>"
                          : info.unresolved_calls[i].function_name;
        }
        reason += " - effects unknown";
        info.impurity_reasons.push_back(std::move(reason));
    }

    populate_purity_classification(ctx, info, param_index_set);
    info.confidence = determine_confidence(ctx, info);
    compute_purity_score(info);

    // Store
    results_[make_result_key(ctx.file, ctx.start_line, ctx.start_column)] =
        info;

    current_func_ = nullptr;
    return info;
}

void SideEffectAnalyzer::inner_function_begins() {
    if (frame_ < 0) return;
    frames_.push_back(NameFrame{frame_, {}});
    frame_ = static_cast<int>(frames_.size()) - 1;
    in_inner_signature_ = true;
}

void SideEffectAnalyzer::inner_function_ends() {
    if (frame_ > root_frame_) frame_ = frames_[static_cast<size_t>(frame_)].parent;
}

void SideEffectAnalyzer::declare_in_frame(std::string_view name,
                                          bool is_parameter) {
    if (frame_ < 0) return;
    frames_[static_cast<size_t>(frame_)].names.emplace(name, is_parameter);
}

namespace {
// Finding 13: a by-reference/pointer parameter declarator can carry the
// C/C++ sigil in either the registered name (add_parameter, from the
// signature) or the write-site identifier (record_access, from the lvalue
// base) but not necessarily both — a mismatch there falls through
// classify_target straight to AccessTarget::Global (`apply_context_lookup_mode(
// nlohmann::json& params)` then reports "writes to global 'params'" for a
// write to the parameter itself). Normalize both sides the same way so a
// reference/pointer parameter matches regardless of which side kept the
// sigil.
std::string_view strip_ref_ptr_sigils(std::string_view name) {
    while (!name.empty() &&
          (name.front() == '*' || name.front() == '&' || name.front() == ' '))
        name.remove_prefix(1);
    return name;
}
}  // namespace

void SideEffectAnalyzer::add_parameter(std::string_view name, int index) {
    if (!current_func_) return;
    declare_in_frame(strip_ref_ptr_sigils(name), /*is_parameter=*/true);
    if (in_inner_signature_) return;
    current_func_->parameters[std::string(strip_ref_ptr_sigils(name))] = index;
}

void SideEffectAnalyzer::set_receiver(std::string_view name,
                                      std::string_view receiver_type) {
    if (!current_func_ || in_inner_signature_) return;
    // For the functions written inside this one.
    declare_in_frame(strip_ref_ptr_sigils(name), /*is_parameter=*/false);
    current_func_->receiver_name = std::string(name);
    current_func_->receiver_type = std::string(receiver_type);
}

void SideEffectAnalyzer::add_local_variable(std::string_view name, int line) {
    if (!current_func_) return;
    declare_in_frame(name, /*is_parameter=*/false);
    if (frame_ > root_frame_) return;
    current_func_->local_variables[std::string(name)] = line;
}

void SideEffectAnalyzer::enter_scope() {
    if (!current_func_) return;
    absl::flat_hash_map<std::string, int> outer(
        current_func_->local_variables.begin(),
        current_func_->local_variables.end());
    current_func_->outer_scopes.push_back(std::move(outer));
    current_func_->scope_depth++;
}

void SideEffectAnalyzer::exit_scope() {
    if (!current_func_ || current_func_->outer_scopes.empty()) return;
    current_func_->outer_scopes.pop_back();
    current_func_->scope_depth--;
}

void SideEffectAnalyzer::record_access(
    std::string_view identifier, const std::vector<std::string>& field_path,
    AccessType access_type, int line, int column) {
    if (!current_func_) return;
    if (static_cast<int>(current_func_->accesses.size()) >=
        config_.max_accesses_per_function) {
        return;
    }

    auto target_type = classify_target(identifier);
    auto target = build_target_string(identifier, field_path, target_type);

    FieldAccess access{};
    access.target = target;
    access.target_type = target_type;
    access.type = access_type;
    access.line = line;
    access.column = column;
    access.seq_num = current_func_->seq_num;
    access.base_identifier = std::string(identifier);
    access.field_path = field_path;

    current_func_->accesses.push_back(std::move(access));
    current_func_->seq_num++;

    if (access_type == AccessType::Write) {
        record_write_side_effect(target_type, identifier, line);
    }
}

void SideEffectAnalyzer::record_function_call(
    std::string_view func_name, std::string_view qualifier,
    bool is_method, int line, int column) {
    if (!current_func_) return;

    // Unknown function - record for Phase 2 resolution
    current_func_->unresolved_calls.push_back(UnresolvedCallInfo{
        std::string(func_name), std::string(qualifier), is_method, line, column});
}

void SideEffectAnalyzer::record_dynamic_call(std::string_view description,
                                             int line, int column) {
    if (!current_func_) return;

    current_func_->side_effects |= side_effect::kDynamicCall;
    current_func_->external_calls.push_back(ExternalCallInfo{
        std::string(description), line, column, false, {}, {},
        "dynamic dispatch - cannot determine target"});
    current_func_->impurity_reasons.push_back(
        "dynamic call at line " + std::to_string(line) + ": " +
        std::string(description));
}

void SideEffectAnalyzer::record_throw(std::string_view throw_type,
                                      int line, int column) {
    if (!current_func_) return;

    current_func_->side_effects |= side_effect::kThrow;
    current_func_->throw_sites.push_back(
        ThrowSiteInfo{std::string(throw_type), line, column});
    // MCP-15: the kThrow bit alone left the result impure with no reason, so
    // include_reasons omitted `throw` provenance entirely. Name the effect and
    // the site line.
    current_func_->impurity_reasons.push_back(
        "throw at line " + std::to_string(line));
}

void SideEffectAnalyzer::record_defer() {
    if (current_func_) current_func_->defer_count++;
}

void SideEffectAnalyzer::record_try_finally() {
    if (current_func_) current_func_->try_finally_count++;
}

void SideEffectAnalyzer::record_error_return() {
    if (current_func_ && !in_inner_signature_) {
        current_func_->returns_error = true;
    }
}

void SideEffectAnalyzer::record_error_return(int line) {
    if (!current_func_) return;
    current_func_->returns_error = true;
    current_func_->error_return_lines.push_back(line);
}

void SideEffectAnalyzer::record_return_value() {
    if (current_func_) current_func_->returns_value = true;
}

void SideEffectAnalyzer::record_catch(const CatchSiteInfo& site) {
    if (current_func_) current_func_->catch_sites.push_back(site);
}

void SideEffectAnalyzer::record_dropped_error(int line,
                                              std::string_view detail) {
    if (!current_func_) return;
    EhFinding f;
    f.signal = EhSignal::DroppedError;
    // `_ = f()` is the developer writing "I know". errcheck, the Go
    // community's own tool, excludes the explicit blank by default (-blank
    // turns it on), and pocketbase's 29 were all cleanup or best-effort
    // calls. Low: it is worth a glance, not a high-severity defect. The
    // unchecked form errcheck does report — a bare `f()` statement — needs
    // return types this analysis does not have, and is a known gap.
    f.severity = FindingSeverity::Low;
    f.confidence = 0.5;
    f.line = line;
    f.detail = std::string(detail);
    current_func_->error_findings.push_back(std::move(f));
}

void SideEffectAnalyzer::record_call_site_resources(std::string_view callee,
                                                    int line, bool guarded,
                                                    uint32_t branch_id,
                                                    std::string_view qualifier) {
    if (!current_func_) return;
    // A Ruby setter (`frame.post_context = v` arrives as callee
    // "post_context=") is an assignment spelled as a call — JS/Python
    // attribute assignment never reaches the work classifier, and neither
    // should this. rack's show_exceptions read as a torn write because
    // "post_context=" prefix-matched the publish verb.
    if (!callee.empty() && callee.back() == '=') return;
    // Undo-cost model: what state this call changed, in source order. Kept
    // beside the resource pairing because both answer "what is outstanding
    // when an error fires", one for handles and one for state.
    if (WorkKind wk = classify_work_callee(callee); wk != WorkKind::None) {
        current_func_->work_ops.push_back(
            WorkOp{std::string(callee), line, wk, guarded, branch_id,
                   std::string(qualifier)});
    }
    switch (classify_resource_callee(callee)) {
        case ResourceOpKind::Acquire:
            current_func_->resource_acquires.push_back(
                ResourceOp{std::string(callee), line, guarded});
            break;
        case ResourceOpKind::Release:
            current_func_->resource_releases.push_back(
                ResourceOp{std::string(callee), line, guarded});
            break;
        case ResourceOpKind::None:
            break;
    }
}

void SideEffectAnalyzer::record_finally_hijack(int line,
                                               std::string_view verb) {
    if (!current_func_) return;
    EhFinding f;
    f.signal = EhSignal::FinallyHijacksControlFlow;
    // High and near-certain: unlike most signals here this is not a judgment
    // about intent. A return in a finally DOES discard the exception, in
    // every language that has the construct, and it is invisible at the call
    // site — there is no catch for a reader to find.
    f.severity = FindingSeverity::High;
    f.confidence = 0.85;
    f.line = line;
    f.detail = std::string(verb) + " in finally discards any in-flight error";
    current_func_->error_findings.push_back(std::move(f));
}

void SideEffectAnalyzer::record_channel_op(int line) {
    if (!current_func_) return;
    current_func_->side_effects |= side_effect::kChannel;
    current_func_->impurity_reasons.push_back(
        "channel operation at line " + std::to_string(line));
}

const SideEffectInfo* SideEffectResults::find(std::string_view file, int line,
                                              int column) const {
    if (!map_) return nullptr;
    auto it = map_->find(make_result_key(file, line, column));
    return it != map_->end() ? &it->second : nullptr;
}

std::shared_ptr<const SideEffectInfo> SideEffectResults::find_shared(
    std::string_view file, int line, int column) const {
    const SideEffectInfo* info = find(file, line, column);
    if (!info) return nullptr;
    return std::shared_ptr<const SideEffectInfo>(map_, info);
}

std::shared_ptr<const SideEffectInfo> SideEffectAnalyzer::get_result(
    std::string_view file, int line, int column) const {
    // In publishing mode the handle pins the published generation and the
    // aliasing shared_ptr keeps it alive for the caller. In direct mode it
    // aliases the live map with no ownership, as the raw pointer did.
    return results().find_shared(file, line, column);
}

SideEffectResults SideEffectAnalyzer::results() const {
    if (read_published_.load(std::memory_order_acquire)) {
        auto snap = published_.load(std::memory_order_acquire);
        if (snap) return SideEffectResults(std::move(snap));
    }
    // Direct mode: alias the live staging map without copying. Safe because
    // no concurrent publisher writes the staging map while `read_published_`
    // is false — publication is what turns staging into the frozen side and
    // redirects readers to the snapshot.
    return SideEffectResults(std::shared_ptr<const SideEffectResultMap>(
        &results_, [](const SideEffectResultMap*) {}));
}

void SideEffectAnalyzer::begin_staging() {
    // Freeze the current generation for readers, then let writers keep
    // mutating `results_` as a private staging map. The frozen copy is what
    // every reader sees until commit/abort; a reader still holding an older
    // generation keeps it alive through its own handle.
    auto frozen = std::make_shared<const SideEffectResultMap>(results_);
    published_.store(frozen, std::memory_order_release);
    pre_staging_ = std::move(frozen);
    read_published_.store(true, std::memory_order_release);
}

void SideEffectAnalyzer::commit_staging() {
    published_.store(std::make_shared<const SideEffectResultMap>(results_),
                     std::memory_order_release);
    read_published_.store(true, std::memory_order_release);
    pre_staging_.reset();
}

void SideEffectAnalyzer::abort_staging() {
    if (pre_staging_) {
        results_ = *pre_staging_;
        published_.store(pre_staging_, std::memory_order_release);
        pre_staging_.reset();
    }
    read_published_.store(true, std::memory_order_release);
}

void SideEffectAnalyzer::publish() {
    published_.store(std::make_shared<const SideEffectResultMap>(results_),
                     std::memory_order_release);
    read_published_.store(true, std::memory_order_release);
}

// Forward-decl: anonymous-namespace classifier defined later in file.
namespace {
uint32_t classify_callee_category(std::string_view callee);
}

void SideEffectAnalyzer::add_result(std::string key, SideEffectInfo info) {
    results_[std::move(key)] = std::move(info);
}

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
                uint32_t cat = classify_callee_category(callee);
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

namespace {
// Cross-language conservative impure-callee classifier. Names matched
// case-insensitively against the bare callee identifier (no qualifier
// prefix). Source: Go's classifyKnownCallee with a few cross-language
// additions for Python/JS/TS coverage on the real-project corpora.
uint32_t classify_callee_category(std::string_view callee) {
    // Word-boundary match (kw entries are lowercase): a keyword matches only
    // as the whole identifier, as a snake_case-bounded segment
    // (`db_query`, `query_db`, `db_query_now`), or as a camelCase tail word
    // (`executeQuery`). A bare prefix never matches — `querySelector` is a
    // DOM read, `login` is not `log`, `closest` is not `close`
    // (stdlib-name collision class, 2026-08-30 sweep).
    auto matches_keyword = [](std::string_view name, std::string_view kw) {
        if (kw.empty() || name.size() < kw.size()) return false;
        for (size_t pos = 0; pos + kw.size() <= name.size(); ++pos) {
            size_t i = 0;
            for (; i < kw.size(); ++i) {
                char a = static_cast<char>(
                    std::tolower(static_cast<unsigned char>(name[pos + i])));
                if (a != kw[i]) break;
            }
            if (i < kw.size()) continue;
            size_t end = pos + kw.size();
            bool right_boundary = end == name.size() || name[end] == '_';
            if (pos == 0 && right_boundary) return true;
            if (pos > 0 && name[pos - 1] == '_' && right_boundary) return true;
            if (pos > 0 && end == name.size() &&
                std::isupper(static_cast<unsigned char>(name[pos])))
                return true;
        }
        return false;
    };

    // Leading-camel stdlib compounds: <verb><decoration>, where the
    // decoration is a stdlib spelling habit rather than a new word sense
    // (fs.readFileSync, os.OpenFile, io.ReadAll, http.Server.ListenAndServe,
    // net.Dialer.DialContext). The boundary rule cannot reach the leading
    // word, so strip one known decoration and re-run the SAME boundary rule
    // on the stem. Enumerating every compound instead would leave the family
    // open (306 readFileSync call sites in the next.js corpus scored pure
    // when only the pocketbase compounds were listed).
    static constexpr std::string_view compound_suffixes[] = {
        "sync", "all", "file", "context", "andserve"};
    std::string_view stem;
    for (auto sfx : compound_suffixes) {
        if (callee.size() <= sfx.size()) continue;
        size_t at = callee.size() - sfx.size();
        size_t i = 0;
        for (; i < sfx.size(); ++i) {
            if (static_cast<char>(std::tolower(
                    static_cast<unsigned char>(callee[at + i]))) != sfx[i])
                break;
        }
        if (i == sfx.size()) {
            stem = callee.substr(0, at);
            break;
        }
    }
    // The stem carries the leading verb that the boundary rule cannot reach on
    // the full identifier (`readFileSync` -> `readFile` -> leading word `readfile`).
    // It must NOT re-run the camel-tail arm: the stem is `callee` minus its final
    // decoration, so a camel-tail word in the stem (`<x>RequestContext` -> stem
    // `<x>Request` -> tail `request`) is a different sense, not the leading verb,
    // and readmits false positives the pre-word-boundary tree never had. The stem
    // match is therefore restricted to the leading word (snake/prefix boundary at
    // pos 0 only). Trade-off: leading-camel compounds whose keyword is NOT the
    // stem's first word (appendFileSync, safeReaddirSync) lose the bonus TPs the
    // unrestricted stem re-match had picked up; those are not stdlib verb-decorations.
    auto matches_leading = [](std::string_view name, std::string_view kw) {
        if (name.size() < kw.size()) return false;
        size_t i = 0;
        for (; i < kw.size(); ++i) {
            char a = static_cast<char>(
                std::tolower(static_cast<unsigned char>(name[i])));
            if (a != kw[i]) return false;
        }
        return name.size() == kw.size() || name[kw.size()] == '_';
    };
    auto matches_any = [&](const auto& keywords) {
        for (auto kw : keywords) {
            if (matches_keyword(callee, kw)) return true;
            if (!stem.empty() && matches_leading(stem, kw)) return true;
        }
        return false;
    };

    // I/O: print, log, write, read, scan, open, close, fopen, etc.
    // Compound spellings that carry the keyword as a leading camel word
    // (`println`, `fprintf`) need their own entry — leading camel words do
    // not match under the boundary rule.
    static constexpr std::string_view io_keywords[] = {
        "print", "println", "fprint", "puts",  "fputs", "printf", "fprintf",
        "scanf", "fscanf", "fopen", "fread", "fwrite", "open",
        "close", "log",    "logger",
        // Filesystem verbs (pocketbase audit: os.MkdirAll / os.RemoveAll
        // scored pure). Stems chosen to not collide with in-memory names:
        // bare "read"/"write"/"remove"/"create"/"stat" stay unlisted.
        "mkdir", "rmdir",  "removeall", "readfile", "writefile", "readdir",
        "walkdir", "chmod", "chown", "symlink", "truncate",
        // Leading-camel compounds the boundary rule cannot reach through
        // the stem: os.MkdirAll / os.OpenFile / io.ReadAll.
        "mkdirall", "openfile", "readall",
        // PHP filesystem/stream builtins (battery audit: file_put_contents
        // in FileCookieJar::save carried no io). "file" covers the
        // file_get/put_contents/exists family; unlink is the posix delete.
        "file", "fput", "fget", "unlink", "tempnam", "tmpfile"};
    if (matches_any(io_keywords)) return side_effect::kIO;

    // Network: send, recv, fetch, dial, listen, accept, connect,
    // http.Get/Post/etc.
    static constexpr std::string_view net_keywords[] = {
        "send", "recv", "fetch", "dial", "listen", "accept",
        "connect", "request", "httpget", "httppost"};
    if (matches_any(net_keywords)) return side_effect::kNetwork;

    // Database: query, exec, prepare, execute, transaction
    static constexpr std::string_view db_keywords[] = {
        "query", "execute", "prepare", "transaction", "commit",
        "rollback"};
    if (matches_any(db_keywords)) return side_effect::kDatabase;

    // Throw/panic/raise
    static constexpr std::string_view throw_keywords[] = {
        "panic", "raise", "throw", "abort"};
    if (matches_any(throw_keywords)) return side_effect::kThrow;

    // Dynamic / reflective
    static constexpr std::string_view dynamic_keywords[] = {"eval", "exec"};
    if (matches_any(dynamic_keywords)) return side_effect::kDynamicCall;

    return side_effect::kNone;
}
}  // namespace


// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

AccessTarget SideEffectAnalyzer::classify_target(
    std::string_view identifier) const {
    if (!current_func_) return AccessTarget::Unknown;

    auto& ctx = *current_func_;
    std::string id(strip_ref_ptr_sigils(identifier));

    for (int i = frame_; i > root_frame_;) {
        const NameFrame& inner = frames_[static_cast<size_t>(i)];
        if (const auto it = inner.names.find(id); it != inner.names.end()) {
            return it->second ? AccessTarget::Parameter : AccessTarget::Local;
        }
        i = inner.parent;
    }

    if (ctx.parameters.contains(id)) return AccessTarget::Parameter;

    // "$this" is PHP's spelling (variable_name text keeps the sigil):
    // without it every $this-> property mutation classified as a GLOBAL
    // write (guzzle reported global_writes=725 in a codebase with zero
    // `global` statements — 2026-08-26 re-panel finding).
    if (id == ctx.receiver_name || id == "this" || id == "self" ||
        id == "$this")
        return AccessTarget::Receiver;

    if (ctx.local_variables.contains(id)) return AccessTarget::Local;

    for (const auto& scope : ctx.outer_scopes) {
        if (scope.contains(id)) return AccessTarget::Closure;
    }
    for (int i = ctx.enclosing_frame; i >= 0;) {
        const NameFrame& frame = frames_[static_cast<size_t>(i)];
        if (frame.names.contains(id)) return AccessTarget::Closure;
        i = frame.parent;
    }

    return AccessTarget::Global;
}

std::string SideEffectAnalyzer::build_target_string(
    std::string_view identifier,
    const std::vector<std::string>& field_path,
    AccessTarget target_type) const {
    std::string_view prefix;
    switch (target_type) {
        case AccessTarget::Parameter: prefix = "param:"; break;
        case AccessTarget::Receiver: prefix = "receiver:"; break;
        case AccessTarget::Local: prefix = "local:"; break;
        case AccessTarget::Global: prefix = "global:"; break;
        case AccessTarget::Closure: prefix = "closure:"; break;
        default: prefix = "unknown:"; break;
    }

    std::string target;
    target.reserve(prefix.size() + identifier.size() + field_path.size() * 8);
    target.append(prefix);
    target.append(identifier);
    for (const auto& field : field_path) {
        target.push_back('.');
        target.append(field);
    }
    return target;
}

void SideEffectAnalyzer::record_write_side_effect(AccessTarget target_type,
                                                   std::string_view identifier,
                                                   int line) {
    if (!current_func_) return;
    auto& ctx = *current_func_;
    std::string line_str = std::to_string(line);

    switch (target_type) {
        case AccessTarget::Parameter:
            ctx.side_effects |= side_effect::kParamWrite;
            ctx.impurity_reasons.push_back(
                "writes to parameter '" + std::string(identifier) +
                "' at line " + line_str);
            break;
        case AccessTarget::Receiver:
            ctx.side_effects |= side_effect::kReceiverWrite;
            ctx.impurity_reasons.push_back(
                "writes to receiver at line " + line_str);
            break;
        case AccessTarget::Global:
            ctx.side_effects |= side_effect::kGlobalWrite;
            ctx.impurity_reasons.push_back(
                "writes to global '" + std::string(identifier) +
                "' at line " + line_str);
            break;
        case AccessTarget::Closure:
            ctx.side_effects |= side_effect::kClosureWrite;
            ctx.impurity_reasons.push_back(
                "writes to closure variable '" + std::string(identifier) +
                "' at line " + line_str);
            break;
        default:
            break;
    }
}

AccessPattern SideEffectAnalyzer::analyze_access_pattern(
    const std::vector<FieldAccess>& accesses) const {
    AccessPattern pattern{};

    if (accesses.empty()) {
        pattern.pattern = AccessPatternType::Pure;
        return pattern;
    }

    pattern.accesses = accesses;

    // Group by target
    absl::flat_hash_map<std::string, std::vector<FieldAccess>> by_target;
    for (const auto& access : accesses) {
        by_target[access.target].push_back(access);
    }

    bool has_write = false;
    bool has_interleaved = false;
    bool has_write_then_read = false;

    // Deterministic violation order (Karpathy rule 4): by_target is an absl
    // hash map, so the emitted violations came out in per-process hash order.
    std::vector<std::string> targets;
    targets.reserve(by_target.size());
    for (const auto& [target, _] : by_target) targets.push_back(target);
    std::sort(targets.begin(), targets.end());

    for (const auto& target : targets) {
        auto& target_accesses = by_target[target];
        auto tap = analyze_target_accesses(target, target_accesses);

        if (tap.write_count > 0) has_write = true;

        if (tap.pattern == AccessPatternType::Interleaved) {
            has_interleaved = true;
            pattern.violations.push_back(PatternViolation{
                ViolationType::InterleavedAccess, target, tap.first_write_line,
                0, 0, "interleaved read/write pattern on " + target, 0.7});
        } else if (tap.pattern == AccessPatternType::WriteThenRead) {
            has_write_then_read = true;
            pattern.violations.push_back(PatternViolation{
                ViolationType::WriteBeforeRead, target, tap.first_write_line,
                tap.first_read_after_write_line, tap.first_write_line,
                "write before read on " + target, 0.8});
        }

        if (tap.write_count > 0 && !target_accesses.empty()) {
            auto tt = target_accesses[0].target_type;
            if (tt == AccessTarget::Parameter) {
                pattern.parameter_writes++;
                pattern.violations.push_back(PatternViolation{
                    ViolationType::MutateParameter, target,
                    tap.first_write_line, 0, 0,
                    "mutation of parameter " + target, 0.9});
            } else if (tt == AccessTarget::Receiver) {
                pattern.receiver_writes++;
                pattern.violations.push_back(PatternViolation{
                    ViolationType::MutateReceiver, target,
                    tap.first_write_line, 0, 0,
                    "mutation of receiver", 0.6});
            } else if (tt == AccessTarget::Global) {
                pattern.global_writes++;
            } else if (tt == AccessTarget::Closure) {
                pattern.closure_writes++;
            }
        }

        pattern.total_reads += tap.read_count;
        pattern.total_writes += tap.write_count;
    }

    pattern.unique_targets = static_cast<int>(by_target.size());

    if (!has_write) {
        pattern.pattern = AccessPatternType::Pure;
    } else if (has_interleaved) {
        pattern.pattern = AccessPatternType::Interleaved;
    } else if (has_write_then_read) {
        pattern.pattern = AccessPatternType::WriteThenRead;
    } else if (pattern.total_reads == 0) {
        pattern.pattern = AccessPatternType::WriteOnly;
    } else {
        pattern.pattern = AccessPatternType::ReadThenWrite;
    }

    return pattern;
}

TargetAccessPattern SideEffectAnalyzer::analyze_target_accesses(
    std::string_view target,
    std::vector<FieldAccess>& accesses) const {
    std::sort(accesses.begin(), accesses.end(),
              [](const FieldAccess& a, const FieldAccess& b) {
                  return a.seq_num < b.seq_num;
              });

    TargetAccessPattern tap{};
    tap.target = std::string(target);
    if (!accesses.empty()) tap.target_type = accesses[0].target_type;

    std::string seq;
    seq.reserve(accesses.size());
    bool first_read_seen = false;
    bool first_write_seen = false;
    bool read_after_write = false;

    for (const auto& access : accesses) {
        if (access.type == AccessType::Read) {
            seq.push_back('R');
            tap.read_count++;
            if (!first_read_seen) {
                tap.first_read_line = access.line;
                first_read_seen = true;
            }
            if (first_write_seen && !read_after_write) {
                tap.first_read_after_write_line = access.line;
                read_after_write = true;
            }
        } else {
            seq.push_back('W');
            tap.write_count++;
            if (!first_write_seen) {
                tap.first_write_line = access.line;
                first_write_seen = true;
            }
        }
    }

    tap.sequence = seq;
    tap.pattern = classify_access_sequence(seq);

    return tap;
}

void SideEffectAnalyzer::populate_purity_classification(
    const FunctionAnalysisContext& ctx, SideEffectInfo& info,
    const absl::flat_hash_map<int, bool>& param_index_set) const {

    auto& pc = info.purity_classification;

    for (const auto& [idx, _] : param_index_set) {
        pc.mutated_parameters.push_back(idx);
    }
    std::sort(pc.mutated_parameters.begin(), pc.mutated_parameters.end());

    pc.mutates_receiver =
        (info.categories & side_effect::kReceiverWrite) != 0;

    // Globals
    absl::flat_hash_map<std::string, bool> global_set;
    for (const auto& gw : info.global_writes) {
        global_set[gw.global_name] = true;
    }
    for (const auto& [name, _] : global_set) {
        pc.mutated_globals.push_back(name);
    }
    std::sort(pc.mutated_globals.begin(), pc.mutated_globals.end());

    // Closures
    absl::flat_hash_map<std::string, bool> closure_set;
    for (const auto& access : ctx.accesses) {
        if (access.type == AccessType::Write &&
            access.target_type == AccessTarget::Closure) {
            closure_set[access.base_identifier] = true;
        }
    }
    for (const auto& [name, _] : closure_set) {
        pc.mutated_closures.push_back(name);
    }
    std::sort(pc.mutated_closures.begin(), pc.mutated_closures.end());

    pc.performs_io = (info.categories & side_effect::kIO) != 0;
    pc.performs_network = (info.categories & side_effect::kNetwork) != 0;
    pc.performs_database = (info.categories & side_effect::kDatabase) != 0;
    pc.can_throw = (info.categories & side_effect::kThrow) != 0 ||
                   !info.throw_sites.empty();
}

PurityConfidence SideEffectAnalyzer::determine_confidence(
    const FunctionAnalysisContext& ctx,
    const SideEffectInfo& info) const {
    if (info.categories & side_effect::kUncertaintyMask)
        return PurityConfidence::Low;

    if (!ctx.external_calls.empty()) {
        return ctx.external_calls.size() > 5 ? PurityConfidence::Low
                                             : PurityConfidence::Medium;
    }

    if (info.categories != side_effect::kNone)
        return PurityConfidence::High;

    return config_.strict_mode ? PurityConfidence::High
                               : PurityConfidence::Medium;
}

void SideEffectAnalyzer::compute_purity_score(SideEffectInfo& info) const {
    bool has_unresolved = !info.unresolved_calls.empty();
    info.purity_level = compute_purity_level(info.categories, has_unresolved);

    if (info.categories == side_effect::kNone && !has_unresolved) {
        info.is_pure = true;
        info.purity_score = 1.0;
        info.purity_confidence_score =
            static_cast<double>(info.confidence) /
            static_cast<double>(PurityConfidence::Proven);
    } else if (info.categories == side_effect::kNone && has_unresolved) {
        info.is_pure = false;
        info.purity_score = kUnknownCallsScore;
        info.purity_confidence_score = 0.6;
    } else {
        info.is_pure = false;
        switch (info.purity_level) {
            case PurityLevel::ObjectState:
                info.purity_score = 0.6;
                info.purity_confidence_score = 0.8;
                break;
            case PurityLevel::ModuleGlobal:
                info.purity_score = 0.3;
                info.purity_confidence_score = 0.8;
                break;
            case PurityLevel::ExternalDependency:
                info.purity_score = 0.0;
                info.purity_confidence_score = 0.9;
                break;
            default:
                info.purity_score = 0.0;
                info.purity_confidence_score = 0.5;
                break;
        }
    }
}

uint32_t effects_of_callee(std::string_view callee) {
    return classify_callee_category(callee);
}

}  // namespace lci
