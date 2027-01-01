#include <lci/search/search_options.h>

#include <lci/language_map.h>

#include <cctype>
#include <string_view>

namespace lci {

// -- File classification ------------------------------------------------------

namespace {

bool has_extension(std::string_view path, std::string_view ext) {
    if (path.size() < ext.size()) return false;
    auto suffix = path.substr(path.size() - ext.size());
    for (size_t i = 0; i < ext.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(suffix[i])) !=
            std::tolower(static_cast<unsigned char>(ext[i]))) {
            return false;
        }
    }
    return true;
}

std::string_view file_base(std::string_view path) {
    auto slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        slash = path.rfind('\\');
    }
    if (slash == std::string_view::npos) return path;
    return path.substr(slash + 1);
}

bool is_code_extension(std::string_view ext) {
    // Single source of truth: the centralized extension table (language_map.h).
    return language_info(ext).is_code;
}

bool is_doc_extension(std::string_view ext) {
    static constexpr std::string_view exts[] = {
        ".md", ".markdown", ".txt", ".rst", ".adoc",
        ".asciidoc", ".rdoc", ".org", ".wiki", ".textile",
    };
    for (auto e : exts) {
        if (has_extension(ext, e)) return true;
    }
    return false;
}

bool is_config_extension(std::string_view ext) {
    static constexpr std::string_view exts[] = {
        ".json", ".yaml", ".yml", ".toml", ".ini",
        ".cfg", ".conf", ".xml", ".kdl", ".env", ".properties",
    };
    for (auto e : exts) {
        if (has_extension(ext, e)) return true;
    }
    return false;
}

}  // namespace

std::string_view file_extension(std::string_view path) {
    // Match Go filepath.Ext: the extension is the suffix beginning at the final
    // dot in the FINAL path element. Strip the directory first so a dot in a
    // parent directory name (e.g. "dir.v1/Makefile") cannot leak in.
    auto base = file_base(path);
    auto dot = base.rfind('.');
    if (dot == std::string_view::npos) return {};
    return base.substr(dot);
}

FileCategory classify_file(std::string_view path, bool is_test) {
    auto ext = file_extension(path);
    if (is_code_extension(ext)) {
        return is_test ? FileCategory::Test : FileCategory::Code;
    }
    if (is_doc_extension(ext)) return FileCategory::Documentation;
    if (is_config_extension(ext)) return FileCategory::Config;
    return FileCategory::Unknown;
}

double score_file_type(std::string_view path, bool is_test) {
    auto cat = classify_file(path, is_test);
    switch (cat) {
        case FileCategory::Code: return kCodeFileBoost;
        case FileCategory::Documentation: return kDocFilePenalty;
        case FileCategory::Config: return kConfigFileBoost;
        case FileCategory::Test: return kCodeFileBoost * 0.8;
        case FileCategory::Unknown: return 0.0;
    }
    return 0.0;
}

}  // namespace lci
