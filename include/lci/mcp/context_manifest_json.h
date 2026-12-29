#pragma once

// The JSON form of a context manifest and of the context hydrated from it.

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <lci/context_manifest.h>

namespace lci {
namespace mcp {

/// Serializes a ContextManifest to JSON.
nlohmann::json manifest_to_json(const ContextManifest& manifest);

/// Deserializes a ContextManifest from JSON. Returns empty error on success.
std::string manifest_from_json(const nlohmann::json& j,
                               ContextManifest& out);

/// Overload that reports each selector-less or wrong-typed ref in `invalid_out`
/// (reason invalid_ref, original selectors preserved) instead of only keeping
/// the well-typed refs. Returns empty error on success; a fatal error aborts
/// before any ref is inspected. Exposed for testing.
std::string manifest_from_json(const nlohmann::json& j, ContextManifest& out,
                               std::vector<UnresolvedRef>& invalid_out);

/// Validates a ContextManifest. Returns empty string if valid.
std::string validate_manifest(const ContextManifest& manifest);

/// Computes stats for a manifest.
ManifestStats compute_manifest_stats(const ContextManifest& manifest);

/// Serializes one hydrated ref, as it stands in a HydratedContext.
nlohmann::json hydrated_ref_to_json(const HydratedRef& ref);

/// Serializes a HydratedContext to JSON.
nlohmann::json hydrated_context_to_json(const HydratedContext& ctx);

}  // namespace mcp
}  // namespace lci
