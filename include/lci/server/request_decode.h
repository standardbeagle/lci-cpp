#pragma once

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include <nlohmann/json.hpp>

namespace lci::server_request {

struct Search {
    std::string pattern;
    int max_results{100};
    int max_context_lines{1};
    bool case_insensitive{};
    bool declaration_only{};
    // Trailing CLI path args (`lci grep pattern <path>...`). Each entry is a
    // root-relative file or directory prefix; results are scoped index-side.
    std::vector<std::string> paths;
};

struct LimitedPattern {
    std::string pattern;
    int max_results{100};
};

/// Every field-reading endpoint gates on this first: a parsed body that
/// is not a JSON object is a client error (400), not a type_error
/// escaping into httplib (500).
inline bool require_object(const nlohmann::json& body, std::string& error) {
    if (!body.is_object()) {
        error = "JSON body must be an object";
        return false;
    }
    return true;
}

template <typename T>
bool optional_field(const nlohmann::json& body, const char* name, T& value,
                    std::string& error) {
    auto it = body.find(name);
    if (it == body.end()) return true;
    if constexpr (std::is_same_v<T, bool>) {
        if (!it->is_boolean()) {
            error = std::string(name) + " must be a boolean";
            return false;
        }
    } else if constexpr (std::is_integral_v<T>) {
        if (!it->is_number_integer()) {
            error = std::string(name) + " must be an integer";
            return false;
        }
    } else {
        static_assert(std::is_same_v<T, int>,
                      "optional_field supports integral and bool types");
    }
    value = it->get<T>();
    return true;
}

/// Optional nullable field: absent or explicit null leaves `value`
/// empty; present with the wrong type is a client error (false+error).
template <typename T>
bool optional_nullable_field(const nlohmann::json& body, const char* name,
                             std::optional<T>& value, std::string& error) {
    auto it = body.find(name);
    if (it == body.end() || it->is_null()) return true;
    T v{};
    if (!optional_field(body, name, v, error)) return false;
    value = v;
    return true;
}

/// Optional array of strings: anything else that is present is a client error.
inline bool optional_string_array(const nlohmann::json& body, const char* name,
                                  std::vector<std::string>& value,
                                  std::string& error) {
    auto it = body.find(name);
    if (it == body.end()) return true;
    const bool strings =
        it->is_array() && std::all_of(it->begin(), it->end(), [](const auto& e) {
            return e.is_string();
        });
    if (!strings) {
        error = std::string(name) + " must be an array of strings";
        return false;
    }
    value = it->get<std::vector<std::string>>();
    return true;
}

/// Optional string field: present-but-not-a-string is a client error
/// (400), absent or explicit null keeps `value` unchanged.
inline bool optional_string(const nlohmann::json& body, const char* name,
                            std::string& value, std::string& error) {
    auto it = body.find(name);
    if (it == body.end() || it->is_null()) return true;
    if (!it->is_string()) {
        error = std::string(name) + " must be a string";
        return false;
    }
    value = it->get<std::string>();
    return true;
}

inline bool pattern(const nlohmann::json& body, std::string& value,
                    std::string& error) {
    if (!body.is_object()) {
        error = "JSON body must be an object";
        return false;
    }
    auto it = body.find("pattern");
    if (it == body.end() || !it->is_string() || it->get_ref<const std::string&>().empty()) {
        error = "pattern is required and must be a non-empty string";
        return false;
    }
    value = it->get<std::string>();
    return true;
}

inline std::optional<Search> decode_search(const nlohmann::json& body,
                                           std::string& error) {
    Search request;
    if (!pattern(body, request.pattern, error) ||
        !optional_field(body, "max_results", request.max_results, error) ||
        !optional_field(body, "max_context_lines", request.max_context_lines,
                        error) ||
        !optional_field(body, "case_insensitive", request.case_insensitive,
                        error) ||
        !optional_field(body, "declaration_only", request.declaration_only,
                        error)) {
        return std::nullopt;
    }
    // Multi-path CLI scoping. Absent = unscoped (empty vector).
    if (!optional_string_array(body, "paths", request.paths, error))
        return std::nullopt;
    if (request.max_results <= 0) request.max_results = 100;
    // Ceiling raised 1000 -> 100000: the old clamp silently truncated
    // exhaustive-extraction callers (err-lookup passes -n 1000000 and
    // documented being burned by an earlier silent 2000 cap). 100k rows
    // ~= 50 MB JSON — bounded, and only paid when explicitly requested.
    request.max_results = std::min(request.max_results, 100000);
    request.max_context_lines = std::clamp(request.max_context_lines, 0, 100);
    return request;
}

inline std::optional<LimitedPattern> decode_limited_pattern(
    const nlohmann::json& body, std::string& error) {
    LimitedPattern request;
    if (!pattern(body, request.pattern, error) ||
        !optional_field(body, "max_results", request.max_results, error)) {
        return std::nullopt;
    }
    if (request.max_results <= 0) request.max_results = 100;
    request.max_results = std::min(request.max_results, 100000);
    return request;
}

/// True when `target` is `root` or lies below it. Both must be canonical
/// already: the comparison is lexical, by path component.
inline bool is_within_root(const std::filesystem::path& root,
                           const std::filesystem::path& target) {
    const auto rel = target.lexically_relative(root);
    // Empty means that no relative path exists (another drive on Windows);
    // the root itself gives ".".
    return !rel.empty() && *rel.begin() != "..";
}

}  // namespace lci::server_request
