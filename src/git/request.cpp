#include <lci/git/request.h>

#include <limits>

#include <lci/git/provider.h>

namespace lci {
namespace git {

namespace {

// An optional string field: absent and null leave `out` empty.
bool read_string(const nlohmann::json& request, const char* key,
                 std::string& out, std::string& error) {
    out.clear();
    auto it = request.find(key);
    if (it == request.end() || it->is_null()) return true;
    if (!it->is_string()) {
        error = std::string(key) + " must be a string";
        return false;
    }
    out = it->get<std::string>();
    return true;
}

bool check_ref(const char* key, const std::string& ref, std::string& error) {
    if (ref.empty() || is_safe_ref(ref)) return true;
    error = std::string(key) + " '" + ref + "' is not a valid git revision";
    return false;
}

bool check_object(const nlohmann::json& request, std::string& error) {
    if (request.is_object()) return true;
    error = "request must be a JSON object";
    return false;
}

}  // namespace

bool parse_change_scope(const nlohmann::json& request, AnalysisScope absent,
                        AnalysisParams& out, std::string& error) {
    if (!check_object(request, error)) return false;
    std::string scope;
    if (!read_string(request, "scope", scope, error)) return false;
    out.scope = absent;
    if (auto it = request.find("scope");
        it != request.end() && !it->is_null()) {
        const auto parsed = parse_analysis_scope(scope);
        if (!parsed) {
            error = "invalid scope '" + scope +
                    "', must be staged, wip, commit, or range";
            return false;
        }
        out.scope = *parsed;
    }
    if (!read_string(request, "base_ref", out.base_ref, error) ||
        !read_string(request, "target_ref", out.target_ref, error) ||
        !check_ref("base_ref", out.base_ref, error) ||
        !check_ref("target_ref", out.target_ref, error))
        return false;

    const std::string name(to_string(out.scope));
    switch (out.scope) {
        case AnalysisScope::Staged:
        case AnalysisScope::WIP:
            if (!out.base_ref.empty() || !out.target_ref.empty()) {
                error = "scope=" + name +
                        " takes no base_ref or target_ref; use scope=commit "
                        "or scope=range to name revisions";
                return false;
            }
            break;
        case AnalysisScope::Commit:
            if (!out.target_ref.empty()) {
                error = "scope=commit takes base_ref (the commit, default "
                        "HEAD), not target_ref; use scope=range for "
                        "base_ref..target_ref";
                return false;
            }
            break;
        case AnalysisScope::Range:
            if (out.base_ref.empty()) {
                error = "scope=range requires base_ref (target_ref defaults "
                        "to HEAD)";
                return false;
            }
            break;
    }
    return true;
}

bool parse_analysis_request(const nlohmann::json& request, AnalysisParams& out,
                            std::string& error) {
    out = AnalysisParams::defaults();
    if (!parse_change_scope(request, AnalysisScope::Staged, out, error))
        return false;

    if (auto it = request.find("focus");
        it != request.end() && !it->is_null()) {
        constexpr std::string_view kAccepted =
            "duplicates, naming, metrics, words, or all";
        if (!it->is_array()) {
            error = "focus must be an array of " + std::string(kAccepted);
            return false;
        }
        out.focus.clear();
        for (const auto& f : *it) {
            const std::string v = f.is_string() ? f.get<std::string>() : f.dump();
            if (v != "duplicates" && v != "naming" && v != "metrics" &&
                v != "words" && v != "all") {
                error = "invalid focus '" + v + "', must be " +
                        std::string(kAccepted);
                return false;
            }
            out.focus.push_back(v);
        }
    }
    if (auto it = request.find("similarity_threshold");
        it != request.end() && !it->is_null()) {
        const double t = it->is_number() ? it->get<double>() : -1.0;
        if (!(t >= 0.0 && t <= 1.0)) {
            error = "similarity_threshold must be a number in [0, 1]";
            return false;
        }
        out.similarity_threshold = t;
    }
    if (auto it = request.find("max_findings");
        it != request.end() && !it->is_null()) {
        if (!it->is_number_integer() || it->get<long long>() < 1 ||
            it->get<long long>() > std::numeric_limits<int>::max()) {
            error = "max_findings must be an integer >= 1";
            return false;
        }
        out.max_findings = it->get<int>();
    }
    return true;
}

bool parse_hotspots_request(const nlohmann::json& request,
                            ChangeFrequencyParams& out, std::string& error) {
    out = ChangeFrequencyParams::defaults();
    if (!check_object(request, error)) return false;
    std::string window;
    if (!read_string(request, "time_window", window, error)) return false;
    if (!window.empty()) {
        if (!try_parse_time_window(window)) {
            error = "invalid time_window '" + window +
                    "', must be 7d, 30d, 90d, or 1y";
            return false;
        }
        out.time_window = window;
    }
    return read_string(request, "file_pattern", out.file_pattern, error);
}

RepositoryCheck open_repository(const std::string& project_root,
                                Provider& out) {
    RepositoryCheck check;
    if (!Provider::create(project_root, out)) {
        check.reason = "not a git repository: " +
                       (project_root.empty() ? std::string("<no root>")
                                             : project_root);
        return check;
    }
    if (out.repo_root() != project_root && !out.tracks_any(project_root)) {
        check.nested = true;
        check.reason =
            "project root is untracked in the enclosing git repository at " +
            out.repo_root();
        return check;
    }
    check.available = true;
    return check;
}

}  // namespace git
}  // namespace lci
