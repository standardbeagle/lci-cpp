#pragma once

#include <string_view>

#include <nlohmann/json_fwd.hpp>

namespace lci {
namespace cli {

/// Prints one element of an answer with `levels`: a line with its place, kind
/// and signature that starts with `indent`, then a line for each other level.
/// The kind is left out where the signature says it (`func`, `def`, `pub fn`).
/// Tags that the first line already shows, the words of the name and the
/// folder, are printed only when the answer has no name.
void print_element(const nlohmann::json& element, std::string_view indent = {});

/// The line that says what the levels not asked for would cost.
void print_costs(const nlohmann::json& answer);

}  // namespace cli
}  // namespace lci
