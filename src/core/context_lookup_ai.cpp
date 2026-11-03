// The ai section (fill_ai_context). It runs last and reads the sections
// filled before it (relationships, semantic, structure, usage) instead of
// recomputing anything: a natural-language summary, code smells detected from
// the usage metrics, and refactoring suggestions that include the smells.

#include <lci/core/context_lookup.h>

#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>

#include <lci/types.h>

namespace lci {

namespace {

// Go's determineSeverity(value, mediumThreshold, highThreshold).
std::string determine_severity(int value, int medium_threshold,
                               int high_threshold) {
    if (value >= high_threshold) return "critical";
    if (value >= medium_threshold) return "high";
    return "medium";
}

// Go's hasGoodNaming: reject short/generic/temp-ish names.
bool has_good_naming(const std::string& name) {
    if (name.size() < 3) return false;
    static const char* const kGeneric[] = {"temp", "data", "info",
                                           "item", "obj",  "val"};
    for (const char* g : kGeneric) {
        if (name == g) return false;
    }
    return name.find("temp") == std::string::npos &&
          name.find("tmp") == std::string::npos;
}

// Go's generateNaturalLanguageSummary. Reads only already-filled sections.
std::string generate_natural_language_summary(const CodeObjectContext& ctx) {
    std::ostringstream out;
    out << "This " << to_string(ctx.object_id.type) << " `"
        << ctx.object_id.name << "`";

    if (!ctx.structure_context.file_path.empty()) {
        out << " located in " << ctx.structure_context.file_path;
    }
    if (!ctx.direct_relationships.incoming_references.empty()) {
        out << " that is referenced by "
            << ctx.direct_relationships.incoming_references.size()
            << " other objects";
    }
    if (!ctx.direct_relationships.called_functions.empty()) {
        out << " and calls "
            << ctx.direct_relationships.called_functions.size()
            << " other functions";
    }
    if (ctx.usage_analysis.complexity_metrics.cyclomatic_complexity > 5) {
        out << " with high cyclomatic complexity ("
            << ctx.usage_analysis.complexity_metrics.cyclomatic_complexity
            << ")";
    }
    if (ctx.semantic_context.criticality_analysis.is_critical) {
        out << " and is marked as "
            << ctx.semantic_context.criticality_analysis.criticality_type
            << "-critical";
    }
    if (ctx.usage_analysis.call_frequency > 0) {
        out << ". It is called approximately "
            << ctx.usage_analysis.call_frequency << " times";
    }
    if (ctx.usage_analysis.test_coverage.has_tests) {
        out << " and has test coverage";
    } else {
        out << " but lacks test coverage";
    }
    out << ".";

    if (!ctx.semantic_context.service_dependencies.empty()) {
        const auto& services = ctx.semantic_context.service_dependencies;
        out << " It depends on " << services.size()
            << " external services including ";
        if (services.size() > 3) {
            out << services[0].service_name << " and others";
        } else {
            for (size_t i = 0; i < services.size(); ++i) {
                if (i > 0) out << ", ";
                out << services[i].service_name;
            }
        }
        out << ".";
    }

    if (ctx.usage_analysis.change_impact.estimated_impact > 7) {
        out << " Changes to this object would have high impact on the "
              "system.";
    }
    return out.str();
}

// Smells computed from the usage metrics and relationships: function length,
// cyclomatic complexity, parameter count, class size, change impact.
std::vector<CodeSmell> detect_code_smells(const CodeObjectContext& ctx) {
    std::vector<CodeSmell> smells;
    const auto& metrics = ctx.usage_analysis.complexity_metrics;

    if (metrics.line_count > 50) {
        CodeSmell s;
        s.type = "long-function";
        s.description = "Function is " + std::to_string(metrics.line_count) +
                        " lines long (consider < 30 lines)";
        s.severity = determine_severity(metrics.line_count, 30, 50);
        s.location = ctx.location;
        smells.push_back(std::move(s));
    }

    if (metrics.cyclomatic_complexity > 10) {
        CodeSmell s;
        s.type = "high-cyclomatic-complexity";
        s.description = "Cyclomatic complexity is " +
                        std::to_string(metrics.cyclomatic_complexity) +
                        " (consider < 10)";
        s.severity = determine_severity(metrics.cyclomatic_complexity, 10, 15);
        s.location = ctx.location;
        smells.push_back(std::move(s));
    }

    if (ctx.object_id.type == SymbolType::Class &&
        ctx.direct_relationships.child_objects.size() > 15) {
        int child_count =
            static_cast<int>(ctx.direct_relationships.child_objects.size());
        CodeSmell s;
        s.type = "god-class";
        s.description = "Class has " + std::to_string(child_count) +
                        " methods/fields (consider splitting "
                        "responsibilities)";
        s.severity = determine_severity(child_count, 10, 15);
        s.location = ctx.location;
        smells.push_back(std::move(s));
    }

    if (metrics.parameter_count > 5) {
        CodeSmell s;
        s.type = "long-parameter-list";
        s.description = "Function takes " +
                        std::to_string(metrics.parameter_count) +
                        " parameters (consider <= 5)";
        s.severity = determine_severity(metrics.parameter_count, 6, 8);
        s.location = ctx.location;
        smells.push_back(std::move(s));
    }

    if (ctx.usage_analysis.change_impact.estimated_impact > 8) {
        CodeSmell s;
        s.type = "shotgun-surgery";
        s.description =
            "Changes to this object require modifications in many "
            "different places";
        s.severity = "high";
        s.location = ctx.location;
        smells.push_back(std::move(s));
    }

    return smells;
}

// Suggestions from the metrics, plus one "Address <smell>" line per
// high/critical smell in `smells` (detected first, see fill_ai_context).
std::vector<std::string> generate_refactoring_suggestions(
    const CodeObjectContext& ctx, const std::vector<CodeSmell>& smells) {
    std::vector<std::string> suggestions;
    const auto& metrics = ctx.usage_analysis.complexity_metrics;

    if (metrics.cyclomatic_complexity > 10) {
        suggestions.push_back(
            "Consider breaking down this function into smaller functions to "
            "reduce cyclomatic complexity");
    }
    if (metrics.cognitive_complexity > 15) {
        suggestions.push_back(
            "High cognitive complexity detected - consider simplifying "
            "logic and reducing nesting");
    }
    if (metrics.parameter_count > 5) {
        suggestions.push_back(
            "Too many parameters - consider using a parameter object or "
            "configuration struct");
    }
    if (ctx.usage_analysis.fan_in > 20) {
        suggestions.push_back(
            "This function is heavily used - consider adding comprehensive "
            "tests and documentation");
    }
    if (ctx.usage_analysis.fan_out > 10) {
        suggestions.push_back(
            "This function calls many other functions - consider applying "
            "the facade pattern");
    }
    if (!ctx.usage_analysis.test_coverage.has_tests) {
        suggestions.push_back(
            "Add unit tests to ensure reliability and prevent regressions");
    }
    if (ctx.semantic_context.service_dependencies.size() > 3) {
        suggestions.push_back(
            "Multiple service dependencies detected - consider implementing "
            "dependency injection");
    }
    for (const auto& smell : smells) {
        if (smell.severity == "high" || smell.severity == "critical") {
            suggestions.push_back("Address " + smell.type + ": " +
                                  smell.description);
        }
    }
    if (!has_good_naming(ctx.object_id.name)) {
        suggestions.push_back(
            "Consider using more descriptive names to improve code "
            "readability");
    }
    if (ctx.documentation.empty()) {
        suggestions.push_back(
            "Add documentation to explain the purpose and usage of this "
            "object");
    }
    return suggestions;
}

}  // namespace

// Gated wholesale on `include_ai_text` (false leaves the section empty).
// Smells are detected before the suggestions so the suggestions can name
// them.
void fill_ai_context(CodeObjectContext& ctx, bool include_ai_text) {
    if (!include_ai_text) return;

    ctx.ai_context.natural_language_summary =
        generate_natural_language_summary(ctx);
    ctx.ai_context.code_smells = detect_code_smells(ctx);
    ctx.ai_context.refactoring_suggestions =
        generate_refactoring_suggestions(ctx, ctx.ai_context.code_smells);
}

}  // namespace lci
