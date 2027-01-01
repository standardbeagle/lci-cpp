#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <lci/types.h>
#include <lci/core/atomic_shared_ptr.h>

namespace lci {

// ---------------------------------------------------------------------------
// PostingsIndex - token -> (fileID -> firstOffset) index
// ---------------------------------------------------------------------------

/// Token + first-occurrence-offset extracted from a single file.
/// Mirrors the inline definition in pipeline_types.h for use outside the
/// indexing pipeline (e.g. tests).
struct PostingsToken {
    std::string token;
    int offset{};
};

/// Unique-postings-token cap policy, shared by the pipeline worker and the
/// incremental (watcher) path. Harm-based, not prediction-based: the cost a
/// file imposes on the postings index IS its unique-token count, and the
/// tokenizer counts it exactly -- so past a ceiling every file is capped,
/// whatever its bytes look like. Content classifiers only choose WHICH
/// ceiling:
///   - data files and detected payload sections: configured_cap
///   - code files: 4x configured_cap -- no legitimate source file carries
///     that vocabulary (biggest in this repo: ~8k uniques at the default
///     16k ceiling), so the wide ceiling is a pure backstop with zero
///     false-positive surface on normal code
/// 0 disables capping entirely.
inline size_t postings_token_cap(bool is_code_file, bool payload_content,
                                 int configured_cap) {
    if (configured_cap <= 0) return 0;
    const auto cap = static_cast<size_t>(configured_cap);
    return (is_code_file && !payload_content) ? cap * 4 : cap;
}

class PostingsIndex {
  public:
    /// Longest token retained by the tokenizer. Uniform on index AND
    /// implied for queries: a longer query misses postings everywhere,
    /// so the search engine's scan-all fallback answers it exactly.
    static constexpr size_t kMaxTokenBytes = 64;

    PostingsIndex();

    /// Indexes a file's content, recording first occurrence of each token.
    /// Tokenizes content inline; suitable for unit tests and single-file
    /// integration paths. max_unique_tokens caps the token set (0 = no
    /// cap); a capped file is recorded as PARTIAL and self-nominates in
    /// every find() so the prefilter stays a superset (see find()).
    void index_file(FileID file_id, std::string_view content,
                    size_t max_unique_tokens = 0);

    /// Indexes pre-tokenized postings produced by the parallel worker
    /// pool. Caller owns tokenization (see tokenize_content); this path
    /// just merges the (token, offset) pairs into tokens_/reverse_keys_
    /// without re-walking content. Single-threaded use only — meant to
    /// run on the FileIntegrator thread. truncated=true records the file
    /// as PARTIAL (its token set was capped during tokenization).
    void index_file_pretokenized(FileID file_id,
                                 std::vector<PostingsToken> tokens,
                                 bool truncated = false);

    /// Stateless tokenizer used by the pipeline worker pool. Extracts
    /// (token, first-offset) pairs from content using the same rules as
    /// index_file's internal scan (ASCII alnum/underscore tokens, ≥3
    /// chars after trim, lowercased, dedup by first occurrence).
    /// max_unique_tokens: stop collecting NEW tokens past this many
    /// (0 = unbounded); sets *truncated when the cap bit. Data files
    /// (word lists, JSON full of hex ids) have unbounded unique-token
    /// counts that the postings maps would retain at ~10x the file size;
    /// code files never hit a sane cap.
    static std::vector<PostingsToken> tokenize_content(
        std::string_view content, size_t max_unique_tokens = 0,
        bool* truncated = nullptr);

    /// Removes all postings for a file.
    void remove_file(FileID file_id);

    /// Finds candidate files for a token.
    /// Returns file IDs and their first-occurrence offsets. PARTIAL files
    /// (token set capped at index time) are always included, with offset
    /// -1: this index is a prefilter, and a prefilter is only correct as
    /// a SUPERSET of the true match set — a capped file must self-nominate
    /// for every query or tokens past its cap become silent misses. The
    /// content scan downstream discards the false positives.
    void find(std::string_view token, bool case_insensitive,
              std::vector<FileID>& files_out,
              absl::flat_hash_map<FileID, int>& offsets_out) const;

    /// Certified-absence narrowing for an arbitrary LITERAL pattern.
    ///
    /// `possible` is a strict SUPERSET of the files whose content can
    /// contain `pattern` as a substring, derived from the pattern's token
    /// runs ([A-Za-z0-9_]+, lowercased — postings store lowercase, so the
    /// superset holds for case-sensitive and -insensitive queries alike):
    ///   - a run delimited by non-token chars on both sides WITHIN the
    ///     pattern must appear as an exact stored token;
    ///   - a run touching the pattern's start may extend further left in
    ///     content, so any stored token with that SUFFIX qualifies;
    ///   - a run touching the pattern's end matches stored-token PREFIXes;
    ///   - a single-run pattern (both edges open) matches stored tokens
    ///     CONTAINING the run.
    /// Per-run file sets are intersected; PARTIAL files are then unioned
    /// in unconditionally (their token set is incomplete, so their absence
    /// from any lookup proves nothing).
    ///
    /// Runs shorter than 3 bytes or longer than kMaxTokenBytes are not
    /// indexed and contribute no constraint (dropping a conjunct keeps the
    /// superset). `informative` is false when NO run contributed — the
    /// caller must then scan without narrowing; `possible` is meaningless.
    struct Narrowing {
        bool informative{false};
        absl::flat_hash_set<FileID> possible;
    };
    Narrowing narrow(std::string_view pattern) const;

    /// Number of files whose token set was capped (recorded PARTIAL).
    int partial_file_count() const;

    /// Byte-census for `lci debug memprofile`: interned token string
    /// bytes, total (token,file) posting entries, and reverse-key
    /// entries. Estimates content, not container overhead.
    struct MemoryStats {
        size_t token_string_bytes{};
        size_t posting_entries{};
        size_t reverse_key_entries{};
    };
    MemoryStats memory_stats() const;

    /// Returns the number of distinct tokens indexed.
    int token_count() const;

    /// Returns the number of files indexed.
    int file_count() const;

    void clear();

    /// Opens (enabled=true) or closes (enabled=false) a bulk-build window.
    /// During the window, writes accumulate into a private unpublished
    /// snapshot and a single atomic publish happens on close — avoiding the
    /// O(files^2) cost of cloning the growing tokens map per file. Outside
    /// the window writes are clone-mutate-publish (RCU) per call.
    void set_bulk_indexing(bool enabled);

    /// Does the costly part of closing the window ahead of it, so that the
    /// close itself only swaps a pointer while readers wait.
    void fold_staged();

    /// Takes over what `other` holds, sharing it.
    void copy_from(const PostingsIndex& other);

  private:
    /// Immutable read-side state, swapped atomically (RCU). Readers load
    /// the shared_ptr once and operate on the frozen snapshot with zero
    /// locks; writers clone-mutate-publish under write_mu_ (or, during a
    /// bulk window, mutate staging_ in place and publish once). Mirrors
    /// FileContentStore's snapshot model.
    /// Tokens are interned behind a dense uint32 id. The previous shape
    /// stored each token string once as the map key PLUS once per
    /// containing file in reverse_keys — "function" in 3000 files was
    /// 3001 string copies; reverse_keys was most of the index's bytes.
    /// Now the string lives once in token_to_id and every other
    /// appearance is 4 bytes. remove_file erases a token's file entries but
    /// keeps the id + string even when its postings empty: vocabulary is
    /// bounded and churn-stable, and reclaiming ids would need an
    /// id->string back-reference that reintroduces the second copy.
    struct Snapshot {
        /// Tokens and their posting lists, indexed by token id: slot i
        /// belongs to the token whose token_to_id value is i. Never shrinks
        /// (see above). A posting list is a plain (file, first-offset)
        /// vector, 8 bytes per entry; no read needs keyed lookup.
        struct Lists {
            absl::flat_hash_map<std::string, uint32_t> token_to_id;
            std::vector<std::vector<std::pair<FileID, int>>> postings;
        };
        /// The bulk of the index, which generations share. A file that has
        /// left it since stands in gone_from_base, and its postings there no
        /// longer count.
        struct Base {
            Lists lists;
            absl::flat_hash_set<FileID> files;
        };
        std::shared_ptr<const Base> base{std::make_shared<const Base>()};
        absl::flat_hash_set<FileID> gone_from_base;

        /// The files written since. Moved into the base when a write leaves
        /// too much beside it (see fold_into_base).
        Lists recent;
        /// Per file of `recent`: token id -> the index of its entry within
        /// postings[token id]. With the position a removal swap-pops the
        /// exact slot, so its cost is the file's token count, not the length
        /// of the lists; the moved entry's file updates its own position.
        absl::flat_hash_map<FileID, absl::flat_hash_map<uint32_t, uint32_t>>
            recent_positions;

        /// Runs `fn(lists, counts)` for the base and for what came since;
        /// counts(file) is false for a posting that no longer counts.
        template <class Fn>
        void for_each_lists(Fn&& fn) const {
            fn(base->lists,
               [this](FileID file) { return !gone_from_base.contains(file); });
            fn(recent, [](FileID) { return true; });
        }

        /// Files indexed with a capped token set. Unioned into every
        /// find() result — see find() for why the superset is mandatory.
        absl::flat_hash_set<FileID> partial_files;
    };

    AtomicSharedPtr<const Snapshot> snapshot_;
    mutable std::mutex write_mu_;
    /// Non-null only inside a bulk window (guarded by write_mu_).
    std::shared_ptr<Snapshot> staging_;

    /// Loads the current published read snapshot (lock-free).
    std::shared_ptr<const Snapshot> load_snapshot() const;

    /// Applies a mutation to the index: in the bulk staging snapshot when a
    /// bulk window is open, otherwise clone-mutate-publish.
    template <class Fn>
    void write_snapshot(Fn&& fn);

    /// Takes a file's postings out of the snapshot being written.
    static void drop_file(Snapshot& snap, FileID file_id);

    /// Removes recent.postings[token_id][pos] by swap-pop.
    static void erase_posting_at(Snapshot& snap, uint32_t token_id,
                                 uint32_t pos);

    /// Moves the recent files into a new base, when they or the gone ones are
    /// more than a quarter of it. So a generation is copied cheaply, and the
    /// work of making a base is spread over the writes that asked for it.
    static void fold_into_base(Snapshot& snap);

    static bool is_token_char(uint8_t b);
    static bool is_all_ascii(std::string_view s);
    static void add_token(absl::flat_hash_map<std::string, int>& dst,
                          std::string_view raw, int abs_start,
                          size_t max_unique_tokens, bool* truncated);
};

}  // namespace lci
