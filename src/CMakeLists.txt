add_library(lci_lib STATIC
    config/config.cpp
    error.cpp
    core/file_content_store.cpp
    core/file_service.cpp
    core/line_scanner.cpp
    core/trigram.cpp
    core/symbol_store.cpp
    core/callers_report.cpp
    core/element_levels.cpp
    core/glossary.cpp
    core/project_dictionary.cpp
    core/file_outline.cpp
    core/symbol_filter.cpp
    core/symbol_source.cpp
    core/changed_functions.cpp
    core/reference_tracker.cpp
    core/reference_resolver.cpp
    core/reference_queries.cpp
    core/import_resolver.cpp
    core/portable.cpp
    core/kdl.cpp
    core/path_classifier.cpp
    core/subprocess.cpp
    core/postings.cpp
    parser/parser.cpp
    parser/svelte_script.cpp
    parser/parser_pool.cpp
    parser/unified_extractor.cpp
    parser/unified_extractor_symbols.cpp
    parser/unified_extractor_references.cpp
    parser/unified_extractor_side_effects.cpp
    parser/unified_extractor_catch_sites.cpp
    parser/unified_extractor_go.cpp
    parser/unified_extractor_js_ts.cpp
    parser/unified_extractor_python.cpp
    parser/unified_extractor_java.cpp
    parser/unified_extractor_csharp.cpp
    parser/unified_extractor_rust.cpp
    parser/unified_extractor_php.cpp
    parser/unified_extractor_kotlin.cpp
    parser/unified_extractor_ruby.cpp
    parser/unified_extractor_zig.cpp
    parser/unified_extractor_c_family.cpp
    config/gitignore.cpp
    indexing/binary_detector.cpp
    indexing/generated_artifacts.cpp
    indexing/pipeline_scanner.cpp
    indexing/pipeline_processor.cpp
    indexing/pipeline_integrator.cpp
    indexing/pipeline_progress.cpp
    indexing/pipeline.cpp
    indexing/master_index.cpp
    indexing/master_index_writes.cpp
    indexing/master_index_copy.cpp
    indexing/master_index_search.cpp
    indexing/index_consistency.cpp
    indexing/deleted_file_tracker.cpp
    indexing/debounced_rebuilder.cpp
    indexing/watcher.cpp
    search/engine.cpp
    search/file_category.cpp
    search/content_match.cpp
    search/ranking.cpp
    search/search_coordinator.cpp
    search/engine_context.cpp
    search/element_search.cpp
    search/file_scope.cpp
    search/word_search.cpp
    semantic/name_splitter.cpp
    semantic/stemmer.cpp
    semantic/fuzzy_matcher.cpp
    semantic/synonym_table.cpp
    analysis/call_graph.cpp
    analysis/side_effect_analyzer.cpp
    analysis/side_effect_classifiers.cpp
    analysis/side_effect_propagation.cpp
    analysis/scope_set.cpp
    analysis/finding_suppressions.cpp
    analysis/error_handling_analyzer.cpp
    analysis/health_analyzer.cpp
    analysis/ci_vocabulary_analyzer.cpp
    analysis/coupling_analyzer.cpp
    analysis/feature_analyzer.cpp
    analysis/layer_analyzer.cpp
    analysis/module_analyzer.cpp
    analysis/english_words.cpp
    analysis/entry_signatures.cpp
    analysis/naming_analyzer.cpp
    analysis/code_similarity.cpp
    analysis/clone_detector.cpp
    analysis/codebase_intelligence.cpp
    core/graph_propagator.cpp
    core/semantic_annotator.cpp
    core/context_lookup.cpp
    core/context_lookup_relationships.cpp
    core/context_lookup_variables.cpp
    core/context_lookup_structure.cpp
    core/context_lookup_semantic.cpp
    core/context_lookup_usage.cpp
    core/context_lookup_ai.cpp
    server/server.cpp
    server/socket_paths.cpp
    server/instance_registry.cpp
    server/reaper.cpp
    server/routes.cpp
    server/server_endpoints.cpp
    server/commit_indexes.cpp
    server/server_endpoints_symbols.cpp
    server/handlers_search.cpp
    server/insight_api.cpp
    server/server_endpoints_insight.cpp
    server/client.cpp
    mcp/server.cpp
    mcp/runtime.cpp
    mcp/response.cpp
    mcp/tool_allowlist.cpp
    mcp/validation.cpp
    mcp/handlers_core.cpp
    mcp/handlers_analysis.cpp
    mcp/handlers_side_effects.cpp
    mcp/handlers_search.cpp
    mcp/handlers_get_context.cpp
    mcp/handlers_find_files.cpp
    mcp/insight_graph.cpp
    mcp/insight_sections.cpp
    mcp/insight_modes.cpp
    mcp/insight_detailed.cpp
    mcp/insight_deadcode.cpp
    mcp/insight_impact.cpp
    mcp/insight_security.cpp
    mcp/insight_dynamic.cpp
    mcp/insight_model.cpp
    mcp/handlers_explore.cpp
    mcp/handlers_index.cpp
    mcp/handlers_context.cpp
    mcp/context_manifest_json.cpp
    mcp/context_manifest_loader.cpp
    mcp/context_manifest_expander.cpp
    mcp/context_manifest_expansions.cpp
    cli/cli_core.cpp
    cli/search.cpp
    cli/grep.cpp
    cli/grep_filters.cpp
    cli/hook.cpp
    cli/ast_filters.cpp
    cli/status.cpp
    cli/server.cpp
    cli/index_host.cpp
    cli/mcp.cpp
    cli/context.cpp
    cli/commands.cpp
    cli/commands_config.cpp
    cli/commands_query.cpp
    cli/print_element.cpp
    cli/debug.cpp
    cli/memprofile.cpp
    cli/update.cpp
    cli/profiling.cpp
    update/updater.cpp
    git/types.cpp
    git/provider.cpp
    git/worktree.cpp
    git/commit_files.cpp
    git/analyzer.cpp
    git/name_check.cpp
    git/serialize.cpp
    git/request.cpp
    git/frequency_analyzer.cpp
)

target_include_directories(lci_lib PUBLIC
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_BINARY_DIR}/generated"
)

target_link_libraries(lci_lib PUBLIC
    nlohmann_json::nlohmann_json
    nlohmann_json_schema_validator
    httplib::httplib
    absl::flat_hash_map
    xxHash::xxhash
    tree-sitter
    tree-sitter-go
    tree-sitter-python
    tree-sitter-javascript
    tree-sitter-typescript
    tree-sitter-tsx
    tree-sitter-rust
    tree-sitter-c
    tree-sitter-cpp
    tree-sitter-java
    tree-sitter-c-sharp
    tree-sitter-php
    tree-sitter-kotlin
    tree-sitter-zig
    tree-sitter-ruby
    efsw
    rapidfuzz::rapidfuzz
    ${LCI_LIBSTEMMER_TARGET}
    re2::re2
)

# Platform-specific libraries
if(WIN32)
    target_link_libraries(lci_lib PUBLIC psapi)
endif()
# CoreServices framework no longer needed: efsw vendors its own FSEvents bindings.

# Optional: gperftools for --profile-cpu / --profile-memory wiring (DEV ONLY).
#
# OFF by default so release binaries stay self-contained. Auto-detecting the
# system gperftools and linking its SHARED libprofiler/libtcmalloc made the
# release binary hard-depend on libprofiler.so.0; machines without
# libgoogle-perftools installed fail at load ("error while loading shared
# libraries: libprofiler.so.0"). Enable explicitly for local profiling:
# -DLCI_ENABLE_GPERFTOOLS=ON. When disabled, profiling.cpp fails fast at
# runtime (Karpathy rule 6) with a clear rebuild hint.
#
# tcmalloc replaces the global allocator and is incompatible with the
# sanitizer allocators (ASan/TSan/MSan); linking both aborts at startup
# ("Attempt to free invalid pointer"). Force-disabled under any -fsanitize
# build so sanitizer presets (e.g. tsan) link and run even if ON is passed.
option(LCI_ENABLE_GPERFTOOLS "Link gperftools (shared libprofiler/libtcmalloc) for --profile-cpu/--profile-memory; dev only, breaks self-contained release" OFF)
string(FIND "${CMAKE_CXX_FLAGS}" "-fsanitize" LCI_SANITIZER_POS)
if(LCI_SANITIZER_POS GREATER -1)
    set(LCI_SANITIZER_BUILD ON)
else()
    set(LCI_SANITIZER_BUILD OFF)
endif()
if(NOT LCI_ENABLE_GPERFTOOLS)
    message(STATUS "gperftools disabled (LCI_ENABLE_GPERFTOOLS=OFF) - --profile-cpu/--profile-memory fail-fast at runtime")
elseif(LCI_SANITIZER_BUILD)
    message(STATUS "sanitizer build - gperftools/tcmalloc force-disabled (allocator conflict)")
else()
    find_library(LCI_GPERFTOOLS_PROFILER profiler)
    find_library(LCI_GPERFTOOLS_TCMALLOC tcmalloc)
    find_path(LCI_GPERFTOOLS_INCLUDE gperftools/profiler.h)
    if(LCI_GPERFTOOLS_PROFILER AND LCI_GPERFTOOLS_TCMALLOC AND LCI_GPERFTOOLS_INCLUDE)
        message(STATUS "gperftools found - enabling --profile-cpu / --profile-memory")
        target_compile_definitions(lci_lib PUBLIC LCI_HAVE_GPERFTOOLS=1)
        target_include_directories(lci_lib PUBLIC "${LCI_GPERFTOOLS_INCLUDE}")
        target_link_libraries(lci_lib PUBLIC
            "${LCI_GPERFTOOLS_PROFILER}"
            "${LCI_GPERFTOOLS_TCMALLOC}"
        )
    else()
        message(FATAL_ERROR "LCI_ENABLE_GPERFTOOLS=ON but gperftools not found "
            "(apt: libgoogle-perftools-dev, brew: gperftools, vcpkg: gperftools)")
    endif()
endif()

# Optional: STATICALLY link tcmalloc_minimal as the allocator (Linux).
#
# Measured on the dotnet stress corpus (15.8k files / 597k symbols):
# glibc malloc's arena contention under 12 index workers was ~25% of CPU
# with visible futex wait; tcmalloc_minimal cut the parse phase 21.9s ->
# 14.0s and the whole cold start 35.8s -> 27.2s (-24%), RSS unchanged.
# STATIC (.a) linking keeps the release binary self-contained — the
# earlier SHARED gperftools auto-link broke the tarball on machines
# without libprofiler.so.0, which is why LCI_ENABLE_GPERFTOOLS above is
# opt-in. Force-disabled under sanitizers (allocator conflict) and when
# LCI_ENABLE_GPERFTOOLS already links its own (shared) tcmalloc.
# Absence of the static archive is a loud STATUS downgrade, not an
# error: the build still works, just on glibc malloc.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(LCI_TCMALLOC_DEFAULT ON)
else()
    set(LCI_TCMALLOC_DEFAULT OFF)
endif()
option(LCI_ENABLE_TCMALLOC
    "Statically link tcmalloc_minimal into the lci binaries (-24% cold start on dense corpora)"
    ${LCI_TCMALLOC_DEFAULT})
set(LCI_TCMALLOC_LIB "")
if(LCI_ENABLE_TCMALLOC AND LCI_SANITIZER_BUILD)
    message(STATUS "sanitizer build - tcmalloc_minimal force-disabled (allocator conflict)")
elseif(LCI_ENABLE_TCMALLOC AND LCI_ENABLE_GPERFTOOLS)
    message(STATUS "LCI_ENABLE_GPERFTOOLS already links shared tcmalloc - static tcmalloc_minimal skipped")
elseif(LCI_ENABLE_TCMALLOC)
    find_library(LCI_TCMALLOC_STATIC NAMES libtcmalloc_minimal.a)
    if(LCI_TCMALLOC_STATIC)
        message(STATUS "tcmalloc_minimal (static) enabled: ${LCI_TCMALLOC_STATIC}")
        set(LCI_TCMALLOC_LIB "${LCI_TCMALLOC_STATIC}")
    else()
        message(STATUS "libtcmalloc_minimal.a not found - building WITHOUT "
            "tcmalloc (glibc malloc; ~24% slower cold start on dense "
            "corpora). apt: libgoogle-perftools-dev")
    endif()
endif()

add_executable(lci
    cli/main.cpp
)
if(MSVC)
    # Every path and argument in this program is UTF-8 narrow text, and
    # subprocess.cpp already widens as UTF-8. Without this, std::filesystem reads
    # the same bytes in the ANSI code page and non-ASCII file names go wrong.
    target_sources(lci PRIVATE "${CMAKE_SOURCE_DIR}/cmake/utf8-code-page.manifest")
endif()
if(LCI_TCMALLOC_LIB)
    # Last on the final executable so its malloc/free win symbol resolution.
    target_link_libraries(lci PRIVATE "${LCI_TCMALLOC_LIB}")
endif()
# Test binaries link the same allocator the product ships (karpathy #5:
# test what runs in production, allocator included).
set(LCI_TCMALLOC_LIB "${LCI_TCMALLOC_LIB}" PARENT_SCOPE)

# The Linux release links libstdc++ and libgcc into lci, so that it starts on a
# system whose GCC runtime is older than the build machine's. It does not lower the
# glibc version the binary needs. OFF elsewhere: some distributions ship the static
# libstdc++ as a package of its own.
option(LCI_STATIC_GCC_RUNTIME "Link libstdc++ and libgcc statically into lci" OFF)
if(LCI_STATIC_GCC_RUNTIME)
    if(LCI_ENABLE_GPERFTOOLS)
        # The shared gperftools libraries would bring in a second libstdc++.
        message(FATAL_ERROR "LCI_STATIC_GCC_RUNTIME and LCI_ENABLE_GPERFTOOLS exclude each other")
    endif()
    target_link_options(lci PRIVATE -static-libstdc++ -static-libgcc)
endif()

target_include_directories(lci PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_BINARY_DIR}/generated"
)

target_link_libraries(lci PRIVATE
    lci_lib
    nlohmann_json::nlohmann_json
    CLI11::CLI11
    absl::strings
    absl::flat_hash_map
)

# Project warning flags (target-scoped, do not leak into FetchContent libs).
target_compile_options(lci_lib PRIVATE ${LCI_WARNING_FLAGS})
target_compile_options(lci PRIVATE ${LCI_WARNING_FLAGS})

# Precompiled headers. The heaviest, most widely-included headers — nlohmann/json
# (~25k lines, in 26 TUs) and absl flat_hash_map (39 TUs) — are parsed once into
# the PCH instead of per translation unit. Largest clean-build compile-time win
# for the library. Both deps are linked PUBLIC above, so their include dirs are
# already on lci_lib's compile line; the std headers are ubiquitous (<string> in
# 134 TUs, <vector> in 100).
target_precompile_headers(lci_lib PRIVATE
    <string>
    <string_view>
    <vector>
    <memory>
    <unordered_map>
    <nlohmann/json.hpp>
    <absl/container/flat_hash_map.h>
)
