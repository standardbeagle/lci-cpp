#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include <lci/analysis/finding_suppressions.h>
#include <lci/core/atomic_shared_ptr.h>
#include <lci/side_effects.h>
#include <lci/types.h>

namespace lci {

/// Configuration for side effect analysis behavior.
struct SideEffectAnalyzerConfig {
    bool strict_mode{true};
    int max_accesses_per_function{1000};
};

/// Tracks state while analyzing a single function.
struct FunctionAnalysisContext {
    std::string name;
    std::string file;
    int start_line{};
    int start_column{};
    int end_line{};
    /// Frame of names around a nested function; -1 for an outermost one.
    int enclosing_frame{-1};

    absl::flat_hash_map<std::string, int> parameters;
    std::string receiver_name;
    std::string receiver_type;

    absl::flat_hash_map<std::string, int> local_variables;
    int scope_depth{};
    std::vector<absl::flat_hash_map<std::string, int>> outer_scopes;

    std::vector<FieldAccess> accesses;
    int seq_num{};

    uint32_t side_effects{};

    std::vector<ExternalCallInfo> external_calls;
    std::vector<UnresolvedCallInfo> unresolved_calls;
    std::vector<ThrowSiteInfo> throw_sites;

    int defer_count{};
    int try_finally_count{};
    bool returns_error{};
    bool returns_value{};
    std::vector<int> error_return_lines;

    std::vector<CatchSiteInfo> catch_sites;
    std::vector<EhFinding> error_findings;   // dropped-error etc., pre-classified
    /// State-changing calls in source order — the undo-cost model. See
    /// classify_work_pairing.
    std::vector<WorkOp> work_ops;
    std::vector<ResourceOp> resource_acquires;
    std::vector<ResourceOp> resource_releases;

    std::vector<std::string> impurity_reasons;
};

/// Canonical per-function result map: key "file:line:column" -> record.
using SideEffectResultMap = absl::flat_hash_map<std::string, SideEffectInfo>;

/// Pinned reader view over one published generation of side-effect records.
///
/// Handlers hold this by value for the duration of one query. It owns a
/// shared_ptr to the immutable map, so a concurrent publish (the bulk
/// index's single snapshot swap) can never free the generation underneath
/// an in-flight iteration — the previous contract returned a raw reference
/// into the live map, which a reindex rehashed while handlers iterated it.
class SideEffectResults {
  public:
    SideEffectResults() = default;
    explicit SideEffectResults(std::shared_ptr<const SideEffectResultMap> map)
        : map_(std::move(map)) {}

    const SideEffectResultMap& map() const { return *map_; }
    const SideEffectResultMap* operator->() const { return map_.get(); }
    const SideEffectResultMap& operator*() const { return *map_; }

    bool empty() const { return !map_ || map_->empty(); }
    size_t size() const { return map_ ? map_->size() : 0; }
    auto begin() const { return map_->begin(); }
    auto end() const { return map_->end(); }

    /// Keyed lookup within the pinned generation. The pointer is valid for
    /// as long as THIS handle lives.
    const SideEffectInfo* find(std::string_view file, int line,
                               int column = 0) const;

    /// Keyed lookup that owns its generation: the returned pointer aliases
    /// this handle's map, so the record stays valid however many publishes
    /// happen after the handle itself is gone.
    std::shared_ptr<const SideEffectInfo> find_shared(std::string_view file,
                                                      int line,
                                                      int column = 0) const;

  private:
    std::shared_ptr<const SideEffectResultMap> map_;
};

/// Two-phase conservative side-effect analyzer.
///
/// Phase 1: Per-function internal analysis (this class).
/// Phase 2: Transitive resolution via call graph (SideEffectPropagator).
///
/// Design: if we say it is pure, it IS pure.
class SideEffectAnalyzer {
  public:
    explicit SideEffectAnalyzer(std::string_view language,
                                const SideEffectAnalyzerConfig& config = {});

    // -- Function lifecycle ---------------------------------------------------

    // `start_column` distinguishes functions that share a start line
    // (minified JS, one-liners); the result key is file:line:column.
    // Callers without column information pass 0 (the pre-fix behaviour).
    // `enclosing_frame`: for a function written inside the one that ended
    // last, the current_frame() where it was met. The outer one has reported
    // its error handling and resources already.
    void begin_function(std::string_view name, std::string_view file,
                        int start_line, int end_line, int start_column = 0,
                        int enclosing_frame = -1);
    SideEffectInfo end_function();

    /// A function also takes the effects of those written inside it. Between
    /// these two calls names belong to an inner one; its parameters are added
    /// before inner_signature_ends().
    void inner_function_begins();
    void inner_signature_ends() { in_inner_signature_ = false; }
    void inner_function_ends();
    int current_frame() const { return frame_; }

    /// Per-file suppression directives (see finding_suppressions.h). Set by
    /// the extractor before the file's functions are walked; applied to
    /// error and resource findings when each function ends. Reset to empty
    /// for a file without directives.
    void set_suppressions(FindingSuppressions s) { suppressions_ = std::move(s); }

    // -- Registration ---------------------------------------------------------

    void add_parameter(std::string_view name, int index);
    void set_receiver(std::string_view name, std::string_view receiver_type);
    void add_local_variable(std::string_view name, int line);
    void enter_scope();
    void exit_scope();

    // -- Recording effects ----------------------------------------------------

    void record_access(std::string_view identifier,
                       const std::vector<std::string>& field_path,
                       AccessType access_type, int line, int column);

    void record_function_call(std::string_view func_name,
                              std::string_view qualifier, bool is_method,
                              int line, int column);

    void record_dynamic_call(std::string_view description, int line, int column);
    void record_throw(std::string_view throw_type, int line, int column);
    void record_defer();
    void record_try_finally();
    void record_error_return();
    void record_error_return(int line);
    void record_channel_op(int line);

    /// A `return <expr>` site — the function hands a value to its caller
    /// (gates the leak-no-release factory suppression).
    void record_return_value();

    /// One catch/except/rescue site with its syntactic facts; classified into
    /// swallow findings (empty-catch / catch-and-continue / broad-catch /
    /// log-and-swallow / rethrow-no-cause) at end_function.
    void record_catch(const CatchSiteInfo& site);

    /// A finally/ensure block that returns or throws, discarding any
    /// in-flight exception. `verb` is "return" or "throw" for the message.
    void record_finally_hijack(int line, std::string_view verb);

    /// Go dropped-error evidence: `_ = err` / `_ = f()`. Always high
    /// severity — the caller reaches this only for a SOLE discarded result,
    /// which is unambiguously an error being thrown away.
    void record_dropped_error(int line, std::string_view detail);

    /// Classifies a call site against the acquire/release tables and records
    /// a ResourceOp when it matches. `guarded` = inside a defer/errdefer/
    /// finally/ensure/using/with scope. No-op for unclassified callees.
    /// `branch_id` is the enclosing alternative arm (WorkOp::branch_id).
    void record_call_site_resources(std::string_view callee, int line,
                                    bool guarded, uint32_t branch_id = 0,
                                    std::string_view qualifier = {});

    // -- Results --------------------------------------------------------------

    /// Lock-free read of the currently published generation. The returned
    /// handle pins that generation for its lifetime, so callers iterate a
    /// stable map even while a reindex swaps in the next one. In direct
    /// (non-publishing) use the handle aliases the live staging map and
    /// behaves exactly like the old `const Map&` accessor.
    SideEffectResults results() const;
    /// One record from the published generation, owning that generation
    /// (see SideEffectResults::find_shared). A raw pointer here would dangle
    /// as soon as later publishes freed its generation (IDX-2 review B1).
    std::shared_ptr<const SideEffectInfo> get_result(std::string_view file,
                                                     int line,
                                                     int column = 0) const;

    /// Bulk-index publication protocol (RCU, one swap on commit).
    ///
    /// `begin_staging` freezes the current results as the reader-visible
    /// snapshot and marks the analyzer so the run's per-worker merges land in
    /// a private staging map. Readers keep seeing the frozen generation.
    /// `commit_staging` publishes the staged results with a single atomic
    /// swap; `abort_staging` discards them and restores the pre-run
    /// generation byte-for-byte. A cancelled reindex therefore never leaks
    /// partial records to handlers.
    ///
    /// Writer contract: every writer runs inside MasterIndex's bulk_mu_.
    /// index_directory holds it for its whole run, which covers this
    /// protocol and the pipeline workers' merge_results (serialised among
    /// themselves by the processor's own mutex); the warmup passes
    /// (populate_from_index, propagate_transitive, publish) take it through
    /// run_exclusive_of_index_writes. So no two writers overlap, and only
    /// readers are lock-free.
    void begin_staging();
    void commit_staging();
    void abort_staging();

    /// One-shot publish for the warmup path: snapshots the current results
    /// as the reader-visible generation (and enables read-from-snapshot).
    void publish();

    /// Moves the accumulated per-function records out, leaving this
    /// analyzer empty and reusable. Used by the index pipeline's
    /// per-worker analyzers to drain each file's records into the shared
    /// analyzer without sharing mutable state across workers.
    SideEffectResultMap take_results() {
        auto out = std::move(results_);
        results_.clear();
        return out;
    }

    /// Merges records drained from another analyzer. insert_or_assign: a
    /// re-processed file's functions replace their old records (functions
    /// deleted from a file leave stale keys behind — same staleness the
    /// one-shot warmup pass had, now bounded per file instead of global).
    void merge_results(SideEffectResultMap&& other) {
        for (auto& [key, info] : other) {
            results_.insert_or_assign(key, std::move(info));
        }
    }

    /// Walks every function/method symbol in the indexer and augments results_
    /// with a conservative purity classification derived from callee-name
    /// heuristics. Functions whose outgoing refs target only internal symbols
    /// stay Pure; those that call a known I/O / network / database / throw /
    /// dynamic-eval symbol get marked accordingly.
    ///
    /// Runs AFTER the AST pass (UnifiedExtractor driving begin_function /
    /// record_access / record_throw via set_side_effect_sink): for a function
    /// the AST already recorded, it only OR-s in the heuristic categories the
    /// AST can't see from a bare call node, preserving the AST-derived
    /// param/receiver/global writes and throws. For functions with no AST
    /// record it builds the heuristic-only classification as a fallback.
    ///
    /// C++ counterpart to Go's SideEffectAnalyzer.AnalyzeAll(symbolIndex).
    void populate_from_index(const class MasterIndex& indexer);

    /// Phase 2: propagates side effects transitively upstream through the call
    /// graph. A function that (transitively) calls an impure function becomes
    /// impure even when its own local analysis showed no effects. Runs a
    /// fixpoint over caller edges (bounded iterations for cycle safety) and
    /// recomputes is_pure / purity_score from the combined local+transitive
    /// categories. Call after populate_from_index. C++ counterpart to Go's
    /// SideEffectPropagator.Propagate (internal/core/side_effect_propagation.go).
    void propagate_transitive(const class MasterIndex& indexer);

    /// True when the last propagate_transitive hit its iteration cap before
    /// converging — the transitive assessment is partial and must not be
    /// reported silently. False before the first run or when converged.
    bool fixpoint_truncated() const { return fixpoint_truncated_; }

    /// Iteration cap propagate_transitive enforces (finding 7: surfaced
    /// alongside fixpoint_truncated() so a consumer can report "hit the
    /// cap at N iterations" rather than a bare boolean).
    static constexpr int kMaxPropagationIterations = 100;

    /// Direct write to results_ — used by populate_from_index above and
    /// future callers that build SideEffectInfo outside the
    /// begin_function/end_function lifecycle.
    void add_result(std::string key, SideEffectInfo info);

  private:
    bool fixpoint_truncated_{};
    AccessTarget classify_target(std::string_view identifier) const;
    std::string build_target_string(std::string_view identifier,
                                    const std::vector<std::string>& field_path,
                                    AccessTarget target_type) const;
    void record_write_side_effect(AccessTarget target_type,
                                  std::string_view identifier, int line);

    AccessPattern analyze_access_pattern(
        const std::vector<FieldAccess>& accesses) const;
    TargetAccessPattern analyze_target_accesses(
        std::string_view target,
        std::vector<FieldAccess>& accesses) const;

    void populate_purity_classification(
        const FunctionAnalysisContext& ctx, SideEffectInfo& info,
        const absl::flat_hash_map<int, bool>& param_index_set) const;
    PurityConfidence determine_confidence(
        const FunctionAnalysisContext& ctx,
        const SideEffectInfo& info) const;
    void compute_purity_score(SideEffectInfo& info) const;

    std::string language_;
    FunctionAnalysisContext* current_func_{};
    FindingSuppressions suppressions_;
    FunctionAnalysisContext current_func_storage_;
    /// The names each function of an outermost one declares itself, with the
    /// frame of the function around it: what a nested function writes to in
    /// one of those is a closure variable, not a global.
    struct NameFrame {
        int parent{-1};
        /// True for a parameter.
        absl::flat_hash_map<std::string, bool> names;
    };
    void declare_in_frame(std::string_view name, bool is_parameter);
    std::vector<NameFrame> frames_;
    int frame_{-1};
    /// Frame of the function being judged; any below it is of an inner one.
    int root_frame_{-1};
    bool in_inner_signature_{};
    absl::flat_hash_map<std::string, SideEffectInfo> results_;
    SideEffectAnalyzerConfig config_;

    /// RCU read side. `published_` holds the reader-visible generation;
    /// `read_published_` gates whether readers come from it (bulk/warmup
    /// publication) or from the live staging map (direct unit use, which
    /// has no concurrency and must keep reflecting writes immediately).
    mutable AtomicSharedPtr<const SideEffectResultMap> published_;
    mutable std::atomic<bool> read_published_{false};
    /// Frozen pre-run generation, used to restore `results_` byte-for-byte
    /// when a staged bulk run is cancelled.
    std::shared_ptr<const SideEffectResultMap> pre_staging_;
};

/// Classifies an access sequence string (e.g. "RRWWRR") into a pattern type.
AccessPatternType classify_access_sequence(std::string_view seq);

/// Computes PurityLevel from combined side effect categories.
PurityLevel compute_purity_level(uint32_t categories, bool has_unresolved_calls);

/// What a call to a function of this name does, as far as the name tells
/// (side_effect:: categories); kNone when it does not.
uint32_t effects_of_callee(std::string_view callee);

/// Resource acquire/release callee classification (prefix tables, extends the
/// classify_callee_category mechanism).
enum class ResourceOpKind : uint8_t { None = 0, Acquire, Release };
ResourceOpKind classify_resource_callee(std::string_view callee);

/// Undo-cost work classification (same prefix-table mechanism).
WorkKind classify_work_callee(std::string_view callee);
void classify_work_pairing(const std::vector<WorkOp>& ops,
                           const std::vector<int>& throw_lines,
                           bool has_catch, uint32_t effects,
                           std::vector<EhFinding>& out);

/// Classifies one catch site's syntactic facts into swallow findings.
/// Appends to `out`, deterministic order. Exposed for unit tests.
/// Classifies one catch site into findings. `fn_name` is the enclosing
/// function's name: a name that promises a sentinel on failure (isValid*,
/// try*) makes a sentinel return the answer rather than a swallow.
void classify_catch_site(const CatchSiteInfo& site, std::string_view fn_name,
                         std::vector<EhFinding>& out);

/// Pairs a function's acquires against its release credits and appends
/// leak-no-release / leak-on-error-path / unguarded-release findings.
/// `throw_lines` = lines of throw/raise/panic sites. `returns_value` marks a
/// function that returns a value: factories/constructors hand the acquired
/// resource to their caller, so leak-no-release is suppressed there
/// (pocketbase DefaultDBConnect class — precision over recall, no dataflow).
/// Exposed for unit tests.
void classify_resource_pairing(const std::vector<ResourceOp>& acquires,
                               const std::vector<ResourceOp>& releases,
                               const std::vector<int>& throw_lines,
                               bool returns_value,
                               std::vector<EhFinding>& out);

}  // namespace lci
