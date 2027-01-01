#include "print_element.h"

#include "name_aggregation.h"

#include <cstdio>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace lci {
namespace cli {

namespace {

std::string joined(const nlohmann::json& list, const char* between = ", ") {
    std::string out;
    for (const auto& item : list) {
        if (!out.empty()) out += between;
        out += item.get_ref<const std::string&>();
    }
    return out;
}

std::string counted(const nlohmann::json& names) {
    return format_aggregated_names(names.get<std::vector<std::string>>());
}

void add(std::string& line, const std::string& part) {
    if (part.empty()) return;
    if (!line.empty()) line += "; ";
    line += part;
}

std::string summary_of(const nlohmann::json& element) {
    const auto& summary = element.at("summary");
    const std::string from = summary.at("from");
    if (from == "none") return "none written";
    return summary.at("text").get<std::string>() +
           (from == "author" ? " (@lci:desc)" : "");
}

std::string tags_of(const nlohmann::json& element) {
    const auto& tags = element.at("tags");
    const auto& computed = tags.at("computed");
    const bool has_name = element.contains("name");
    std::string line;
    if (tags.contains("author")) add(line, "author: " + joined(tags["author"]));
    if (!has_name && computed.contains("words")) {
        add(line, "words: " + joined(computed["words"]));
    }
    if (!has_name && computed.contains("module")) {
        add(line, "module: " + computed["module"].get<std::string>());
    }
    if (computed.contains("effects")) {
        add(line, "effects: " + joined(computed["effects"]));
    }
    if (computed.contains("cluster")) {
        add(line, "cluster: " + computed["cluster"].get<std::string>());
    }
    return line;
}

std::string meta_of(const nlohmann::json& e) {
    std::string line = e.at("is_exported").get<bool>() ? "exported" : "";
    const auto number = [&](const char* field, const char* what) {
        if (e.contains(field)) {
            add(line, std::to_string(e[field].get<int>()) + " " + what);
        }
    };
    add(line, "complexity " + std::to_string(e.value("complexity", 0)));
    if (e.contains("end_line")) {
        add(line, "to line " + std::to_string(e["end_line"].get<int>()));
    }
    number("parameter_count", "parameters");
    if (e.contains("receiver_type")) {
        add(line, "of " + e["receiver_type"].get<std::string>());
    }
    for (const char* flags : {"function_flags", "variable_flags"}) {
        if (e.contains(flags)) add(line, joined(e[flags]));
    }
    // A resolved count of 0 is no proof of an unused symbol while calls of
    // its name stay unattributed: name them beside it.
    const int incoming = e.value("incoming_refs", 0);
    std::string in = std::to_string(incoming) + " incoming";
    if (e.value("dynamic_callers", 0) + e.value("unresolved_callers", 0) > 0) {
        in = incoming > 0 ? std::to_string(incoming) + " confirmed incoming"
                          : std::string("none confirmed incoming");
    }
    if (const int n = e.value("dynamic_callers", 0); n > 0) {
        in += " + " + std::to_string(n) + " " +
              e.value("dynamic_certainty", "possible") +
              " (receiver type unknown)";
    }
    if (const int n = e.value("unresolved_callers", 0); n > 0) {
        in += " + " + std::to_string(n) + " unresolved";
    }
    add(line, in + " and " + std::to_string(e.value("outgoing_refs", 0)) +
                  " outgoing refs");
    if (e.contains("lines_with_name")) {
        add(line, std::to_string(e["lines_with_name"].get<int>()) +
                      (e.value("lines_with_name_more", false) ? "+" : "") +
                      " lines with this name");
    }
    if (e.contains("last_change")) {
        const auto& change = e["last_change"];
        add(line, change.contains("uncommitted")
                      ? std::string("changed since the last commit")
                      : "changed " + change.at("date").get<std::string>() +
                            " in " + change.at("commit").get<std::string>());
    }
    return line;
}

/// Whether the signature itself says that this is a function: a keyword such
/// as `func`, alone or after modifiers (`pub fn`), stands before the name.
bool signature_says_function(std::string_view signature,
                             std::string_view name) {
    while (!signature.empty()) {
        const size_t space = signature.find(' ');
        const std::string_view word = signature.substr(0, space);
        for (const std::string_view keyword :
             {"func", "def", "fn", "fun", "function", "function*"}) {
            if (word == keyword) return true;
        }
        const bool is_the_name =
            word.substr(0, name.size()) == name &&
            (word.size() == name.size() || word[name.size()] == '(' ||
             word[name.size()] == '<');
        if (is_the_name || space == std::string_view::npos) break;
        signature.remove_prefix(space + 1);
    }
    return false;
}

}  // namespace

void print_element(const nlohmann::json& e, std::string_view indent) {
    const std::string before(indent);
    const auto line = [&](const char* label, const std::string& text) {
        if (!text.empty()) {
            std::printf("%s  %s: %s\n", before.c_str(), label, text.c_str());
        }
    };
    const std::string signature = e.value("signature", "");
    std::string head;
    if (e.contains("name")) {
        if (e.contains("file")) head = e["file"].get<std::string>() + ":";
        head += std::to_string(e.at("line").get<int>()) + ": ";
        const std::string type = e.at("type");
        if (type != "function" ||
            !signature_says_function(signature,
                                     e["name"].get_ref<const std::string&>())) {
            head += type + " ";
        }
        if (e.value("declaration", false)) head += "declaration ";
    } else {
        head = e.at("object_id").get<std::string>() + " ";
    }
    head += !signature.empty() ? signature : e.value("name", "");
    std::printf("%s%s\n", before.c_str(), head.c_str());

    line("called by its author", e.value("author_name", ""));
    if (e.contains("tags")) line("tags", tags_of(e));
    if (e.contains("signature_types")) {
        std::string types;
        for (const auto& type : e["signature_types"]) {
            if (!types.empty()) types += ", ";
            types += type.at("name").get<std::string>() + " " +
                     type.at("file").get<std::string>() + ":" +
                     std::to_string(type.at("line").get<int>());
        }
        line("types", types);
    }
    if (e.contains("summary")) line("summary", summary_of(e));
    if (e.contains("scope_chain")) line("in", joined(e["scope_chain"], " > "));
    if (e.contains("parent")) {
        const auto& p = e["parent"];
        line("parent", p.at("file").get<std::string>() + ":" +
                           std::to_string(p.at("line").get<int>()) + ": " +
                           p.at("type").get<std::string>() + " " +
                           p.at("name").get<std::string>() +
                           "; summary: " + summary_of(p));
    }
    for (const char* names : {"callers", "callees", "tests"}) {
        if (e.contains(names) && !e[names].empty()) {
            line(names, counted(e[names]));
        }
    }
    if (e.contains("shared_name")) {
        const auto& shared = e["shared_name"];
        line("shared name",
             std::to_string(shared.at("declarations").get<int>()) +
                 " declarations; " + shared.at("note").get<std::string>());
    }
    if (e.contains("types")) line("uses types", joined(e["types"]));
    if (e.contains("type_hierarchy") && e["type_hierarchy"].is_object()) {
        for (const auto& [relation, names] : e["type_hierarchy"].items()) {
            if (!names.empty()) line(relation.c_str(), joined(names));
        }
    }
    if (e.contains("is_exported")) line("meta", meta_of(e));
    if (e.contains("body")) {
        std::printf("%s", e["body"].get_ref<const std::string&>().c_str());
        if (const int left = e.value("body_lines_left_out", 0); left > 0) {
            std::printf("... %d more lines; lci show has them\n", left);
        }
        if (e.value("body_stale", false)) {
            std::printf("... the file has changed since it was indexed\n");
        }
    }
}

void print_costs(const nlohmann::json& answer) {
    if (!answer.contains("costs")) return;
    std::string costs;
    for (const auto& [level, characters] : answer["costs"].items()) {
        if (!costs.empty()) costs += ", ";
        costs += level + " " + std::to_string(characters.get<size_t>());
    }
    std::printf("... more with --levels, in characters: %s\n", costs.c_str());
}

}  // namespace cli
}  // namespace lci
