#include <lci/core/symbol_source.h>

#include <algorithm>
#include <string>

#include <nlohmann/json.hpp>

#include <lci/indexing/master_index.h>

namespace lci {

void attach_source_excerpt(nlohmann::json& answer, const EnhancedSymbol& sym,
                           const MasterIndex& index) {
    static constexpr int kMaxExcerptLines = 12;

    const int start_line = std::max(1, sym.symbol.line);
    int end_line = sym.symbol.end_line > 0 ? sym.symbol.end_line : start_line;
    if (end_line < start_line) end_line = start_line;
    const int capped_end =
        std::min(end_line, start_line + kMaxExcerptLines - 1);

    auto fc = index.file_content_store().get_file(sym.symbol.file_id);
    if (!fc) return;

    nlohmann::json lines = nlohmann::json::array();
    lines.get_ref<nlohmann::json::array_t&>().reserve(
        static_cast<size_t>(capped_end - start_line + 1));
    for (int line = start_line; line <= capped_end; ++line) {
        auto ref = index.file_content_store().get_line(sym.symbol.file_id,
                                                      line - 1);
        auto text = index.file_content_store().get_string(ref);
        lines.push_back({{"line", line}, {"text", std::string(text)}});
    }
    if (lines.empty()) return;

    answer["source_excerpt"] =
        nlohmann::json{{"start_line", start_line},
                       {"end_line", capped_end},
                       {"truncated", capped_end < end_line},
                       {"lines", std::move(lines)}};
    answer["source_hint"] =
        "source_excerpt is extracted from the indexed source. Use it for "
        "nearby code, initializer, and short body questions; read the file "
        "only if you need lines outside this excerpt.";
}

}  // namespace lci
