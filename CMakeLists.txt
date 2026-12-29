cmake_minimum_required(VERSION 3.27)

# Use ccache as the compiler launcher when it is installed — automatic for
# local dev builds, a no-op where absent. Must be set before project()/
# enable_language. `NOT DEFINED` respects an explicit -DCMAKE_CXX_COMPILER_LAUNCHER
# passed by CI, so this only fills the gap for developers.
if(NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(CCACHE_PROGRAM ccache)
    if(CCACHE_PROGRAM)
        # Another worktree of this repo compiles the same files at another path.
        # BASEDIR hashes paths below this tree as relative ones and NOHASHDIR
        # leaves the build directory out, so its results are found again. ccache
        # caches users of a precompiled header only with this sloppiness, and
        # with -fpch-preprocess (below). They are set here and not in each
        # developer's ccache.conf, so that every worktree has the same keys.
        set(LCI_CCACHE_LAUNCHER "${CMAKE_COMMAND}" -E env
            CCACHE_SLOPPINESS=pch_defines,time_macros
            CCACHE_NOHASHDIR=1
            "CCACHE_BASEDIR=${CMAKE_SOURCE_DIR}"
            "${CCACHE_PROGRAM}")
        set(CMAKE_C_COMPILER_LAUNCHER ${LCI_CCACHE_LAUNCHER})
        set(CMAKE_CXX_COMPILER_LAUNCHER ${LCI_CCACHE_LAUNCHER})
        message(STATUS "lci: using ccache compiler launcher (${CCACHE_PROGRAM})")
    endif()
endif()

# The presets keep one FetchContent cache for each preset, shared by every checkout
# (~/.cache/lci-cpp-deps/<preset>). A dependency's *-subbuild directory keeps the
# generator that filled it, so a tree with another generator fails to configure
# against it. Such a tree gets a directory of its own; Makefile trees, and a base
# directory given by hand, stay where they are.
if(FETCHCONTENT_BASE_DIR MATCHES "/\\.cache/lci-cpp-deps/[^/]+$"
   AND NOT CMAKE_GENERATOR STREQUAL "Unix Makefiles")
    string(MAKE_C_IDENTIFIER "${CMAKE_GENERATOR}" _lci_generator_key)
    string(TOLOWER "${_lci_generator_key}" _lci_generator_key)
    set(FETCHCONTENT_BASE_DIR "${FETCHCONTENT_BASE_DIR}-${_lci_generator_key}")
endif()

# The version has one source, the v* git tag: release CI and the fleet deploy pass
# -DLCI_VERSION=<x.y.z> from the pushed tag, and any other build reads the newest tag
# reachable from HEAD. A tree with no tags in reach (shallow CI checkout, source
# tarball) reports 0.0.0 rather than a number that describes some other commit.
if(NOT DEFINED LCI_VERSION)
    set(LCI_VERSION "0.0.0")
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" describe --tags --match "v[0-9]*" --abbrev=0
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            OUTPUT_VARIABLE LCI_NEAREST_TAG
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE LCI_NEAREST_TAG_RESULT)
        if(LCI_NEAREST_TAG_RESULT EQUAL 0)
            string(REGEX REPLACE "^v" "" LCI_VERSION "${LCI_NEAREST_TAG}")
        endif()
    endif()
    message(STATUS "lci version ${LCI_VERSION} (from git tags; -DLCI_VERSION overrides)")
endif()

# The oldest macOS a build runs on. Without it the binary takes the build machine's
# version and refuses to start on anything older. It has to be set before project().
# -DCMAKE_OSX_DEPLOYMENT_TARGET or MACOSX_DEPLOYMENT_TARGET overrides it.
if(NOT DEFINED ENV{MACOSX_DEPLOYMENT_TARGET})
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS version")
endif()

project(lci
    VERSION ${LCI_VERSION}
    DESCRIPTION "Lightning Code Index - fast semantic code search"
    LANGUAGES C CXX
)

# The compiler's half of the shared cache keys above. A cached object may come
# from another worktree, so none may hold its own tree's path.
if(LCI_CCACHE_LAUNCHER AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}=."
                        "$<$<COMPILE_LANGUAGE:CXX>:-fpch-preprocess>")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# macOS universal binary support (arm64 + x86_64)
option(LCI_UNIVERSAL_BINARY "Build macOS universal binary (arm64 + x86_64)" OFF)
if(LCI_UNIVERSAL_BINARY AND APPLE)
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "macOS architectures" FORCE)
endif()

# Compiler detection and warning flag list.
#
# Flags live in LCI_WARNING_FLAGS and are applied PER-TARGET in src/ and tests/,
# NOT at directory scope. Directory-scope add_compile_options propagates into
# FetchContent vendored libraries (tree-sitter, re2, abseil, nlohmann_json_schema_validator,
# etc.) which have their own warning hygiene policies — combining -Werror with
# their existing warnings tanks the build for reasons orthogonal to our code.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS "13.0")
        message(FATAL_ERROR "GCC 13+ required, found ${CMAKE_CXX_COMPILER_VERSION}")
    endif()
    # -Wno-unused-{parameter,function} on purpose: stubs / deferred-handler
    # surfaces are tracked in Dart with explicit follow-up tasks (Karpathy rule
    # 6 — surface signal, don't silence). Compile-time noise on those interferes
    # with -Werror gating on the warnings that DO catch real bugs.
    set(LCI_WARNING_FLAGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                          -Wno-unused-parameter -Wno-unused-function)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    # Apple Clang uses its own version numbering (e.g. 15.x ships with C++20 support)
    # -Wno-unused-{parameter,function} on purpose: stubs / deferred-handler
    # surfaces are tracked in Dart with explicit follow-up tasks (Karpathy rule
    # 6 — surface signal, don't silence). Compile-time noise on those interferes
    # with -Werror gating on the warnings that DO catch real bugs.
    set(LCI_WARNING_FLAGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                          -Wno-unused-parameter -Wno-unused-function)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS "17.0")
        message(FATAL_ERROR "Clang 17+ required, found ${CMAKE_CXX_COMPILER_VERSION}")
    endif()
    # -Wno-unused-{parameter,function} on purpose: stubs / deferred-handler
    # surfaces are tracked in Dart with explicit follow-up tasks (Karpathy rule
    # 6 — surface signal, don't silence). Compile-time noise on those interferes
    # with -Werror gating on the warnings that DO catch real bugs.
    set(LCI_WARNING_FLAGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                          -Wno-unused-parameter -Wno-unused-function)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    # /wd4100 = unused parameter, /wd4505 = unused static function (match the
    # -Wno-unused-{parameter,function} rationale on GCC/Clang).
    set(LCI_WARNING_FLAGS /W4 /permissive- /wd4100 /wd4505)
    # windows.h defines min/max macros that break std::numeric_limits<T>::max()
    # and friends with C2589 wherever a TU transitively includes it (httplib,
    # efsw). Kill them globally instead of parenthesizing call sites one by one.
    add_compile_definitions(NOMINMAX)
    # Bare windows.h also pulls the LEGACY winsock.h; any TU that later
    # reaches winsock2.h (httplib) then dies on sockaddr redefinition
    # (C2011 in ws2def.h). Lean-and-mean drops winsock.h globally so
    # include order stops mattering.
    add_compile_definitions(WIN32_LEAN_AND_MEAN)
endif()

option(LCI_WARNINGS_AS_ERRORS "Treat warnings as errors (for CI)" OFF)
if(LCI_WARNINGS_AS_ERRORS)
    if(MSVC)
        list(APPEND LCI_WARNING_FLAGS /WX)
    else()
        list(APPEND LCI_WARNING_FLAGS -Werror)
    endif()
endif()

# Prefer a fast linker (mold > lld) when installed — the link of `lci` and the
# monolithic `lci_tests` (links all deps + ~1700 tests) is a real slice of
# build time, more so with debug info. Linux/ELF only: mold targets ELF (no
# Mach-O), and Apple's default ld64 is fine, so don't override the linker on
# macOS. No-op if neither is present.
if(NOT MSVC AND NOT APPLE)
    find_program(MOLD_LINKER mold)
    find_program(LLD_LINKER ld.lld)
    if(MOLD_LINKER)
        add_link_options(-fuse-ld=mold)
        message(STATUS "lci: using mold linker (${MOLD_LINKER})")
    elseif(LLD_LINKER)
        add_link_options(-fuse-ld=lld)
        message(STATUS "lci: using lld linker")
    endif()
endif()

# Version header generation
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/lci/version.h"
    @ONLY
)

# MCP JSON Schema embedding — schemas live as plain .json under share/lci/mcp-schemas/
# (human-reviewable, single source of truth) and are embedded into generated headers
# as C++ raw string literals so the binary has no runtime FS lookup. Mirrors Go's
# go:embed pattern. To add a schema: drop file in share/lci/mcp-schemas/, append to
# LCI_MCP_SCHEMAS, include the generated header (#include <lci/mcp/schemas/<name>.h>).
set(LCI_MCP_SCHEMAS search)
foreach(_schema IN LISTS LCI_MCP_SCHEMAS)
    set(_src "${CMAKE_CURRENT_SOURCE_DIR}/share/lci/mcp-schemas/${_schema}.json")
    set(_dst "${CMAKE_CURRENT_BINARY_DIR}/generated/lci/mcp/schemas/${_schema}.h")
    # Embedding happens at configure time; without this dependency, editing
    # the .json silently keeps the stale generated header until the next
    # manual reconfigure.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_src}")
    file(READ "${_src}" _schema_text)
    # Guard: raw string literal terminator R"LCI(...)LCI" — pick a delimiter no schema uses.
    string(TOUPPER "${_schema}" _schema_up)
    file(CONFIGURE
        OUTPUT "${_dst}"
        CONTENT "// Auto-generated from share/lci/mcp-schemas/${_schema}.json — DO NOT EDIT.\n// Edit the .json source; CMake regenerates on configure.\n#pragma once\nnamespace lci { namespace mcp { namespace schemas {\nconstexpr const char* k${_schema_up}_SCHEMA = R\"LCISCHEMA(${_schema_text})LCISCHEMA\";\n}}}\n"
        @ONLY
    )
endforeach()

# Framework entry-signature registry — JSON data (content, not config) under
# share/lci/, embedded like the MCP schemas so the binary needs no runtime
# file lookup.
set(_fwsig_src "${CMAKE_CURRENT_SOURCE_DIR}/share/lci/framework-entry-signatures.json")
set(_fwsig_dst "${CMAKE_CURRENT_BINARY_DIR}/generated/lci/analysis/framework_signatures_data.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_fwsig_src}")
file(READ "${_fwsig_src}" _fwsig_text)
file(CONFIGURE
    OUTPUT "${_fwsig_dst}"
    CONTENT "// Auto-generated from share/lci/framework-entry-signatures.json — DO NOT EDIT.\n#pragma once\nnamespace lci::analysis {\ninline constexpr const char* kFrameworkEntrySignaturesJson = R\"LCIFWSIG(${_fwsig_text})LCIFWSIG\";\n}  // namespace lci::analysis\n"
    @ONLY
)

# English word list embedding — SCOWL-derived list under src/analysis/data/
# (see the README there for provenance). Same go:embed pattern as the MCP
# schemas, but chunked: MSVC caps one string literal at 64KB, so the ~860KB
# list is emitted as an array of raw literals split on line boundaries.
set(_words_src "${CMAKE_CURRENT_SOURCE_DIR}/src/analysis/data/scowl_english_words.txt")
set(_words_dst "${CMAKE_CURRENT_BINARY_DIR}/generated/lci/analysis/english_words_data.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_words_src}")
if("${_words_src}" IS_NEWER_THAN "${_words_dst}")
    file(STRINGS "${_words_src}" _word_lines)
    list(LENGTH _word_lines _n_words)
    # MSVC's per-literal cap is 16380 bytes (C2026 "string too big"), not the
    # 64KB total-after-concatenation limit; ~1500 lines ≈ 14KB stays under it.
    set(_chunk_size 1200)
    set(_chunks "")
    set(_i 0)
    while(_i LESS _n_words)
        math(EXPR _end "${_i} + ${_chunk_size} - 1")
        if(_end GREATER_EQUAL _n_words)
            math(EXPR _end "${_n_words} - 1")
        endif()
        list(SUBLIST _word_lines ${_i} ${_chunk_size} _chunk_lines)
        list(JOIN _chunk_lines "\n" _chunk_text)
        # Emit the literal WITH its byte length: string_view{lit} runs a
        # constexpr strlen per literal, and ~660KB of that blows clang's
        # default -fconstexpr-steps budget (gcc/MSVC were fine).
        string(LENGTH "${_chunk_text}\n" _chunk_len)
        string(APPEND _chunks
               "std::string_view{R\"LCIWORDS(${_chunk_text}\n)LCIWORDS\", ${_chunk_len}},\n")
        math(EXPR _i "${_end} + 1")
    endwhile()
    file(CONFIGURE
        OUTPUT "${_words_dst}"
        CONTENT "// Auto-generated from src/analysis/data/scowl_english_words.txt — DO NOT EDIT.\n#pragma once\n#include <string_view>\nnamespace lci::analysis {\ninline constexpr std::string_view kEnglishWordChunks[] = {\n${_chunks}};\ninline constexpr int kEnglishWordCount = ${_n_words};\n}  // namespace lci::analysis\n"
        @ONLY
    )
endif()

# Dependencies via vcpkg (preferred) or FetchContent (fallback)
include(FetchContent)

# Force vendored FetchContent dependencies to build static so the released
# binary is self-contained (the CPack tarball ships only bin/lci). On a fresh
# CI configure efsw and json-schema-validator otherwise build as shared
# libraries, and the packaged binary then fails at runtime with a missing
# libefsw.so / libnlohmann_json_schema_validator.so.2. Local builds already
# cache this OFF; pin it explicitly so CI matches.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build vendored dependencies static" FORCE)

# CMake 4 removed compatibility with cmake_minimum_required(VERSION <3.5), and
# vendored dependencies still declare it (xxHash 0.8.2's cmake_unofficial is the
# first to hard-error). Configure then fails outright on a CMake 4 host while a
# CMake 3.x host builds fine — the whole failure is invisible until someone
# builds on a newer box. Give the vendored subprojects the 3.5 policy floor;
# this project keeps its own 3.27 minimum declared above.
if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.0)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING
        "Policy floor for vendored dependencies that predate CMake 4")
endif()

# Keep dependency resolution out of conda/mamba prefixes.
#
# A conda install on PATH makes CMake search its prefix, and one hit is enough
# to poison the whole build: find_package(nlohmann_json CONFIG) resolves to
# $CONDA/share/cmake/nlohmann_json, and that imported target then injects
# $CONDA/include ahead of every vendored header directory. Conda ships its own
# GoogleTest there, so the test TUs compile against conda's older
# MakeAndRegisterTestInfo(const char*, ...) while linking the vendored
# v1.15.2 archive that exports MakeAndRegisterTestInfo(std::string, ...) —
# lci_tests fails to link with undefined symbols that are demonstrably present
# in libgtest.a, which reads as a corrupt toolchain rather than a mismatch.
# Observed on beagle-ab2, which has two conda installs on PATH.
#
# `conda-meta` is the marker every conda prefix carries, so this finds them
# without hardcoding install locations. Set LCI_ALLOW_CONDA_PREFIXES=ON to opt
# back in (e.g. a build that deliberately targets a conda environment).
option(LCI_ALLOW_CONDA_PREFIXES
       "Allow find_package to resolve dependencies from conda prefixes" OFF)
if(NOT LCI_ALLOW_CONDA_PREFIXES)
    string(REPLACE ":" ";" _lci_path_dirs "$ENV{PATH}")
    foreach(_lci_dir IN LISTS _lci_path_dirs)
        get_filename_component(_lci_prefix "${_lci_dir}" DIRECTORY)
        if(_lci_prefix AND IS_DIRECTORY "${_lci_prefix}/conda-meta")
            list(APPEND CMAKE_IGNORE_PREFIX_PATH "${_lci_prefix}")
        endif()
    endforeach()
    if(CMAKE_IGNORE_PREFIX_PATH)
        list(REMOVE_DUPLICATES CMAKE_IGNORE_PREFIX_PATH)
        message(STATUS "Ignoring conda prefixes: ${CMAKE_IGNORE_PREFIX_PATH}")
    endif()
    unset(_lci_path_dirs)
    unset(_lci_dir)
    unset(_lci_prefix)
endif()

find_package(nlohmann_json CONFIG QUIET)
if(NOT nlohmann_json_FOUND)
    FetchContent_Declare(nlohmann_json
    SYSTEM
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG v3.11.3
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(nlohmann_json)
endif()

find_package(CLI11 CONFIG QUIET)
if(NOT CLI11_FOUND)
    FetchContent_Declare(cli11
    SYSTEM
        GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
        GIT_TAG v2.4.2
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(cli11)
endif()

find_package(httplib CONFIG QUIET)
if(NOT httplib_FOUND)
    FetchContent_Declare(httplib
    SYSTEM
        GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
        GIT_TAG v0.46.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(httplib)
endif()

# Raise the listen backlog from httplib's default of 5. The IndexServer accepts
# bursts of concurrent local clients (CLI fan-out, tests); a backlog of 5 drops
# connections under an 8+-connection burst (ECONNREFUSED -> intermittent
# ServerTest.ConcurrentRequests failures). 128 matches typical SOMAXCONN.
if(TARGET httplib)
    target_compile_definitions(httplib INTERFACE CPPHTTPLIB_LISTEN_BACKLOG=128)
elseif(TARGET httplib::httplib)
    target_compile_definitions(httplib::httplib INTERFACE CPPHTTPLIB_LISTEN_BACKLOG=128)
endif()

# httplib sends without MSG_NOSIGNAL and ignores SIGPIPE only once a Server
# exists. In a process that is only a client (`lci mcp`, the CLI), a server that
# closes during a send would end the process instead of failing the request.
# macOS has no such flag: open_connection() in src/server/client.cpp sets
# SO_NOSIGPIPE there.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(TARGET httplib)
        target_compile_definitions(httplib INTERFACE CPPHTTPLIB_SEND_FLAGS=MSG_NOSIGNAL)
    elseif(TARGET httplib::httplib)
        target_compile_definitions(httplib::httplib INTERFACE CPPHTTPLIB_SEND_FLAGS=MSG_NOSIGNAL)
    endif()
endif()

find_package(xxHash CONFIG QUIET)
if(NOT xxHash_FOUND)
    FetchContent_Declare(xxhash
    SYSTEM
        GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git
        GIT_TAG v0.8.2
        GIT_SHALLOW TRUE
        SOURCE_SUBDIR cmake_unofficial
    )
    FetchContent_MakeAvailable(xxhash)
endif()

find_package(absl CONFIG QUIET)
if(NOT absl_FOUND)
    set(ABSL_PROPAGATE_CXX_STD ON)
    set(ABSL_BUILD_TESTING OFF)
    FetchContent_Declare(abseil-cpp
    SYSTEM
        GIT_REPOSITORY https://github.com/abseil/abseil-cpp.git
        GIT_TAG 20240722.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(abseil-cpp)
endif()

# efsw — cross-platform file watcher (Linux inotify / macOS FSEvents / Windows ReadDirectoryChangesW)
# License: MIT. Replaces hand-rolled per-platform watcher in src/indexing/watcher.cpp.
# 1.7 at least: older ones drop the system's overflow message.
find_package(efsw 1.7 CONFIG QUIET)
if(NOT efsw_FOUND)
    set(VERBOSE OFF CACHE BOOL "" FORCE)
    set(BUILD_TEST_APP OFF CACHE BOOL "" FORCE)
    # The version is part of the folder's name. Dependency folders are kept between
    # builds, and those of 1.4.1 hold a patch we applied then: git cannot move them
    # to another version ("Failed to unstash changes"), and every configure fails.
    set(LCI_EFSW_VERSION 1.7.5)
    FetchContent_Declare(efsw
    SYSTEM
        GIT_REPOSITORY https://github.com/SpartanJ/efsw.git
        GIT_TAG ${LCI_EFSW_VERSION}
        GIT_SHALLOW TRUE
        SOURCE_DIR ${FETCHCONTENT_BASE_DIR}/efsw-${LCI_EFSW_VERSION}-src
    )
    FetchContent_MakeAvailable(efsw)
endif()

# rapidfuzz-cpp — header-only SIMD-accelerated string similarity.
# License: MIT. Replaces hand-rolled Jaro-Winkler / Levenshtein / cosine
# in src/semantic/fuzzy_matcher.cpp. Matches the algorithm scale used by
# the rapidfuzz/Python ecosystem most users compare against.
find_package(rapidfuzz CONFIG QUIET)
if(NOT rapidfuzz_FOUND)
    FetchContent_Declare(rapidfuzz
    SYSTEM
        GIT_REPOSITORY https://github.com/rapidfuzz/rapidfuzz-cpp.git
        GIT_TAG v3.0.5
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(rapidfuzz)
endif()

# libstemmer (Snowball) — canonical Porter2 stemming algorithm.
# License: BSD-3-Clause. Replaces 449-LOC hand-port of Porter2 in
# src/semantic/stemmer.cpp. libstemmer == Go surgebase/porter2 fixture
# (29,417-word voc.txt/output.txt, used by both Snowball upstream and the
# surgebase Go test suite — see tests/data/porter2_fixture/).
#
# Karpathy: stemmer is on hot index/query path. Wrapper uses thread-local
# sb_stemmer (one per thread, reused across calls) + thread-local output
# buffer — zero alloc per token. See src/semantic/stemmer.cpp.
#
# Build mode: prefer vcpkg/system libstemmer; fall back to fetching the
# snowballstem/snowball-website libstemmer_c distribution and building an
# English-only static lib (avoid 30-language bloat). The distribution ships
# pre-generated C source so no Snowball compiler dependency is needed.
find_package(unofficial-libstemmer CONFIG QUIET)
if(unofficial-libstemmer_FOUND)
    # vcpkg target name
    set(LCI_LIBSTEMMER_TARGET unofficial::libstemmer::libstemmer)
elseif(EXISTS /usr/include/libstemmer.h)
    add_library(libstemmer_system INTERFACE)
    target_link_libraries(libstemmer_system INTERFACE stemmer)
    set(LCI_LIBSTEMMER_TARGET libstemmer_system)
else()
    FetchContent_Declare(libstemmer_c
    SYSTEM
        URL https://snowballstem.org/dist/libstemmer_c-2.2.0.tar.gz
        URL_HASH SHA256=b941d9fe9cf36b4e2f8d3873cd4d8b8775bd94867a1df8d8c001bb8b688377c3
    )
    FetchContent_MakeAvailable(libstemmer_c)
    # English-only build: runtime + UTF-8 English stemmer + custom thin
    # libstemmer_c.c that registers only english. Skips ~30 unused languages.
    set(LCI_LIBSTEMMER_SRC_DIR "${libstemmer_c_SOURCE_DIR}")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/libstemmer_english_only.c.in"
        "${CMAKE_CURRENT_BINARY_DIR}/generated/libstemmer_english_only.c"
        @ONLY
    )
    add_library(libstemmer_lci STATIC
        "${LCI_LIBSTEMMER_SRC_DIR}/runtime/api.c"
        "${LCI_LIBSTEMMER_SRC_DIR}/runtime/utilities.c"
        "${LCI_LIBSTEMMER_SRC_DIR}/src_c/stem_UTF_8_english.c"
        "${CMAKE_CURRENT_BINARY_DIR}/generated/libstemmer_english_only.c"
    )
    target_include_directories(libstemmer_lci PUBLIC
        "${LCI_LIBSTEMMER_SRC_DIR}/include"
    )
    target_include_directories(libstemmer_lci PRIVATE
        "${LCI_LIBSTEMMER_SRC_DIR}/runtime"
        "${LCI_LIBSTEMMER_SRC_DIR}"
    )
    # libstemmer C source predates strict warnings — silence to keep -Werror builds clean.
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        target_compile_options(libstemmer_lci PRIVATE
            -Wno-unused-parameter -Wno-unused-function
            -Wno-sign-compare -Wno-conversion -Wno-pedantic
        )
    endif()
    set(LCI_LIBSTEMMER_TARGET libstemmer_lci)
endif()

# re2 — Google's RE2 regex engine. License: BSD-3-Clause. Replaces std::regex
# in lci-cpp hot paths (regex_analyzer/engine, search.cpp regex_filter,
# semantic_annotator, vocabulary_analyzer, git/pattern_detector).
#
# Karpathy rule: std::regex is order-of-magnitude slower than RE2 on the search
# hot path. RE2 guarantees linear-time matching, has stable memory profile,
# and is reusable across threads when compiled once (immutable after ctor).
#
# Build mode: prefer vcpkg/system re2; fall back to FetchContent from the
# upstream Google repo at a pinned tag.
find_package(re2 CONFIG QUIET)
if(NOT re2_FOUND)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/AddRe2.cmake)
endif()

# nlohmann-json-schema-validator — JSON Schema draft-7/2019-09 validator built
# on nlohmann::json. License: MIT. Slated to replace hand-rolled MCP request
# validation (FIX-B). Dep wiring lives here; handler swap is a separate task.
find_package(nlohmann_json_schema_validator CONFIG QUIET)
if(NOT nlohmann_json_schema_validator_FOUND)
    set(JSON_VALIDATOR_INSTALL OFF CACHE BOOL "" FORCE)
    set(JSON_VALIDATOR_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(JSON_VALIDATOR_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(nlohmann_json_schema_validator
    SYSTEM
        GIT_REPOSITORY https://github.com/pboettch/json-schema-validator.git
        GIT_TAG 2.3.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(nlohmann_json_schema_validator)
endif()

# tree-sitter is a C library.
#
# Always build from FetchContent at a pinned tag (v0.24.6). System / vcpkg
# tree-sitter is unreliable across distros: the pinned CI vcpkg baseline
# (01f602195) ships a stripped-down api.h that forward-declares TSNode as
# an opaque type, which breaks every TU using TSNode by value. Pinning to
# the upstream tag keeps Go-parity and Karpathy-rule hot paths deterministic.
FetchContent_Declare(tree-sitter
    SYSTEM
    # v0.24.6, as an archive in a folder named after its commit, for the reasons in
    # cmake/TreeSitterGrammars.cmake.
    URL https://github.com/tree-sitter/tree-sitter/archive/21a517c423010811147b0b1aa1e7aedc39ce91aa.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE
    SOURCE_DIR ${FETCHCONTENT_BASE_DIR}/tree-sitter-21a517c42301-src
)
FetchContent_GetProperties(tree-sitter)
if(NOT tree-sitter_POPULATED)
    FetchContent_Populate(tree-sitter)
    add_library(tree-sitter STATIC
        "${tree-sitter_SOURCE_DIR}/lib/src/lib.c"
    )
    target_include_directories(tree-sitter PUBLIC
        "${tree-sitter_SOURCE_DIR}/lib/include"
    )
    target_include_directories(tree-sitter PRIVATE
        "${tree-sitter_SOURCE_DIR}/lib/src"
    )
endif()

# Tree-sitter language grammars (13 languages)
include(cmake/TreeSitterGrammars.cmake)
build_all_ts_grammars()

add_subdirectory(src)

enable_testing()
add_subdirectory(tests)

# The models tier (models/README.md): statewalk lifecycle models and the hand-written TLA+,
# checked with TLC and driven against this build. Not part of `ctest`: it needs statewalk and
# docker. `cmake --build <dir> --target models` runs it; LCI_MODELS_NEXT_BIN names a build with
# another version for the upgrade transitions.
set(LCI_MODELS_NEXT_BIN "" CACHE FILEPATH "A second lci build, for the models tier's upgrade steps")
set(_lci_models_args --lci $<TARGET_FILE:lci> --out ${CMAKE_BINARY_DIR}/models)
if(LCI_MODELS_NEXT_BIN)
    list(APPEND _lci_models_args --lci-next ${LCI_MODELS_NEXT_BIN})
endif()
add_custom_target(models
    COMMAND ${CMAKE_SOURCE_DIR}/models/run.sh ${_lci_models_args}
    DEPENDS lci
    USES_TERMINAL
    COMMENT "Checking lifecycle models and driving lci through them (models/run.sh)")

# ---------------------------------------------------------------------------
# CPack packaging (DEB, RPM, TGZ)
# ---------------------------------------------------------------------------
set(CPACK_PACKAGE_NAME "lci")
set(CPACK_PACKAGE_VENDOR "StandardBeagle")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Lightning Code Index - fast semantic code search for AI assistants")
set(CPACK_PACKAGE_VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
set(CPACK_PACKAGE_VERSION_MINOR ${PROJECT_VERSION_MINOR})
set(CPACK_PACKAGE_VERSION_PATCH ${PROJECT_VERSION_PATCH})
set(CPACK_PACKAGE_CONTACT "andy@standardbeagle.com")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
endif()
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/standardbeagle/lci-cpp")

install(TARGETS lci RUNTIME DESTINATION bin COMPONENT lci_runtime)

# FetchContent dependencies (httplib, absl, nlohmann, gtest, benchmark, etc.)
# unconditionally register their own install() rules. Restrict CPack to only
# the lci_runtime component so the package contains exactly bin/lci and no
# third-party headers or static libs. Both CPACK_COMPONENTS_ALL and the
# per-generator *_COMPONENT_INSTALL flags are required; the latter switches
# the generator out of "dump everything" mode.
set(CPACK_COMPONENTS_ALL lci_runtime)
set(CPACK_COMPONENT_LCI_RUNTIME_DESCRIPTION "Lightning Code Index binary")
set(CPACK_COMPONENTS_GROUPING ALL_COMPONENTS_IN_ONE)
set(CPACK_ARCHIVE_COMPONENT_INSTALL ON)
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_RPM_COMPONENT_INSTALL ON)

# Packages carry no symbol table. Linux only: MSVC keeps symbols in the PDB, and on
# macOS a strip after linking touches the code signature.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(CPACK_STRIP_FILES TRUE)
endif()

set(CPACK_GENERATOR "TGZ")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND CPACK_GENERATOR "DEB" "RPM")
endif()

# DEB-specific
set(CPACK_DEBIAN_PACKAGE_SECTION "devel")
# Declared from what the built binary links, because that differs by build: vcpkg
# links OpenSSL and zlib statically, FetchContent dynamically. The hand-kept list this
# replaces named them for every build and set a libc floor below the one the binary
# needs, so dpkg could install a package that then failed at startup.
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "amd64")

# RPM-specific
set(CPACK_RPM_PACKAGE_LICENSE "MIT")
set(CPACK_RPM_PACKAGE_GROUP "Development/Tools")

include(CPack)
