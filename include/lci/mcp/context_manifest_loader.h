#pragma once

#include <string>
#include <vector>

#include <lci/context_manifest.h>
#include <lci/mcp/server.h>

namespace lci {

class MasterIndex;
class SideEffectAnalyzer;

namespace mcp {

/// Hydrates every ref of `manifest`, applies its expansions, and answers with
/// as much of that as fits in `max_tokens` (0 = no limit): primaries first,
/// then expansions, each identity once. `invalid_refs` are the refs that the
/// parser refused; they are reported as unresolved next to those that fail
/// here. `analyzer` as in register_context_handlers.
ToolResult hydrate_manifest(const ContextManifest& manifest,
                            std::vector<UnresolvedRef> invalid_refs,
                            FormatType format, int max_tokens,
                            MasterIndex& indexer,
                            const std::string& project_root,
                            const SideEffectAnalyzer* analyzer);

}  // namespace mcp
}  // namespace lci
