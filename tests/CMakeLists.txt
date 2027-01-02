include(FetchContent)

FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
    GIT_SHALLOW TRUE
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# Google Benchmark
# Its regex-backend probe try_RUNs a sanitizer-instrumented binary at
# configure time; under -fsanitize=thread that binary can abort (sanitizer
# vs kernel ASLR) and the probe then hard-fails the whole tsan configure
# ("Failed to determine the source files for the regular expression
# backend"). Pin the probe results so nothing is executed during
# configure. CXXFeatureCheck early-returns when HAVE_<VAR> is DEFINED (any
# value counts as available — so pin ONLY the backend we want); the
# posix/gnu probes may still run and fail, which is harmless once
# std::regex is pinned available.
set(HAVE_STD_REGEX 1 CACHE INTERNAL "benchmark regex backend pinned")
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(googlebenchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG v1.9.1
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(googlebenchmark)

# ---------------------------------------------------------------------------
# Unit tests (existing)
# ---------------------------------------------------------------------------
add_executable(lci_tests
    version_test.cpp
    symbol_contract_test.cpp
    symbol_contract_health.cpp
    language_map_test.cpp
    types_test.cpp
    side_effects_test.cpp
    idcodec_test.cpp
    portable_test.cpp
    subprocess_test.cpp
    config_test.cpp
    kdl_test.cpp
    gitignore_test.cpp
    file_content_store_test.cpp
    line_scanner_file_service_test.cpp
    parser_pool_test.cpp
    unified_extractor_test.cpp
    answer_completeness_test.cpp
    cow_containers_test.cpp
    worktree_index_test.cpp
    index_host_test.cpp
    commit_index_test.cpp
    show_source_test.cpp
    hook_test.cpp
    language_extraction_test.cpp
    language_construct_conformance_test.cpp
    svelte_extraction_test.cpp
    symbol_store_test.cpp
    trigram_test.cpp
    reference_tracker_test.cpp
    pipeline_test.cpp
    integrator_test.cpp
    master_index_test.cpp
    master_index_search_test.cpp
    search_rg_differential_test.cpp
    watcher_test.cpp
    search_engine_test.cpp
    semantic_test.cpp
    error_handling_analyzer_test.cpp
    side_effect_analyzer_test.cpp
    side_effect_extraction_test.cpp
    codebase_intelligence_test.cpp
    path_classifier_test.cpp
    analysis_test.cpp
    call_graph_test.cpp
    server_test.cpp
    server_insight_api_test.cpp
    worker_pool_test.cpp
    client_test.cpp
    mcp_server_test.cpp
    mcp_validation_pagination_test.cpp
    mcp_handlers_core_test.cpp
    mcp_runtime_test.cpp
    mcp_handlers_analysis_test.cpp
    mcp_handlers_explore_index_test.cpp
    element_levels_test.cpp
    project_dictionary_test.cpp
    name_check_test.cpp
    mcp_handlers_context_test.cpp
    mcp_handlers_search_test.cpp
    cli_test.cpp
    git_test.cpp
    updater_test.cpp
    index_performance_test.cpp
    json_schema_smoketest.cpp
)
if(MSVC)
    # Same narrow code page as the shipped lci.exe (see src/CMakeLists.txt).
    target_sources(lci_tests PRIVATE "${CMAKE_SOURCE_DIR}/cmake/utf8-code-page.manifest")
endif()
# Only the files that read this tree's path get it. On a whole target it would
# stand in every compile command, and no result could be found again from
# another worktree. It holds for spec_runner.cpp in every target that compiles
# it. __FILE__ is no substitute: with the shared cache keys it is relative.
set_source_files_properties(
    mcp_server_test.cpp
    semantic_test.cpp
    server_insight_api_test.cpp
    symbol_contract_test.cpp
    integration/spec_runner.cpp
    PROPERTIES COMPILE_DEFINITIONS "LCI_TESTS_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"")
target_include_directories(lci_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_BINARY_DIR}/generated"
    "${CMAKE_CURRENT_SOURCE_DIR}/helpers"
)
target_link_libraries(lci_tests PRIVATE
    lci_lib
    nlohmann_json_schema_validator
    GTest::gtest_main
)
# Same allocator as the shipped binary (set in src/CMakeLists.txt; empty
# when tcmalloc is disabled/unavailable — plain glibc malloc then).
if(LCI_TCMALLOC_LIB)
    target_link_libraries(lci_tests PRIVATE "${LCI_TCMALLOC_LIB}")
endif()

# 60s per-test cap. ServerTest fixtures spawn IndexServer instances that have
# hung indefinitely under parallel ctest load (pre-existing parallel-flake
# class). Without a cap, one hang blocks the run. The tests that build their
# own corpus run many times slower unoptimized or under a sanitizer, so those
# builds get a wider cap: a working test must not read as a hang.
set(LCI_TEST_TIMEOUT_SECONDS 60)
if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR CMAKE_CXX_FLAGS MATCHES "-fsanitize=")
    set(LCI_TEST_TIMEOUT_SECONDS 300)
endif()

include(GoogleTest)
# Listing the tests runs the binary at build time, by default under a 5 s
# limit. An ASan build of lci_tests on a loaded CI runner took longer, and the
# link step failed with "Process terminated due to timeout".
set(LCI_TEST_DISCOVERY_TIMEOUT 120)
gtest_discover_tests(lci_tests
    DISCOVERY_TIMEOUT ${LCI_TEST_DISCOVERY_TIMEOUT}
    PROPERTIES
        LABELS "unit"
        TIMEOUT ${LCI_TEST_TIMEOUT_SECONDS}
)

# ---------------------------------------------------------------------------
# This file replaces operator new to count allocations. The static tcmalloc
# defines operator new too, so with tcmalloc the file is a program of its own.
# ---------------------------------------------------------------------------
if(LCI_TCMALLOC_LIB)
    add_executable(lci_allocation_tests list_symbols_scaling_test.cpp)
    target_include_directories(lci_allocation_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/helpers"
    )
    target_link_libraries(lci_allocation_tests PRIVATE
        lci_lib
        GTest::gtest_main
    )
    gtest_discover_tests(lci_allocation_tests
        DISCOVERY_TIMEOUT ${LCI_TEST_DISCOVERY_TIMEOUT}
        PROPERTIES
            LABELS "unit"
            TIMEOUT ${LCI_TEST_TIMEOUT_SECONDS}
    )
else()
    target_sources(lci_tests PRIVATE list_symbols_scaling_test.cpp)
endif()

# ---------------------------------------------------------------------------
# Test helpers infrastructure tests
# ---------------------------------------------------------------------------
add_executable(lci_helpers_tests
    helpers/test_helpers_test.cpp
)
target_include_directories(lci_helpers_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_BINARY_DIR}/generated"
    "${CMAKE_CURRENT_SOURCE_DIR}/helpers"
)
target_link_libraries(lci_helpers_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(lci_helpers_tests
    DISCOVERY_TIMEOUT ${LCI_TEST_DISCOVERY_TIMEOUT}
    PROPERTIES LABELS "infrastructure"
)

# ---------------------------------------------------------------------------
# Memory soak test
# ---------------------------------------------------------------------------
# Drives the in-process MCP engine through repeated reindex+query cycles and
# asserts RSS plateaus. Complements the sanitizer preset: LSan only sees
# unreachable memory at exit; this catches reachable unbounded growth — the
# failure mode that matters for a long-running server. RUN_SERIAL because RSS
# is a whole-process measurement and sibling tests under -j add noise.
# Linux-only: the measurement reads /proc/self/status (the test SKIPs where
# that is absent, and the file does not compile on Windows at all).
if(NOT WIN32)
add_executable(lci_soak_tests
    soak/soak_memory_test.cpp
)
target_include_directories(lci_soak_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_BINARY_DIR}/generated"
)
target_link_libraries(lci_soak_tests PRIVATE
    lci_lib
    GTest::gtest_main
)
add_test(NAME lci_memory_soak COMMAND lci_soak_tests)
set_tests_properties(lci_memory_soak PROPERTIES
    LABELS "soak"
    TIMEOUT 900
    RUN_SERIAL TRUE)
endif()

# ---------------------------------------------------------------------------
# What the files that once took gigabytes cost now, on generated ones. A
# program of its own: it reads the process's heap, with glibc's allocator.
# ---------------------------------------------------------------------------
if(NOT WIN32 AND NOT APPLE)
    add_executable(lci_index_defense_tests soak/index_defense_test.cpp)
    target_include_directories(lci_index_defense_tests PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${CMAKE_BINARY_DIR}/generated"
        "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(lci_index_defense_tests PRIVATE
        lci_lib
        GTest::gtest_main
    )
    gtest_discover_tests(lci_index_defense_tests
        DISCOVERY_TIMEOUT ${LCI_TEST_DISCOVERY_TIMEOUT}
        PROPERTIES
            LABELS "soak"
            TIMEOUT 600
    )
endif()

# ---------------------------------------------------------------------------
# The statewalk driver of the race models (models/README.md). Not a CTest test:
# testwalk's scenarios tier runs it. Not on Windows, where that tier's other
# driver needs Unix sockets too.
# ---------------------------------------------------------------------------
if(NOT WIN32)
    add_executable(lci_model_driver
        model_driver/main.cpp
        model_driver/failed_build.cpp
        model_driver/flush_during_rewatch.cpp
        model_driver/half_written_index.cpp
    )
    target_include_directories(lci_model_driver PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${CMAKE_BINARY_DIR}/generated"
        "${CMAKE_CURRENT_SOURCE_DIR}/helpers"
    )
    target_link_libraries(lci_model_driver PRIVATE lci_lib)
    # Same allocator as the shipped binary, as for lci_tests.
    if(LCI_TCMALLOC_LIB)
        target_link_libraries(lci_model_driver PRIVATE "${LCI_TCMALLOC_LIB}")
    endif()
endif()

# ---------------------------------------------------------------------------
# Index-size smoke tests (large long-tail repos across languages)
# ---------------------------------------------------------------------------
# Indexes real oversized repos (next.js, dotnet/runtime, kubernetes, ...)
# with default config and asserts RSS growth stays under a hard ceiling —
# the 26 GB / crashed-host incident class. Pass-by-skip when the corpora
# are not fetched (scripts/fetch-smoke-corpora.sh); local runs only, like
# the real-project suites. One ctest entry, and so one process, per corpus: in
# one process each corpus's RSS baseline held what the one before had left.
# RUN_SERIAL: each takes several GB.
add_executable(lci_index_size_smoke
    soak/index_size_smoke_test.cpp
)
target_include_directories(lci_index_size_smoke PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_BINARY_DIR}/generated"
)
target_compile_definitions(lci_index_size_smoke PRIVATE
    LCI_PROJECT_ROOT="${CMAKE_SOURCE_DIR}"
)
target_link_libraries(lci_index_size_smoke PRIVATE
    lci_lib
    GTest::gtest_main
)
gtest_discover_tests(lci_index_size_smoke
    DISCOVERY_TIMEOUT ${LCI_TEST_DISCOVERY_TIMEOUT}
    PROPERTIES
        LABELS "soak"
        TIMEOUT 3600
        RUN_SERIAL TRUE
)

# The integration + real-project suites and the parity runner spawn child
# processes via fork/exec (tests/parity/runner/modes/*.cpp, child_guard.h) and
# only ever run on the Linux CI legs. They are gated to Linux: Windows has no
# fork/exec port, and on macOS they are never executed (the macOS leg runs only
# the unit suite) so compiling the un-run, not-yet-ported runner there buys
# nothing — and it trips libc++'s stricter transitive includes. The enforced
# Windows/macOS green bar is the unit suite (lci_tests) plus spec_diff tests.
# A runner port to Windows/macOS is tracked as a deferred follow-up.
if(NOT WIN32 AND NOT APPLE)

# ---------------------------------------------------------------------------
# Integration tests (non-real-project)
# ---------------------------------------------------------------------------
add_executable(lci_integration_tests
    integration/pipeline_integration_test.cpp
    integration/search_parity_test.cpp
    integration/server_lifecycle_test.cpp
    integration/mcp_tools_integration_test.cpp
    integration/spec_runner.cpp
    integration/spec_migration_test.cpp
)
target_include_directories(lci_integration_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_BINARY_DIR}/generated"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(lci_integration_tests PRIVATE
    lci_lib
    lci_parity_runner_lib
    spec_diff
    GTest::gtest_main
)
if(LCI_TCMALLOC_LIB)
    target_link_libraries(lci_integration_tests PRIVATE "${LCI_TCMALLOC_LIB}")
endif()

# All integration spec_runner tests bundled into one ctest entry.
# Spec descriptors in http / mcp / cli modes spawn lci server children
# on /tmp/lci-<hash(corpus)>.sock — two parallel tests on the same
# corpus race on bind+connect, producing flaky golden-mismatch and
# wait_for_ready timeouts. Per-test ctest entries with RESOURCE_LOCK
# didn't fully serialize on this scheduler, and a per-test corpus
# symlink scheme broke the path-substitution layer in goldens. The
# bundle pattern matches lci_real_project_suite — single binary
# invocation, gtest reports its own pass/fail per case, ctest sees
# one exit code.
add_test(NAME lci_integration_suite
         COMMAND lci_integration_tests)
set_tests_properties(lci_integration_suite PROPERTIES
    LABELS "integration"
    ENVIRONMENT "LCI_CPP=$<TARGET_FILE:lci>;PARITY_CORPORA=${CMAKE_CURRENT_SOURCE_DIR}/parity/corpora"
    TIMEOUT 600
    # Spawns lci server children on per-corpus sockets. Without isolation it
    # races the parity suite's server spawns under -j (socket bind/connect
    # contention + subprocess pile-up), producing flaky golden-mismatch and
    # wait_for_ready timeouts. RUN_SERIAL runs it when no other test is
    # active, removing the cross-suite contention.
    RUN_SERIAL TRUE
)

# ---------------------------------------------------------------------------
# Real-project tests (bundled into one binary, run as ONE ctest entry so
# the in-process setup_real_project cache amortizes indexing across all
# TEST_F cases on the same corpus). Cuts integration wall by ~5× on the
# real-project subset (165s separate-process → 17s bundled).
# ---------------------------------------------------------------------------
add_executable(lci_real_project_tests
    integration/real_project_integration_test.cpp
    integration/real_project_analysis_test.cpp
    integration/real_project_context_test.cpp
    integration/real_project_phrase_test.cpp
    integration/real_project_performance_test.cpp
    integration/real_project_side_effects_test.cpp
    integration/real_project_typescript_test.cpp
    integration/real_project_feature_audit_test.cpp
    integration/real_project_languages_test.cpp
    integration/spec_runner.cpp
)
target_include_directories(lci_real_project_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_BINARY_DIR}/generated"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(lci_real_project_tests PRIVATE
    lci_lib
    lci_parity_runner_lib
    spec_diff
    GTest::gtest_main
)

add_test(NAME lci_real_project_suite
         COMMAND lci_real_project_tests)
set_tests_properties(lci_real_project_suite PROPERTIES
    LABELS "integration"
    ENVIRONMENT "LCI_CPP=$<TARGET_FILE:lci>;PARITY_CORPORA=${CMAKE_CURRENT_SOURCE_DIR}/parity/corpora"
    # 600s for the whole bundled suite; cache makes per-test cost near
    # zero after the first indexed corpus, so this is generous.
    TIMEOUT 600
    # Same rationale as lci_integration_suite: spawns lci server children;
    # serialize against other tests to avoid socket/subprocess contention.
    RUN_SERIAL TRUE
)

# docs/REFERENCE.md and the examples in docs/I-WANT-TO.md against what lci says.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME docs_match_the_program
    COMMAND Python3::Interpreter ${CMAKE_SOURCE_DIR}/scripts/docs_check.py
        --lci $<TARGET_FILE:lci>)
set_tests_properties(docs_match_the_program PROPERTIES
    LABELS "integration"
    TIMEOUT 300)

add_test(NAME tail_bundle_isolation_contract
    COMMAND ${CMAKE_COMMAND}
        -DCTEST_FILE=${CMAKE_CURRENT_BINARY_DIR}/CTestTestfile.cmake
        -P ${CMAKE_CURRENT_SOURCE_DIR}/helpers/tail_isolation_test.cmake)
set_tests_properties(tail_bundle_isolation_contract PROPERTIES
    LABELS "infrastructure")

# Discrimination fixtures for the contract above: proves the gate rejects the
# cross-call false pass and tolerates both CTest quoting forms.
add_test(NAME tail_bundle_isolation_selftest
    COMMAND ${CMAKE_COMMAND}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/helpers/tail_isolation_selftest.cmake)
set_tests_properties(tail_bundle_isolation_selftest PROPERTIES
    LABELS "infrastructure")

endif() # NOT WIN32 AND NOT APPLE

# ---------------------------------------------------------------------------
# Benchmark suite (indexing, search, trigram, parser, semantic)
# ---------------------------------------------------------------------------
# Gated to Linux: the benchmarks only ever run on the Linux self-hosted runner
# (the `benchmarks` CI job), and the sources use std::regex flag spellings
# (std::regex::multiline) that MSVC rejects and that are not worth validating on
# libc++ either. No Windows/macOS benchmark runner exists, so building them off
# Linux buys nothing.
if(NOT WIN32 AND NOT APPLE)
    add_executable(lci_benchmarks
        benchmarks/benchmark_main.cpp
        benchmarks/real_project_benchmarks.cpp
        benchmarks/real_project_advanced_benchmarks.cpp
    )
    target_include_directories(lci_benchmarks PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${CMAKE_BINARY_DIR}/generated"
        "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(lci_benchmarks PRIVATE
        lci_lib
        benchmark::benchmark
        benchmark::benchmark_main
    )

    # CTest labels for benchmarks (run separately from unit tests)
    add_test(NAME lci_benchmarks COMMAND lci_benchmarks --benchmark_min_time=0.01s)
    set_tests_properties(lci_benchmarks PROPERTIES
        LABELS "benchmark"
        # MasterIndex uses its own worker pool and this process peaks above
        # 2 GiB.  Letting CTest overlap it with another bundled suite turns
        # host contention into 2x wall-time variance.
        RUN_SERIAL TRUE)
endif() # NOT WIN32 AND NOT APPLE

# ---------------------------------------------------------------------------
# Fuzz targets (Clang libFuzzer only)
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND LCI_ENABLE_FUZZING)
    # ASan/UBSan + SanitizerCoverage are applied build-wide by the `fuzz` preset
    # (CMAKE_CXX_FLAGS=-fsanitize=address,undefined,fuzzer-no-link) so that
    # lci_lib and every vendored dep (abseil, re2, ...) are instrumented
    # uniformly. That uniformity is required: mixing ASan-instrumented fuzz TUs
    # with a non-instrumented abseil trips abseil's container poisoning and
    # aborts with "CHECK failed: AddrIsInMem" the moment a flat_hash_map is
    # built (e.g. in Config()). Here the fuzz executables only add the libFuzzer
    # driver itself at link time; `fuzzer` must be a list element, not part of a
    # space-joined string, or clang folds it into one bad -fsanitize= value.
    set(FUZZ_LINK_FLAGS -fsanitize=fuzzer)

    # One recipe per target: include dirs (public headers + generated config),
    # link lci_lib, add the fuzzer driver, and the project warning flags. The
    # fuzz sources under fuzz/ share fuzz_fixture.h via "" include (compiler
    # searches the including file's dir first), so no extra include path needed.
    function(lci_add_fuzz_target name)
        add_executable(${name} fuzz/${name}.cpp)
        target_include_directories(${name} PRIVATE
            "${CMAKE_SOURCE_DIR}/include"
            "${CMAKE_BINARY_DIR}/generated"
        )
        target_link_libraries(${name} PRIVATE lci_lib)
        target_compile_options(${name} PRIVATE ${LCI_WARNING_FLAGS})
        target_link_options(${name} PRIVATE ${FUZZ_LINK_FLAGS})
    endfunction()

    # Narrow pure-logic targets (trigram, search-input) plus the four
    # complex-surface targets: the tree-sitter extraction engine, the full MCP
    # stdio/JSON-RPC boundary (all 14 tools + the unknown-param guard), the
    # find_files matcher, and the get_context id-codec / call-hierarchy path.
    set(LCI_FUZZ_TARGETS
        fuzz_trigram_extract
        fuzz_search_input
        fuzz_symbol_extract
        fuzz_mcp_dispatch
        fuzz_find_files
        fuzz_get_context
        fuzz_config_kdl
        fuzz_query_parser)
    foreach(_ft IN LISTS LCI_FUZZ_TARGETS)
        lci_add_fuzz_target(${_ft})
    endforeach()

    # Register each target as a bounded ctest "smoke" run so the corpus is
    # actually exercised as a regression gate, not merely built — a non-zero
    # exit means a crash / ASan / UBSan finding. libFuzzer writes new inputs to
    # its first positional (corpus) arg, so point it at a throwaway dir under
    # the build tree and pass any committed seeds as a second, read-only input
    # dir; the checked-in seeds are never mutated. Short budget keeps CI fast;
    # deep runs use the same binary with a larger -max_total_time by hand.
    if(BUILD_TESTING)
        foreach(_ft IN LISTS LCI_FUZZ_TARGETS)
            set(_work "${CMAKE_CURRENT_BINARY_DIR}/fuzz_corpus/${_ft}")
            file(MAKE_DIRECTORY "${_work}")
            set(_positional "${_work}")
            set(_seed "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/${_ft}")
            if(EXISTS "${_seed}")
                list(APPEND _positional "${_seed}")
            endif()
            add_test(NAME ${_ft}_smoke
                COMMAND ${_ft} -runs=5000 -max_total_time=25 -timeout=10
                        -rss_limit_mb=4096 ${_positional})
            # detect_leaks=1: per-iteration leaks on the untrusted-input
            # surface are exactly what fuzzing should catch; the harness's
            # process-lifetime index is reachable via statics, so LSan does
            # not flag it.
            set_tests_properties(${_ft}_smoke PROPERTIES
                LABELS "fuzz"
                TIMEOUT 120
                ENVIRONMENT "ASAN_OPTIONS=detect_leaks=1")
        endforeach()
    endif()
endif()

# Project warning flags applied per-test-target (matches src/CMakeLists.txt
# rationale: keep -Werror out of FetchContent vendored libs). Fuzz targets get
# the warning flags inside lci_add_fuzz_target above.
foreach(_t IN ITEMS lci_tests lci_allocation_tests lci_helpers_tests lci_integration_tests lci_benchmarks lci_model_driver)
    if(TARGET ${_t})
        target_compile_options(${_t} PRIVATE ${LCI_WARNING_FLAGS})
    endif()
endforeach()

# ---------------------------------------------------------------------------
# Copy fixture files to build directory for runtime access
# ---------------------------------------------------------------------------
file(COPY "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/"
    DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/fixtures/"
)

# Reusable test-side libraries (consumed by parity harness AND future
# integration gtests). Must be added BEFORE tests/parity so the parity
# build can link the spec_diff target.
add_subdirectory(lib/spec_diff)
# Parity runner is Linux-only (fork/exec; run only on the Linux CI legs).
if(NOT WIN32 AND NOT APPLE)
    add_subdirectory(parity)
endif()
