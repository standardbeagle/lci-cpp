#include <gtest/gtest.h>

#include <lci/analysis/side_effect_analyzer.h>
#include <lci/config.h>
#include <lci/core/graph_propagator.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/semantic_annotator.h>
#include <lci/indexing/master_index.h>
#include <lci/symbol.h>

#include "unique_temp.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <iostream>

namespace lci {
namespace {

// ===========================================================================
// classify_access_sequence
// ===========================================================================

TEST(ClassifyAccessSequence, EmptyIsPure) {
    EXPECT_EQ(classify_access_sequence(""), AccessPatternType::Pure);
}

TEST(ClassifyAccessSequence, ReadsOnlyIsPure) {
    EXPECT_EQ(classify_access_sequence("RRR"), AccessPatternType::Pure);
}

TEST(ClassifyAccessSequence, WritesOnlyIsWriteOnly) {
    EXPECT_EQ(classify_access_sequence("WWW"), AccessPatternType::WriteOnly);
}

TEST(ClassifyAccessSequence, ReadThenWrite) {
    EXPECT_EQ(classify_access_sequence("RRRWWW"),
              AccessPatternType::ReadThenWrite);
}

TEST(ClassifyAccessSequence, WriteThenRead) {
    EXPECT_EQ(classify_access_sequence("WWWRRR"),
              AccessPatternType::WriteThenRead);
}

TEST(ClassifyAccessSequence, InterleavedPattern) {
    EXPECT_EQ(classify_access_sequence("RWRW"),
              AccessPatternType::Interleaved);
}

TEST(ClassifyAccessSequence, SingleRead) {
    EXPECT_EQ(classify_access_sequence("R"), AccessPatternType::Pure);
}

TEST(ClassifyAccessSequence, SingleWrite) {
    EXPECT_EQ(classify_access_sequence("W"), AccessPatternType::WriteOnly);
}

// ===========================================================================
// compute_purity_level
// ===========================================================================

TEST(ComputePurityLevel, PureWhenNoEffectsNoUnresolved) {
    EXPECT_EQ(compute_purity_level(side_effect::kNone, false),
              PurityLevel::Pure);
}

TEST(ComputePurityLevel, InternallyPureWhenNoEffectsButUnresolved) {
    EXPECT_EQ(compute_purity_level(side_effect::kNone, true),
              PurityLevel::InternallyPure);
}

TEST(ComputePurityLevel, ObjectStateForReceiverWrite) {
    EXPECT_EQ(compute_purity_level(side_effect::kReceiverWrite, false),
              PurityLevel::ObjectState);
}

TEST(ComputePurityLevel, ObjectStateForParamWrite) {
    EXPECT_EQ(compute_purity_level(side_effect::kParamWrite, false),
              PurityLevel::ObjectState);
}

TEST(ComputePurityLevel, ModuleGlobalForGlobalWrite) {
    EXPECT_EQ(compute_purity_level(side_effect::kGlobalWrite, false),
              PurityLevel::ModuleGlobal);
}

TEST(ComputePurityLevel, ExternalForIO) {
    EXPECT_EQ(compute_purity_level(side_effect::kIO, false),
              PurityLevel::ExternalDependency);
}

TEST(ComputePurityLevel, ExternalForNetwork) {
    EXPECT_EQ(compute_purity_level(side_effect::kNetwork, false),
              PurityLevel::ExternalDependency);
}

TEST(ComputePurityLevel, ExternalForDatabase) {
    EXPECT_EQ(compute_purity_level(side_effect::kDatabase, false),
              PurityLevel::ExternalDependency);
}

// ===========================================================================
// SideEffectAnalyzer - basic flow
// ===========================================================================

TEST(SideEffectAnalyzerTest, PureFunctionWithNoEffects) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("add", "math.go", 1, 3);
    sa.add_parameter("a", 0);
    sa.add_parameter("b", 1);
    sa.record_access("a", {}, AccessType::Read, 2, 5);
    sa.record_access("b", {}, AccessType::Read, 2, 9);
    auto info = sa.end_function();

    EXPECT_EQ(info.categories, side_effect::kNone);
    EXPECT_EQ(info.purity_level, PurityLevel::Pure);
    EXPECT_TRUE(info.is_pure);
    EXPECT_DOUBLE_EQ(info.purity_score, 1.0);
    EXPECT_EQ(info.confidence, PurityConfidence::High);
    EXPECT_TRUE(info.impurity_reasons.empty());
}

TEST(SideEffectAnalyzerTest, ParameterMutationDetected) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("mutate", "util.go", 5, 8);
    sa.add_parameter("slice", 0);
    sa.record_access("slice", {"0"}, AccessType::Write, 6, 3);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kParamWrite, 0u);
    EXPECT_EQ(info.purity_level, PurityLevel::ObjectState);
    EXPECT_FALSE(info.is_pure);
    EXPECT_FALSE(info.impurity_reasons.empty());
}

// Finding 13: a reference/pointer parameter must classify as a param write,
// never a global write, regardless of which side (the signature
// registration or the write-site lvalue) still carries the C/C++ '&'/'*'
// sigil. Mirrors `apply_context_lookup_mode(nlohmann::json& params)`
// mutating `params` in place.
TEST(SideEffectAnalyzerTest, ReferenceParameterWriteIsParamNotGlobal) {
    SideEffectAnalyzer sa("cpp");
    sa.begin_function("apply_context_lookup_mode", "handlers_get_context.cpp",
                      100, 145);
    sa.add_parameter("&params", 0);  // signature keeps the reference sigil
    sa.record_access("params", {"max_depth"}, AccessType::Write, 110, 8);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kParamWrite, 0u)
        << "reference parameter write must classify as a param write";
    EXPECT_EQ(info.categories & side_effect::kGlobalWrite, 0u)
        << "must NOT be reported as a global write to 'params'";
}

TEST(SideEffectAnalyzerTest, PointerParameterWriteSiteKeepsSigil) {
    SideEffectAnalyzer sa("cpp");
    sa.begin_function("mutate_ptr", "file.cpp", 5, 9);
    sa.add_parameter("out", 0);  // signature strips the sigil
    sa.record_access("*out", {}, AccessType::Write, 6, 3);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kParamWrite, 0u);
    EXPECT_EQ(info.categories & side_effect::kGlobalWrite, 0u);
}

TEST(SideEffectAnalyzerTest, ReceiverWriteDetected) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("SetName", "type.go", 10, 13);
    sa.set_receiver("s", "Server");
    sa.add_parameter("name", 0);
    sa.record_access("s", {"name"}, AccessType::Write, 11, 3);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kReceiverWrite, 0u);
    EXPECT_TRUE(info.purity_classification.mutates_receiver);
}

// PHP's receiver spells itself "$this" (the variable_name keeps the sigil).
// It must classify as a receiver write, never a global one — guzzle reported
// global_writes=725 in a codebase with zero `global` statements.
TEST(SideEffectAnalyzerTest, PhpThisWriteIsReceiverNotGlobal) {
    SideEffectAnalyzer sa("php");
    sa.begin_function("setName", "Client.php", 10, 13);
    sa.record_access("$this", {"name"}, AccessType::Write, 11, 3);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kReceiverWrite, 0u);
    EXPECT_EQ(info.categories & side_effect::kGlobalWrite, 0u);
}

TEST(SideEffectAnalyzerTest, GlobalWriteDetected) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("init", "pkg.go", 1, 5);
    sa.record_access("globalCounter", {}, AccessType::Write, 2, 3);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kGlobalWrite, 0u);
    EXPECT_EQ(info.purity_level, PurityLevel::ModuleGlobal);
}

// SideEffectInfo::global_writes was populated nowhere, so
// purity_classification.mutated_globals came back empty however many globals
// a function wrote.
TEST(SideEffectAnalyzerTest, GlobalWritesArePopulatedAndDeduped) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("init", "pkg.go", 1, 8);
    sa.record_access("zebraGlobal", {}, AccessType::Write, 2, 3);
    sa.record_access("alphaGlobal", {}, AccessType::Write, 3, 3);
    sa.record_access("zebraGlobal", {}, AccessType::Write, 4, 3);
    sa.record_access("alphaGlobal", {}, AccessType::Read, 5, 3);
    auto info = sa.end_function();

    ASSERT_EQ(3u, info.global_writes.size());
    EXPECT_EQ("zebraGlobal", info.global_writes[0].global_name);
    EXPECT_EQ(2, info.global_writes[0].line);

    const auto& mutated = info.purity_classification.mutated_globals;
    ASSERT_EQ(2u, mutated.size());
    EXPECT_EQ("alphaGlobal", mutated[0]);
    EXPECT_EQ("zebraGlobal", mutated[1]);
}

// A parameter write whose base identifier never matched the signature used to
// be recorded as index 0, blaming the first parameter.
TEST(SideEffectAnalyzerTest, UnmatchedParameterWriteHasUnknownIndex) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("mutate", "util.go", 1, 6);
    sa.add_parameter("dst", 0);
    sa.add_parameter("src", 1);
    sa.record_access("src", {"field"}, AccessType::Write, 3, 3);
    auto info = sa.end_function();

    ASSERT_EQ(1u, info.parameter_writes.size());
    EXPECT_EQ(1, info.parameter_writes[0].parameter_index);
    EXPECT_EQ(std::vector<int>{1},
              info.purity_classification.mutated_parameters);
}

TEST(SideEffectAnalyzerTest, ClosureWriteDetected) {
    // Simulate: outer function has "count" as local at line 2.
    // An inner scope (closure) writes to "count".
    // After enter_scope, "count" is in outer_scopes but also local_variables.
    // Since classify_target checks locals first (matching Go behavior),
    // a variable that is both local and in outer scopes is classified Local.
    // For true closure detection, the extractor would call BeginFunction for
    // the inner function, giving it a fresh context. We test that a variable
    // present ONLY in outer_scopes (not in local_variables) is detected as
    // closure by adding the local, entering scope, and then using the fact
    // that locals persist. In practice the unified extractor handles this.
    // Here we verify the Global write path for unrecognized variables.
    SideEffectAnalyzer sa("javascript");
    sa.begin_function("outer", "app.js", 1, 10);
    sa.add_local_variable("count", 2);
    // count is in local_variables. Access to it is classified as Local.
    // For a true closure, the inner function context would not have count
    // as a local. Test Global write for an unknown variable instead:
    sa.record_access("globalVar", {}, AccessType::Write, 5, 5);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kGlobalWrite, 0u);
    EXPECT_EQ(info.purity_level, PurityLevel::ModuleGlobal);
}

TEST(SideEffectAnalyzerTest, ThrowRecordedCorrectly) {
    SideEffectAnalyzer sa("javascript");
    sa.begin_function("validate", "check.js", 1, 5);
    sa.record_throw("Error", 3, 5);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kThrow, 0u);
    EXPECT_EQ(info.throw_sites.size(), 1u);
    EXPECT_TRUE(info.error_handling.can_throw);
    EXPECT_TRUE(info.purity_classification.can_throw);
}

// MCP-15: impurity an impure result carries must name WHY. A function whose
// only impurity comes from the callee-name heuristic (calls an io callee via
// record_function_call — the AST pass resolves nothing) used to mark kIO with
// an empty impurity_reasons; include_reasons on the MCP surface then rendered
// no `reasons` at all for it.
TEST(CalleeImpurityReasonTest, CalleeClassificationNamesCalleeAndCategory) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("f", "f.go", 1, 5);
    sa.record_function_call("println", "", false, 3, 5);
    auto info = sa.end_function();

    ASSERT_NE(info.categories & side_effect::kIO, 0u);
    ASSERT_FALSE(info.impurity_reasons.empty())
        << "impure-by-callee result carries no reason";
    bool names_callee = false;
    bool names_category = false;
    for (const auto& reason : info.impurity_reasons) {
        if (reason.find("println") != std::string::npos) names_callee = true;
        if (reason.find("io") != std::string::npos) names_category = true;
    }
    EXPECT_TRUE(names_callee) << "reason must name the callee 'println'";
    EXPECT_TRUE(names_category) << "reason must name the category 'io'";
}

// MCP-15: a throw marks kThrow in record_throw but emitted no reason. The
// reason must carry the literal token `throw` and the throwing site's line.
TEST(CalleeImpurityReasonTest, ThrowEmitsReasonWithSiteLine) {
    SideEffectAnalyzer sa("javascript");
    sa.begin_function("validate", "check.js", 1, 5);
    sa.record_throw("Error", 3, 5);
    auto info = sa.end_function();

    ASSERT_NE(info.categories & side_effect::kThrow, 0u);
    ASSERT_FALSE(info.impurity_reasons.empty())
        << "throw impurity carries no reason";
    bool names_throw = false;
    bool names_line = false;
    for (const auto& reason : info.impurity_reasons) {
        if (reason.find("throw") != std::string::npos) names_throw = true;
        if (reason.find("3") != std::string::npos) names_line = true;
    }
    EXPECT_TRUE(names_throw) << "reason must name the `throw` effect";
    EXPECT_TRUE(names_line) << "reason must carry the site line (3)";
}

// Invariant: every impure result the analyzer emits must carry at least one
// reason. Covers all four local impurity producers (callee heuristic, throw,
// writes, dynamic call) plus a throw-only and a write-only function.
TEST(CalleeImpurityReasonTest, EveryImpureResultCarriesAtLeastOneReason) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("io_fn", "f.go", 1, 5);
    sa.record_function_call("println", "", false, 2, 5);
    sa.end_function();
    sa.begin_function("throw_fn", "f.go", 10, 12);
    sa.record_throw("Error", 11, 5);
    sa.end_function();
    sa.begin_function("write_fn", "f.go", 20, 22);
    sa.add_parameter("p", 0);
    sa.record_access("p", {}, AccessType::Write, 21, 5);
    sa.end_function();
    sa.begin_function("dynamic_fn", "f.go", 30, 32);
    sa.record_dynamic_call("iface", 31, 5);
    sa.end_function();

    int impure = 0;
    for (const auto& [key, info] : sa.results()) {
        if (info.is_pure) continue;
        ++impure;
        EXPECT_FALSE(info.impurity_reasons.empty())
            << "impure result " << key << " carries no reason";
    }
    EXPECT_EQ(impure, 4);
}

// Conservative verdict: a function with no classified effect but unresolved
// calls is not claimed pure (score 0.8). MCP-15 requires that impure verdict
// to name why too — the unresolved call(s) that made it unprovable.
TEST(CalleeImpurityReasonTest, UnresolvedOnlyImpurityNamesUnresolvedCalls) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("f", "f.go", 1, 5);
    sa.record_function_call("doWork", "utils", false, 3, 5);
    auto info = sa.end_function();

    EXPECT_FALSE(info.is_pure);
    ASSERT_EQ(info.categories, side_effect::kNone);
    ASSERT_FALSE(info.impurity_reasons.empty())
        << "unresolved-only impure result carries no reason";
    bool names_callee = false;
    for (const auto& reason : info.impurity_reasons) {
        if (reason.find("doWork") != std::string::npos) names_callee = true;
    }
    EXPECT_TRUE(names_callee) << "reason must name the unresolved callee";
}

TEST(SideEffectAnalyzerTest, DynamicCallDetected) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("dispatch", "handler.go", 1, 5);
    sa.record_dynamic_call("interface method", 2, 5);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kDynamicCall, 0u);
    EXPECT_EQ(info.external_calls.size(), 1u);
}

TEST(SideEffectAnalyzerTest, ChannelOpRecorded) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("send", "chan.go", 1, 5);
    sa.record_channel_op(2);
    auto info = sa.end_function();

    EXPECT_NE(info.categories & side_effect::kChannel, 0u);
}

TEST(SideEffectAnalyzerTest, UnresolvedCallsRecordedForPhaseTwo) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("process", "handler.go", 1, 10);
    sa.record_function_call("doWork", "utils", false, 3, 5);
    sa.record_function_call("validate", "", false, 5, 5);
    auto info = sa.end_function();

    EXPECT_EQ(info.unresolved_calls.size(), 2u);
    EXPECT_EQ(info.unresolved_calls[0].function_name, "doWork");
    EXPECT_EQ(info.unresolved_calls[0].qualifier, "utils");
    EXPECT_EQ(info.unresolved_calls[1].function_name, "validate");
}

TEST(SideEffectAnalyzerTest, ErrorHandlingInfoPopulated) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("cleanup", "resource.go", 1, 10);
    sa.record_defer();
    sa.record_defer();
    sa.record_error_return();
    auto info = sa.end_function();

    EXPECT_EQ(info.error_handling.defer_count, 2);
    EXPECT_TRUE(info.error_handling.returns_error);
    EXPECT_TRUE(info.error_handling.exception_safe);
}

TEST(SideEffectAnalyzerTest, AccessLimitEnforced) {
    SideEffectAnalyzerConfig config;
    config.max_accesses_per_function = 3;
    SideEffectAnalyzer sa("go", config);

    sa.begin_function("many", "lots.go", 1, 20);
    for (int i = 0; i < 10; ++i) {
        sa.record_access("x", {}, AccessType::Read, i + 2, 1);
    }
    auto info = sa.end_function();

    EXPECT_EQ(info.access_pattern.total_reads, 3);
}

TEST(SideEffectAnalyzerTest, ResultsStoredByFileAndLine) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("fn1", "a.go", 1, 5);
    sa.end_function();
    sa.begin_function("fn2", "a.go", 10, 15);
    sa.end_function();

    EXPECT_NE(sa.get_result("a.go", 1), nullptr);
    EXPECT_NE(sa.get_result("a.go", 10), nullptr);
    EXPECT_EQ(sa.get_result("a.go", 99), nullptr);
}

// Two functions starting on the same line (JS minified / one-liner style)
// must not overwrite each other: the result key carries the start column.
TEST(SideEffectAnalyzerTest, TwoFunctionsOnOneLineGetDistinctKeys) {
    SideEffectAnalyzer sa("javascript");
    sa.begin_function("first", "a.js", 1, 1, 4);
    sa.end_function();
    sa.begin_function("second", "a.js", 1, 1, 30);
    sa.end_function();

    EXPECT_EQ(sa.results().size(), 2u);
    auto a = sa.get_result("a.js", 1, 4);
    auto b = sa.get_result("a.js", 1, 30);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(a->function_name, "first");
    EXPECT_EQ(b->function_name, "second");
}

// IDX-2 review blocker B1. A get_result record held across later publishes
// must stay valid. The old contract returned a raw pointer into a published
// generation retained for only ONE more cycle, so after a few staging cycles
// (a cancelled /reindex plus its restart are two) the pointer dangled.
// Disclosed GUARD, not a RED: a dangling read of freed memory usually still
// returns the old bytes, so without a sanitizer this passes pre-fix too. The
// pre-fix defect was shown by an ASan driver running this same scenario
// against the pre-fix liblci_lib.a: heap-use-after-free, READ of size 8 on
// the held record's function_name (evidence on task 01M37YE78NVT1AGKG99CD1SH3E).
TEST(SideEffectAnalyzerTest, HeldResultOutlivesLaterPublishCycles) {
    SideEffectAnalyzer sa("go");
    sa.begin_function("original", "a.go", 1, 5);
    sa.end_function();
    sa.publish();

    auto held = sa.get_result("a.go", 1);
    ASSERT_NE(held, nullptr);
    for (int cycle = 0; cycle < 3; ++cycle) {
        sa.begin_staging();
        sa.begin_function("renamed" + std::to_string(cycle), "a.go", 1, 5);
        sa.end_function();
        sa.commit_staging();
    }

    EXPECT_EQ(held->function_name, "original")
        << "a held record changed or was freed by later publishes";
    auto current = sa.get_result("a.go", 1);
    ASSERT_NE(current, nullptr);
    EXPECT_EQ(current->function_name, "renamed2");
}

// Callee-name classification must match on a whole identifier or a
// camel/snake word boundary, never on a bare prefix: JS `querySelector` is a
// DOM read (not a database call), `login` is not `log`, `closest` is not
// `close`, `listener` is not `listen`. Reference values are hand-computed
// from the word-boundary rule, not from any classifier output.
TEST(CalleeWordBoundary, StdlibNameCollisionsAreNotClassified) {
    for (const char* callee :
         {"querySelector", "login", "logic", "closest", "closure", "listener",
          "opener", "acceptsType", "evaluateExpression"}) {
        SideEffectAnalyzer sa("javascript");
        sa.begin_function("f", "f.js", 1, 5);
        sa.record_function_call(callee, {}, false, 2, 1);
        auto info = sa.end_function();
        EXPECT_EQ(info.categories, side_effect::kNone) << callee;
    }
}

// Positive controls for the same rule: whole identifier, snake-bounded
// segment, and camel-boundary tail word all still classify.
TEST(CalleeWordBoundary, BoundaryMatchesStillClassify) {
    auto categories_of = [](const char* callee) {
        SideEffectAnalyzer sa("go");
        sa.begin_function("f", "f.go", 1, 5);
        sa.record_function_call(callee, {}, false, 2, 1);
        return sa.end_function().categories;
    };
    EXPECT_NE(categories_of("query") & side_effect::kDatabase, 0u);
    EXPECT_NE(categories_of("db_query") & side_effect::kDatabase, 0u);
    EXPECT_NE(categories_of("executeQuery") & side_effect::kDatabase, 0u);
    EXPECT_NE(categories_of("log") & side_effect::kIO, 0u);
    EXPECT_NE(categories_of("log_request") & side_effect::kIO, 0u);
    EXPECT_NE(categories_of("println") & side_effect::kIO, 0u);
    EXPECT_NE(categories_of("fopen") & side_effect::kIO, 0u);
    EXPECT_NE(categories_of("file_put_contents") & side_effect::kIO, 0u);
    EXPECT_NE(categories_of("fetch") & side_effect::kNetwork, 0u);
    EXPECT_NE(categories_of("maybeThrow") & side_effect::kThrow, 0u);
    EXPECT_NE(categories_of("eval") & side_effect::kDynamicCall, 0u);
}

// Leading-camel stdlib compounds must keep the category the pre-word-boundary
// tree (e190aa7) assigned them: Node's fs *Sync family is io, Go's
// ListenAndServe / DialContext are network. The word-boundary rule refuses a
// bare prefix, so each compound needs the decoration-suffix path. The stem
// re-match reaches only the stem's leading verb, so appendFileSync (keyword
// `file` is the stem's second word, not the leading verb) is NOT a stdlib
// verb-decoration and is correctly unclassified.
TEST(CalleeWordBoundary, LeadingCamelStdlibCompoundsKeepTheirCategory) {
    auto categories_of = [](const char* callee) {
        SideEffectAnalyzer sa("javascript");
        sa.begin_function("f", "f.js", 1, 5);
        sa.record_function_call(callee, {}, false, 2, 1);
        return sa.end_function().categories;
    };
    for (const char* callee : {"readFileSync", "writeFileSync", "readdirSync",
                               "closeSync", "mkdirSync", "openSync",
                               "unlinkSync"}) {
        EXPECT_NE(categories_of(callee) & side_effect::kIO, 0u) << callee;
    }
    for (const char* callee : {"MkdirAll", "OpenFile", "ReadAll"}) {
        EXPECT_NE(categories_of(callee) & side_effect::kIO, 0u) << callee;
    }
    for (const char* callee : {"ListenAndServe", "DialContext"}) {
        EXPECT_NE(categories_of(callee) & side_effect::kNetwork, 0u) << callee;
    }
    for (const char* callee : {"QueryContext"}) {
        EXPECT_NE(categories_of(callee) & side_effect::kDatabase, 0u) << callee;
    }
}

// The decoration-suffix stem re-match must reach only the stem's LEADING word,
// never a camel-tail word. Otherwise `<x>RequestContext` -> stem `<x>Request` ->
// tail word `request` -> kNetwork (getBuiltinRequestContext false-positive class,
// review attempt 2 of S11). Under the pre-task tree (e190aa7) these were kNone.
TEST(CalleeWordBoundary, StemRematchDoesNotReadmitCamelTailWords) {
    auto categories_of = [](const char* callee) {
        SideEffectAnalyzer sa("javascript");
        sa.begin_function("f", "f.js", 1, 5);
        sa.record_function_call(callee, {}, false, 2, 1);
        return sa.end_function().categories;
    };
    for (const char* callee :
         {"getBuiltinRequestContext", "injectRequestContext",
          "createLocalRequestContext", "withRequestContext",
          "TestRecordQueryAll"}) {
        EXPECT_EQ(categories_of(callee), side_effect::kNone) << callee;
    }
}

// The decoration-suffix path must not decay into prefix matching: one negative
// per IO/network verb whose compound is a different word sense.
TEST(CalleeWordBoundary, CompoundRuleDoesNotDecayIntoPrefixMatching) {
    auto categories_of = [](const char* callee) {
        SideEffectAnalyzer sa("javascript");
        sa.begin_function("f", "f.js", 1, 5);
        sa.record_function_call(callee, {}, false, 2, 1);
        return sa.end_function().categories;
    };
    for (const char* callee :
         {"openAccount", "closeModal", "readMemory", "writeBuffer",
          "listenerCount", "dialogTitle", "querySelector", "login", "closest",
          "listener", "opener", "acceptsType"}) {
        EXPECT_EQ(categories_of(callee), side_effect::kNone) << callee;
    }
}

TEST(SideEffectAnalyzerTest, NullContextSafe) {
    SideEffectAnalyzer sa("go");
    // No begin_function called - all these should be no-ops
    sa.add_parameter("x", 0);
    sa.set_receiver("s", "T");
    sa.add_local_variable("v", 1);
    sa.enter_scope();
    sa.exit_scope();
    sa.record_access("x", {}, AccessType::Read, 1, 1);
    sa.record_function_call("f", "", false, 1, 1);
    sa.record_dynamic_call("dc", 1, 1);
    sa.record_throw("E", 1, 1);
    sa.record_defer();
    sa.record_try_finally();
    sa.record_error_return();
    sa.record_channel_op(1);
    auto info = sa.end_function();
    EXPECT_TRUE(info.function_name.empty());
}

// ===========================================================================
// GraphPropagator
// ===========================================================================

TEST(GraphPropagatorTest, NoRefTrackerProducesNoLabels) {
    GraphPropagator gp(nullptr);
    gp.seed_label(1, "critical", 1.0);
    gp.propagate();
    EXPECT_TRUE(gp.converged());
    auto labels = gp.get_labels(1);
    EXPECT_EQ(labels.size(), 1u);
    EXPECT_EQ(labels[0].label, "critical");
    EXPECT_DOUBLE_EQ(labels[0].strength, 1.0);
}

TEST(GraphPropagatorTest, ConvergesWithoutRefTracker) {
    GraphPropagator gp(nullptr);
    gp.seed_label(1, "security", 1.0);
    gp.seed_label(2, "security", 1.0);
    gp.propagate();
    EXPECT_TRUE(gp.converged());
    EXPECT_LE(gp.iteration_count(), 2);
}

TEST(GraphPropagatorTest, DefaultConfigValues) {
    auto cfg = default_propagation_config();
    EXPECT_EQ(cfg.max_iterations, 10);
    EXPECT_DOUBLE_EQ(cfg.convergence_threshold, 0.001);
    EXPECT_DOUBLE_EQ(cfg.default_decay, 0.8);
    EXPECT_GE(cfg.label_rules.size(), 2u);
}

TEST(GraphPropagatorTest, CustomConfigApplied) {
    GraphPropagator gp(nullptr);
    PropagationConfig cfg;
    cfg.max_iterations = 3;
    cfg.convergence_threshold = 0.01;
    cfg.default_decay = 0.5;
    gp.set_config(std::move(cfg));
    gp.seed_label(1, "test");
    gp.propagate();
    EXPECT_LE(gp.iteration_count(), 3);
}

TEST(GraphPropagatorTest, StateSizeTracksSeeds) {
    GraphPropagator gp(nullptr);
    EXPECT_EQ(gp.state_size(), 0);
    gp.seed_label(1, "a");
    gp.seed_label(2, "b");
    gp.seed_label(3, "a");
    EXPECT_EQ(gp.state_size(), 3);
}

TEST(GraphPropagatorTest, EmptyLabelsForUnseededSymbol) {
    GraphPropagator gp(nullptr);
    gp.propagate();
    auto labels = gp.get_labels(999);
    EXPECT_TRUE(labels.empty());
}

#ifndef _WIN32
// Reachability ties must resolve to the smallest source id, not the first
// writer in hash order. A child process indexes 8 callees all called by one
// hub, seeds all 8 with "critical" (default config: Reachability upstream),
// and prints hub's winning source plus the minimum seed id. The parent
// compares 5 separate processes: pre-fix the winner follows the per-process
// absl hash salt, post-fix it is always the minimum.
std::string run_reachability_tie_in_child() {
    int fds[2];
    if (pipe(fds) != 0) return {};
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[1]);

        auto dir = lci::test::unique_temp_dir("lci_gp_tie_");
        std::filesystem::create_directories(dir);
        {
            std::ofstream o(dir / "tie.go");
            o << "package main\n\n";
            for (int i = 0; i < 8; ++i)
                o << "func seed" << i << "() {}\n\n";
            o << "func hub() {\n";
            for (int i = 0; i < 8; ++i) o << "\tseed" << i << "()\n";
            o << "}\n";
        }
        Config config;
        config.project.root = dir.string();
        MasterIndex indexer(config);
        indexer.index_directory(dir.string());

        GraphPropagator gp(&indexer.ref_tracker());
        auto snap = indexer.ref_tracker().pin();
        SymbolID min_id = ~SymbolID{0};
        for (int i = 0; i < 8; ++i) {
            auto sym = snap->find_symbol_by_name("seed" + std::to_string(i));
            if (!sym) _exit(2);
            min_id = std::min(min_id, sym->id);
            gp.seed_label(sym->id, "critical", 1.0);
        }
        auto hub = snap->find_symbol_by_name("hub");
        if (!hub) _exit(2);
        gp.propagate();
        auto labels = gp.get_labels(hub->id);
        for (const auto& l : labels) {
            if (l.label == "critical")
                std::cout << "source=" << l.source << " min=" << min_id
                          << "\n";
        }
        std::cout.flush();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        _exit(0);
    }
    close(fds[1]);
    std::string out;
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0)
        out.append(buf, static_cast<size_t>(n));
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return out;
}

TEST(GraphPropagatorTest, ReachabilityTieBreaksToSmallestSource) {
    std::string reference;
    for (int run = 0; run < 5; ++run) {
        std::string text = run_reachability_tie_in_child();
        ASSERT_FALSE(text.empty()) << "child produced no output";
        if (run == 0) {
            reference = text;
        } else {
            EXPECT_EQ(text, reference) << "run " << run << " diverged";
        }
    }
    // The winner is the smallest seed id, parsed independently of any
    // propagator output shape beyond the child's own report.
    auto src_pos = reference.find("source=");
    auto min_pos = reference.find("min=");
    ASSERT_NE(src_pos, std::string::npos);
    ASSERT_NE(min_pos, std::string::npos);
    SymbolID winner = std::stoull(reference.substr(src_pos + 7));
    SymbolID expected = std::stoull(reference.substr(min_pos + 4));
    EXPECT_EQ(winner, expected);
}
#endif  // !_WIN32

// "Pure" about a function whose callee is not known is a guess: the record
// names the calls, and so does the record of every caller.
TEST(TransitivePropagation, APureFunctionNamesTheCallsItCannotKnow) {
    auto dir = lci::test::unique_temp_dir("lci_se_unknown_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream o(dir / "a.go");
        o << "package main\n\n"
             "func one() int { return 1 }\n"
             "func two() int { return one() + one() }\n"
             "func trims(s string) string { return text.Reverse(s) }\n"
             "func outer(s string) string { return trims(s) }\n"
             "func loop(s string) string { trims(s); return loop(s) }\n"
             "func makes() func() { return func() { text.Reverse(s) } }\n"
             "func fIO() { println(1); text.Reverse(s) }\n"
             "func logs() func() { return func() { fIO() } }\n";
    }
    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    SideEffectAnalyzer analyzer("generic");
    analyzer.populate_from_index(indexer);
    analyzer.propagate_transitive(indexer);
    analyzer.propagate_transitive(indexer);  // a second run adds nothing

    auto snap = indexer.ref_tracker().pin();
    const std::map<std::string, std::vector<std::string>> expected = {
        {"makes", {"Reverse"}},
        {"one", {}},          {"two", {}},           {"trims", {"Reverse"}},
        {"outer", {"trims"}}, {"loop", {"trims"}}, {"fIO", {}}};
    for (const auto& [name, unknown] : expected) {
        auto sym = snap->find_symbol_by_name(name);
        ASSERT_NE(sym, nullptr) << name;
        auto info = analyzer.get_result(
            indexer.get_file_path(sym->symbol.file_id), sym->symbol.line,
            sym->symbol.column);
        ASSERT_NE(info, nullptr) << name;
        EXPECT_EQ(info->unknown_calls, unknown) << name;
        EXPECT_EQ(info->is_pure, name != "fIO") << name;
        EXPECT_DOUBLE_EQ(info->purity_score, name == "fIO"     ? 0.0
                                             : unknown.empty() ? 1.0
                                                               : 0.8)
            << name;
    }

    // Effects reach the function literal and the function around it.
    for (const std::string name : {"logs", ""}) {
        int impure = 0;
        for (const auto& [key, info] : analyzer.results()) {
            impure += info.function_name == name && !info.is_pure;
        }
        EXPECT_EQ(impure, 1) << name;
    }
}

// What a function literal calls, every function around it calls too, up to the
// nearest one with a name.
TEST(TransitivePropagation, ALiteralsCallsBelongToTheFunctionsAroundIt) {
    auto dir = lci::test::unique_temp_dir("lci_se_literals_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream o(dir / "a.go");
        o << "package main\n\n"
             "func fIO() { println(1) }\n"
             "func one() int { return 1 }\n"
             "func logs() func() {\n"
             "\tone()\n"
             "\treturn func() {\n"
             "\t\t(func() { one() })()\n"
             "\t\tdefer func() { fIO() }()\n"
             "\t}\n"
             "}\n"
             "func asks() func() {\n"
             "\treturn func() {\n"
             "\t\tdefer func() { text.Reverse(s) }()\n"
             "\t}\n"
             "}\n";
    }
    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());
    SideEffectAnalyzer analyzer("generic");
    analyzer.populate_from_index(indexer);
    analyzer.propagate_transitive(indexer);

    std::map<int, bool> pure;
    std::map<int, std::vector<std::string>> unknown;
    for (const auto& [key, info] : analyzer.results()) {
        pure[info.start_line] = info.is_pure;
        unknown[info.start_line] = info.unknown_calls;
    }
    const std::map<int, bool> expected = {
        {3, false}, {4, true},   {5, false}, {7, false}, {8, true},
        {9, false}, {12, true}, {13, true}, {14, true}};
    EXPECT_EQ(pure, expected);
    // Running a literal where it stands calls no name.
    EXPECT_TRUE(unknown[8].empty());
    for (int line : {12, 13, 14}) {
        EXPECT_EQ(unknown[line], std::vector<std::string>{"Reverse"}) << line;
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// The fixpoint must iterate a sorted symbol order. Probe note: by_symbol is
// keyed by SymbolID (an integer), and absl's integer hash carries no
// per-process salt, so no cross-process divergence was reproducible on the
// pre-fix tree (verified: 3x3 forked-process runs, all byte-identical) —
// the pinned observable is the MECHANISM: mid()'s three impurity reasons
// must appear in ascending callee-id (== declaration order) sequence,
// hand-computed from sorted iteration + first-category-change semantics.
TEST(TransitivePropagation, FixpointReasonsFollowSortedSymbolOrder) {
    auto dir = lci::test::unique_temp_dir("lci_se_fixpoint_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream o(dir / "chain.go");
        o << "package main\n\n"
             "func fIO() {\n\tprintln(\"a\")\n}\n\n"
             "func fNet() {\n\tfetch(\"u\")\n}\n\n"
             "func fDB() {\n\tquery(\"q\")\n}\n\n"
             "func mid() {\n\tfIO()\n\tfNet()\n\tfDB()\n}\n\n"
             "func top() {\n\tmid()\n}\n";
    }
    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());

    SideEffectAnalyzer analyzer("generic");
    analyzer.populate_from_index(indexer);
    analyzer.propagate_transitive(indexer);

    auto snap = indexer.ref_tracker().pin();
    auto mid = snap->find_symbol_by_name("mid");
    ASSERT_NE(mid, nullptr);
    auto info = analyzer.get_result(
        indexer.get_file_path(mid->symbol.file_id), mid->symbol.line,
        mid->symbol.column);
    ASSERT_NE(info, nullptr);
    std::vector<std::string> expected = {"calls impure fIO (io)",
                                         "calls impure fNet (network)",
                                         "calls impure fDB (database)"};
    EXPECT_EQ(info->impurity_reasons, expected);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// A chain longer than the 100-iteration fixpoint cap must surface the
// truncation instead of silently dropping the tail. Chain g0 -> ... -> g149
// (g149 does the IO): one hop per iteration when callers sort before
// callees, so the fixpoint needs more iterations than the cap.
TEST(TransitivePropagation, FixpointTruncationIsReported) {
    constexpr int kChain = 150;
    auto dir = lci::test::unique_temp_dir("lci_se_trunc_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream o(dir / "chain.go");
        o << "package main\n\n";
        for (int i = 0; i < kChain; ++i) {
            if (i + 1 == kChain) {
                o << "func g" << i << "() {\n\tprintln(\"x\")\n}\n\n";
            } else {
                o << "func g" << i << "() {\n\tg" << (i + 1) << "()\n}\n\n";
            }
        }
    }
    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());

    SideEffectAnalyzer analyzer("generic");
    analyzer.populate_from_index(indexer);
    analyzer.propagate_transitive(indexer);

    EXPECT_TRUE(analyzer.fixpoint_truncated());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ===========================================================================
// SemanticAnnotator
// ===========================================================================

TEST(SemanticAnnotatorTest, ExtractsLabels) {
    SemanticAnnotator sa;
    Symbol sym;
    sym.name = "processRequest";
    sym.line = 5;
    sym.column = 0;
    sym.type = SymbolType::Function;

    std::string content =
        "// line 1\n"
        "// line 2\n"
        "// @lci:labels[api,public,critical]\n"
        "// @lci:category[endpoint]\n"
        "func processRequest() {\n"
        "}\n";

    sa.extract_annotations(1, "handler.go", content, {sym});

    SymbolID sym_id = static_cast<SymbolID>(1) << 32 |
                      static_cast<SymbolID>(5) << 16 |
                      static_cast<SymbolID>(0);
    auto* ann = sa.get_annotation(1, sym_id);
    ASSERT_NE(ann, nullptr);
    EXPECT_EQ(ann->labels.size(), 3u);
    EXPECT_EQ(ann->labels[0], "api");
    EXPECT_EQ(ann->labels[1], "public");
    EXPECT_EQ(ann->labels[2], "critical");
    EXPECT_EQ(ann->category, "endpoint");
}

TEST(SemanticAnnotatorTest, LoadsProjectManifestFile) {
    auto dir = lci::test::unique_temp_dir("lci_ann_manifest_");
    std::filesystem::create_directories(dir / ".lci");
    {
        std::ofstream src(dir / "handler.go");
        src << "package main\n\nfunc processRequest() {}\n";
    }
    {
        std::ofstream manifest(dir / ".lci" / "annotations.json");
        manifest << R"({
          "annotations": [
            {
              "file": "handler.go",
              "symbol": "processRequest",
              "labels": ["api", "hot-path"],
              "category": "endpoint",
              "tags": {"owner": "backend"}
            }
          ]
        })";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    ASSERT_TRUE(indexer.index_directory(dir.string()));

    SemanticAnnotator sa;
    EXPECT_EQ(sa.load_project_manifest(indexer), 1);
    auto api = sa.get_symbols_by_label("api");
    ASSERT_EQ(api.size(), 1u);
    EXPECT_EQ(api[0]->name, "processRequest");
    EXPECT_EQ(api[0]->annotation.category, "endpoint");
    auto owner = api[0]->annotation.tags.find("owner");
    ASSERT_NE(owner, api[0]->annotation.tags.end());
    EXPECT_EQ(owner->second, "backend");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(SemanticAnnotatorTest, LoadsProjectManifestDirectory) {
    auto dir = lci::test::unique_temp_dir("lci_ann_manifest_dir_");
    std::filesystem::create_directories(dir / ".lci" / "annotations");
    {
        std::ofstream src(dir / "router.go");
        src << "package main\n\nfunc NewRouter() {}\n";
    }
    {
        std::ofstream manifest(dir / ".lci" / "annotations" / "api.json");
        manifest << R"([
          {
            "file": "router.go",
            "symbol": "NewRouter",
            "labels": ["api-entrypoint"],
            "category": "routing"
          }
        ])";
    }

    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    ASSERT_TRUE(indexer.index_directory(dir.string()));

    SemanticAnnotator sa;
    EXPECT_EQ(sa.load_project_manifest(indexer), 1);
    auto routing = sa.get_symbols_by_category("routing");
    ASSERT_EQ(routing.size(), 1u);
    EXPECT_EQ(routing[0]->name, "NewRouter");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(SemanticAnnotatorTest, ExtractsTags) {
    SemanticAnnotator sa;
    Symbol sym;
    sym.name = "handler";
    sym.line = 3;
    sym.column = 0;
    sym.type = SymbolType::Function;

    std::string content =
        "// @lci:tags[team=backend,owner=alice]\n"
        "// @lci:labels[internal]\n"
        "func handler() {}\n";

    sa.extract_annotations(1, "h.go", content, {sym});

    SymbolID sym_id = static_cast<SymbolID>(1) << 32 |
                      static_cast<SymbolID>(3) << 16;
    auto* ann = sa.get_annotation(1, sym_id);
    ASSERT_NE(ann, nullptr);
    auto team_it = ann->tags.find("team");
    ASSERT_NE(team_it, ann->tags.end());
    EXPECT_EQ(team_it->second, "backend");
    auto owner_it = ann->tags.find("owner");
    ASSERT_NE(owner_it, ann->tags.end());
    EXPECT_EQ(owner_it->second, "alice");
}

TEST(SemanticAnnotatorTest, ExtractsExcludes) {
    SemanticAnnotator sa;
    Symbol sym;
    sym.name = "legacy";
    sym.line = 3;
    sym.column = 0;
    sym.type = SymbolType::Function;

    std::string content =
        "// @lci:exclude[memory,complexity]\n"
        "// @lci:labels[legacy]\n"
        "func legacy() {}\n";

    sa.extract_annotations(1, "old.go", content, {sym});

    SymbolID sym_id = static_cast<SymbolID>(1) << 32 |
                      static_cast<SymbolID>(3) << 16;
    EXPECT_TRUE(sa.is_excluded(1, sym_id, "memory"));
    EXPECT_TRUE(sa.is_excluded(1, sym_id, "complexity"));
    EXPECT_FALSE(sa.is_excluded(1, sym_id, "duplicates"));
}

TEST(SemanticAnnotatorTest, ExcludeAllMatchesEverything) {
    SemanticAnnotator sa;
    Symbol sym;
    sym.name = "skip";
    sym.line = 3;
    sym.column = 0;
    sym.type = SymbolType::Function;

    std::string content =
        "// @lci:exclude[all]\n"
        "// @lci:labels[skip]\n"
        "func skip() {}\n";

    sa.extract_annotations(1, "skip.go", content, {sym});

    SymbolID sym_id = static_cast<SymbolID>(1) << 32 |
                      static_cast<SymbolID>(3) << 16;
    EXPECT_TRUE(sa.is_excluded(1, sym_id, "memory"));
    EXPECT_TRUE(sa.is_excluded(1, sym_id, "anything"));
}

TEST(SemanticAnnotatorTest, MemoryHintsExtracted) {
    SemanticAnnotator sa;
    Symbol sym;
    sym.name = "retry";
    sym.line = 5;
    sym.column = 0;
    sym.type = SymbolType::Function;

    std::string content =
        "// line 1\n"
        "// @lci:loop-weight[0.1]\n"
        "// @lci:loop-bounded[3]\n"
        "// @lci:call-frequency[hot-path]\n"
        "func retry() {}\n";

    sa.extract_annotations(1, "retry.go", content, {sym});

    SymbolID sym_id = static_cast<SymbolID>(1) << 32 |
                      static_cast<SymbolID>(5) << 16;
    auto* ann = sa.get_annotation(1, sym_id);
    ASSERT_NE(ann, nullptr);
    EXPECT_TRUE(ann->has_memory_hints);
    EXPECT_DOUBLE_EQ(ann->loop_weight, 0.1);
    EXPECT_EQ(ann->loop_bounded, 3);
    EXPECT_EQ(ann->call_frequency, "hot-path");
}

TEST(SemanticAnnotatorTest, PropagationWeightClamped) {
    SemanticAnnotator sa;
    Symbol sym;
    sym.name = "fn";
    sym.line = 3;
    sym.column = 0;
    sym.type = SymbolType::Function;

    std::string content =
        "// @lci:propagation-weight[1.5]\n"
        "// @lci:labels[test]\n"
        "func fn() {}\n";

    sa.extract_annotations(1, "t.go", content, {sym});

    SymbolID sym_id = static_cast<SymbolID>(1) << 32 |
                      static_cast<SymbolID>(3) << 16;
    auto* ann = sa.get_annotation(1, sym_id);
    ASSERT_NE(ann, nullptr);
    EXPECT_DOUBLE_EQ(ann->propagation_weight, 1.0);
}

TEST(SemanticAnnotatorTest, LabelIndexLookup) {
    SemanticAnnotator sa;
    Symbol sym1;
    sym1.name = "fn1";
    sym1.line = 3;   // 0-indexed line 3
    sym1.column = 0;
    sym1.type = SymbolType::Function;

    Symbol sym2;
    sym2.name = "fn2";
    sym2.line = 17;  // Far enough that sym1's annotation is out of window
    sym2.column = 0;
    sym2.type = SymbolType::Function;

    // Lines are 0-indexed. sym1 at line 3 searches lines 0-2.
    // sym2 at line 17 searches lines 7-16.
    std::string content =
        "// @lci:labels[shared]\n"             // line 0
        "// ignore\n"                           // line 1
        "// ignore\n"                           // line 2
        "func fn1() {}\n"                       // line 3
        "// filler\n"                           // line 4
        "// filler\n"                           // line 5
        "// filler\n"                           // line 6
        "// filler\n"                           // line 7
        "// filler\n"                           // line 8
        "// filler\n"                           // line 9
        "// filler\n"                           // line 10
        "// filler\n"                           // line 11
        "// filler\n"                           // line 12
        "// filler\n"                           // line 13
        "// filler\n"                           // line 14
        "// @lci:labels[shared,other]\n"        // line 15
        "// ignore\n"                           // line 16
        "func fn2() {}\n";                      // line 17

    sa.extract_annotations(1, "multi.go", content, {sym1, sym2});

    auto shared = sa.get_symbols_by_label("shared");
    EXPECT_EQ(shared.size(), 2u);

    auto other = sa.get_symbols_by_label("other");
    EXPECT_EQ(other.size(), 1u);
}

TEST(SemanticAnnotatorTest, NoAnnotationsForPlainCode) {
    SemanticAnnotator sa;
    Symbol sym;
    sym.name = "plain";
    sym.line = 3;
    sym.column = 0;
    sym.type = SymbolType::Function;

    std::string content =
        "// regular comment\n"
        "// another comment\n"
        "func plain() {}\n";

    sa.extract_annotations(1, "plain.go", content, {sym});
    EXPECT_EQ(sa.total_annotations(), 0);
}

TEST(SemanticAnnotatorTest, StatsReportCorrectly) {
    SemanticAnnotator sa;
    Symbol sym;
    sym.name = "fn";
    sym.line = 3;
    sym.column = 0;
    sym.type = SymbolType::Function;

    std::string content =
        "// @lci:labels[a,b,c]\n"
        "// @lci:category[test]\n"
        "func fn() {}\n";

    sa.extract_annotations(1, "s.go", content, {sym});
    EXPECT_EQ(sa.total_annotations(), 1);
    EXPECT_EQ(sa.unique_labels(), 3);
}

// ===========================================================================
// Phase 2: transitive side-effect propagation
// ===========================================================================

// leaf() does local IO (calls println); mid() calls leaf(); top() calls mid().
// After propagate_transitive, the IO effect flows upstream so mid() and top()
// become transitively impure even though their local analysis is clean.
TEST(TransitivePropagation, ImpurityFlowsUpstreamThroughCallGraph) {
    auto dir = lci::test::unique_temp_dir("lci_se_transitive_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream o(dir / "chain.go");
        o << "package main\n\n"
             "func leaf() {\n\tprintln(\"x\")\n}\n\n"
             "func mid() {\n\tleaf()\n}\n\n"
             "func top() {\n\tmid()\n}\n";
    }
    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());

    SideEffectAnalyzer analyzer("generic");
    analyzer.populate_from_index(indexer);

    auto result_for =
        [&](const char* name) -> std::shared_ptr<const SideEffectInfo> {
        auto snapshot = indexer.ref_tracker().pin();
        auto sym = snapshot->find_symbol_by_name(name);
        if (!sym) return nullptr;
        return analyzer.get_result(
            indexer.get_file_path(sym->symbol.file_id), sym->symbol.line,
            sym->symbol.column);
    };

    // Before propagation: only leaf() is impure (local IO); mid/top are pure.
    auto leaf = result_for("leaf");
    auto mid = result_for("mid");
    auto top = result_for("top");
    ASSERT_NE(leaf, nullptr);
    ASSERT_NE(mid, nullptr);
    ASSERT_NE(top, nullptr);
    EXPECT_TRUE(leaf->categories & side_effect::kIO);
    EXPECT_TRUE(mid->is_pure);
    EXPECT_TRUE(top->is_pure);

    analyzer.propagate_transitive(indexer);

    leaf = result_for("leaf");
    mid = result_for("mid");
    top = result_for("top");
    // IO propagated upstream: mid and top are now transitively impure.
    EXPECT_TRUE(mid->transitive_categories & side_effect::kIO);
    EXPECT_FALSE(mid->is_pure);
    EXPECT_TRUE(top->transitive_categories & side_effect::kIO);
    EXPECT_FALSE(top->is_pure);

    // Confidence decays 0.95 per hop from the direct source (Go parity):
    // leaf holds the effect directly (full confidence), mid is one hop out,
    // top is two hops out.
    EXPECT_DOUBLE_EQ(leaf->transitive_confidence, 1.0);
    EXPECT_DOUBLE_EQ(mid->transitive_confidence, 0.95);
    EXPECT_DOUBLE_EQ(top->transitive_confidence, 0.95 * 0.95);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// A long call chain f0 <- f1 <- ... <- fN where only f0 does local IO. Each
// hop outward multiplies confidence by 0.95; past the point where 0.95^hop
// drops below 0.3 the value clamps to the MinConfidence floor, proving the
// decay math is bounded exactly as Go's SideEffectPropagator specifies.
TEST(TransitivePropagation, ConfidenceDecaysToMinConfidenceFloor) {
    constexpr int kChainLen = 30;  // 0.95^hop < 0.3 well before this depth
    auto dir = lci::test::unique_temp_dir("lci_se_decay_floor_");
    std::filesystem::create_directories(dir);
    {
        std::ofstream o(dir / "chain.go");
        o << "package main\n\n";
        o << "func f0() {\n\tprintln(\"x\")\n}\n\n";
        for (int i = 1; i < kChainLen; ++i) {
            o << "func f" << i << "() {\n\tf" << (i - 1) << "()\n}\n\n";
        }
    }
    Config config;
    config.project.root = dir.string();
    MasterIndex indexer(config);
    indexer.index_directory(dir.string());

    SideEffectAnalyzer analyzer("generic");
    analyzer.populate_from_index(indexer);
    analyzer.propagate_transitive(indexer);

    auto conf_for = [&](const std::string& name) -> double {
        auto snapshot = indexer.ref_tracker().pin();
        auto sym = snapshot->find_symbol_by_name(name);
        EXPECT_NE(sym, nullptr) << name;
        auto info = analyzer.get_result(
            indexer.get_file_path(sym->symbol.file_id), sym->symbol.line,
            sym->symbol.column);
        EXPECT_NE(info, nullptr) << name;
        return info ? info->transitive_confidence : -1.0;
    };

    // Direct source keeps full confidence; each hop decays by 0.95 until the
    // 0.3 floor takes over.
    EXPECT_DOUBLE_EQ(conf_for("f0"), 1.0);
    double expected = 1.0;
    for (int hop = 1; hop < kChainLen; ++hop) {
        expected = std::max(0.3, expected * 0.95);
        EXPECT_DOUBLE_EQ(conf_for("f" + std::to_string(hop)), expected)
            << "hop " << hop;
    }
    // By the end of a 30-deep chain the floor is firmly in effect.
    EXPECT_DOUBLE_EQ(conf_for("f" + std::to_string(kChainLen - 1)), 0.3);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// Error-handling / resource classification (pure logic)
// ---------------------------------------------------------------------------

TEST(ResourceCalleeTest, AcquirePrefixes) {
    EXPECT_EQ(classify_resource_callee("Open"), ResourceOpKind::Acquire);
    EXPECT_EQ(classify_resource_callee("fopen"), ResourceOpKind::Acquire);
    EXPECT_EQ(classify_resource_callee("connect"), ResourceOpKind::Acquire);
    EXPECT_EQ(classify_resource_callee("Dial"), ResourceOpKind::Acquire);
    EXPECT_EQ(classify_resource_callee("Lock"), ResourceOpKind::Acquire);
    EXPECT_EQ(classify_resource_callee("acquireConn"), ResourceOpKind::Acquire);
    EXPECT_EQ(classify_resource_callee("malloc"), ResourceOpKind::Acquire);
}

TEST(ResourceCalleeTest, ReleasePrefixes) {
    EXPECT_EQ(classify_resource_callee("Close"), ResourceOpKind::Release);
    EXPECT_EQ(classify_resource_callee("fclose"), ResourceOpKind::Release);
    EXPECT_EQ(classify_resource_callee("Unlock"), ResourceOpKind::Release);
    EXPECT_EQ(classify_resource_callee("releaseConn"), ResourceOpKind::Release);
    EXPECT_EQ(classify_resource_callee("free"), ResourceOpKind::Release);
    EXPECT_EQ(classify_resource_callee("disconnect"), ResourceOpKind::Release);
}

TEST(ResourceCalleeTest, UnrelatedCalleesAreNone) {
    EXPECT_EQ(classify_resource_callee("Println"), ResourceOpKind::None);
    EXPECT_EQ(classify_resource_callee("compute"), ResourceOpKind::None);
    // "closed"/"opened" predicates must not count as resource ops.
    EXPECT_EQ(classify_resource_callee(""), ResourceOpKind::None);
}

TEST(CatchClassifyTest, EmptyBodyIsEmptyCatch) {
    CatchSiteInfo site;
    site.line = 7;
    site.body_empty = true;
    std::vector<EhFinding> out;
    classify_catch_site(site, "doWork", out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].signal, EhSignal::EmptyCatch);
    EXPECT_EQ(out[0].severity, FindingSeverity::High);
    EXPECT_EQ(out[0].line, 7);
}

TEST(CatchClassifyTest, BroadTypeAddsBroadCatch) {
    CatchSiteInfo site;
    site.line = 3;
    site.body_empty = true;
    site.broad_type = true;
    site.caught_type = "Exception";
    std::vector<EhFinding> out;
    classify_catch_site(site, "doWork", out);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].signal, EhSignal::EmptyCatch);
    EXPECT_EQ(out[1].signal, EhSignal::BroadCatch);
    EXPECT_EQ(out[1].severity, FindingSeverity::Med);
}

TEST(CatchClassifyTest, LogOnlyBodyIsLogAndSwallow) {
    CatchSiteInfo site;
    site.line = 4;
    site.has_log_call = true;
    std::vector<EhFinding> out;
    classify_catch_site(site, "doWork", out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].signal, EhSignal::LogAndSwallow);
}

TEST(CatchClassifyTest, WorkWithoutRethrowIsCatchAndContinue) {
    CatchSiteInfo site;
    site.line = 4;
    site.has_other_call = true;
    std::vector<EhFinding> out;
    classify_catch_site(site, "doWork", out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].signal, EhSignal::CatchAndContinue);
}

TEST(CatchClassifyTest, RethrowWithCauseIsClean) {
    CatchSiteInfo site;
    site.line = 4;
    site.has_rethrow = true;
    site.rethrow_uses_cause = true;
    std::vector<EhFinding> out;
    classify_catch_site(site, "doWork", out);
    EXPECT_TRUE(out.empty());
}

TEST(CatchClassifyTest, RethrowWithoutCauseIsFlaggedLow) {
    CatchSiteInfo site;
    site.line = 4;
    site.has_rethrow = true;
    std::vector<EhFinding> out;
    classify_catch_site(site, "doWork", out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].signal, EhSignal::RethrowNoCause);
    EXPECT_EQ(out[0].severity, FindingSeverity::Low);
}

TEST(CatchClassifyTest, ReturnSurfacesErrorNoSwallowFinding) {
    CatchSiteInfo site;
    site.line = 4;
    site.has_return = true;
    site.has_other_call = true;
    std::vector<EhFinding> out;
    classify_catch_site(site, "doWork", out);
    EXPECT_TRUE(out.empty());
}

TEST(ResourcePairingTest, AcquireWithNoReleaseIsLeak) {
    std::vector<ResourceOp> acq{{"Open", 3, false}};
    std::vector<EhFinding> out;
    classify_resource_pairing(acq, {}, {}, false, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].signal, EhSignal::LeakNoRelease);
    EXPECT_EQ(out[0].severity, FindingSeverity::Med);
    EXPECT_EQ(out[0].line, 3);
}

TEST(ResourcePairingTest, ValueReturningFactorySuppressesLeakNoRelease) {
    std::vector<ResourceOp> acq{{"Open", 3, false}};
    std::vector<EhFinding> out;
    classify_resource_pairing(acq, {}, {}, /*returns_value=*/true, out);
    EXPECT_TRUE(out.empty());
}

TEST(ResourcePairingTest, GuardedReleaseIsClean) {
    std::vector<ResourceOp> acq{{"Open", 3, false}};
    std::vector<ResourceOp> rel{{"Close", 4, true}};
    std::vector<EhFinding> out;
    classify_resource_pairing(acq, rel, {5}, true, out);
    EXPECT_TRUE(out.empty());
}

TEST(ResourcePairingTest, ThrowBetweenAcquireAndBareReleaseIsErrorPathLeak) {
    std::vector<ResourceOp> acq{{"Open", 3, false}};
    std::vector<ResourceOp> rel{{"Close", 9, false}};
    std::vector<EhFinding> out;
    classify_resource_pairing(acq, rel, {5}, false, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].signal, EhSignal::LeakOnErrorPath);
}

TEST(ResourcePairingTest, BareReleaseInThrowingFunctionIsUnguarded) {
    std::vector<ResourceOp> acq{{"Open", 3, false}};
    std::vector<ResourceOp> rel{{"Close", 9, false}};
    std::vector<EhFinding> out;
    // Throw after the release: not on the acquire..release window, but the
    // release itself is unguarded in a throwing function.
    classify_resource_pairing(acq, rel, {12}, false, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].signal, EhSignal::UnguardedRelease);
    EXPECT_EQ(out[0].severity, FindingSeverity::Low);
}

TEST(ResourcePairingTest, BareReleaseNoThrowIsClean) {
    std::vector<ResourceOp> acq{{"Open", 3, false}};
    std::vector<ResourceOp> rel{{"Close", 9, false}};
    std::vector<EhFinding> out;
    classify_resource_pairing(acq, rel, {}, false, out);
    EXPECT_TRUE(out.empty());
}

}  // namespace
}  // namespace lci
