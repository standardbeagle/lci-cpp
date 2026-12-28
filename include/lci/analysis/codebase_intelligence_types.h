#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

namespace lci {

struct EnhancedSymbol;

/// Pairs a file path with its enhanced symbols for analysis input.
/// Bridges the gap between FileInfo (no embedded symbols) and analysis APIs.
struct FileSymbolData {
    std::string path;
    std::vector<const EnhancedSymbol*> symbols;
    /// Optional ownership token for symbol pointers sourced from an RCU view.
    std::shared_ptr<const void> owner;
};

// ============================================================================
// Thresholds (matching Go constants)
// ============================================================================

namespace ci_thresholds {
inline constexpr int kComplexityLow = 10;
inline constexpr int kComplexityModerate = 15;
inline constexpr int kComplexityHigh = 20;
inline constexpr int kHotspotComplexity = 10;
inline constexpr int kHotspotLinecount = 50;
inline constexpr int kHighReferenceCount = 10;
inline constexpr int kHighUsage = 5;
inline constexpr double kRiskScoreMax = 10.0;
inline constexpr double kMaintainabilityMin = 0.0;
inline constexpr double kMaintainabilityMax = 100.0;
inline constexpr int kLongFunction = 50;
inline constexpr int kLongFunctionHighSev = 100;
inline constexpr int kGodClass = 15;
inline constexpr int kGodClassHighSev = 25;
inline constexpr int kShotgunSurgery = 10;
inline constexpr int kShotgunSurgeryHighSev = 20;
inline constexpr int kRiskScoreCutoff = 5;
inline constexpr int kMaxDetailedSmells = 5;
inline constexpr int kMaxProblematicSymbols = 5;
// Massive files are a first-class defect for LLM consumers: a file past
// ~1000 lines no longer fits a working context alongside the task, and past
// ~2000 lines even a targeted read blows the budget. Weighted above
// cyclomatic complexity in the health score.
inline constexpr int kMassiveFileLines = 1000;
inline constexpr int kMassiveFileHighSevLines = 2000;
inline constexpr int kMaxMassiveFiles = 5;
// Findability: a name with this many distinct definitions is ambiguous —
// a search on it cannot single out a symbol. The same bar bounds the
// expected result set a vague name fails to narrow below.
inline constexpr int kAmbiguousNameDefs = 5;
inline constexpr int kMaxAmbiguousNames = 10;
// Obscurity: corpus frequency at which a token counts as the repo's own
// vocabulary; display caps for obscure tokens and vague names.
inline constexpr int kVaguenessCorpusWord = 3;
inline constexpr int kMaxVagueTokens = 8;
inline constexpr int kMaxVagueNames = 10;
// Synonym-split groups reported (same concept, multiple spellings).
inline constexpr int kMaxSynonymSplits = 8;
}  // namespace ci_thresholds

// ============================================================================
// Tier 1: High-Level Overview Types
// ============================================================================

/// A code hotspot (high complexity area).
struct Hotspot {
    std::string location;
    double complexity{};
    double risk_score{};
};

/// High complexity function info for drill-down.
struct FunctionInfo {
    std::string object_id;
    std::string entity_id;
    std::string name;
    std::string location;
    std::string file_id;
    double complexity{};
    int line_count{};
};

/// Complexity distribution metrics.
struct ComplexityMetrics {
    double average_cc{};
    double median_cc{};
    /// Highest cyclomatic complexity seen across all functions/methods.
    /// Feeds the health score's worst-case penalty (D3 de-saturation).
    double max_cc{};
    absl::flat_hash_map<std::string, double> percentiles;
    std::vector<FunctionInfo> high_complexity_funcs;
    absl::flat_hash_map<std::string, int> distribution;
};

/// Technical debt analysis.
struct TechnicalDebtMetrics {
    double ratio{};
    std::string estimate;
    std::vector<std::string> components;
};

/// Analysis metadata.
struct AnalysisMetadata {
    int analysis_time_ms{};
    int files_analyzed{};
    std::chrono::system_clock::time_point analyzed_at;
    std::string index_version;
};

/// Detected code smell with drill-down capability.
struct CodeSmellEntry {
    std::string type;
    std::string symbol;
    std::string object_id;
    std::string location;
    std::string severity;
    std::string description;
};

/// Symbol with quality issues and drill-down capability.
struct ProblematicSymbol {
    std::string object_id;
    std::string name;
    std::string location;
    int risk_score{};
    std::vector<std::string> tags;
};

/// Quality metrics.
struct QualityMetrics {
    double maintainability_index{};
    double technical_debt_ratio{};
};

/// Function purity summary.
struct PuritySummary {
    int total_functions{};
    int pure_functions{};
    /// Pure ones that call something whose effects are not known.
    int pure_with_unknown_calls{};
    int impure_functions{};
    double purity_ratio{};
    int with_param_writes{};
    int with_global_writes{};
    int with_io_effects{};
    int with_throws{};
    int with_external_calls{};
    std::string detailed_query;
};

/// One error-handling / resource finding, ready for LCF + JSON emission.
/// (docs/plans/2026-08-17-error-handling-score-design.md)
struct EhFindingEntry {
    std::string severity;   ///< "high" / "med" / "low"
    std::string signal;     ///< e.g. "empty-catch", "leak-no-release"
    std::string symbol;     ///< function name
    std::string location;   ///< root-relative file:line (always carries file)
    std::string object_id;  ///< encode_symbol_id, "" when unresolved
    std::string detail;     ///< evidence, e.g. "caught=Exception"
    double confidence{};
    // Sort keys (severity desc, file, line).
    std::string file;
    int line{};
};

/// A public-API symbol that transitively reaches a swallow/leak site.
struct EhExposureEntry {
    std::string api_symbol;
    std::string api_location;  ///< root-relative file:line
    std::string sink_symbol;   ///< the swallow/funnel function reached
    int depth{};               ///< call-graph hops
    int reach{};               ///< api symbol's transitive caller count
    /// "swallow": the error can vanish at the sink. "cause-loss": the sink
    /// rethrows without the cause — the API's caller receives a transformed
    /// error whose stack and cause chain died at the sink (the generic-
    /// rethrow funnel). Incident triage reads this as "where could error X
    /// have been erased or renamed on its way out of API Y".
    std::string kind{"swallow"};
    /// What a production log will hold when the sink fires, derived from
    /// the sink's own findings: "none" (nothing logged), "message" (a
    /// sentence, no stack — log-and-swallow message-only), "full" (whole
    /// error logged). Empty for cause-loss sinks (nothing is swallowed;
    /// the failure surfaces, renamed).
    std::string log;
};

/// Repo-level error-handling rollup (== ERROR HANDLING ==).
struct ErrorHandlingSummary {
    double score{};  ///< 0..10, monotone non-saturating rollup
    /// Module scores keyed by package name, sorted ascending by score.
    std::vector<std::pair<std::string, double>> module_scores;
    int throwers{};
    double handled_ratio{};
    int swallow_sites{};
    int unchecked_errors{};
    /// Undo cost: functions where an error leaves work half-applied.
    /// `uncompensated` counts transactions committed with no rollback path
    /// plus torn multi-write sequences; `irreversible_first` counts the
    /// ordering that creates the problem. Separate from swallow_sites — a
    /// function can report an error perfectly and still lose the data.
    int uncompensated{};
    int irreversible_first{};
    /// Findings silenced by `lci-disable*` directives. Printed when non-zero
    /// so a clean report and a silenced one do not look the same.
    int suppressed{};
    int functions_scored{};
    /// True when the classifier saw NO error-flow constructs at all (no
    /// throwers, no swallows, no unchecked errors, no findings) in a
    /// non-empty corpus. A perfect score over zero signal is
    /// indistinguishable from a corpus whose idioms the classifier does
    /// not know (e.g. Postgres ereport/elog), so renderers report "no
    /// signal" instead of 10.00.
    bool no_signal{};
    std::vector<EhFindingEntry> findings;  ///< severity desc, file, line
    std::vector<EhExposureEntry> exposure;
};

/// Repo-level resource-management rollup (== RESOURCE MANAGEMENT ==).
struct ResourceSummary {
    double score{};
    int acquisitions{};
    double released_ratio{};
    double guarded_ratio{};
    int functions_scored{};
    /// See ErrorHandlingSummary::no_signal — here: zero acquisitions seen.
    bool no_signal{};
    std::vector<EhFindingEntry> findings;
};

/// Performance anti-pattern.
struct PerformanceAntiPattern {
    std::string type;
    std::string symbol;
    std::string object_id;
    std::string location;
    std::string severity;
    std::string description;
    std::string language;
    std::string suggestion;
};

/// Performance analysis summary.
struct PerformanceSummary {
    int total_patterns{};
    absl::flat_hash_map<std::string, int> by_severity;
    absl::flat_hash_map<std::string, int> by_type;
    absl::flat_hash_map<std::string, int> by_language;
    std::vector<std::string> most_affected_files;
};

/// Performance analysis results.
struct PerformanceAnalysis {
    std::vector<PerformanceAntiPattern> patterns;
    PerformanceSummary summary;
    AnalysisMetadata analysis_metadata;
};

/// Health dashboard combining all health metrics.
/// A file too large for an LLM to read whole (>= kMassiveFileLines).
struct MassiveFile {
    std::string path;
    int lines{};
};

struct HealthDashboard {
    double overall_score{};
    std::vector<MassiveFile> massive_files;
    ComplexityMetrics complexity;
    TechnicalDebtMetrics technical_debt;
    std::vector<Hotspot> hotspots;
    AnalysisMetadata analysis_metadata;
    std::vector<CodeSmellEntry> detailed_smells;
    std::vector<ProblematicSymbol> problematic_symbols;
    absl::flat_hash_map<std::string, int> smell_counts;
    PerformanceAnalysis* performance_patterns{};
    PuritySummary* purity_summary{};
};

// ============================================================================
// Domain Vocabulary Types
// ============================================================================

/// Domain-specific term cluster.
struct DomainTerm {
    std::string domain;
    std::vector<std::string> terms;
    double confidence{};
    int count{};
};

/// Domain pattern for classification.
struct DomainPattern {
    std::vector<std::string> keywords;
    double exact_weight{};
    double prefix_weight{};
};

/// Semantic domain found in codebase.
struct SemanticDomain {
    std::string name;
    int count{};
    double confidence{};
    std::vector<std::string> example_symbols;
    std::vector<std::string> matched_terms;
};

/// Vocabulary term.
struct SemanticTerm {
    std::string term;
    int count{};
    std::vector<std::string> example_symbols;
    std::vector<std::string> domains;
};

/// Vocabulary scope information.
struct VocabularyScope {
    int total_files{};
    int production_files{};
    int test_files_excluded{};
    std::vector<std::string> source_directories;
    int total_symbols{};
    int total_functions{};
    int total_variables{};
    int total_types{};
};

/// Semantic vocabulary analysis results.
struct SemanticVocabulary {
    std::vector<SemanticDomain> domains_present;
    std::vector<std::string> domains_absent;
    std::vector<SemanticTerm> unique_terms;
    std::vector<SemanticTerm> common_terms;
    VocabularyScope analysis_scope;
    int vocabulary_size{};
};

// ============================================================================
// Tier 1: Repository Map Types
// ============================================================================

/// Symbol reference for quick browsing.
struct SymbolRef {
    std::string object_id;
    std::string entity_id;
    std::string name;
    std::string symbol_type;
    std::string location;
    std::string file_id;
    int complexity{};
};

/// Critical function signature.
struct FunctionSignature {
    std::string object_id;
    std::string entity_id;
    std::string name;
    std::string module;
    std::string signature;
    double importance_score{};
    int referenced_by{};
    std::string symbol_type;
    bool is_exported{};
    std::string file_id;
    std::string location;
};

/// Module boundary with metrics.
struct ModuleBoundary {
    std::string entity_id;
    std::string name;
    std::string type;
    std::string path;
    double cohesion_score{};
    double coupling_score{};
    double stability{};
    int file_count{};
    int function_count{};
    // Graph-based: number of significant communities this directory's
    // members split across (>=3 members or >=20% each). Pairs with
    // cohesion_score so a large dir reads "8 clusters", not just a damning
    // low ratio (cohesion is mechanically size-biased).
    int community_count{};
    // Graph-based modules (Louvain communities; directories are labels):
    // every directory this community's members live in, majority first;
    // dir_purity = share of members in the majority directory; external_deps
    // = number of OTHER modules this one has call edges to. A community
    // spanning directories (dir_purity < 1) is an architecture finding, not
    // an error.
    std::vector<std::string> spanned_dirs;
    double dir_purity{1.0};
    int external_deps{};
    std::vector<std::string> file_ids;
    std::vector<std::string> function_ids;
    std::vector<std::string> class_ids;
    std::vector<SymbolRef> example_functions;
    std::vector<SymbolRef> example_classes;
};

/// Entry point.
struct EntryPointDef {
    std::string object_id;
    std::string entity_id;
    std::string name;
    std::string type;
    std::string location;
    std::string signature;
    bool is_exported{};
    std::string file_id;
    double importance{};
    // Seated by an authoritative pin (config annotation, @lci:entry, or a
    // framework signature) — emitters keep pinned entries first and exempt
    // them from trivial-name demotion.
    bool pinned{};
};

/// Repository map.
struct RepositoryMap {
    std::vector<FunctionSignature> critical_functions;
    std::vector<ModuleBoundary> module_boundaries;
    std::vector<DomainTerm> domain_terms;
    std::vector<EntryPointDef> entry_points;
    std::chrono::system_clock::time_point analyzed_at;
    int total_files{};
    int total_functions{};
    int total_symbols{};
    std::string note;
};

/// Entry points list.
struct EntryPointsList {
    std::vector<EntryPointDef> main_functions;
    // How the api ranking was grounded: "annotated" (author-declared),
    // "framework" (registry signature), or "heuristic" (ranked exports —
    // a labeled guess).
    std::string confidence{"heuristic"};
};

// ============================================================================
// Coupling & Cohesion Types (Tier 3 statistics)
// ============================================================================

/// Coupling metrics for package-level analysis.
struct CouplingMetrics {
    absl::flat_hash_map<std::string, int> afferent_coupling;
    absl::flat_hash_map<std::string, int> efferent_coupling;
    absl::flat_hash_map<std::string, double> instability;
    absl::flat_hash_map<std::string, double> module_coupling;
    double average_coupling{};
    double max_coupling{};
};

/// Cohesion metrics for package-level analysis.
struct CohesionMetrics {
    absl::flat_hash_map<std::string, double> relational_cohesion;
    double average_cohesion{};
    double min_cohesion{1.0};
    std::vector<std::string> low_cohesion_modules;
};

// ============================================================================
// Violation Type
// ============================================================================

/// Detected architectural violation.
struct Violation {
    std::string type;
    std::string severity;
    std::string description;
    std::string location;
};

// ============================================================================
// Module Analysis Types (Tier 2)
// ============================================================================

/// Module analysis metrics.
struct ModuleAnalysisMetrics {
    int total_modules{};
    double average_cohesion{};
    double average_coupling{};
    double architectural_score{};
};

/// Module analysis results.
/// A file whose symbols predominantly join ANOTHER module's call-graph
/// community — a misplacement candidate. Files joining a shared/utility
/// community (one no single directory owns) are never listed: a utility
/// spanning modules is good structure, not drift.
struct MisplacedFile {
    std::string file;         // repo-relative path
    std::string home;         // directory (declared module) it lives in
    std::string belongs_with; // directory owning the community it joins
    int symbols{};            // members joining the foreign community
    int total_symbols{};      // the file's total graph members
    // "misplaced": direct edges with the destination dominate home — a move
    //   candidate. "entangled": the community says it belongs elsewhere and
    //   it talks to the destination heavily, but home traffic still
    //   dominates — untangle, don't move. "extension": home and destination
    //   live under different package manifests — a deliberate cross-package
    //   extension point, reported for awareness, not relocation.
    std::string kind{"misplaced"};
};

/// A module pair whose interaction is tight coupling rather than an
/// interface: the caller reaches many DISTINCT symbols inside the callee.
/// Few distinct targets under many edges is interface-like and never listed.
struct TightCoupling {
    std::string caller;  // directory
    std::string callee;  // directory
    int edges{};             // call edges caller -> callee
    int distinct_targets{};  // distinct callee symbols hit (interface width)
};

/// One call-graph community — the ACTUAL structure, surfaced as a
/// refactoring guide beside the declared-module scoring. `label` is the
/// owning directory, or "(shared)" for a utility community no directory
/// owns (spanning those is good structure).
struct CommunitySummary {
    std::string label;
    int size{};                       // graph members
    int files{};                      // distinct files
    std::vector<std::string> dirs;    // directories touched, majority first
};

struct ModuleAnalysis {
    std::vector<ModuleBoundary> modules;
    std::string detection_strategy;
    // Graph-based modules only: directories whose symbols split across
    // several communities (each with a significant share) — the divergence
    // signal between the directory layout and the real call structure.
    std::vector<std::string> split_dirs;
    // Graph-based only: current-vs-actual findings. See the struct docs.
    std::vector<MisplacedFile> misplaced_files;
    std::vector<TightCoupling> tight_couplings;
    // The measured communities themselves (refactoring guide; the scores
    // above judge the CURRENT organization against them).
    std::vector<CommunitySummary> communities;
    // Louvain modularity Q of the partition, -1 when not graph-based.
    double modularity{-1.0};
    absl::flat_hash_map<std::string, int> module_types;
    absl::flat_hash_map<std::string, std::vector<std::string>> layer_distribution;
    std::vector<Violation> violations;
    ModuleAnalysisMetrics metrics;
};

// ============================================================================
// Layer Analysis Types (Tier 2)
// ============================================================================

/// Metrics for a single architectural layer.
struct LayerMetricsData {
    int module_count{};
    int symbol_count{};
    double cohesion_score{};
};

/// Detected architectural layer.
struct ArchitecturalLayer {
    std::string name;
    std::vector<std::string> modules;
    int depth{};
    std::vector<std::string> component_types;
    LayerMetricsData metrics;
};

/// Detected architectural pattern.
struct LayerPattern {
    std::string name;
    std::string description;
    double confidence{};
    std::vector<std::string> violations;
};

/// Layer analysis results. Call-edge layer violations live in the overview
/// graph section (insight_graph), not here: this analyzer only sees names.
struct LayerAnalysis {
    std::vector<ArchitecturalLayer> layers;
    std::vector<LayerPattern> patterns;
};

// ============================================================================
// Feature Analysis Types (Tier 2)
// ============================================================================

/// A code component within a feature.
struct ComponentInfo {
    std::string name;
    std::string type;
    std::string location;
    double complexity{};
    std::vector<std::string> dependencies;
};

/// Cross-feature dependency.
struct FeatureDependency {
    std::string feature_a;
    std::string feature_b;
    std::string type;
    double strength{};
};

/// Feature analysis metrics.
///
/// Features are Louvain communities of the symbol reference graph, so these are
/// real graph quantities: `avg_cohesion` is the mean per-feature internal-edge
/// fraction — internal / (internal + boundary) edges, in [0, 1] — and
/// `avg_complexity` is the mean per-feature average cyclomatic complexity of its
/// member symbols. (Earlier revisions computed name-prefix cohesion and a
/// name-length proxy here; both are gone.)
struct FeatureAnalysisMetrics {
    int total_features{};
    double average_components{};
    double avg_cohesion{};
    double avg_complexity{};
};

/// Detected feature.
struct Feature {
    std::string name;
    std::string primary_module;
    std::vector<ComponentInfo> components;
    double confidence{};
};

/// Feature analysis results.
struct FeatureAnalysis {
    std::vector<Feature> features;
    std::vector<FeatureDependency> cross_feature_deps;
    std::vector<ComponentInfo> orphan_components;
    FeatureAnalysisMetrics metrics;
};

// ============================================================================
// Statistics Report Type (Tier 3)
// ============================================================================

/// Aggregate statistics for the `statistics` mode: complexity distribution,
/// package coupling/cohesion, quality, and function purity.
struct StatisticsReport {
    ComplexityMetrics complexity;
    CouplingMetrics coupling;
    CohesionMetrics cohesion;
    QualityMetrics quality;
    double purity_ratio{};
};

// ============================================================================
// Structure Analysis Type (directory tree exploration)
// ============================================================================

/// Directory/file-type breakdown for the `structure` mode. `types` is sorted
/// by extension ascending; `top_dirs` is sorted by file count descending.
struct StructureAnalysis {
    // dir_count/file_count/symbol_count are the corpus census — one source of
    // truth shared with the overview repository map (D4: modes must agree).
    // dir_count counts the root plus every distinct ancestor directory of an
    // indexed file, not just top-level segments (those live in top_dirs).
    int dir_count{};
    int file_count{};
    int symbol_count{};   // ALL symbols, same census as RepositoryMap
    int function_count{}; // function-like (Function|Method) subset, explicit
    int max_depth{};
    std::vector<std::pair<std::string, int>> types;
    int code{};
    int tests{};
    int config{};
    int docs{};
    // Go parity: FileCategories.Other (json:"other",
    // codebase_intelligence_types.go:745). Extension-less files that
    // categorizeFile leaves as the default bucket land here, NOT in code.
    int other{};
    // Attribute-tagged segments (PathClassifier): files whose stored file
    // attribute is example/vendored/generated. tests/docs above absorb the
    // Test/Docs attributes. Zero when the corpus carries no such files.
    int example{};
    int vendored{};
    int generated{};
    std::vector<std::pair<std::string, int>> top_dirs;
};

// ============================================================================
// Unified Response Type
// ============================================================================

/// Unified codebase intelligence response.
struct CodebaseIntelligenceResponse {
    // Tier 1 sub-objects. Owned: the response frees them. They stay pointers
    // (rather than std::optional like the tier 2/3 fields below) because
    // "absent" is meaningful here — each is emitted only when the caller
    // asked for it via CodebaseIntelligenceInclude — and consumers test them
    // for null.
    std::unique_ptr<RepositoryMap> repository_map;
    std::unique_ptr<HealthDashboard> health_dashboard;
    std::unique_ptr<EntryPointsList> entry_points;
    std::unique_ptr<SemanticVocabulary> semantic_vocabulary;
    // Tier 2/3 analysis payloads. Value-owned (optional). Populated by the
    // engine's detailed/statistics/structure builders; the MCP handler renders
    // LCF from these rather than recomputing the analysis inline.
    std::optional<ModuleAnalysis> module_analysis;
    std::optional<LayerAnalysis> layer_analysis;
    std::optional<FeatureAnalysis> feature_analysis;
    std::vector<DomainTerm> domain_terms;
    std::optional<StatisticsReport> statistics_report;
    std::optional<StructureAnalysis> structure_analysis;
    std::string analysis_mode;
    int tier{};
    AnalysisMetadata analysis_metadata;
    absl::flat_hash_map<std::string, std::string> navigation_hints;
};

}  // namespace lci
