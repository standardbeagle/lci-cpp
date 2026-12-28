#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/handlers_explore.h>

#include <nlohmann/json.hpp>

#include "unique_temp.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <new>
#include <string>

// =============================================================================
// Scoped heap-allocation counter.
//
// This replaces operator new for the whole program, so this file is a program
// of its own where the static tcmalloc is linked, which defines it too. Every
// override below just forwards to malloc/free and bumps a counter when counting
// is armed (off by default). The test arms it around one handler call to prove the filter loop allocates
// nothing per symbol (P3: allocations per call must not scale with index size).
// =============================================================================

namespace {
std::atomic<bool> g_count_allocs{false};
std::atomic<long long> g_alloc_count{0};

void record_alloc_if_armed() {
    if (g_count_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
}
}  // namespace

void* operator new(std::size_t n) {
    record_alloc_if_armed();
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void* operator new[](std::size_t n) {
    record_alloc_if_armed();
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    record_alloc_if_armed();
    return std::malloc(n ? n : 1);
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    record_alloc_if_armed();
    return std::malloc(n ? n : 1);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}
void operator delete[](void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}

namespace lci {
namespace mcp {
namespace {

// =============================================================================
// list_symbols read-path scaling (P3 perf).
//
// The filter loop walks EVERY indexed symbol on each list_symbols call. Two
// properties are pinned:
//   1. allocations per call do not grow with symbol count (1k vs 10k, same
//      file count): the loop may not copy or lower anything per symbol.
//   2. latency stays linear in symbol count: a 10x index costs < 12x time
//      (best-of-5 interleaved — relative, never absolute ns).
// Corpora share a file count so the measured dimension is symbols, and file
// paths exceed SSO so a per-symbol path copy would hit the heap and be
// counted.
// =============================================================================

class ListSymbolsScalingFixture : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        small_ = make_scaled_corpus(4, 250);   // 1 000 functions
        big_ = make_scaled_corpus(4, 2500);    // 10 000 functions
    }
    static void TearDownTestSuite() {
        std::filesystem::remove_all(small_->dir);
        std::filesystem::remove_all(big_->dir);
        small_.reset();
        big_.reset();
    }

    struct ScaledCorpus {
        std::filesystem::path dir;
        std::unique_ptr<MasterIndex> indexer;
    };

    // Root-relative path deliberately longer than the 15-char SSO buffer.
    static std::string scaled_file_path(int file) {
        return "deeply/nested/source/dirs/beyond/short/string/opt/pkg" +
               std::to_string(file) + "/file_" + std::to_string(file) +
               ".go";
    }

    static std::unique_ptr<ScaledCorpus> make_scaled_corpus(
        int files, int syms_per_file) {
        auto corpus = std::make_unique<ScaledCorpus>();
        corpus->dir = lci::test::unique_temp_dir("lci_ls_scale_");
        std::filesystem::remove_all(corpus->dir);
        std::filesystem::create_directories(corpus->dir);
        for (int f = 0; f < files; ++f) {
            auto path = corpus->dir / scaled_file_path(f);
            std::filesystem::create_directories(path.parent_path());
            std::string content = "package pkg" + std::to_string(f) + "\n";
            content.reserve(content.size() +
                            static_cast<size_t>(syms_per_file) * 30);
            for (int i = 0; i < syms_per_file; ++i) {
                content += "func fn" + std::to_string(i) + "() { _ = 1 }\n";
            }
            std::ofstream out(path);
            out << content;
        }
        Config config;
        config.project.root = corpus->dir.string();
        corpus->indexer = std::make_unique<MasterIndex>(config);
        corpus->indexer->index_directory(corpus->dir.string());
        return corpus;
    }

    inline static std::unique_ptr<ScaledCorpus> small_;
    inline static std::unique_ptr<ScaledCorpus> big_;
};

// The filter loop walks every indexed symbol on each call. Allocations per
// call must not grow with symbol count: 10k symbols may not allocate ~10x
// what 1k allocates (the old loop copied the file path into every row — a
// malloc per symbol, invisible to a latency-only check but the defect the
// task names). Counted via the process-wide operator new hook above, armed
// only around the handler call. This is the AUTHORITATIVE, load-independent
// carrier of the per-symbol-heap regression class that 7031c53 removed; the
// wall-clock sibling below is a coarse backstop only, because a timing ratio
// cannot separate the regression from the fix under parallel load (see that
// test).
TEST_F(ListSymbolsScalingFixture,
       ListSymbolsAllocationsDoNotScaleWithSymbolCount) {
    auto allocs_for_list = [](MasterIndex& idx) {
        nlohmann::json params = nlohmann::json::object();
        params["max"] = 10;
        (void)handle_list_symbols(params, idx);  // warm-up (allocates freely)
        const long long before =
            g_alloc_count.load(std::memory_order_relaxed);
        g_count_allocs.store(true, std::memory_order_relaxed);
        auto result = handle_list_symbols(params, idx);
        g_count_allocs.store(false, std::memory_order_relaxed);
        EXPECT_FALSE(result.is_error) << result.text;
        auto j = nlohmann::json::parse(result.text);
        EXPECT_GT(j["total"].get<int>(), 0);
        return g_alloc_count.load(std::memory_order_relaxed) - before;
    };
    long long allocs_1k = allocs_for_list(*small_->indexer);
    long long allocs_10k = allocs_for_list(*big_->indexer);
    std::printf("[ ListSymbolsAlloc ] 1k=%lld 10k=%lld\n", allocs_1k,
                allocs_10k);
    EXPECT_LT(allocs_10k, allocs_1k * 2)
        << "allocations per list_symbols scale with symbol count: "
        << allocs_1k << " @1k vs " << allocs_10k << " @10k";
    EXPECT_LT(allocs_10k - allocs_1k, 200)
        << "filter loop allocates per symbol: " << allocs_1k
        << " @1k vs " << allocs_10k << " @10k";
}

// Coarse superlinear-latency backstop: 10x symbols must not cost a grossly
// superlinear multiple of wall time (a relative assertion only — never an
// absolute ns bound). This is NOT the regression detector. The precise
// per-symbol-heap shape that 7031c53 removed is carried load-independently and
// deterministically by ListSymbolsAllocationsDoNotScaleWithSymbolCount above
// (the operator-new counter reads ~186 vs ~10 189 allocs on the fix vs the
// regression — a >50x gap no scheduler noise can bridge). A wall-clock ratio
// CANNOT separate regression from fix on a shared suite: the two measured only
// 10.69x vs 13.26x on a quiet box (7031c53), a margin smaller than ordinary
// jitter, and the previous best-of-5 / 12.0 tripped under `ctest -j4` when one
// scheduling stall on the ~3.5ms 10k sample — while the ~0.3ms 1k sample
// caught a clean run — pushed the ratio to 13.62. Wall-clock is therefore kept
// only as a quadratric-blowup net: interleave many rounds so each side's
// minimum converges on its uncontended floor where one exists, and hold the
// bound above the largest contention-inflated reading rather than above the
// quiet mean. Quiet-machine baseline here: best-of-25 floor ~11x (12-core box);
// under sustained external load the ratio was measured up to ~17x, so the bound
// is set at 25x — ~2.3x the quiet floor and ~47% clear of the worst load spike,
// yet far below the ~100x a genuine O(n^2) collect walk would cost.
TEST_F(ListSymbolsScalingFixture,
       ListSymbolsTenfoldSymbolsScaleLinearly) {
    auto time_list_once = [](MasterIndex& idx) {
        nlohmann::json params = nlohmann::json::object();
        params["max"] = 10;
        auto start = std::chrono::steady_clock::now();
        auto result = handle_list_symbols(params, idx);
        auto ns = static_cast<long long>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
        EXPECT_FALSE(result.is_error) << result.text;
        return ns;
    };
    for (int warm = 0; warm < 3; ++warm) {  // retire cold-cache/branch outliers
        (void)time_list_once(*small_->indexer);
        (void)time_list_once(*big_->indexer);
    }
    long long best_small = std::numeric_limits<long long>::max();
    long long best_big = std::numeric_limits<long long>::max();
    for (int round = 0; round < 25; ++round) {  // interleave: equal exposure
        best_small = std::min(best_small, time_list_once(*small_->indexer));
        best_big = std::min(best_big, time_list_once(*big_->indexer));
    }
    // best_small is a single list_symbols call over a 1k-symbol index
    // (collect + sort + JSON, ~ms), an absolute reading that cannot measure
    // 0ns; the clamp never substitutes a fabricated denominator.
    double ratio = static_cast<double>(best_big) /
                   static_cast<double>(std::max<long long>(best_small, 1));
    std::printf("[ ListSymbolsLatency ] 1k=%.3fus 10k=%.3fus ratio=%.2f\n",
                best_small / 1e3, best_big / 1e3, ratio);
    EXPECT_LT(ratio, 25.0)
        << "10x symbols cost " << ratio << "x time (1k=" << best_small
        << "ns 10k=" << best_big << "ns)";
}

namespace {

// Mean per-call latency (microseconds) of a batch of k_calls list_symbols
// calls over `idx`, max=10 page (the shape every list_symbols scaling guard
// uses). A single call over a 10k-symbol index already costs a few
// milliseconds — above the scheduler quantum — so a modest batch widens each
// sample across many switch windows and the best-of-rounds minimum, taken
// inside an interleaved loop, drives each side to its uncontended floor even
// under `ctest -j4` contention. The handler result is checked but not parsed
// inside the timed loop: JSON parse cost is symmetric between corpora and
// would only inflate the numbers without sharpening the ratio.
double batch_list_symbols_us(MasterIndex& idx, int k_calls) {
    nlohmann::json params = nlohmann::json::object();
    params["max"] = 10;
    (void)handle_list_symbols(params, idx);  // retire cold-start allocations
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < k_calls; ++i) {
        EXPECT_FALSE(handle_list_symbols(params, idx).is_error);
    }
    auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::micro>(t1 - t0).count() /
           static_cast<double>(k_calls);
}

}  // namespace

// The list_symbols surface's LINEAR-IN-FILES negative control — the throat
// the symbol-scaling guards above cannot have. Those hold the file count
// constant (4 vs 4) and vary symbols, so a per-file corpus walk is invisible
// to them by construction; and the O(n^2) collect walk they DO reject against
// is a superlinear-SYMBOLS tripwire, not the file-count regression this task's
// acceptance names ("must still FAIL against a deliberately linear-in-files
// regression"). Here the two corpora share an identical total symbol count
// (10 000) but differ 10x in FILE count (10 files x 1000 vs 100 files x 100).
// The correct collect loop costs ~O(total symbols) per call — the outer file
// loop does only O(1) work per file — so latency must be flat in file count
// and the true ratio is ~1. A genuine linear-in-files regression (a corpus
// walk repeated per file, the exact shape get_entry_point_dependencies used
// to have) reads ~10x: the per-file scan runs 10x more often on the
// 100-file corpus while the symbol work is unchanged. Threshold 2.0 sits
// between the two, unchanged from the get_context guard, and is a RELATIVE
// bound only — never an absolute ns/µs SLO. Measurement is hardened the same
// way (interleaved batched samples, best-of-rounds minimum), and an
// unmeasurable small-side floor is skipped rather than fabricated into a
// denominator (index_performance_test.cpp's postings_remove_scaling_ratio
// rule). RED/GREEN evidence in the commit message.
TEST_F(ListSymbolsScalingFixture,
       ListSymbolsTenfoldFilesFlatInFileCount) {
    auto file_small = make_scaled_corpus(10, 1000);   // 10 files, 10 000 syms
    auto file_big = make_scaled_corpus(100, 100);     // 100 files, 10 000 syms
    ASSERT_TRUE(file_small != nullptr);
    ASSERT_TRUE(file_big != nullptr);

    // Pin the corpus invariant once, outside the timed loop: both sides walk
    // the SAME 10 000 symbols, only the file count differs (10x). If this
    // ever breaks the ratio below would compare apples to oranges.
    {
        nlohmann::json params = nlohmann::json::object();
        params["max"] = 1;
        EXPECT_EQ(nlohmann::json::parse(
                      handle_list_symbols(params, *file_small->indexer).text)
                      ["total"]
                          .get<int>(),
                  10000)
            << "10-file corpus must carry 10 000 symbols";
        EXPECT_EQ(nlohmann::json::parse(
                      handle_list_symbols(params, *file_big->indexer).text)
                      ["total"]
                          .get<int>(),
                  10000)
            << "100-file corpus must carry 10 000 symbols";
    }

    // A few-ms-per-call measurement: a 5-call batch (~12ms) is far above clock
    // resolution, and 20 interleaved rounds let each side's minimum settle on
    // its uncontended floor under load. The minimum takes many short samples
    // rather than few long ones: a short one is more often undisturbed. With 20
    // calls a batch the test needed 134 s under TSan on a quiet machine, and
    // passed its 300 s limit on a busy one.
    constexpr int kBatch = 5;
    constexpr int kRounds = 20;
    for (int warm = 0; warm < 3; ++warm) {  // retire cold-cache/branch outliers
        (void)batch_list_symbols_us(*file_small->indexer, 1);
        (void)batch_list_symbols_us(*file_big->indexer, 1);
    }
    double best_small = std::numeric_limits<double>::infinity();
    double best_big = std::numeric_limits<double>::infinity();
    for (int round = 0; round < kRounds; ++round) {  // interleave: equal exposure
        best_small = std::min(
            best_small, batch_list_symbols_us(*file_small->indexer, kBatch));
        best_big =
            std::min(best_big, batch_list_symbols_us(*file_big->indexer, kBatch));
    }
    // A 0µs/call floor is below clock resolution, not a fast measurement: it
    // would collapse the ratio onto best_big alone and report a false
    // regression. Widen the batch before concluding; skip honestly if still 0,
    // never substitute a fabricated denominator.
    if (best_small <= 0.0) {
        std::error_code ec;
        std::filesystem::remove_all(file_small->dir, ec);
        std::filesystem::remove_all(file_big->dir, ec);
        GTEST_SKIP() << "10-file list_symbols floor measured " << best_small
                     << "us/call: below this host's clock resolution, "
                        "scaling ratio unmeasurable (no fabricated "
                        "denominator substituted)";
    }
    double ratio = best_big / best_small;
    std::printf(
        "[ ListSymbolsFileScaling ] 10file=%.3fus/call 100file=%.3fus/call "
        "ratio=%.2f\n",
        best_small, best_big, ratio);
    std::fflush(stdout);
    EXPECT_LT(ratio, 2.0)
        << "list_symbols cost scaled with file count, not symbol count: "
        << "10x files at constant 10k symbols cost " << best_big
        << "us/call vs " << best_small << "us/call (per-file scan suspected)";

    std::error_code ec;
    std::filesystem::remove_all(file_small->dir, ec);
    std::filesystem::remove_all(file_big->dir, ec);
}

}  // namespace
}  // namespace mcp
}  // namespace lci
