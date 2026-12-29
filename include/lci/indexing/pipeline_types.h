#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <lci/core/reference_tracker.h>
#include <lci/core/trigram.h>
#include <lci/error.h>
#include <lci/reference.h>
#include <lci/scope.h>
#include <lci/symbol.h>
#include <lci/types.h>

namespace lci {

/// A file discovered by the scanner, ready for processing.
struct FileTask {
    std::string path;
    std::string language;
    int64_t size{};
    int priority{};
    /// Pre-assigned FileID from the producer's batch_load. Workers use
    /// this directly to skip the redundant store_->add_file snapshot
    /// copy in the hot path. 0 = not pre-loaded (worker falls back to
    /// load_file_from_disk).
    FileID preloaded_id{};
};

/// Per-position metadata captured from a parser pass.
/// Keyed by 1-based (line, column) so the integrator can match it back to
/// Symbol entries (which carry the same coordinates).
struct ProcessedSymbolMetadata {
    int line{};
    int column{};
    int complexity{};
    int cognitive_complexity{};
    int max_nesting{};
    std::string signature;
    std::string doc_comment;
};

/// Packs a 1-based (line, column) pair into one key, so per-file position
/// tables can be hashed instead of scanned. Both the processor (complexity,
/// declarations) and the integrator (symbol metadata) key on this.
constexpr uint64_t pack_position(int line, int column) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(line)) << 32) |
           static_cast<uint32_t>(column);
}

/// Result of processing a single file through the pipeline.
/// Token + first-occurrence-offset pair extracted by the worker pool.
/// Moved out of FileIntegrator::merge_postings so per-byte tokenization
/// runs in parallel instead of serial on the integrator thread.
struct ProcessedToken {
    std::string token;
    int offset{};
};

/// Why tree-sitter symbol extraction produced nothing for a file.
///
/// "Zero symbols" used to be indistinguishable from "extraction never ran",
/// so an unsupported grammar, an exhausted parser pool and a parse failure
/// all reported success with an empty symbol list — the file was searchable
/// as text and invisible to every symbol endpoint, with no diagnostic.
enum class ParseSkipReason : uint8_t {
    None = 0,           // Extraction ran.
    UnsupportedGrammar, // No tree-sitter grammar for this extension.
    Oversize,           // Larger than index.max_parse_file_size.
    MinifiedBundle,     // Trigram-hostile generated/minified source.
    ParserUnavailable,  // Parser pool exhausted or grammar init failed.
    ParseFailed,        // tree-sitter returned no tree.
};

/// Human-readable name for a ParseSkipReason.
constexpr std::string_view to_string(ParseSkipReason r) {
    switch (r) {
        case ParseSkipReason::None: return "none";
        case ParseSkipReason::UnsupportedGrammar: return "unsupported_grammar";
        case ParseSkipReason::Oversize: return "oversize";
        case ParseSkipReason::MinifiedBundle: return "minified_bundle";
        case ParseSkipReason::ParserUnavailable: return "parser_unavailable";
        case ParseSkipReason::ParseFailed: return "parse_failed";
    }
    return "unknown";
}

struct ProcessedFile {
    std::string path;
    FileID file_id{};
    std::vector<Symbol> symbols;
    std::vector<EnhancedSymbol> enhanced_symbols;
    std::vector<Reference> references;
    std::vector<FieldType> field_types;  // struct/class field types
    std::vector<ScopeInfo> scopes;
    std::vector<ProcessedSymbolMetadata> symbol_metadata;
    std::vector<ProcessedToken> postings_tokens;  // worker-built
    /// Worker-extracted import bindings. Extracted while the worker holds
    /// the content, because the content store's LRU may evict the file
    /// before integration; the integrator never re-reads the store.
    FileImportData imports;
    std::vector<int> line_offsets;
    std::string language;
    std::string stage;
    /// Worker hit the data-file unique-token cap during postings
    /// tokenization; the integrator records the file PARTIAL so it
    /// self-nominates in postings lookups.
    bool postings_truncated{};
    std::chrono::nanoseconds duration{};
    Error error{};
    bool has_error{};
    /// Per-file trigram bloom, worker-built (null when the content is
    /// trigram-hostile — then trigram_hostile is set and the integrator
    /// marks the file unfiltered instead).
    std::shared_ptr<const TrigramBloom> trigram_bloom;
    bool trigram_hostile{};
    /// Set when the file is trigram-indexed but carries no symbols. Replaces
    /// the old parse_skipped_oversize bool, which lumped minified-bundle
    /// skips in with genuine oversize ones and had no value at all for the
    /// three failure paths that returned silently.
    ParseSkipReason parse_skip_reason{ParseSkipReason::None};
};

/// Pipeline buffer size constants.
namespace pipeline_constants {
inline constexpr int kTaskChannelBaseMultiplier = 8;
inline constexpr int kResultChannelBaseMultiplier = 16;
inline constexpr int kMaxTaskChannelBuffer = 1000;
inline constexpr int kMaxResultChannelBuffer = 2000;
inline constexpr auto kTaskChannelTimeout = std::chrono::seconds(5);
inline constexpr int kMaxBackPressureRetries = 10;
}  // namespace pipeline_constants

/// Calculates optimal channel buffer sizes based on CPU count and file count.
std::pair<int, int> calculate_optimal_channel_buffers(int file_count);

}  // namespace lci
