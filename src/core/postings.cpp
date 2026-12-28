#include <lci/core/reference_tracker.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>

namespace lci {

// ---------------------------------------------------------------------------
// PostingsIndex
// ---------------------------------------------------------------------------

PostingsIndex::PostingsIndex() {
    snapshot_.store(std::make_shared<const Snapshot>(),
                    std::memory_order_release);
}

std::shared_ptr<const PostingsIndex::Snapshot>
PostingsIndex::load_snapshot() const {
    return snapshot_.load(std::memory_order_acquire);
}

template <class Fn>
void PostingsIndex::write_snapshot(Fn&& fn) {
    std::lock_guard<std::mutex> lk(write_mu_);
    if (staging_) {
        // Bulk window: mutate the private unpublished snapshot in place;
        // a single publish happens in set_bulk_indexing(false).
        fn(*staging_);
        return;
    }
    auto next = std::make_shared<Snapshot>(
        *snapshot_.load(std::memory_order_acquire));
    fn(*next);
    fold_into_base(*next);
    snapshot_.store(std::move(next), std::memory_order_release);
}

void PostingsIndex::set_bulk_indexing(bool enabled) {
    std::lock_guard<std::mutex> lk(write_mu_);
    if (enabled) {
        if (!staging_) {
            staging_ = std::make_shared<Snapshot>(
                *snapshot_.load(std::memory_order_acquire));
        }
    } else if (staging_) {
        snapshot_.store(std::move(staging_), std::memory_order_release);
        staging_ = nullptr;
    }
}

void PostingsIndex::fold_staged() {
    std::lock_guard<std::mutex> lk(write_mu_);
    if (staging_) fold_into_base(*staging_);
}

bool PostingsIndex::is_token_char(uint8_t b) {
    return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') ||
           (b >= '0' && b <= '9') || b == '_';
}

bool PostingsIndex::is_all_ascii(std::string_view s) {
    for (char c : s) {
        if (static_cast<uint8_t>(c) > 0x7F) return false;
    }
    return true;
}

void PostingsIndex::add_token(absl::flat_hash_map<std::string, int>& dst,
                               std::string_view raw, int abs_start,
                               size_t max_unique_tokens, bool* truncated) {
    if (raw.size() < 3) return;

    // Reject non-ASCII without allocating — raw is a view into source.
    if (!is_all_ascii(raw)) return;

    // Thread-local lowercase buffer reused across tokens. Avoids the
    // previous per-call std::string alloc that fired ~once per token
    // and dominated PostingsIndex::add_token in malloc profiles.
    thread_local std::string lower;
    lower.assign(raw.size(), '\0');
    for (size_t i = 0; i < raw.size(); ++i) {
        lower[i] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(raw[i])));
    }

    // Trim leading/trailing non-alnum/underscore via string_view (zero
    // alloc).
    auto is_valid = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    };
    std::string_view trimmed(lower);
    while (!trimmed.empty() && !is_valid(trimmed.front())) {
        trimmed.remove_prefix(1);
    }
    while (!trimmed.empty() && !is_valid(trimmed.back())) {
        trimmed.remove_suffix(1);
    }

    if (trimmed.size() < 3) return;
    // Length ceiling: identifiers top out well under 64 bytes; longer
    // "tokens" are base64/minified runs that averaged 387 B/token and
    // held 21 MB of the 54k-token self-index census while never being
    // searched. Dropping one MUST mark the file PARTIAL: narrow()
    // certifies absence from any file whose token set is complete, and a
    // silently-dropped run would turn its own substrings into certified
    // misses (a 70-byte identifier would become unfindable).
    if (trimmed.size() > kMaxTokenBytes) {
        if (truncated != nullptr) *truncated = true;
        return;
    }

    // try_emplace does the lookup + insert in one hash op (vs old code's
    // contains() + operator[] = two ops). Materialise the std::string
    // key only on insert; reusing the trimmed view via the heterogeneous
    // lookup overload of flat_hash_map.find lets us skip allocation on
    // duplicate hits.
    auto it = dst.find(trimmed);
    if (it == dst.end()) {
        // Exact truncation: only an actually-dropped NEW token flips the
        // flag. Repeats of collected tokens and a file whose unique count
        // merely equals the cap stay non-partial.
        if (max_unique_tokens > 0 && dst.size() >= max_unique_tokens) {
            if (truncated != nullptr) *truncated = true;
            return;
        }
        dst.emplace(std::string(trimmed), abs_start);
    }
}

std::vector<PostingsToken> PostingsIndex::tokenize_content(
    std::string_view content, size_t max_unique_tokens, bool* truncated) {
    if (truncated != nullptr) *truncated = false;
    std::vector<PostingsToken> result;
    if (content.empty()) return result;

    // Local dedup map: thread-local could leak state across files; a
    // per-call map is the safe default. Reserved heuristically based on
    // a rough 1-token-per-10-bytes density.
    absl::flat_hash_map<std::string, int> tokens_for_file;
    const size_t reserve_hint = content.size() / 10 + 8;
    tokens_for_file.reserve(max_unique_tokens > 0
                                ? std::min(max_unique_tokens, reserve_hint)
                                : reserve_hint);

    // The cap bounds MEMORY, not the scan: the whole content is still
    // walked (same linear cost code files pay), but once the map holds
    // max_unique_tokens, new tokens are dropped and the file is marked
    // truncated. Repeats of collected tokens never trip the cap, so a
    // capped file still records its dominant vocabulary exactly.
    int start = -1;
    for (int i = 0; i < static_cast<int>(content.size()); ++i) {
        auto b = static_cast<uint8_t>(content[static_cast<size_t>(i)]);
        if (is_token_char(b)) {
            if (start < 0) start = i;
            continue;
        }
        if (start >= 0) {
            add_token(tokens_for_file,
                      content.substr(static_cast<size_t>(start),
                                     static_cast<size_t>(i - start)),
                      start, max_unique_tokens, truncated);
            start = -1;
        }
    }
    if (start >= 0) {
        add_token(tokens_for_file,
                  content.substr(static_cast<size_t>(start)),
                  start, max_unique_tokens, truncated);
    }

    result.reserve(tokens_for_file.size());
    for (auto& [tok, off] : tokens_for_file) {
        result.push_back(PostingsToken{std::move(const_cast<std::string&>(tok)),
                                       off});
    }
    return result;
}

void PostingsIndex::erase_posting_at(Snapshot& snap, uint32_t token_id,
                                     uint32_t pos) {
    auto& vec = snap.recent.postings[token_id];
    const uint32_t last = static_cast<uint32_t>(vec.size()) - 1;
    if (pos != last) {
        vec[pos] = vec[last];
        const FileID moved_file = vec[pos].first;
        // Invariant: a file has an entry in postings[t] iff t is in its
        // positions. at() throws on violation -- fail fast, never
        // silently insert a phantom position.
        snap.recent_positions.at(moved_file).at(token_id) = pos;
    }
    vec.pop_back();
}

void PostingsIndex::drop_file(Snapshot& snap, FileID file_id) {
    snap.partial_files.erase(file_id);
    if (snap.base->files.contains(file_id)) {
        snap.gone_from_base.insert(file_id);
    }
    const auto positions = snap.recent_positions.find(file_id);
    if (positions == snap.recent_positions.end()) return;
    for (const auto& [token_id, pos] : positions->second) {
        erase_posting_at(snap, token_id, pos);
        // The id + interned string stay even when postings empty --
        // see the Snapshot comment.
    }
    snap.recent_positions.erase(positions);
}

void PostingsIndex::fold_into_base(Snapshot& snap) {
    const size_t in_base = snap.base->files.size();
    if (snap.recent_positions.size() * 4 <= in_base &&
        snap.gone_from_base.size() * 4 <= in_base) {
        return;
    }
    // `snap` changes last, when nothing can throw any more.
    auto next = std::make_shared<Snapshot::Base>();
    for (const auto& [file, positions] : snap.recent_positions) {
        next->files.insert(file);
    }
    if (snap.gone_from_base.size() == in_base) {
        next->lists = std::move(snap.recent);
    } else {
        const auto take = [&next](const Snapshot::Lists& lists,
                                  const auto& counts) {
            for (const auto& [token, id] : lists.token_to_id) {
                std::vector<std::pair<FileID, int>>* into = nullptr;
                for (const auto& posting : lists.postings[id]) {
                    if (!counts(posting.first)) continue;
                    if (into == nullptr) {
                        const auto [at, inserted] =
                            next->lists.token_to_id.try_emplace(
                                token, static_cast<uint32_t>(
                                           next->lists.postings.size()));
                        if (inserted) next->lists.postings.emplace_back();
                        into = &next->lists.postings[at->second];
                    }
                    into->push_back(posting);
                }
            }
        };
        snap.for_each_lists(take);
        for (const FileID file : snap.base->files) {
            if (!snap.gone_from_base.contains(file)) next->files.insert(file);
        }
    }
    snap.base = std::move(next);
    snap.gone_from_base.clear();
    snap.recent = {};
    // Not clear(), which would keep the table's memory.
    snap.recent_positions = {};
}

void PostingsIndex::index_file_pretokenized(FileID file_id,
                                            std::vector<PostingsToken> tokens,
                                            bool truncated) {
    if (tokens.empty() && !truncated) return;

    write_snapshot([&](Snapshot& snap) {
        // Double-index guard, per FILE not per entry: a re-index without
        // a prior remove would append duplicate postings, so clear the
        // file's old entries first. The normal pipeline removes stale
        // data before re-integrating, making this a no-op there.
        drop_file(snap, file_id);
        if (truncated) snap.partial_files.insert(file_id);

        auto& refs = snap.recent_positions[file_id];
        refs.reserve(tokens.size());
        for (auto& pt : tokens) {
            // Intern: move the string in only on first sight; every later
            // appearance of this token, in any file, costs 4 bytes.
            auto [it, inserted] = snap.recent.token_to_id.try_emplace(
                std::move(pt.token),
                static_cast<uint32_t>(snap.recent.postings.size()));
            if (inserted) snap.recent.postings.emplace_back();
            const uint32_t id = it->second;
            // tokenize dedups per file and the guard above cleared any
            // prior entries, so a plain append cannot duplicate.
            auto& vec = snap.recent.postings[id];
            refs.emplace(id, static_cast<uint32_t>(vec.size()));
            vec.emplace_back(file_id, pt.offset);
        }
    });
}

void PostingsIndex::index_file(FileID file_id, std::string_view content,
                               size_t max_unique_tokens) {
    if (content.empty()) return;
    bool truncated = false;
    auto tokens = tokenize_content(content, max_unique_tokens, &truncated);
    index_file_pretokenized(file_id, std::move(tokens), truncated);
}

void PostingsIndex::remove_file(FileID file_id) {
    write_snapshot([&](Snapshot& snap) { drop_file(snap, file_id); });
}

void PostingsIndex::find(std::string_view token, bool case_insensitive,
                          std::vector<FileID>& files_out,
                          absl::flat_hash_map<FileID, int>& offsets_out) const {
    files_out.clear();
    offsets_out.clear();

    if (token.size() < 3) return;

    // Tokens are stored lowercased at index time, so the lookup key must be
    // lowercased unconditionally — a case-sensitive query with any uppercase
    // letter would otherwise never hit and the prefilter would degrade to a
    // full scan. The postings index is a candidate prefilter; the verify
    // scan over file content enforces the caller's case sensitivity.
    std::string tok;
    tok.reserve(token.size());
    for (char c : token) {
        tok.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(c))));
    }

    // Lock-free read over the immutable snapshot.
    auto snap = load_snapshot();
    snap->for_each_lists([&](const Snapshot::Lists& lists, const auto& counts) {
        const auto it = lists.token_to_id.find(tok);
        if (it == lists.token_to_id.end()) return;
        const auto& vec = lists.postings[it->second];
        files_out.reserve(files_out.size() + vec.size() +
                          snap->partial_files.size());
        for (const auto& [fid, off] : vec) {
            if (!counts(fid)) continue;
            files_out.push_back(fid);
            offsets_out[fid] = off;
        }
    });

    // PARTIAL files self-nominate (offset -1 = "unknown, scan me"): their
    // token set was capped at index time, so their absence from the token
    // map proves nothing. Without this union the caller's non-empty result
    // suppresses its scan-all fallback and capped tokens become silent
    // misses. See the header comment on find().
    for (FileID fid : snap->partial_files) {
        if (!offsets_out.contains(fid)) {
            files_out.push_back(fid);
            offsets_out[fid] = -1;
        }
    }
}

PostingsIndex::Narrowing PostingsIndex::narrow(std::string_view pattern) const {
    Narrowing n;
    if (pattern.empty()) return n;

    // Split the pattern into token runs, recording which sides touch the
    // pattern's own boundary (an open side is unconstrained in content).
    struct QueryRun {
        std::string text;  // lowercased
        bool left_open{};
        bool right_open{};
    };
    std::vector<QueryRun> runs;
    size_t i = 0;
    const size_t n_bytes = pattern.size();
    while (i < n_bytes) {
        if (!is_token_char(static_cast<uint8_t>(pattern[i]))) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < n_bytes &&
               is_token_char(static_cast<uint8_t>(pattern[i]))) {
            ++i;
        }
        QueryRun run;
        run.text.reserve(i - start);
        for (size_t k = start; k < i; ++k) {
            run.text.push_back(static_cast<char>(
                std::tolower(static_cast<unsigned char>(pattern[k]))));
        }
        run.left_open = (start == 0);
        run.right_open = (i == n_bytes);
        runs.push_back(std::move(run));
    }

    auto snap = load_snapshot();

    bool first_constraint = true;
    for (const auto& run : runs) {
        // Un-indexed run lengths contribute no constraint; dropping a
        // conjunct keeps `possible` a superset (see header).
        if (run.text.size() < 3 || run.text.size() > kMaxTokenBytes) {
            continue;
        }

        absl::flat_hash_set<FileID> current;
        snap->for_each_lists([&](const Snapshot::Lists& lists,
                                 const auto& counts) {
            auto add_postings = [&](uint32_t id) {
                for (const auto& [fid, off] : lists.postings[id]) {
                    if (counts(fid)) current.insert(fid);
                }
            };
            if (!run.left_open && !run.right_open) {
                // Interior run: content must hold it as an exact token.
                const auto it = lists.token_to_id.find(run.text);
                if (it != lists.token_to_id.end()) add_postings(it->second);
                return;
            }
            // Edge run: the matching content token may extend past the
            // open side(s). One linear pass over the interned vocabulary
            // — bounded by the token census (~50k on the self repo), and
            // only paid for patterns whose first/last char is a token
            // char.
            const std::string& t = run.text;
            for (const auto& [token, id] : lists.token_to_id) {
                if (token.size() < t.size()) continue;
                bool match;
                if (run.left_open && run.right_open) {
                    match = token.find(t) != std::string::npos;
                } else if (run.left_open) {
                    match = token.ends_with(t);
                } else {
                    match = token.starts_with(t);
                }
                if (match) add_postings(id);
            }
        });

        n.informative = true;
        if (first_constraint) {
            n.possible = std::move(current);
            first_constraint = false;
        } else {
            absl::flat_hash_set<FileID> intersect;
            intersect.reserve(std::min(n.possible.size(), current.size()));
            for (FileID fid : n.possible) {
                if (current.contains(fid)) intersect.insert(fid);
            }
            n.possible = std::move(intersect);
        }
        if (n.possible.empty()) break;  // Conjunction can only shrink.
    }

    if (!n.informative) return n;

    // PARTIAL files self-nominate: their token set is incomplete, so no
    // lookup miss certifies absence there (same superset rule as find()).
    for (FileID fid : snap->partial_files) {
        n.possible.insert(fid);
    }
    return n;
}

PostingsIndex::MemoryStats PostingsIndex::memory_stats() const {
    auto snap = load_snapshot();
    MemoryStats st;
    snap->for_each_lists([&st](const Snapshot::Lists& lists, const auto&) {
        for (const auto& [tok, id] : lists.token_to_id) {
            st.token_string_bytes += tok.size();
        }
        for (const auto& vec : lists.postings) {
            st.posting_entries += vec.size();
        }
    });
    for (const auto& [fid, positions] : snap->recent_positions) {
        st.reverse_key_entries += positions.size();
    }
    return st;
}

int PostingsIndex::partial_file_count() const {
    return static_cast<int>(load_snapshot()->partial_files.size());
}

int PostingsIndex::token_count() const {
    // Counts tokens with at least one live posting: interned ids whose
    // file sets have emptied are storage residue, not indexed tokens.
    auto snap = load_snapshot();
    const auto in_base = [&snap](const auto& posting) {
        return !snap->gone_from_base.contains(posting.first);
    };
    const auto& base = snap->base->lists;
    int live = 0;
    for (const auto& vec : base.postings) {
        if (std::any_of(vec.begin(), vec.end(), in_base)) ++live;
    }
    for (const auto& [token, id] : snap->recent.token_to_id) {
        if (snap->recent.postings[id].empty()) continue;
        const auto it = base.token_to_id.find(token);
        const bool counted =
            it != base.token_to_id.end() &&
            std::any_of(base.postings[it->second].begin(),
                        base.postings[it->second].end(), in_base);
        if (!counted) ++live;
    }
    return live;
}

int PostingsIndex::file_count() const {
    const auto snap = load_snapshot();
    return static_cast<int>(snap->base->files.size() -
                            snap->gone_from_base.size() +
                            snap->recent_positions.size());
}

void PostingsIndex::copy_from(const PostingsIndex& other) {
    std::lock_guard<std::mutex> lk(write_mu_);
    const auto theirs = other.load_snapshot();
    if (staging_) {
        staging_ = std::make_shared<Snapshot>(*theirs);
    } else {
        snapshot_.store(theirs, std::memory_order_release);
    }
}

void PostingsIndex::clear() {
    write_snapshot([](Snapshot& snap) { snap = Snapshot{}; });
}

}  // namespace lci
