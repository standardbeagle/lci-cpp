#include <lci/mcp/context_manifest_json.h>

#include <chrono>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include <lci/mcp/time_format.h>

namespace lci {
namespace mcp {

namespace {

/// Emits a one-line stderr warning the first time a verbose-shape key is
/// accepted on the load path. Karpathy rule 6 (no silent fallback): the
/// Go-shape compact keys are the contract; verbose keys are a transitional
/// accommodation that must surface.
void warn_verbose_key_once(const char* key, const char* compact) {
    std::cerr << "lci: warning: context_manifest accepted verbose key '"
              << key << "' (compact form is '" << compact
              << "' per Go reference internal/types/context_manifest_types.go"
                 " — DART-2PPeRKfyrceR)\n";
}

/// Reads a string field from a JSON object honouring a compact key (Go
/// reference) with an optional verbose-key fallback. Returns true if any
/// form was found and assigns to `out`. Emits a stderr warning on verbose
/// hits.
bool read_string_keyed(const nlohmann::json& j, const char* compact,
                       const char* verbose, std::string& out) {
    if (j.contains(compact) && j[compact].is_string()) {
        out = j[compact].get<std::string>();
        return true;
    }
    if (verbose && j.contains(verbose) && j[verbose].is_string()) {
        warn_verbose_key_once(verbose, compact);
        out = j[verbose].get<std::string>();
        return true;
    }
    return false;
}

}  // namespace

// -- JSON serialization -------------------------------------------------------

// Emits the Go-shape compact manifest body (matches internal/types/
// context_manifest_types.go json tags):
//   top-level: t (task), c (created RFC3339Nano), v (version), p (project_root),
//              r (refs), s (stats)
//   ref:       f, s, l:{s,e}, role, n (note), x
//   stats:     rc, tl, fc, rb
// The compact-key wire shape is locked by the context_manifest integration
// golden + the manifest round-trip unit tests.
nlohmann::json manifest_to_json(const ContextManifest& m) {
    nlohmann::json j;
    if (!m.task.empty()) j["t"] = m.task;
    // Created timestamp — Go's MarshalJSON does not stamp `c` (it is a passed-
    // through field), but emitting it on save is harmless because Go's
    // ContextManifest.Created uses `omitempty` on unmarshal. Stamp it so
    // round-trips through C++ preserve a creation time when none was set.
    j["c"] = format_rfc3339_nano_local(std::chrono::system_clock::now());
    // Go sets v="1.0" in MarshalJSON; mirror that default if caller did not
    // supply one explicitly.
    j["v"] = m.version.empty() ? std::string{"1.0"} : m.version;
    if (!m.project_root.empty()) j["p"] = m.project_root;

    auto& refs = j["r"];
    refs = nlohmann::json::array();
    refs.get_ref<nlohmann::json::array_t&>().reserve(m.refs.size());
    for (const auto& r : m.refs) {
        nlohmann::json rj;
        rj["f"] = r.file;
        if (!r.symbol.empty()) rj["s"] = r.symbol;
        if (r.has_line_range) {
            rj["l"] = {{"s", r.line_range.start},
                       {"e", r.line_range.end}};
        }
        if (!r.role.empty()) rj["role"] = r.role;
        if (!r.note.empty()) rj["n"] = r.note;
        if (!r.expansions.empty()) rj["x"] = r.expansions;
        if (!r.body_hash.empty()) rj["h"] = r.body_hash;
        refs.push_back(std::move(rj));
    }

    // Stats block — Go MarshalJSON calls ComputeStats(); mirror.
    auto stats = compute_manifest_stats(m);
    nlohmann::json sj;
    sj["rc"] = stats.ref_count;
    if (stats.total_lines > 0) sj["tl"] = stats.total_lines;
    if (stats.file_count > 0) sj["fc"] = stats.file_count;
    // Role breakdown — Go emits when non-empty.
    nlohmann::json rb = nlohmann::json::object();
    for (const auto& r : m.refs) {
        if (r.role.empty()) continue;
        if (rb.contains(r.role)) {
            rb[r.role] = rb[r.role].get<int>() + 1;
        } else {
            rb[r.role] = 1;
        }
    }
    if (!rb.empty()) sj["rb"] = std::move(rb);
    j["s"] = std::move(sj);

    return j;
}

// Accepts Go-shape compact keys as primary. Verbose keys (task/version/
// project_root/refs/note/start/end) are accepted as a transitional fallback
// with a one-line stderr warning per occurrence — karpathy rule 6, no silent
// fallback. The ref-level compact contract (f/s never fall back) is enforced
// by the parse tests ContextManifestParse.VerboseSelectorRefIsInvalidRef-
// NotEmptyRef / .BareObjectRefIsInvalidRefNotEmptyRef /
// .EmptyLineRangeObjectRefIsInvalidRefNotEmptyRef and the load-handler test
// ContextResolutionFixture.VerboseSelectorRefIsInvalidRefAndIsolatesValidSibling
// (tests/mcp_handlers_context_test.cpp); the on-disk round-trip of the compact
// shape is pinned by RealProjectContextManifestTest.SaveAndLoadCompactKeys-
// FileRoundTrip (tests/integration/real_project_context_test.cpp, corpora-
// gated). (The retired Go-parity descriptors save-compact-keys.parity.json and
// save-verbose-keys-rejected.parity.json are named here only for history; the
// tests above are the live enforcement.)
//
// Type handling:
//  - A top-level scalar (t/v/p) present but not a string is a fatal error: a
//    wrong-typed version must never be read as "absent" and default to 1.0.
//  - A per-ref selector of the wrong type (f/s/role/note, or a line-range
//    bound that is not an integer) is isolated as an invalid_ref unresolved
//    entry carrying the selectors that WERE well-typed, so a single bad ref
//    never aborts the load and never silently widens a file-scoped identity
//    into a global symbol-only lookup.
std::string manifest_from_json(const nlohmann::json& j, ContextManifest& out,
                               std::vector<UnresolvedRef>& invalid_out) {
    out = {};
    invalid_out = {};

    auto check_top_string = [&](const char* compact,
                                const char* verbose) -> std::string {
        if ((j.contains(compact) && !j[compact].is_string()) ||
            (verbose && j.contains(verbose) && !j[verbose].is_string())) {
            return std::string("manifest field '") + compact +
                   "' must be a string";
        }
        return {};
    };
    if (auto e = check_top_string("t", "task"); !e.empty()) return e;
    if (auto e = check_top_string("v", "version"); !e.empty()) return e;
    if (auto e = check_top_string("p", "project_root"); !e.empty()) return e;

    read_string_keyed(j, "t", "task", out.task);
    read_string_keyed(j, "v", "version", out.version);
    read_string_keyed(j, "p", "project_root", out.project_root);

    // Refs array: Go uses `r`; accept verbose `refs` as load-only fallback.
    const nlohmann::json* refs_ptr = nullptr;
    if (j.contains("r") && j["r"].is_array()) {
        refs_ptr = &j["r"];
    } else if (j.contains("refs") && j["refs"].is_array()) {
        warn_verbose_key_once("refs", "r");
        refs_ptr = &j["refs"];
    } else {
        return "missing or invalid 'r' (refs) array";
    }

    for (const auto& rj : *refs_ptr) {
        if (!rj.is_object()) {
            UnresolvedRef bad;
            bad.reason = RefResolution::InvalidRef;
            invalid_out.push_back(std::move(bad));
            continue;
        }
        // Well-typed string selectors are retained for the unresolved report;
        // a present-but-wrong-typed selector invalidates the whole ref.
        auto opt_string = [&](const char* k) -> std::optional<std::string> {
            if (!rj.contains(k)) return std::nullopt;
            if (!rj[k].is_string()) return std::nullopt;  // signalled below
            return rj[k].get<std::string>();
        };
        const bool f_bad = rj.contains("f") && !rj["f"].is_string();
        const bool s_bad = rj.contains("s") && !rj["s"].is_string();
        const bool role_bad = rj.contains("role") && !rj["role"].is_string();
        const bool hash_bad = rj.contains("h") && !rj["h"].is_string();
        // note: compact `n` or verbose `note` must both be strings if present.
        const bool note_bad =
            (rj.contains("n") && !rj["n"].is_string()) ||
            (rj.contains("note") && !rj["note"].is_string());
        // line range: if `l` present it must be an object; its s/e (or
        // start/end) bounds, when present, must be integers.
        bool lines_bad = false;
        bool has_lines = false;
        int lstart = 0, lend = 0;
        if (rj.contains("l")) {
            if (!rj["l"].is_object()) {
                lines_bad = true;
            } else {
                const auto& lj = rj["l"];
                auto num = [&](const char* k, const char* vk, int& dst) -> bool {
                    const char* use = lj.contains(k) ? k
                                : (lj.contains(vk) ? vk : nullptr);
                    if (!use) return true;
                    if (!lj[use].is_number_integer()) return false;
                    dst = lj[use].get<int>();
                    return true;
                };
                // A `l` object must carry at least one honoured integer bound
                // (s/start or e/end). A bound-less `l: {}` yields no valid line
                // range, so it must not be treated as an honoured selector.
                has_lines = lj.contains("s") || lj.contains("start") ||
                            lj.contains("e") || lj.contains("end");
                if (!num("s", "start", lstart) || !num("e", "end", lend)) {
                    lines_bad = true;
                }
            }
        }

        if (f_bad || s_bad || role_bad || hash_bad || note_bad || lines_bad) {
            UnresolvedRef bad;
            bad.reason = RefResolution::InvalidRef;
            if (auto fv = opt_string("f")) bad.file = std::move(*fv);
            if (auto sv = opt_string("s")) bad.symbol = std::move(*sv);
            if (auto rv = opt_string("role")) bad.role = std::move(*rv);
            if (auto nv = opt_string("n"))
                bad.note = std::move(*nv);
            else if (auto nv = opt_string("note"))
                bad.note = std::move(*nv);
            if (has_lines && !lines_bad) {
                bad.lines = {lstart, lend};
                bad.has_line_range = true;
            }
            invalid_out.push_back(std::move(bad));
            continue;
        }

        ContextRef r;
        // f/s are compact-only by contract; no verbose alias here — a ref
        // carrying only verbose {file, symbol} keys is isolated as an
        // invalid_ref below (enforced by
        // ContextManifestParse.VerboseSelectorRefIsInvalidRefNotEmptyRef,
        // tests/mcp_handlers_context_test.cpp).
        if (rj.contains("f") && rj["f"].is_string()) {
            r.file = rj["f"].get<std::string>();
        }
        if (rj.contains("s") && rj["s"].is_string()) {
            r.symbol = rj["s"].get<std::string>();
        }
        if (has_lines) {
            r.line_range = {lstart, lend};
            r.has_line_range = true;
        }
        if (rj.contains("role") && rj["role"].is_string()) {
            r.role = rj["role"].get<std::string>();
        }
        if (auto hash = opt_string("h")) r.body_hash = std::move(*hash);
        // note: Go uses `n`; accept verbose `note` as load-only fallback.
        read_string_keyed(rj, "n", "note", r.note);
        if (rj.contains("x") && rj["x"].is_array()) {
            for (const auto& x : rj["x"]) {
                if (x.is_string()) {
                    r.expansions.push_back(x.get<std::string>());
                }
            }
        }
        // A ref must carry at least one honoured selector: a compact `f`, a
        // compact `s`, or a valid line range. A ref whose only selector keys
        // are verbose `file`/`symbol` (never honoured at the ref level — the
        // guard below is pinned by
        // ContextManifestParse.VerboseSelectorRefIsInvalidRefNotEmptyRef) and
        // a bare `{}` carry none.
        // Such a ref is an invalid_ref, never an empty accepted ref: it must
        // not enter refs nor count as a resolved ref, and it must not be left
        // for hydrate to mask (which would silently drop the raw selectors).
        // Preserve the well-typed raw selector strings (compact, else verbose),
        // role and note in the unresolved report.
        if (r.file.empty() && r.symbol.empty() && !r.has_line_range) {
            UnresolvedRef bad;
            bad.reason = RefResolution::InvalidRef;
            bad.file = r.file;
            bad.symbol = r.symbol;
            bad.role = r.role;
            bad.note = r.note;
            if (bad.file.empty()) {
                if (auto v = opt_string("file")) bad.file = std::move(*v);
            }
            if (bad.symbol.empty()) {
                if (auto v = opt_string("symbol")) bad.symbol = std::move(*v);
            }
            invalid_out.push_back(std::move(bad));
            continue;
        }
        out.refs.push_back(std::move(r));
    }

    return {};
}

std::string manifest_from_json(const nlohmann::json& j, ContextManifest& out) {
    std::vector<UnresolvedRef> ignored;
    return manifest_from_json(j, out, ignored);
}

std::string validate_manifest(const ContextManifest& m) {
    if (m.refs.empty()) {
        return "manifest must have at least one reference";
    }
    for (size_t i = 0; i < m.refs.size(); ++i) {
        const auto& r = m.refs[i];
        if (r.file.empty() && r.symbol.empty() && !r.has_line_range) {
            return "ref[" + std::to_string(i) +
                   "] must have file, symbol, or line range";
        }
    }
    return {};
}

ManifestStats compute_manifest_stats(const ContextManifest& m) {
    ManifestStats stats;
    stats.ref_count = static_cast<int>(m.refs.size());

    absl::flat_hash_set<std::string> files;
    int total_lines = 0;
    for (const auto& r : m.refs) {
        if (!r.file.empty()) files.insert(r.file);
        if (r.has_line_range) {
            total_lines += r.line_range.end - r.line_range.start + 1;
        }
    }
    stats.file_count = static_cast<int>(files.size());
    stats.total_lines = total_lines;

    return stats;
}

/// Serializes one hydrated ref to its JSON object. Shared by the whole-context
/// serializer and the budget admission loop, which sizes each candidate by
/// dumping just this object.
nlohmann::json hydrated_ref_to_json(const HydratedRef& r) {
    nlohmann::json rj;
    rj["file"] = r.file;
    if (!r.symbol.empty()) rj["symbol"] = r.symbol;
    rj["lines"] = {{"start", r.lines.start}, {"end", r.lines.end}};
    if (!r.role.empty()) rj["role"] = r.role;
    if (!r.note.empty()) rj["note"] = r.note;
    rj["source"] = r.source;
    if (!r.symbol_type.empty()) rj["symbol_type"] = r.symbol_type;
    if (!r.signature.empty()) rj["signature"] = r.signature;
    if (r.is_exported) rj["is_exported"] = true;
    if (r.is_external) rj["is_external"] = true;
    if (r.is_line_range_literal) rj["line_range_literal"] = true;
    if (r.changed) rj["changed"] = true;
    // Purity/side-effect evidence, when a `side_effects` expansion requested
    // it. `available` is explicit so an absent record is never read as pure:
    // an unavailable ref carries a reason instead of `is_pure`.
    if (r.has_purity) {
        nlohmann::json pj;
        pj["available"] = r.purity.available;
        if (r.purity.available) {
            pj["is_pure"] = r.purity.is_pure;
            pj["purity_score"] = r.purity.purity_score;
            if (!r.purity.unknown_calls.empty()) {
                pj["unknown_calls"] = r.purity.unknown_calls;
            }
            if (!r.purity.purity_level.empty()) {
                pj["purity_level"] = r.purity.purity_level;
            }
            if (!r.purity.categories.empty()) {
                pj["local_effects"] = r.purity.categories;
            }
            if (!r.purity.transitive_categories.empty()) {
                pj["transitive_effects"] = r.purity.transitive_categories;
            }
            if (!r.purity.reasons.empty()) pj["reasons"] = r.purity.reasons;
        } else if (!r.purity.unavailability_reason.empty()) {
            pj["reason"] = r.purity.unavailability_reason;
        }
        rj["purity"] = std::move(pj);
    }
    // Every requested role / relationship that collapsed onto this canonical
    // identity survives here, so dedup never loses provenance.
    if (!r.provenance.empty()) rj["provenance"] = r.provenance;
    return rj;
}

nlohmann::json hydrated_context_to_json(const HydratedContext& ctx) {
    nlohmann::json j;
    if (!ctx.task.empty()) j["task"] = ctx.task;

    auto& refs = j["refs"];
    refs = nlohmann::json::array();
    refs.get_ref<nlohmann::json::array_t&>().reserve(ctx.refs.size());
    for (const auto& r : ctx.refs) {
        refs.push_back(hydrated_ref_to_json(r));
    }

    // Structured unresolved entries: the original selector + role + reason,
    // so a caller can act on what failed without parsing warning prose.
    if (!ctx.unresolved.empty()) {
        auto& un = j["unresolved"];
        un = nlohmann::json::array();
        for (const auto& u : ctx.unresolved) {
            nlohmann::json uj;
            uj["file"] = u.file;
            if (!u.symbol.empty()) uj["symbol"] = u.symbol;
            if (!u.role.empty()) uj["role"] = u.role;
            if (!u.note.empty()) uj["note"] = u.note;
            if (u.has_line_range) {
                uj["lines"] = {{"start", u.lines.start}, {"end", u.lines.end}};
            }
            uj["reason"] = to_string(u.reason);
            un.push_back(std::move(uj));
        }
    }

    // Refused expansion directives: unknown, malformed, or depth-exceeding.
    // Reported with the ref they were attached to, never silently skipped.
    if (!ctx.expansion_errors.empty()) {
        auto& ee = j["expansion_errors"];
        ee = nlohmann::json::array();
        for (const auto& e : ctx.expansion_errors) {
            nlohmann::json ej;
            ej["file"] = e.file;
            if (!e.symbol.empty()) ej["symbol"] = e.symbol;
            if (!e.role.empty()) ej["role"] = e.role;
            ej["directive"] = e.directive;
            ej["reason"] = e.reason;
            ee.push_back(std::move(ej));
        }
    }

    j["stats"] = {{"refs_loaded", ctx.stats.refs_loaded},
                  {"symbols_hydrated", ctx.stats.symbols_hydrated},
                  {"tokens_approx", ctx.stats.tokens_approx},
                  {"expansions_applied", ctx.stats.expansions_applied},
                  {"unresolved_count", ctx.stats.unresolved_count},
                  {"expansion_errors", ctx.stats.expansion_errors},
                  {"refs_omitted", ctx.stats.refs_omitted},
                  {"expansions_omitted", ctx.stats.expansions_omitted},
                  {"traversal_truncated", ctx.stats.traversal_truncated},
                  {"truncated", ctx.stats.truncated}};

    if (!ctx.warnings.empty()) j["warnings"] = ctx.warnings;

    return j;
}

}  // namespace mcp
}  // namespace lci
