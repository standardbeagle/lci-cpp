// The files that once made an index server grow without bound, generated at
// the sizes that reach each defense, and held to one bound on heap: what the
// admitted ones cost per byte. Each defense has a test of its own for what it
// leaves out; this one is for what the whole stack costs, on every build,
// where index_size_smoke_test needs gigabytes of fetched repositories.
//
// Memory is glibc's mallinfo2, bytes in use in all arenas: exact for a corpus
// this small, where RSS is mostly arena chunking.

#include <lci/config.h>
#include <lci/indexing/master_index.h>
#include <lci/indexing/pipeline_scanner.h>

#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "helpers/unique_temp.h"

#if defined(__GLIBC__)
#include <malloc.h>
#endif

// A sanitizer has its own allocator, of which mallinfo2 knows nothing.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define LCI_HEAP_UNREADABLE 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define LCI_HEAP_UNREADABLE 1
#endif
#endif

namespace lci {
namespace {

namespace fs = std::filesystem;

constexpr int64_t kKiB = 1024;
constexpr int64_t kMiB = 1024 * kKiB;

// Heap per admitted byte of the parse-capped C file, the data file and the
// one-line bundle together. DisabledCapsExceedTheBound shows that it can fail.
constexpr double kHostileCeiling = 2.1;

class Tree {
  public:
    Tree() : root_(test::unique_temp_dir("lci_defense_")) {
        fs::create_directories(root_);
    }
    ~Tree() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    Tree(const Tree&) = delete;
    Tree& operator=(const Tree&) = delete;

    const fs::path& root() const { return root_; }

    void write(const std::string& rel, const std::string& content) const {
        const fs::path path = root_ / rel;
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << content;
    }

  private:
    fs::path root_;
};

std::string c_functions(const std::string& prefix, int64_t min_bytes) {
    std::string out;
    for (int i = 0; static_cast<int64_t>(out.size()) < min_bytes; ++i) {
        out += "int " + prefix + std::to_string(i) +
               "(int x) {\n    return x * " + std::to_string(i) + " + 1;\n}\n";
    }
    return out;
}

// Lines of tokens that no two share: the data file that took 26 GB.
std::string unique_tokens(int64_t min_bytes) {
    std::string out;
    std::mt19937_64 rng(20260928);
    char line[128];
    while (static_cast<int64_t>(out.size()) < min_bytes) {
        std::snprintf(line, sizeof(line),
                      "{\"id\":\"%016llx\",\"trace\":\"%016llx\"}\n",
                      static_cast<unsigned long long>(rng()),
                      static_cast<unsigned long long>(rng()));
        out += line;
    }
    return out;
}

std::string one_line_bundle(int64_t min_bytes) {
    std::string out;
    for (int i = 0; static_cast<int64_t>(out.size()) < min_bytes; ++i) {
        out += "var a" + std::to_string(i) + "=function(e,t){return e+t*" +
               std::to_string(i) + "};";
    }
    return out;
}

void write_ordinary(const Tree& tree) {
    tree.write("src/control.c", c_functions("lci_control_", 64 * kKiB));
}

void write_hostile(const Tree& tree) {
    // Above index.max_parse_file_size (2 MB): text-indexed, not parsed.
    tree.write("big/parse_capped.c", c_functions("lci_capped_", 3 * kMiB));
    tree.write("data/events.ldjson", unique_tokens(4 * kMiB));
    // No name says that it is minified; only its content does.
    tree.write("public/app.js", one_line_bundle(1536 * kKiB));
}

struct Cost {
    int64_t admitted_bytes{};
    int64_t heap_bytes{};
};

Cost index_cost(const Config& cfg) {
    Cost cost;
#if defined(__GLIBC__)
    auto heap_in_use = [] {
        malloc_trim(0);
        const struct mallinfo2 info = mallinfo2();
        return static_cast<int64_t>(info.uordblks + info.hblkhd);
    };
    for (const auto& task : FileScanner(cfg).scan().tasks) {
        cost.admitted_bytes += task.size;
    }
    const int64_t before = heap_in_use();
    MasterIndex index(cfg);
    EXPECT_TRUE(index.index_directory(cfg.project.root));
    cost.heap_bytes = heap_in_use() - before;
#else
    (void)cfg;
#endif
    return cost;
}

// Heap per byte of what the hostile files add to an ordinary tree.
double hostile_ratio(bool capped) {
    auto config_for = [capped](const Tree& tree) {
        Config cfg = make_default_config();
        cfg.project.root = tree.root().string();
        cfg.index.watch_mode = false;
        if (!capped) {
            cfg.index.max_parse_file_size = 0;  // 0: no cap
            cfg.index.data_file_token_cap = 0;
        }
        return cfg;
    };
    Tree ordinary;
    write_ordinary(ordinary);
    const Cost base = index_cost(config_for(ordinary));

    Tree hostile;
    write_ordinary(hostile);
    write_hostile(hostile);
    const Cost cost = index_cost(config_for(hostile));

    const int64_t bytes = cost.admitted_bytes - base.admitted_bytes;
    EXPECT_GT(bytes, 8 * kMiB) << "the hostile files must be admitted";
    const double ratio =
        static_cast<double>(cost.heap_bytes - base.heap_bytes) /
        static_cast<double>(bytes);
    std::printf("[defense] caps %s: hostile %.1f MB, heap %.2fx\n",
                capped ? "on" : "off",
                static_cast<double>(bytes) / static_cast<double>(kMiB), ratio);
    return ratio;
}

class IndexDefense : public ::testing::Test {
  protected:
    void SetUp() override {
#if !defined(__GLIBC__) || defined(LCI_HEAP_UNREADABLE)
        GTEST_SKIP() << "heap accounting needs glibc's own allocator";
#endif
    }
};

TEST_F(IndexDefense, HostileFilesStayWithinTheHeapBound) {
    EXPECT_LE(hostile_ratio(/*capped=*/true), kHostileCeiling)
        << "a defense no longer bounds what these files cost";
}

// A bound that holds with the caps off would guard nothing.
TEST_F(IndexDefense, DisabledCapsExceedTheBound) {
    EXPECT_GT(hostile_ratio(/*capped=*/false), kHostileCeiling);
}

}  // namespace
}  // namespace lci
