#include <gtest/gtest.h>

#include <lci/core/symbol_store.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace lci {
namespace {

// ---------------------------------------------------------------------------
// Helper to create test symbols
// ---------------------------------------------------------------------------
EnhancedSymbol make_symbol(SymbolID id, const std::string& name,
                           SymbolType type, FileID file_id,
                           int line, int column,
                           int end_line, int end_column) {
    EnhancedSymbol es;
    es.id = id;
    es.symbol.name = name;
    es.symbol.type = type;
    es.symbol.file_id = file_id;
    es.symbol.line = line;
    es.symbol.column = column;
    es.symbol.end_line = end_line;
    es.symbol.end_column = end_column;
    return es;
}

// ---------------------------------------------------------------------------
// SymbolStore - basic operations
// ---------------------------------------------------------------------------
TEST(SymbolStoreTest, EmptyStore) {
    SymbolStore store;
    EXPECT_EQ(store.size(), 0);
    EXPECT_EQ(store.get(1), nullptr);
    EXPECT_TRUE(store.get_all().empty());
}

TEST(SymbolStoreTest, SetAndGet) {
    SymbolStore store;
    auto sym = make_symbol(100, "foo", SymbolType::Function, 1, 10, 0, 20, 0);
    store.set(100, sym);

    EXPECT_EQ(store.size(), 1);
    const auto* found = store.get(100);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->symbol.name, "foo");
    EXPECT_EQ(found->id, 100u);
}

TEST(SymbolStoreTest, SetUpdatesExisting) {
    SymbolStore store;
    store.set(100, make_symbol(100, "foo", SymbolType::Function, 1, 10, 0, 20, 0));
    store.set(100, make_symbol(100, "bar", SymbolType::Method, 1, 10, 0, 20, 0));

    EXPECT_EQ(store.size(), 1);
    EXPECT_EQ(store.get(100)->symbol.name, "bar");
    EXPECT_EQ(store.stats().total_functions, 0);
    EXPECT_EQ(store.stats().total_methods, 1);
}

TEST(SymbolStoreTest, Remove) {
    SymbolStore store;
    store.set(1, make_symbol(1, "a", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "b", SymbolType::Method, 1, 6, 0, 10, 0));
    store.set(3, make_symbol(3, "c", SymbolType::Class, 1, 11, 0, 20, 0));

    EXPECT_TRUE(store.remove(2));
    EXPECT_EQ(store.size(), 2);
    EXPECT_EQ(store.get(2), nullptr);
    EXPECT_NE(store.get(1), nullptr);
    EXPECT_NE(store.get(3), nullptr);
}

// A copy shares its memory with the original until one of them is written,
// also when the original is gone by then.
TEST(SymbolStoreTest, RemoveFromACopyThatOutlivesItsOriginal) {
    auto original = std::make_unique<SymbolStore>();
    for (SymbolID id = 1; id <= 3; ++id) {
        original->set(id, make_symbol(id, "a_name_too_long_to_be_inline_" +
                                              std::to_string(id),
                                      SymbolType::Function, 1, 1, 0, 5, 0));
    }
    SymbolStore copy = *original;
    original.reset();
    EXPECT_TRUE(copy.remove(1));
    ASSERT_NE(copy.get(3), nullptr);
    EXPECT_EQ(copy.get(3)->symbol.name, "a_name_too_long_to_be_inline_3");
}

TEST(SymbolStoreTest, RemoveNonExistent) {
    SymbolStore store;
    EXPECT_FALSE(store.remove(999));
}

TEST(SymbolStoreTest, Clear) {
    SymbolStore store;
    store.set(1, make_symbol(1, "a", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "b", SymbolType::Method, 1, 6, 0, 10, 0));
    store.clear();

    EXPECT_EQ(store.size(), 0);
    EXPECT_EQ(store.get(1), nullptr);
    EXPECT_EQ(store.stats().total_symbols, 0);
}

TEST(SymbolStoreTest, GetAllReturnsSpan) {
    SymbolStore store;
    store.set(1, make_symbol(1, "a", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "b", SymbolType::Method, 1, 6, 0, 10, 0));

    auto all = store.get_all();
    EXPECT_EQ(static_cast<int>(all.size()), 2);
}

TEST(SymbolStoreTest, GetIds) {
    SymbolStore store;
    store.set(10, make_symbol(10, "x", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(20, make_symbol(20, "y", SymbolType::Function, 1, 6, 0, 10, 0));

    auto ids = store.get_ids();
    EXPECT_EQ(ids.size(), 2u);
    std::sort(ids.begin(), ids.end());
    EXPECT_EQ(ids[0], 10u);
    EXPECT_EQ(ids[1], 20u);
}

TEST(SymbolStoreTest, Range) {
    SymbolStore store;
    store.set(1, make_symbol(1, "a", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "b", SymbolType::Method, 1, 6, 0, 10, 0));
    store.set(3, make_symbol(3, "c", SymbolType::Class, 1, 11, 0, 20, 0));

    int count = 0;
    store.range([&](SymbolID, const EnhancedSymbol&) {
        ++count;
        return true;
    });
    EXPECT_EQ(count, 3);
}

TEST(SymbolStoreTest, RangeEarlyStop) {
    SymbolStore store;
    store.set(1, make_symbol(1, "a", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "b", SymbolType::Method, 1, 6, 0, 10, 0));

    int count = 0;
    store.range([&](SymbolID, const EnhancedSymbol&) {
        ++count;
        return false;
    });
    EXPECT_EQ(count, 1);
}

// ---------------------------------------------------------------------------
// SymbolStore - secondary indices
// ---------------------------------------------------------------------------
TEST(SymbolStoreTest, SymbolsByFile) {
    SymbolStore store;
    store.set(1, make_symbol(1, "a", SymbolType::Function, 10, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "b", SymbolType::Method, 10, 6, 0, 10, 0));
    store.set(3, make_symbol(3, "c", SymbolType::Class, 20, 1, 0, 20, 0));

    auto file10 = store.get_symbols_by_file(10);
    EXPECT_EQ(static_cast<int>(file10.size()), 2);

    auto file20 = store.get_symbols_by_file(20);
    EXPECT_EQ(static_cast<int>(file20.size()), 1);

    auto file99 = store.get_symbols_by_file(99);
    EXPECT_TRUE(file99.empty());
}

TEST(SymbolStoreTest, SymbolsByName) {
    SymbolStore store;
    store.set(1, make_symbol(1, "init", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "init", SymbolType::Function, 2, 1, 0, 5, 0));
    store.set(3, make_symbol(3, "main", SymbolType::Function, 1, 6, 0, 10, 0));

    auto init_syms = store.get_symbols_by_name("init");
    EXPECT_EQ(static_cast<int>(init_syms.size()), 2);

    auto main_syms = store.get_symbols_by_name("main");
    EXPECT_EQ(static_cast<int>(main_syms.size()), 1);
}

TEST(SymbolStoreTest, MembersByLastName) {
    SymbolStore store;
    const auto method = [](SymbolID id, const char* name) {
        return make_symbol(id, name, SymbolType::Method, 1, 1, 0, 5, 0);
    };
    store.set(1, method(1, "Plan::Reset"));
    store.set(2, method(2, "Clock::Reset"));
    store.set(3, method(3, "Reset"));

    const auto ids = [&store] {
        const auto found = store.get_members_by_last_name("Reset");
        return std::vector<SymbolID>(found.begin(), found.end());
    };
    EXPECT_EQ(ids(), (std::vector<SymbolID>{1, 2}));
    EXPECT_TRUE(store.get_members_by_last_name("set").empty());

    store.set(1, method(1, "Plan::Start"));
    EXPECT_EQ(ids(), (std::vector<SymbolID>{2}));
    EXPECT_EQ(store.get_members_by_last_name("Start").size(), 1u);

    store.remove(2);
    EXPECT_TRUE(ids().empty());
}

// ---------------------------------------------------------------------------
// SymbolStore - statistics
// ---------------------------------------------------------------------------
TEST(SymbolStoreTest, StatsTracking) {
    SymbolStore store;
    store.set(1, make_symbol(1, "f1", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "m1", SymbolType::Method, 1, 6, 0, 10, 0));
    store.set(3, make_symbol(3, "c1", SymbolType::Class, 1, 11, 0, 20, 0));
    store.set(4, make_symbol(4, "v1", SymbolType::Variable, 1, 21, 0, 22, 0));
    store.set(5, make_symbol(5, "k1", SymbolType::Constant, 1, 23, 0, 24, 0));

    const auto& s = store.stats();
    EXPECT_EQ(s.total_symbols, 5);
    EXPECT_EQ(s.total_functions, 1);
    EXPECT_EQ(s.total_methods, 1);
    EXPECT_EQ(s.total_classes, 1);
    EXPECT_EQ(s.total_variables, 1);
    EXPECT_EQ(s.total_constants, 1);
    EXPECT_EQ(s.files_indexed, 1);
}

TEST(SymbolStoreTest, StatsAfterRemove) {
    SymbolStore store;
    store.set(1, make_symbol(1, "f1", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "f2", SymbolType::Function, 1, 6, 0, 10, 0));
    store.remove(1);

    EXPECT_EQ(store.stats().total_symbols, 1);
    EXPECT_EQ(store.stats().total_functions, 1);
}

TEST(SymbolStoreTest, GetEntryPoints) {
    SymbolStore store;
    auto sym1 = make_symbol(1, "public_fn", SymbolType::Function, 1, 1, 0, 5, 0);
    sym1.is_exported = true;
    store.set(1, sym1);

    auto sym2 = make_symbol(2, "private_fn", SymbolType::Function, 1, 6, 0, 10, 0);
    sym2.is_exported = false;
    store.set(2, sym2);

    auto sym3 = make_symbol(3, "public_method", SymbolType::Method, 1, 11, 0, 20, 0);
    sym3.is_exported = true;
    store.set(3, sym3);

    auto sym4 = make_symbol(4, "public_class", SymbolType::Class, 1, 21, 0, 30, 0);
    sym4.is_exported = true;
    store.set(4, sym4);

    auto entries = store.get_entry_points();
    EXPECT_EQ(entries.size(), 2u);
}

TEST(SymbolStoreTest, GetTopSymbols) {
    SymbolStore store;

    auto sym1 = make_symbol(1, "popular", SymbolType::Function, 1, 1, 0, 5, 0);
    sym1.incoming_ref_count = static_cast<int>(10);
    store.set(1, sym1);

    auto sym2 = make_symbol(2, "medium", SymbolType::Function, 1, 6, 0, 10, 0);
    sym2.incoming_ref_count = static_cast<int>(5);
    store.set(2, sym2);

    auto sym3 = make_symbol(3, "unpopular", SymbolType::Function, 1, 11, 0, 20, 0);
    store.set(3, sym3);

    auto top = store.get_top_symbols(2);
    ASSERT_EQ(top.size(), 2u);
    EXPECT_EQ(top[0], 1u);
    EXPECT_EQ(top[1], 2u);
}

TEST(SymbolStoreTest, RebuildIndices) {
    SymbolStore store;
    store.set(1, make_symbol(1, "a", SymbolType::Function, 10, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "b", SymbolType::Method, 20, 6, 0, 10, 0));

    store.rebuild_indices();

    EXPECT_EQ(store.stats().total_symbols, 2);
    EXPECT_EQ(static_cast<int>(store.get_symbols_by_file(10).size()), 1);
    EXPECT_EQ(static_cast<int>(store.get_symbols_by_file(20).size()), 1);
}

// ---------------------------------------------------------------------------
// SymbolStore - swap-and-delete correctness
// ---------------------------------------------------------------------------
TEST(SymbolStoreTest, SwapAndDeleteMaintainsCorrectness) {
    SymbolStore store;
    store.set(1, make_symbol(1, "first", SymbolType::Function, 1, 1, 0, 5, 0));
    store.set(2, make_symbol(2, "second", SymbolType::Method, 1, 6, 0, 10, 0));
    store.set(3, make_symbol(3, "third", SymbolType::Class, 1, 11, 0, 20, 0));

    store.remove(1);

    EXPECT_EQ(store.get(2)->symbol.name, "second");
    EXPECT_EQ(store.get(3)->symbol.name, "third");
    EXPECT_EQ(store.size(), 2);
}

// ---------------------------------------------------------------------------
// SymbolStore - O(1) lookup benchmark
// ---------------------------------------------------------------------------
namespace {

SymbolStore make_filled_store(int n) {
    SymbolStore store(n);
    for (int i = 1; i <= n; ++i) {
        store.set(static_cast<SymbolID>(i),
                  make_symbol(static_cast<SymbolID>(i),
                              "sym_" + std::to_string(i),
                              SymbolType::Function, 1,
                              i, 0, i + 10, 0));
    }
    return store;
}

long long best_ns_per_lookup(const SymbolStore& store, int n, int batches) {
    volatile const EnhancedSymbol* ptr = nullptr;
    long long best = std::numeric_limits<long long>::max();
    for (int batch = 0; batch < batches; ++batch) {
        auto start = std::chrono::steady_clock::now();
        for (int iter = 0; iter < 20000; ++iter) {
            auto id = static_cast<SymbolID>((iter % n) + 1);
            ptr = store.get(id);
        }
        auto elapsed = std::chrono::steady_clock::now() - start;
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      elapsed).count();
        best = std::min<long long>(best, ns / 20000);
    }
    (void)ptr;
    return best;
}

}  // namespace

TEST(SymbolStoreTest, BenchmarkLookup) {
    // O(1)-ness is asserted RELATIVELY: per-lookup cost must not scale with
    // store size (10x symbols -> ~1x cost; O(n) would read ~10x). An
    // absolute-ns bound — even best-of-K — still failed on the CI runner in
    // a -O0 debug build under full-matrix load; a ratio of two interleaved
    // best-of-K minima is immune to both the build type and the load.
    SymbolStore small = make_filled_store(1000);
    SymbolStore big = make_filled_store(10000);

    long long best_small = std::numeric_limits<long long>::max();
    long long best_big = std::numeric_limits<long long>::max();
    for (int round = 0; round < 10; ++round) {  // interleave: equal exposure
        best_small = std::min(best_small, best_ns_per_lookup(small, 1000, 5));
        best_big = std::min(best_big, best_ns_per_lookup(big, 10000, 5));
    }

    // best_small is a per-lookup AVERAGE over 20000 iterations x 5 batches
    // (best_ns_per_lookup divides by the iteration count), so it cannot round
    // to zero -- timing overhead alone exceeds 1ns/lookup. The clamp never
    // hides an unmeasurable denominator.
    const double ratio = static_cast<double>(best_big) /
                         static_cast<double>(std::max<long long>(best_small, 1));
    EXPECT_LT(ratio, 3.0)
        << "per-lookup cost scaled with store size (O(1) expected): "
        << best_small << "ns @1k vs " << best_big << "ns @10k";
    // Loose sanity ceiling only — generous enough for a loaded -O0 build.
    EXPECT_LT(best_big, 50000) << "lookup pathologically slow";
}

// ---------------------------------------------------------------------------
// SymbolLocationIndex - basic operations
// ---------------------------------------------------------------------------
TEST(SymbolLocationIndexTest, EmptyIndex) {
    SymbolLocationIndex idx;
    EXPECT_EQ(idx.file_count(), 0);
    EXPECT_EQ(idx.total_symbols(), 0);
    EXPECT_FALSE(idx.find_symbol_at_position(1, 1, 0).has_value());
    EXPECT_EQ(idx.find_symbol_id_at_position(1, 1, 0), 0u);
}

TEST(SymbolLocationIndexTest, IndexAndFindSingleLine) {
    SymbolLocationIndex idx;

    std::vector<Symbol> symbols;
    Symbol s;
    s.name = "foo";
    s.type = SymbolType::Function;
    s.file_id = 1;
    s.line = 5;
    s.column = 4;
    s.end_line = 5;
    s.end_column = 20;
    symbols.push_back(s);

    std::vector<EnhancedSymbol> enhanced;
    EnhancedSymbol es;
    es.id = 42;
    es.symbol = s;
    enhanced.push_back(es);

    idx.index_file_symbols(1, symbols, enhanced);

    auto found = idx.find_symbol_at_position(1, 5, 10);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->name, "foo");

    EXPECT_EQ(idx.find_symbol_id_at_position(1, 5, 10), 42u);
}

TEST(SymbolLocationIndexTest, FindMostSpecific) {
    SymbolLocationIndex idx;

    std::vector<Symbol> symbols;
    Symbol outer;
    outer.name = "MyClass";
    outer.type = SymbolType::Class;
    outer.file_id = 1;
    outer.line = 1;
    outer.column = 0;
    outer.end_line = 50;
    outer.end_column = 1;
    symbols.push_back(outer);

    Symbol inner;
    inner.name = "my_method";
    inner.type = SymbolType::Method;
    inner.file_id = 1;
    inner.line = 10;
    inner.column = 4;
    inner.end_line = 20;
    inner.end_column = 5;
    symbols.push_back(inner);

    std::vector<EnhancedSymbol> enhanced;
    EnhancedSymbol es1;
    es1.id = 1;
    es1.symbol = outer;
    enhanced.push_back(es1);
    EnhancedSymbol es2;
    es2.id = 2;
    es2.symbol = inner;
    enhanced.push_back(es2);

    idx.index_file_symbols(1, symbols, enhanced);

    auto found = idx.find_symbol_at_position(1, 15, 8);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->name, "my_method");
}

TEST(SymbolLocationIndexTest, PositionOutsideAllSymbols) {
    SymbolLocationIndex idx;

    std::vector<Symbol> symbols;
    Symbol s;
    s.name = "foo";
    s.type = SymbolType::Function;
    s.file_id = 1;
    s.line = 10;
    s.column = 0;
    s.end_line = 20;
    s.end_column = 1;
    symbols.push_back(s);

    std::vector<EnhancedSymbol> enhanced;
    EnhancedSymbol es;
    es.id = 1;
    es.symbol = s;
    enhanced.push_back(es);

    idx.index_file_symbols(1, symbols, enhanced);

    EXPECT_FALSE(idx.find_symbol_at_position(1, 5, 0).has_value());
    EXPECT_FALSE(idx.find_symbol_at_position(1, 25, 0).has_value());
}

TEST(SymbolLocationIndexTest, GetFileSymbols) {
    SymbolLocationIndex idx;

    std::vector<Symbol> symbols;
    for (int i = 0; i < 3; ++i) {
        Symbol s;
        s.name = "sym_" + std::to_string(i);
        s.type = SymbolType::Function;
        s.file_id = 1;
        s.line = i * 10 + 1;
        s.column = 0;
        s.end_line = i * 10 + 5;
        s.end_column = 0;
        symbols.push_back(s);
    }

    std::vector<EnhancedSymbol> enhanced;
    for (int i = 0; i < 3; ++i) {
        EnhancedSymbol es;
        es.id = static_cast<SymbolID>(i + 1);
        es.symbol = symbols[static_cast<size_t>(i)];
        enhanced.push_back(es);
    }

    idx.index_file_symbols(1, symbols, enhanced);

    auto file_syms = idx.get_file_symbols(1);
    EXPECT_EQ(file_syms.size(), 3u);
}

TEST(SymbolLocationIndexTest, RemoveFile) {
    SymbolLocationIndex idx;

    std::vector<Symbol> symbols;
    Symbol s;
    s.name = "foo";
    s.type = SymbolType::Function;
    s.file_id = 1;
    s.line = 1;
    s.column = 0;
    s.end_line = 10;
    s.end_column = 0;
    symbols.push_back(s);

    std::vector<EnhancedSymbol> enhanced;
    EnhancedSymbol es;
    es.id = 1;
    es.symbol = s;
    enhanced.push_back(es);

    idx.index_file_symbols(1, symbols, enhanced);
    EXPECT_EQ(idx.file_count(), 1);

    idx.remove_file(1);
    EXPECT_EQ(idx.file_count(), 0);
    EXPECT_FALSE(idx.find_symbol_at_position(1, 5, 0).has_value());
}

TEST(SymbolLocationIndexTest, Clear) {
    SymbolLocationIndex idx;

    std::vector<Symbol> symbols;
    Symbol s;
    s.name = "foo";
    s.type = SymbolType::Function;
    s.file_id = 1;
    s.line = 1;
    s.column = 0;
    s.end_line = 10;
    s.end_column = 0;
    symbols.push_back(s);

    std::vector<EnhancedSymbol> enhanced;
    EnhancedSymbol es;
    es.id = 1;
    es.symbol = s;
    enhanced.push_back(es);

    idx.index_file_symbols(1, symbols, enhanced);
    idx.index_file_symbols(2, symbols, enhanced);

    idx.clear();
    EXPECT_EQ(idx.file_count(), 0);
    EXPECT_EQ(idx.total_symbols(), 0);
}

TEST(SymbolLocationIndexTest, MultiLineSymbolLookup) {
    SymbolLocationIndex idx;

    std::vector<Symbol> symbols;
    Symbol s;
    s.name = "big_function";
    s.type = SymbolType::Function;
    s.file_id = 1;
    s.line = 5;
    s.column = 0;
    s.end_line = 50;
    s.end_column = 1;
    symbols.push_back(s);

    std::vector<EnhancedSymbol> enhanced;
    EnhancedSymbol es;
    es.id = 99;
    es.symbol = s;
    enhanced.push_back(es);

    idx.index_file_symbols(1, symbols, enhanced);

    EXPECT_EQ(idx.find_symbol_id_at_position(1, 5, 0), 99u);
    EXPECT_EQ(idx.find_symbol_id_at_position(1, 8, 4), 99u);
    EXPECT_EQ(idx.find_symbol_id_at_position(1, 50, 0), 99u);
}

TEST(SymbolLocationIndexTest, BenchmarkPositionLookup) {
    // This test guards the *complexity* of position lookup (binary search over
    // per-file line ranges, expected ~O(log n)), not an absolute latency SLA.
    // An absolute wall-clock ceiling flakes when the suite runs under -j load
    // (a 5us op can't reliably beat fully saturated cores). Instead we measure
    // best-of-K per-lookup at a small N and a 16x-larger N: CPU contention
    // scales both measurements equally, so their ratio is load-invariant. A
    // regression to O(n) would blow the ratio up ~16x; O(log n) keeps it ~1.4x.
    auto build = [](SymbolLocationIndex& idx, int n) {
        std::vector<Symbol> symbols;
        std::vector<EnhancedSymbol> enhanced;
        symbols.reserve(static_cast<size_t>(n));
        enhanced.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            Symbol s;
            s.name = "func_" + std::to_string(i);
            s.type = SymbolType::Function;
            s.file_id = 1;
            s.line = i * 10 + 1;
            s.column = 0;
            s.end_line = i * 10 + 8;
            s.end_column = 1;
            symbols.push_back(s);

            EnhancedSymbol es;
            es.id = static_cast<SymbolID>(i + 1);
            es.symbol = s;
            enhanced.push_back(es);
        }
        idx.index_file_symbols(1, symbols, enhanced);
    };

    // Best-of-K min per-lookup (ns) for an index of n symbols — see
    // BenchmarkLookup for why the minimum across short batches is the
    // contention-robust estimator.
    auto measure = [](SymbolLocationIndex& idx, int n) -> double {
        volatile SymbolID result = 0;
        long long best_ns_x1000 = std::numeric_limits<long long>::max();
        for (int batch = 0; batch < 50; ++batch) {
            auto start = std::chrono::steady_clock::now();
            for (int iter = 0; iter < 20000; ++iter) {
                int line = (iter % n) * 10 + 3;
                result = idx.find_symbol_id_at_position(1, line, 4);
            }
            auto elapsed = std::chrono::steady_clock::now() - start;
            auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
            best_ns_x1000 = std::min<long long>(best_ns_x1000, (ns * 1000) / 20000);
        }
        (void)result;
        return static_cast<double>(best_ns_x1000) / 1000.0;
    };

    constexpr int kSmall = 256;
    constexpr int kLarge = 4096;  // 16x

    SymbolLocationIndex small_idx;
    SymbolLocationIndex large_idx;
    build(small_idx, kSmall);
    build(large_idx, kLarge);

    double t_small = measure(small_idx, kSmall);
    double t_large = measure(large_idx, kLarge);

    // Load-invariant complexity guard: a 16x size increase must not scale the
    // per-lookup cost anywhere near linearly. O(log n) predicts ~1.5x; a bound
    // of 6x still catches an O(n)/O(sqrt n) regression while tolerating cache
    // effects and timer noise. Guard against a zero small-time division.
    ASSERT_GT(t_small, 0.0);
    double ratio = t_large / t_small;
    EXPECT_LT(ratio, 6.0)
        << "position lookup scaled " << ratio << "x for a 16x symbol increase ("
        << t_small << "ns -> " << t_large << "ns); expected sub-linear (~O(log n))";

    // Loose absolute backstop: catches total breakage (e.g. a 1000x blowup)
    // without flaking under -j contention the way a tight ceiling would.
    EXPECT_LT(t_large, 200000.0) << "position lookup absurdly slow: " << t_large << "ns";
}

// ---------------------------------------------------------------------------
// SymbolStore - set() update path complexity
//
// ReferenceTracker::apply_enrichment re-sets every symbol of a file after
// building the enhanced list, i.e. calls set() with an id that already
// exists. On d84a94a that path did an erase(remove()) over the symbol's
// name bucket for every re-set, so one pass costs sum(bucket sizes):
// 10x symbols sharing the same handful of names cost ~100x, quadratic on
// the serial integrator thread. Pin: per-symbol re-set cost must not grow
// with bucket size. Both stores hold the same symbol count and only the name
// bucket differs. Comparing two sizes instead measures the CPU cache, which
// alone moves the per-symbol cost 3.7x between 2,000 and 20,000 symbols on a
// correct build (clang, 2026-10-20).
// ---------------------------------------------------------------------------
TEST(SymbolStoreTest, SetUpdateCostPerSymbolIndependentOfNameBucketSize) {
    constexpr int kSymbolCount = 20000;
    constexpr int kSharedNameCount = 5;
    auto build = [](bool shared_names) {
        static const char* kNames[kSharedNameCount] = {
            "render", "get", "set", "init", "constructor"};
        SymbolStore store(kSymbolCount);
        for (int i = 0; i < kSymbolCount; ++i) {
            // One file per symbol so the file bucket stays size 1 and the
            // measured dimension is the shared-name bucket.
            const std::string name =
                shared_names ? kNames[i % kSharedNameCount]
                             : "unique_" + std::to_string(i);
            store.set(static_cast<SymbolID>(i + 1),
                      make_symbol(static_cast<SymbolID>(i + 1),
                                  name, SymbolType::Function,
                                  static_cast<FileID>(i + 1), i + 1, 0,
                                  i + 2, 0));
        }
        return store;
    };
    // One apply_enrichment-shaped pass: re-set every existing id with its
    // current data (what apply_enrichment does for un-enriched symbols).
    auto reset_pass = [](SymbolStore& store,
                         std::vector<EnhancedSymbol>& snapshot) {
        auto start = std::chrono::steady_clock::now();
        for (auto& es : snapshot) {
            store.set(es.id, es);
        }
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count();
        return ns / static_cast<long long>(snapshot.size());
    };
    auto take_snapshot = [](SymbolStore& store) {
        std::vector<EnhancedSymbol> v;
        auto all = store.get_all();
        v.assign(all.begin(), all.end());
        return v;
    };
    SymbolStore unique = build(false);
    SymbolStore shared = build(true);
    auto unique_snap = take_snapshot(unique);
    auto shared_snap = take_snapshot(shared);
    (void)reset_pass(unique, unique_snap);  // warmup
    (void)reset_pass(shared, shared_snap);

    // The two sides take turns, and the best turn counts. Load on the machine
    // would have to hit the shared side alone in every turn to fail a correct
    // build; a cost that grows with the bucket is there in every turn.
    double ratio = std::numeric_limits<double>::max();
    long long unique_ns = 0;
    long long shared_ns = 0;
    for (int turn = 0; turn < 7; ++turn) {
        const long long u = reset_pass(unique, unique_snap);
        const long long s = reset_pass(shared, shared_snap);
        const double r =
            static_cast<double>(s) / static_cast<double>(std::max(u, 1LL));
        if (r < ratio) {
            ratio = r;
            unique_ns = u;
            shared_ns = s;
        }
    }
    EXPECT_EQ(unique.stats().total_symbols, kSymbolCount);
    EXPECT_EQ(shared.stats().total_symbols, kSymbolCount);
    EXPECT_EQ(unique.get_symbols_by_name("render").size(), 0u);
    EXPECT_EQ(shared.get_symbols_by_name("render").size(),
              static_cast<size_t>(kSymbolCount / kSharedNameCount));
    std::printf("[ SetUpdateScaling ] unique=%lldns/sym shared=%lldns/sym ratio=%.2f\n",
                unique_ns, shared_ns, ratio);
    std::fflush(stdout);
    EXPECT_LT(ratio, 3.0)
        << "re-set cost per symbol grew with the shared-name bucket "
           "(quadratic apply_enrichment suspected): unique="
        << unique_ns << "ns shared=" << shared_ns << "ns";
}

TEST(SymbolLocationIndexTest, SyntheticFallbackIdReservesHighBit) {
    // index_file_symbols without enhanced symbols synthesizes ids from
    // (line, column, i). Those must carry the reserved high bit so they
    // can never alias a sequential ReferenceTracker SymbolID.
    SymbolLocationIndex idx;
    std::vector<Symbol> symbols;
    for (int i = 0; i < 3; ++i) {
        Symbol s;
        s.name = "f" + std::to_string(i);
        s.type = SymbolType::Function;
        s.file_id = 7;
        s.line = i * 10 + 1;
        s.column = 0;
        s.end_line = i * 10 + 5;
        s.end_column = 1;
        symbols.push_back(s);
    }
    idx.index_file_symbols(7, symbols, {});

    for (int i = 0; i < 3; ++i) {
        SymbolID id = idx.find_symbol_id_at_position(7, i * 10 + 2, 0);
        ASSERT_NE(id, 0u) << "no symbol found at line " << (i * 10 + 2);
        EXPECT_NE(id & kSyntheticSymbolIdBit, 0u)
            << "synthetic fallback id " << id
            << " collides with the sequential id space (high bit not set)";
    }
}

}  // namespace
}  // namespace lci
