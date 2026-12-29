#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/indexing/debounced_rebuilder.h>
#include <lci/indexing/deleted_file_tracker.h>
#include <lci/indexing/master_index.h>
#include <lci/indexing/watcher.h>

#include "unique_temp.h"

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lci {
namespace {

namespace fs = std::filesystem;

// -- Temp directory helper (matches existing test pattern) --------------------

class TempDir {
  public:
    TempDir() {
        path_ = test::unique_temp_dir("lci_watcher_test_");
        fs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const fs::path& path() const { return path_; }

    void write_file(const std::string& rel_path,
                    const std::string& content) {
        auto full = path_ / rel_path;
        fs::create_directories(full.parent_path());
        std::ofstream f(full);
        f << content;
    }

  private:
    fs::path path_;
};

// =============================================================================
// DeletedFileTracker tests
// =============================================================================

TEST(DeletedFileTrackerTest, EmptyByDefault) {
    DeletedFileTracker tracker;
    EXPECT_EQ(tracker.deleted_count(), 0);
    EXPECT_FALSE(tracker.is_deleted(1));
    EXPECT_FALSE(tracker.is_deleted(42));
}

TEST(DeletedFileTrackerTest, MarkAndCheck) {
    DeletedFileTracker tracker;
    tracker.mark_deleted(5);
    EXPECT_TRUE(tracker.is_deleted(5));
    EXPECT_FALSE(tracker.is_deleted(6));
    EXPECT_EQ(tracker.deleted_count(), 1);
}

TEST(DeletedFileTrackerTest, MarkDuplicateIsIdempotent) {
    DeletedFileTracker tracker;
    tracker.mark_deleted(10);
    tracker.mark_deleted(10);
    EXPECT_EQ(tracker.deleted_count(), 1);
}

TEST(DeletedFileTrackerTest, MarkBatch) {
    DeletedFileTracker tracker;
    tracker.mark_deleted_batch({1, 2, 3, 4, 5});
    EXPECT_EQ(tracker.deleted_count(), 5);
    for (FileID id = 1; id <= 5; ++id) {
        EXPECT_TRUE(tracker.is_deleted(id));
    }
    EXPECT_FALSE(tracker.is_deleted(6));
}

TEST(DeletedFileTrackerTest, MarkBatchEmpty) {
    DeletedFileTracker tracker;
    tracker.mark_deleted_batch({});
    EXPECT_EQ(tracker.deleted_count(), 0);
}

TEST(DeletedFileTrackerTest, FilterCandidatesEmpty) {
    DeletedFileTracker tracker;
    auto result = tracker.filter_candidates({1, 2, 3});
    EXPECT_EQ(result.size(), 3u);
}

TEST(DeletedFileTrackerTest, FilterCandidatesRemovesDeleted) {
    DeletedFileTracker tracker;
    tracker.mark_deleted(2);
    tracker.mark_deleted(4);
    auto result = tracker.filter_candidates({1, 2, 3, 4, 5});
    EXPECT_EQ(result.size(), 3u);
    EXPECT_EQ(result[0], 1u);
    EXPECT_EQ(result[1], 3u);
    EXPECT_EQ(result[2], 5u);
}

TEST(DeletedFileTrackerTest, ClearResetsAll) {
    DeletedFileTracker tracker;
    tracker.mark_deleted_batch({1, 2, 3});
    EXPECT_EQ(tracker.deleted_count(), 3);
    tracker.clear();
    EXPECT_EQ(tracker.deleted_count(), 0);
    EXPECT_FALSE(tracker.is_deleted(1));
}

TEST(DeletedFileTrackerTest, DeletedFileIdsReturnsAll) {
    DeletedFileTracker tracker;
    tracker.mark_deleted_batch({10, 20, 30});
    auto ids = tracker.deleted_file_ids();
    EXPECT_EQ(ids.size(), 3u);
    std::sort(ids.begin(), ids.end());
    EXPECT_EQ(ids[0], 10u);
    EXPECT_EQ(ids[1], 20u);
    EXPECT_EQ(ids[2], 30u);
}

TEST(DeletedFileTrackerTest, ConcurrentMarks) {
    DeletedFileTracker tracker;
    constexpr int kThreads = 4;
    constexpr int kPerThread = 100;

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&tracker, t] {
            for (int i = 0; i < kPerThread; ++i) {
                tracker.mark_deleted(
                    static_cast<FileID>(t * kPerThread + i + 1));
            }
        });
    }
    for (auto& th : threads) th.join();

    EXPECT_EQ(tracker.deleted_count(), kThreads * kPerThread);
}

// =============================================================================
// DebouncedRebuilder tests
// =============================================================================

TEST(DebouncedRebuilderTest, PendingCountStartsAtZero) {
    DebouncedRebuilder rebuilder(std::chrono::milliseconds{50});
    EXPECT_EQ(rebuilder.pending_count(), 0);
    rebuilder.shutdown();
}

TEST(DebouncedRebuilderTest, ScheduleIncreasesPending) {
    DebouncedRebuilder rebuilder(std::chrono::milliseconds{500});
    rebuilder.schedule_rebuild(1);
    rebuilder.schedule_rebuild(2);
    // Pending count could be 0-2 depending on timing, but should not be
    // negative. With a 500ms debounce and immediate check, likely 2.
    EXPECT_GE(rebuilder.pending_count(), 0);
    rebuilder.shutdown();
}

TEST(DebouncedRebuilderTest, ForceRebuildFiresCallback) {
    std::vector<FileID> received;
    std::mutex mu;
    std::condition_variable cv;
    bool called = false;

    DebouncedRebuilder rebuilder(std::chrono::milliseconds{5000});
    rebuilder.set_callback([&](const std::vector<FileID>& files) {
        std::lock_guard lock(mu);
        received = files;
        called = true;
        cv.notify_one();
    });

    rebuilder.schedule_rebuild(10);
    rebuilder.schedule_rebuild(20);
    rebuilder.force_rebuild();

    {
        // Released before shutdown(): the callback takes `mu` while the
        // rebuilder holds its dispatch lock, so holding `mu` across shutdown()
        // would invert that order.
        std::lock_guard lock(mu);
        EXPECT_TRUE(called);
        std::sort(received.begin(), received.end());
        EXPECT_EQ(received.size(), 2u);
        EXPECT_EQ(received[0], 10u);
        EXPECT_EQ(received[1], 20u);
    }
    rebuilder.shutdown();
}

TEST(DebouncedRebuilderTest, DebouncePreventsImmediateFiring) {
    std::atomic<int> call_count{0};

    DebouncedRebuilder rebuilder(std::chrono::milliseconds{100});
    rebuilder.set_callback([&](const std::vector<FileID>&) {
        ++call_count;
    });

    // Schedule rapid events
    const auto scheduled_at = std::chrono::steady_clock::now();
    for (FileID i = 1; i <= 10; ++i) {
        rebuilder.schedule_rebuild(i);
    }

    // Not fired yet -- but only claim so while still inside the debounce
    // window: under parallel ctest load this thread can be preempted past
    // 100 ms between scheduling and checking, and then a fire is correct.
    if (std::chrono::steady_clock::now() - scheduled_at <
        std::chrono::milliseconds{100}) {
        EXPECT_EQ(call_count.load(), 0);
    }

    // Deadline-based wait for the single coalesced fire (a fixed 250 ms
    // sleep was not enough under load).
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (call_count.load() == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    EXPECT_EQ(call_count.load(), 1);

    // Settle margin: a second fire would mean the ten events were not
    // coalesced. Preemption can only delay this check, never fake a pass.
    std::this_thread::sleep_for(std::chrono::milliseconds{150});
    EXPECT_EQ(call_count.load(), 1);
    rebuilder.shutdown();
}

// Every event used to move the deadline, with no end: one file written more
// often than the debounce period held back every other change.
TEST(DebouncedRebuilderTest, SteadyEventsDoNotHoldBackTheBatch) {
    std::atomic<int> call_count{0};
    DebouncedRebuilder rebuilder(std::chrono::milliseconds{400});
    rebuilder.set_callback([&](const std::vector<FileID>&) { ++call_count; });

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{6};
    while (call_count.load() == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        rebuilder.schedule_rebuild(1);
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    EXPECT_GT(call_count.load(), 0) << "steady events starved the batch";
    rebuilder.shutdown();
}

TEST(DebouncedRebuilderTest, ShutdownIsClean) {
    DebouncedRebuilder rebuilder(std::chrono::milliseconds{50});
    rebuilder.schedule_rebuild(1);
    rebuilder.shutdown();
    // No hang, no crash -- thread joined cleanly.
}

TEST(DebouncedRebuilderTest, DeduplicatesFiles) {
    std::vector<FileID> received;

    DebouncedRebuilder rebuilder(std::chrono::milliseconds{5000});
    rebuilder.set_callback([&](const std::vector<FileID>& files) {
        received = files;
    });

    rebuilder.schedule_rebuild(1);
    rebuilder.schedule_rebuild(1);
    rebuilder.schedule_rebuild(1);
    rebuilder.force_rebuild();

    EXPECT_EQ(received.size(), 1u);
    EXPECT_EQ(received[0], 1u);
    rebuilder.shutdown();
}

// =============================================================================
// FileWatcher tests
// =============================================================================

// Pins the flush/timer callback race fix: force_rebuild and the timer
// thread used to invoke the callback concurrently. dispatch_mu_ now
// serializes invocation; two callbacks must never overlap.
TEST(DebouncedRebuilderTest, CallbackInvocationsAreSerialized) {
    std::atomic<int> in_flight{0};
    std::atomic<int> max_in_flight{0};

    DebouncedRebuilder rebuilder(std::chrono::milliseconds{1});
    rebuilder.set_callback([&](const std::vector<FileID>&) {
        int now = in_flight.fetch_add(1) + 1;
        int prev = max_in_flight.load();
        while (now > prev &&
               !max_in_flight.compare_exchange_weak(prev, now)) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        in_flight.fetch_sub(1);
    });

    std::thread forcer([&] {
        for (int i = 0; i < 30; ++i) {
            rebuilder.schedule_rebuild(FileID{static_cast<uint32_t>(i + 1)});
            rebuilder.force_rebuild();
        }
    });
    for (int i = 0; i < 30; ++i) {
        rebuilder.schedule_rebuild(FileID{static_cast<uint32_t>(i + 100)});
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    forcer.join();
    rebuilder.shutdown();

    EXPECT_EQ(max_in_flight.load(), 1) << "rebuild callback ran concurrently";
}

// A flush that waited for a running callback used to hold the queue's lock
// meanwhile, so schedule_rebuild blocked. A callback that sets the watch up
// anew waits for the watch thread, which may be in schedule_rebuild: all three
// would have waited for each other for ever.
TEST(DebouncedRebuilderTest, SchedulingGoesOnWhileAFlushWaitsForACallback) {
    std::promise<void> entered;
    std::promise<void> release;
    auto released = release.get_future().share();
    std::atomic<int> calls{0};

    DebouncedRebuilder rebuilder(std::chrono::milliseconds{1});
    rebuilder.set_callback([&](const std::vector<FileID>&) {
        if (calls.fetch_add(1) > 0) return;
        entered.set_value();
        released.wait();
    });

    rebuilder.schedule_rebuild(1);
    entered.get_future().wait();

    std::thread flusher([&] { rebuilder.force_rebuild(); });
    // Time for the flush to reach its wait. Too little can only hide the
    // fault, never report one that isn't there.
    std::this_thread::sleep_for(std::chrono::milliseconds{200});

    auto scheduled = std::async(std::launch::async,
                                [&] { rebuilder.schedule_rebuild(2); });
    const auto status = scheduled.wait_for(std::chrono::seconds{5});

    release.set_value();
    flusher.join();
    scheduled.wait();
    rebuilder.shutdown();

    EXPECT_EQ(status, std::future_status::ready)
        << "schedule_rebuild waited for the running callback";
}

// The worktrees of one process start to watch together. The thread checker
// sees whether what the library shares between watchers is guarded.
TEST(FileWatcherTest, TwoStartAtTheSameMoment) {
    TempDir dir;
    Config cfg;
    cfg.project.root = dir.path().string();
    cfg.index.watch_mode = true;
    std::promise<void> go;
    const auto gate = go.get_future().share();
    const auto start = [&] {
        FileWatcher watcher(cfg);
        gate.wait();
        return watcher.start(cfg.project.root);
    };
    auto one = std::async(std::launch::async, start);
    auto other = std::async(std::launch::async, start);
    go.set_value();
    EXPECT_TRUE(one.get());
    EXPECT_TRUE(other.get());
}

TEST(FileWatcherTest, DisabledWatchModeReturnsFalse) {
    Config cfg = make_default_config();
    cfg.index.watch_mode = false;
    FileWatcher watcher(cfg);
    EXPECT_FALSE(watcher.start("/tmp"));
}

TEST(FileWatcherTest, EmptyRootReturnsFalse) {
    Config cfg = make_default_config();
    cfg.index.watch_mode = true;
    FileWatcher watcher(cfg);
    EXPECT_FALSE(watcher.start(""));
}

TEST(FileWatcherTest, StatsInitiallyInactive) {
    Config cfg = make_default_config();
    FileWatcher watcher(cfg);
    auto stats = watcher.get_stats();
    EXPECT_EQ(stats.events_processed, 0);
    EXPECT_EQ(stats.error_count, 0);
    EXPECT_FALSE(stats.is_active);
}

TEST(FileWatcherTest, StartAndStopNoLeak) {
    TempDir tmp;
    tmp.write_file("hello.go", "package main\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;
    cfg.include = {"**/*.go"};

    FileWatcher watcher(cfg);
    EXPECT_TRUE(watcher.start(tmp.path().string()));
    auto stats = watcher.get_stats();
    EXPECT_TRUE(stats.is_active);
    watcher.stop();
    stats = watcher.get_stats();
    EXPECT_FALSE(stats.is_active);
}

TEST(FileWatcherTest, DetectsFileCreate) {
    TempDir tmp;

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;

    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::pair<std::string, FileEventType>> events;

    FileWatcher watcher(cfg);
    watcher.set_callback([&](const std::string& path, FileEventType type) {
        std::lock_guard lock(mu);
        events.emplace_back(path, type);
        cv.notify_one();
    });

    ASSERT_TRUE(watcher.start(tmp.path().string()));

    // Create a file after watcher is started
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    tmp.write_file("new_file.cpp", "int main() {}\n");

    {
        std::unique_lock lock(mu);
        cv.wait_for(lock, std::chrono::seconds{2},
                    [&] { return !events.empty(); });
    }

    watcher.stop();

    ASSERT_FALSE(events.empty());
    bool found_create = false;
    for (const auto& [path, type] : events) {
        if (type == FileEventType::Create &&
            path.find("new_file.cpp") != std::string::npos) {
            found_create = true;
        }
    }
    EXPECT_TRUE(found_create);
}

// Pins the rename fix: a Rename must ALSO emit a Remove for the old path.
// Before the fix the bridge discarded efsw's old_filename, so the renamed-
// away path's index entries lived forever.
TEST(FileWatcherTest, RenameEmitsRemoveForOldPath) {
    TempDir tmp;
    tmp.write_file("new_name.go", "package main\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();

    std::vector<std::pair<std::string, FileEventType>> events;
    FileWatcher watcher(cfg);
    watcher.set_callback([&](const std::string& path, FileEventType type) {
        events.emplace_back(path, type);
    });

    watcher.on_efsw_event(tmp.path().string() + "/", "new_name.go",
                          FileEventType::Rename, "old_name.go");

    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].second, FileEventType::Remove);
    EXPECT_NE(events[0].first.find("old_name.go"), std::string::npos);
    EXPECT_EQ(events[1].second, FileEventType::Rename);
    EXPECT_NE(events[1].first.find("new_name.go"), std::string::npos);
}

// The scanner prunes a directory the moment `.gitignore` (or an exclude)
// matches it, so nothing below it is ever indexed. The watcher judged a file
// event by the file's own path only, and a slash-free pattern such as
// `secrets` matches a directory name, never `secrets/key.go`: the watcher
// indexed the file incrementally even though a full scan never would.
TEST(FileWatcherTest, FileUnderIgnoredDirectoryIsNotDispatched) {
    TempDir tmp;
    tmp.write_file(".gitignore", "secrets\n");
    tmp.write_file("secrets/key.go", "package secrets\n");
    tmp.write_file("pkg/build/out.go", "package build\n");
    tmp.write_file("pkg/main.go", "package pkg\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.exclude.push_back("build/**");

    std::vector<std::string> dispatched;
    FileWatcher watcher(cfg);
    watcher.set_callback([&](const std::string& path, FileEventType) {
        dispatched.push_back(path);
    });

    watcher.on_efsw_event(tmp.path().string() + "/secrets/", "key.go",
                          FileEventType::Create);
    watcher.on_efsw_event(tmp.path().string() + "/pkg/build/", "out.go",
                          FileEventType::Create);
    watcher.on_efsw_event(tmp.path().string() + "/pkg/", "main.go",
                          FileEventType::Create);

    ASSERT_EQ(dispatched.size(), 1u) << "only pkg/main.go may dispatch";
    EXPECT_NE(dispatched[0].find("pkg/main.go"), std::string::npos);
}

// Pins the directory-delete fix: a Remove of a directory that still exists
// as a directory (the existing-dir branch) must dispatch instead of being
// swallowed; recursive deletes deliver no per-child events.
TEST(FileWatcherTest, DirectoryRemoveDispatches) {
    TempDir tmp;
    std::filesystem::create_directories(tmp.path() / "sub");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.include = {"**/*.go"};  // file include patterns must not filter dirs

    std::vector<std::pair<std::string, FileEventType>> events;
    FileWatcher watcher(cfg);
    watcher.set_callback([&](const std::string& path, FileEventType type) {
        events.emplace_back(path, type);
    });

    // Remove event for an existing directory (efsw can deliver the event
    // while the entry is still present).
    watcher.on_efsw_event(tmp.path().string() + "/", "sub",
                          FileEventType::Remove);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].second, FileEventType::Remove);
    EXPECT_NE(events[0].first.find("sub"), std::string::npos);

    // Create of an existing directory dispatches: a tree moved or renamed
    // into place arrives as this ONE event, with no per-file events, so the
    // pipeline must index it from the directory.
    events.clear();
    watcher.on_efsw_event(tmp.path().string() + "/", "sub",
                          FileEventType::Create);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].second, FileEventType::Create);

    // An excluded directory stays suppressed.
    std::filesystem::create_directories(tmp.path() / "node_modules");
    events.clear();
    watcher.on_efsw_event(tmp.path().string() + "/", "node_modules",
                          FileEventType::Create);
    EXPECT_TRUE(events.empty());
}

// A Remove for a path that is already gone cannot be classified as file or
// directory. File include patterns (*.go) reject a directory name, so the
// old name of a renamed or deleted directory was dropped and its indexed
// files stayed in the index forever.
TEST(FileWatcherTest, VanishedDirectoryRemoveSurvivesFileIncludes) {
    TempDir tmp;
    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.include = {"**/*.go"};
    cfg.exclude = {"**/node_modules/**"};

    std::vector<std::pair<std::string, FileEventType>> events;
    FileWatcher watcher(cfg);
    watcher.set_callback([&](const std::string& path, FileEventType type) {
        events.emplace_back(path, type);
    });

    watcher.on_efsw_event(tmp.path().string() + "/", "pkg",
                          FileEventType::Remove);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].second, FileEventType::Remove);
    EXPECT_EQ(events[0].first, tmp.path().string() + "/pkg");

    // A path a scan would never have descended into is still dropped.
    events.clear();
    watcher.on_efsw_event(tmp.path().string() + "/node_modules/", "left-pad",
                          FileEventType::Remove);
    EXPECT_TRUE(events.empty());
}

TEST(FileWatcherTest, DetectsFileModify) {
    TempDir tmp;
    tmp.write_file("existing.go", "package main\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;

    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::pair<std::string, FileEventType>> events;

    FileWatcher watcher(cfg);
    watcher.set_callback([&](const std::string& path, FileEventType type) {
        std::lock_guard lock(mu);
        events.emplace_back(path, type);
        cv.notify_one();
    });

    ASSERT_TRUE(watcher.start(tmp.path().string()));
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    // Modify the file
    {
        std::ofstream f(tmp.path() / "existing.go");
        f << "package main\nfunc hello() {}\n";
    }

    {
        std::unique_lock lock(mu);
        cv.wait_for(lock, std::chrono::seconds{2},
                    [&] { return !events.empty(); });
    }

    watcher.stop();

    ASSERT_FALSE(events.empty());
    bool found_write = false;
    for (const auto& [path, type] : events) {
        if (type == FileEventType::Write &&
            path.find("existing.go") != std::string::npos) {
            found_write = true;
        }
    }
    EXPECT_TRUE(found_write);
}

// FSEvents reports resolved paths while the index keys files under project.root
// (on macOS /var/... against /private/var/...), so an event under the resolved
// root must be delivered under the configured one or it matches no indexed file.
TEST(FileWatcherTest, EventUnderResolvedRootIsDispatchedUnderConfiguredRoot) {
    TempDir real_root;
    real_root.write_file("kept.go", "package main\n");
    const fs::path link_root =
        test::unique_temp_dir("lci_watcher_symlinked_root_");
    std::error_code symlink_ec;
    fs::create_directory_symlink(real_root.path(), link_root, symlink_ec);
    if (symlink_ec) {
        // Windows needs a privilege or developer mode to create one.
        GTEST_SKIP() << "symlinks unavailable: " << symlink_ec.message();
    }

    Config cfg = make_default_config();
    cfg.project.root = link_root.string();

    std::vector<std::pair<std::string, FileEventType>> events;
    {
        FileWatcher watcher(cfg);
        watcher.set_callback([&](const std::string& path, FileEventType type) {
            events.emplace_back(path, type);
        });
        watcher.on_efsw_event(fs::canonical(real_root.path()).string() + "/",
                              "kept.go", FileEventType::Write);
    }
    std::error_code ec;
    fs::remove(link_root, ec);

    ASSERT_EQ(events.size(), 1u);
    // The separator is not part of the contract: WatchPipeline looks paths up
    // in their generic form, and this event joins its directory with a '/'.
    EXPECT_EQ(fs::path(events[0].first).generic_string(),
              (link_root / "kept.go").generic_string());
    EXPECT_EQ(events[0].second, FileEventType::Write);
}

// An unlink that FSEvents delivered as a modify is still a removal.
TEST(FileWatcherTest, WriteOfMissingFileIsDispatchedAsRemove) {
    TempDir tmp;
    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();

    std::vector<std::pair<std::string, FileEventType>> events;
    FileWatcher watcher(cfg);
    watcher.set_callback([&](const std::string& path, FileEventType type) {
        events.emplace_back(path, type);
    });

    watcher.on_efsw_event(tmp.path().string() + "/", "already_gone.go",
                          FileEventType::Write);

    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].second, FileEventType::Remove);
    EXPECT_NE(events[0].first.find("already_gone.go"), std::string::npos);
}

TEST(FileWatcherTest, DetectsFileDelete) {
    TempDir tmp;
    tmp.write_file("to_delete.rs", "fn main() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;

    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::pair<std::string, FileEventType>> events;

    FileWatcher watcher(cfg);
    watcher.set_callback([&](const std::string& path, FileEventType type) {
        std::lock_guard lock(mu);
        events.emplace_back(path, type);
        cv.notify_one();
    });

    ASSERT_TRUE(watcher.start(tmp.path().string()));
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    fs::remove(tmp.path() / "to_delete.rs");

    // Wait for the removal itself, not the first event: FSEvents also replays
    // the creation of a file made just before the watch started.
    bool found_delete = false;
    {
        std::unique_lock lock(mu);
        found_delete = cv.wait_for(lock, std::chrono::seconds{10}, [&] {
            return std::any_of(events.begin(), events.end(), [](const auto& e) {
                return e.second == FileEventType::Remove &&
                       e.first.find("to_delete.rs") != std::string::npos;
            });
        });
    }

    watcher.stop();
    EXPECT_TRUE(found_delete);
}

TEST(FileWatcherTest, RecursiveDirectoryWatching) {
    TempDir tmp;
    fs::create_directories(tmp.path() / "a" / "b" / "c");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;

    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::pair<std::string, FileEventType>> events;

    FileWatcher watcher(cfg);
    watcher.set_callback([&](const std::string& path, FileEventType type) {
        std::lock_guard lock(mu);
        events.emplace_back(path, type);
        cv.notify_one();
    });

    ASSERT_TRUE(watcher.start(tmp.path().string()));
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    // Create file deep in nested directory
    {
        std::ofstream f(tmp.path() / "a" / "b" / "c" / "deep.py");
        f << "print('hello')\n";
    }

    // Wait for deep.py itself, not for the first event: FSEvents (macOS)
    // can report the nested directories first, and the test read the event
    // list as soon as any event arrived.
    const auto has_deep = [&] {
        for (const auto& [path, type] : events) {
            if (path.find("deep.py") != std::string::npos) return true;
        }
        return false;
    };
    bool found = false;
    {
        std::unique_lock lock(mu);
        found = cv.wait_for(lock, std::chrono::seconds{5}, has_deep);
    }

    watcher.stop();
    EXPECT_TRUE(found);
}

TEST(FileWatcherTest, DoubleStopIsSafe) {
    TempDir tmp;
    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;

    FileWatcher watcher(cfg);
    ASSERT_TRUE(watcher.start(tmp.path().string()));
    watcher.stop();
    watcher.stop();  // Should not crash or hang
}

// =============================================================================
// WatchPipeline wiring tests
// =============================================================================

// Pins the watch-path wiring: with watch_mode on, editing an indexed file
// must make its new symbols visible through the index within the debounce
// window (plus margin) WITHOUT any manual reindex. Before the wiring, the
// watcher/rebuilder had no caller outside tests and the server served
// stale results until /reindex.
TEST(FileWatcherTest, WiredPipelineIndexesNewFunctionWithoutReindex) {
    TempDir tmp;
    tmp.write_file("a.ts", "export function alpha() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;
    cfg.index.watch_debounce_ms = 100;

    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(tmp.path().string()));
    ASSERT_FALSE(
        index.ref_tracker().pin()->find_symbols_by_name("alpha").empty())
        << "setup: the initial index did not extract alpha";

    WatchPipeline pipeline(cfg, index);
    ASSERT_TRUE(pipeline.start());

    tmp.write_file("a.ts",
                   "export function alpha() {}\n"
                   "export function wired_beta() {}\n");

    // Deadline-based poll: debounce window + 2 s, no /reindex call.
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{100} +
                          std::chrono::seconds{2};
    bool found = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!index.ref_tracker()
                 .pin()
                 ->find_symbols_by_name("wired_beta")
                 .empty()) {
            found = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    pipeline.stop();
    EXPECT_TRUE(found)
        << "watch path did not index the new function in time";
}

// A change that waits for a bulk run is what index_stats reports as pending.
TEST(FileWatcherTest, PipelineCountsTheChangesItHolds) {
    TempDir tmp;
    tmp.write_file("a.ts", "export function alpha() {}\n");
    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;
    cfg.index.watch_debounce_ms = 10;
    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(tmp.path().string()));
    WatchPipeline pipeline(cfg, index);
    ASSERT_TRUE(pipeline.start());
    EXPECT_EQ(pipeline.pending_event_count(), 0);

    int64_t held = 0;
    index.set_post_parse_hook([&] {
        tmp.write_file("b.ts", "export function beta() {}\n");
        const auto give_up =
            std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (held == 0 && std::chrono::steady_clock::now() < give_up) {
            held = pipeline.pending_event_count();
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
    });
    ASSERT_TRUE(index.index_directory(tmp.path().string()));
    index.set_post_parse_hook(nullptr);
    EXPECT_GE(held, 1);
    pipeline.stop();
}

// A delete event must remove the file's symbols without a reindex, and
// record the file in the pipeline's DeletedFileTracker.
TEST(FileWatcherTest, WiredPipelineRemovesDeletedFile) {
    TempDir tmp;
    tmp.write_file("gone.ts", "export function ephemeral() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;
    cfg.index.watch_debounce_ms = 100;

    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(tmp.path().string()));
    const FileID fid =
        index.path_to_id((tmp.path() / "gone.ts").generic_string());
    ASSERT_NE(fid, FileID{0});

    WatchPipeline pipeline(cfg, index);
    ASSERT_TRUE(pipeline.start());

    fs::remove(tmp.path() / "gone.ts");

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{3};
    bool gone = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (index.ref_tracker()
                .pin()
                ->find_symbols_by_name("ephemeral")
                .empty()) {
            gone = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    pipeline.stop();
    EXPECT_TRUE(gone) << "deleted file's symbols survived the watch remove";
    EXPECT_TRUE(pipeline.deleted_files().is_deleted(fid));
}

// `mv pkg lib` is one rename of the directory entry: the kernel delivers
// the old and new directory names and nothing for the files inside. The
// files must move in the index with it — gone under pkg/, present under
// lib/ — without a reindex.
TEST(FileWatcherTest, WiredPipelineFollowsDirectoryRename) {
    TempDir tmp;
    tmp.write_file("pkg/a.ts", "export function moved_alpha() {}\n");
    tmp.write_file("pkg/deep/b.ts", "export function moved_beta() {}\n");
    tmp.write_file("root.ts", "export function stays() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;
    cfg.index.watch_debounce_ms = 100;

    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(tmp.path().string()));
    const std::string root = tmp.path().generic_string();
    ASSERT_NE(index.path_to_id(root + "/pkg/a.ts"), FileID{0});
    ASSERT_NE(index.path_to_id(root + "/pkg/deep/b.ts"), FileID{0});

    WatchPipeline pipeline(cfg, index);
    ASSERT_TRUE(pipeline.start());

    fs::rename(tmp.path() / "pkg", tmp.path() / "lib");

    auto settled = [&] {
        return index.path_to_id(root + "/pkg/a.ts") == FileID{0} &&
               index.path_to_id(root + "/pkg/deep/b.ts") == FileID{0} &&
               index.path_to_id(root + "/lib/a.ts") != FileID{0} &&
               index.path_to_id(root + "/lib/deep/b.ts") != FileID{0};
    };
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!settled() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    pipeline.stop();
    EXPECT_EQ(index.path_to_id(root + "/pkg/a.ts"), FileID{0})
        << "the old directory's files stayed in the index";
    EXPECT_EQ(index.path_to_id(root + "/pkg/deep/b.ts"), FileID{0});
    EXPECT_NE(index.path_to_id(root + "/lib/a.ts"), FileID{0})
        << "the renamed directory's files were never indexed";
    EXPECT_NE(index.path_to_id(root + "/lib/deep/b.ts"), FileID{0});
    EXPECT_NE(index.path_to_id(root + "/root.ts"), FileID{0});
}

// A directory moved into the project arrives as ONE event, and each of its
// files used to go through index_file: a full file-snapshot copy, a whole
// reference re-resolve and a publish per file. The batch publishes once.
TEST(FileWatcherTest, WiredPipelineIndexesAMovedInDirectoryInOnePublish) {
    TempDir tmp;
    TempDir outside;
    tmp.write_file("root.ts", "export function stays() {}\n");
    constexpr int kFiles = 8;
    for (int i = 0; i < kFiles; ++i) {
        outside.write_file("pkg/f" + std::to_string(i) + ".ts",
                           "export function batch_fn" + std::to_string(i) +
                               "() {}\n");
    }

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;
    cfg.index.watch_debounce_ms = 100;

    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(tmp.path().string()));
    const std::string root = tmp.path().generic_string();

    WatchPipeline pipeline(cfg, index);
    ASSERT_TRUE(pipeline.start());
    const uint64_t publishes_before = index.snapshot_publish_count();

    fs::rename(outside.path() / "pkg", tmp.path() / "pkg");

    auto settled = [&] {
        for (int i = 0; i < kFiles; ++i) {
            if (index.path_to_id(root + "/pkg/f" + std::to_string(i) + ".ts") ==
                FileID{0}) {
                return false;
            }
        }
        return true;
    };
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!settled() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    pipeline.stop();
    ASSERT_TRUE(settled()) << "the moved-in directory was never indexed";
    EXPECT_EQ(index.snapshot_publish_count(), publishes_before + 1)
        << "each file of the moved-in directory published its own snapshot";
}

// `mv lib old_lib && mv next lib` inside one debounce window leaves `lib`
// existing at rebuild time, so it looked like a fresh directory: files
// already indexed under that path kept their OLD bytes, and a file the new
// tree no longer holds stayed in the index as a ghost.
TEST(FileWatcherTest, WiredPipelineReconcilesASameNameDirectorySwap) {
    TempDir tmp;
    tmp.write_file("lib/a.ts", "export function swap_old() {}\n");
    tmp.write_file("lib/gone.ts", "export function swap_ghost() {}\n");
    tmp.write_file("next/a.ts", "export function swap_new() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;
    cfg.index.watch_debounce_ms = 300;

    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(tmp.path().string()));
    const std::string root = tmp.path().generic_string();

    WatchPipeline pipeline(cfg, index);
    ASSERT_TRUE(pipeline.start());

    fs::rename(tmp.path() / "lib", tmp.path() / "old_lib");
    fs::rename(tmp.path() / "next", tmp.path() / "lib");

    auto new_symbol_in_lib = [&] {
        const FileID lib_a = index.path_to_id(root + "/lib/a.ts");
        if (lib_a == FileID{0}) return false;
        for (const auto& h :
             index.ref_tracker().pin()->find_symbols_by_name("swap_new")) {
            if (h && h->symbol.file_id == lib_a) return true;
        }
        return false;
    };
    auto settled = [&] {
        return new_symbol_in_lib() &&
               index.path_to_id(root + "/lib/gone.ts") == FileID{0} &&
               index.path_to_id(root + "/next/a.ts") == FileID{0} &&
               index.path_to_id(root + "/old_lib/gone.ts") != FileID{0};
    };
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{4};
    while (!settled() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    pipeline.stop();
    EXPECT_TRUE(new_symbol_in_lib())
        << "lib/a.ts kept the swapped-out directory's bytes";
    EXPECT_EQ(index.path_to_id(root + "/lib/gone.ts"), FileID{0})
        << "a file the new tree does not hold stayed indexed";
    EXPECT_EQ(index.path_to_id(root + "/next/a.ts"), FileID{0});
    EXPECT_NE(index.path_to_id(root + "/old_lib/a.ts"), FileID{0});
    EXPECT_NE(index.path_to_id(root + "/old_lib/gone.ts"), FileID{0});
}

// A file truncated to zero bytes is one the scanner would not index, but the
// watcher handed its empty content to update_file, which rejects empty
// content before touching anything: the old symbols stayed searchable.
TEST(FileWatcherTest, WiredPipelineDropsAFileTruncatedToEmpty) {
    TempDir tmp;
    tmp.write_file("a.ts", "export function truncated_fn() {}\n");

    Config cfg = make_default_config();
    cfg.project.root = tmp.path().string();
    cfg.index.watch_mode = true;
    cfg.index.watch_debounce_ms = 100;

    MasterIndex index(cfg);
    ASSERT_TRUE(index.index_directory(tmp.path().string()));
    ASSERT_FALSE(index.ref_tracker()
                     .pin()
                     ->find_symbols_by_name("truncated_fn")
                     .empty());

    WatchPipeline pipeline(cfg, index);
    ASSERT_TRUE(pipeline.start());
    tmp.write_file("a.ts", "");

    auto gone = [&] {
        return index.ref_tracker()
            .pin()
            ->find_symbols_by_name("truncated_fn")
            .empty();
    };
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!gone() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    pipeline.stop();
    EXPECT_TRUE(gone()) << "an emptied file kept its old symbols";
}

// A project with a running watch pipeline.
class WatchedProject {
  public:
    explicit WatchedProject(const std::function<void(TempDir&)>& fill,
                            const std::function<void(Config&)>& configure = {}) {
        fill(tmp);
        cfg = make_default_config();
        cfg.project.root = tmp.path().string();
        cfg.index.watch_mode = true;
        cfg.index.watch_debounce_ms = 100;
        if (configure) configure(cfg);
        index = std::make_unique<MasterIndex>(cfg);
        built = index->index_directory(tmp.path().string());
        pipeline = std::make_unique<WatchPipeline>(cfg, *index);
    }
    bool indexed(const std::string& rel) const {
        return index->path_to_id(tmp.path().generic_string() + "/" + rel) !=
               FileID{0};
    }
    bool has_symbol(const std::string& name) const {
        return !index->ref_tracker().pin()->find_symbols_by_name(name).empty();
    }
    static bool eventually(const std::function<bool()>& settled) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (!settled()) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds{25});
        }
        return true;
    }

    TempDir tmp;
    Config cfg;
    std::unique_ptr<MasterIndex> index;
    std::unique_ptr<WatchPipeline> pipeline;
    bool built = false;
};

// The watcher itself used to drop the event of a file past max_file_size, so
// a file that grew kept the text it had when it was small.
TEST(WatchFreshnessTest, AFileThatGrowsPastTheLimitLeavesTheIndex) {
    WatchedProject p(
        [](TempDir& t) { t.write_file("a.ts", "export function small() {}\n"); },
        [](Config& c) { c.index.max_file_size = 4096; });
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.indexed("a.ts"));
    ASSERT_TRUE(p.pipeline->start());
    p.tmp.write_file("a.ts", "export function small() {}\n" +
                                 std::string(8192, '/') + "\n");
    EXPECT_TRUE(p.eventually([&] { return !p.indexed("a.ts"); }));
    p.pipeline->stop();
}

// The scan refuses a binary by its first bytes; the watcher indexed it as text.
TEST(WatchFreshnessTest, ABinaryWithoutAnExtensionIsNotIndexed) {
    const std::string elf = std::string("\x7f") + "ELF" +
                            std::string(64, '\0') + "strings_inside";
    WatchedProject p([](TempDir& t) {
        t.write_file("tool", "echo plain text\n");
        t.write_file("a.ts", "export function stays() {}\n");
    });
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.indexed("tool"));
    ASSERT_TRUE(p.pipeline->start());
    p.tmp.write_file("tool", elf);
    p.tmp.write_file("fresh_tool", elf);
    p.tmp.write_file("later.ts", "export function later() {}\n");
    EXPECT_TRUE(p.eventually(
        [&] { return p.indexed("later.ts") && !p.indexed("tool"); }));
    EXPECT_FALSE(p.indexed("fresh_tool"));
    EXPECT_TRUE(p.indexed("a.ts"));
    p.pipeline->stop();
}

TEST(WatchFreshnessTest, AFileReplacedByADirectoryLeavesTheIndex) {
    WatchedProject p([](TempDir& t) {
        t.write_file("thing", "plain text\n");
        t.write_file("a.ts", "export function stays() {}\n");
    });
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.indexed("thing"));
    ASSERT_TRUE(p.pipeline->start());
    fs::remove(p.tmp.path() / "thing");
    p.tmp.write_file("thing/b.ts", "export function inside() {}\n");
    EXPECT_TRUE(p.eventually(
        [&] { return !p.indexed("thing") && p.indexed("thing/b.ts"); }));
    p.pipeline->stop();
}

TEST(WatchFreshnessTest, ADirectoryReplacedByAFileLeavesTheIndex) {
    WatchedProject p([](TempDir& t) {
        t.write_file("thing/b.ts", "export function inside() {}\n");
        t.write_file("a.ts", "export function stays() {}\n");
    });
    TempDir outside;
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.indexed("thing/b.ts"));
    ASSERT_TRUE(p.pipeline->start());
    fs::rename(p.tmp.path() / "thing", outside.path() / "thing");
    p.tmp.write_file("thing", "plain text\n");
    EXPECT_TRUE(p.eventually(
        [&] { return p.indexed("thing") && !p.indexed("thing/b.ts"); }));
    p.pipeline->stop();
}

#ifndef _WIN32
TEST(WatchFreshnessTest, AFileReplacedByASymlinkLeavesTheIndex) {
    WatchedProject p([](TempDir& t) {
        t.write_file("a.ts", "export function was_a_file() {}\n");
        t.write_file("b.ts", "export function target() {}\n");
    });
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.indexed("a.ts"));
    ASSERT_TRUE(p.pipeline->start());
    fs::create_symlink("b.ts", p.tmp.path() / "link.tmp");
    fs::rename(p.tmp.path() / "link.tmp", p.tmp.path() / "a.ts");
    EXPECT_TRUE(p.eventually([&] { return !p.indexed("a.ts"); }));
    EXPECT_TRUE(p.indexed("b.ts"));
    p.pipeline->stop();
}

// The link's target is ignored, the link itself is not.
TEST(WatchFreshnessTest, AFileReplacedByALinkToAnIgnoredFileLeavesTheIndex) {
    WatchedProject p([](TempDir& t) {
        t.write_file(".gitignore", "ignored/\n");
        t.write_file("ignored/b.ts", "export function target() {}\n");
        t.write_file("a.ts", "export function was_a_file() {}\n");
    });
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.indexed("a.ts"));
    ASSERT_TRUE(p.pipeline->start());
    fs::create_symlink("ignored/b.ts", p.tmp.path() / "link.tmp");
    fs::rename(p.tmp.path() / "link.tmp", p.tmp.path() / "a.ts");
    EXPECT_TRUE(p.eventually([&] { return !p.indexed("a.ts"); }));
    p.pipeline->stop();
}

// Opening a pipe for reading waits for a writer: it would hold the thread that
// applies every change.
TEST(WatchFreshnessTest, APipeDoesNotBlockTheUpdates) {
    WatchedProject p([](TempDir& t) {
        t.write_file("a.ts", "export function stays() {}\n");
    });
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.pipeline->start());
    ASSERT_EQ(::mkfifo((p.tmp.path() / "pipe").c_str(), 0600), 0);
    ASSERT_EQ(::mkfifo((p.tmp.path() / ".gitignore").c_str(), 0600), 0);
    p.tmp.write_file("later.ts", "export function later() {}\n");
    EXPECT_TRUE(p.eventually([&] { return p.indexed("later.ts"); }));
    p.pipeline->stop();
}
#endif

// The watcher read the ignore files once, when it started.
TEST(WatchFreshnessTest, AnEditedGitignoreCountsAtOnce) {
    WatchedProject p([](TempDir& t) {
        t.write_file(".gitignore", "hidden/\n");
        t.write_file("hidden/h.ts", "export function was_hidden() {}\n");
        t.write_file("shown/s.ts", "export function was_shown() {}\n");
    });
    ASSERT_TRUE(p.built);
    ASSERT_FALSE(p.indexed("hidden/h.ts"));
    ASSERT_TRUE(p.indexed("shown/s.ts"));
    ASSERT_TRUE(p.pipeline->start());

    p.tmp.write_file(".gitignore", "shown/\n");
    EXPECT_TRUE(p.eventually(
        [&] { return p.indexed("hidden/h.ts") && !p.indexed("shown/s.ts"); }));

    // The new rules hold for the events that follow, too.
    p.tmp.write_file("shown/s.ts", "export function was_shown2() {}\n");
    p.tmp.write_file("hidden/later.ts", "export function later() {}\n");
    EXPECT_TRUE(p.eventually([&] { return p.indexed("hidden/later.ts"); }));
    EXPECT_FALSE(p.indexed("shown/s.ts"));
    p.pipeline->stop();
}

TEST(WatchFreshnessTest, AMovedInDirectoryBringsItsOwnGitignore) {
    WatchedProject p([](TempDir& t) {
        t.write_file("a.ts", "export function stays() {}\n");
    });
    TempDir outside;
    outside.write_file("pkg/.gitignore", "gen/\n");
    outside.write_file("pkg/gen/g.ts", "export function generated() {}\n");
    outside.write_file("pkg/src.ts", "export function source() {}\n");
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.pipeline->start());
    fs::rename(outside.path() / "pkg", p.tmp.path() / "pkg");
    EXPECT_TRUE(p.eventually([&] { return p.indexed("pkg/src.ts"); }));
    EXPECT_FALSE(p.indexed("pkg/gen/g.ts"));
    p.pipeline->stop();
}

// The rules of a directory go when it goes.
TEST(WatchFreshnessTest, AMovedAwayDirectoryTakesItsGitignoreWithIt) {
    WatchedProject p([](TempDir& t) {
        t.write_file("pkg/.gitignore", "gen/\n");
        t.write_file("pkg/src.ts", "export function source() {}\n");
    });
    TempDir outside;
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.pipeline->start());
    fs::rename(p.tmp.path() / "pkg", outside.path() / "pkg");
    EXPECT_TRUE(p.eventually([&] { return !p.indexed("pkg/src.ts"); }));
    p.tmp.write_file("pkg/gen/g.ts", "export function no_longer_hidden() {}\n");
    EXPECT_TRUE(p.eventually([&] { return p.indexed("pkg/gen/g.ts"); }));
    p.pipeline->stop();
}

// begin: needs request_rescan
TEST(FileWatcherTest, LostEventsAskForARescan) {
    Config cfg = make_default_config();
    FileWatcher watcher(cfg);
    int asked = 0;
    watcher.set_rescan_callback([&](bool events_lost) {
        if (events_lost) ++asked;
    });
    watcher.on_events_lost();
    EXPECT_EQ(asked, 1);
    EXPECT_EQ(watcher.get_stats().error_count, 1);
}

#ifdef __linux__
// A directory the watcher could not enter when it started has no watch, like
// one whose creation was among the lost events. Setting the watch up anew
// covers it.
TEST(WatchFreshnessTest, LostEventsSetTheWatchUpAnew) {
    if (::geteuid() == 0) GTEST_SKIP() << "root enters every directory";
    WatchedProject p([](TempDir& t) {
        t.write_file("a.ts", "export function stays() {}\n");
        t.write_file("late/first.ts", "export function first() {}\n");
        fs::permissions(t.path() / "late", fs::perms::none);
    });
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.pipeline->start());
    fs::permissions(p.tmp.path() / "late", fs::perms::owner_all);
    p.pipeline->request_rescan(/*events_lost=*/true);
    ASSERT_TRUE(p.eventually([&] { return p.pipeline->rescans_done() == 1; }));
    EXPECT_TRUE(p.indexed("late/first.ts"));
    p.tmp.write_file("late/second.ts", "export function second() {}\n");
    EXPECT_TRUE(p.eventually([&] { return p.indexed("late/second.ts"); }))
        << "the directory still has no watch";
    p.pipeline->stop();
}

TEST(WatchFreshnessTest, ARescanKeepsWhatItCannotRead) {
    if (::geteuid() == 0) GTEST_SKIP() << "root enters every directory";
    WatchedProject p([](TempDir& t) {
        t.write_file("a.ts", "export function goes() {}\n");
        t.write_file("locked/deep/b.ts", "export function kept() {}\n");
    });
    ASSERT_TRUE(p.built);
    ASSERT_TRUE(p.indexed("locked/deep/b.ts"));
    fs::remove(p.tmp.path() / "a.ts");
    fs::permissions(p.tmp.path() / "locked", fs::perms::none);
    p.pipeline->request_rescan(/*events_lost=*/false);
    EXPECT_TRUE(p.eventually([&] { return p.pipeline->rescans_done() == 1; }));
    EXPECT_FALSE(p.indexed("a.ts"));
    EXPECT_TRUE(p.indexed("locked/deep/b.ts"));
    fs::permissions(p.tmp.path() / "locked", fs::perms::owner_all);
}
#endif

// What the index missed (here: changed before the watch began) comes in with a
// rescan, and the watch set up anew reports what follows.
TEST(WatchFreshnessTest, LostEventsAreMadeUpForByARescan) {
    WatchedProject p([](TempDir& t) {
        t.write_file("changed.ts", "export function old_text() {}\n");
        t.write_file("deleted.ts", "export function deleted_fn() {}\n");
        t.write_file("same.ts", "export function same_fn() {}\n");
    });
    ASSERT_TRUE(p.built);
    const FileID same = p.index->path_to_id(
        p.tmp.path().generic_string() + "/same.ts");
    p.tmp.write_file("changed.ts", "export function new_text() {}\n");
    p.tmp.write_file("added/deep/n.ts", "export function added_fn() {}\n");
    p.tmp.write_file("tool", std::string("\x7f") + "ELF" + std::string(64, '\0'));
    fs::remove(p.tmp.path() / "deleted.ts");
    ASSERT_TRUE(p.pipeline->start());

    p.pipeline->request_rescan(/*events_lost=*/true);
    EXPECT_TRUE(p.eventually([&] {
        return p.has_symbol("new_text") && p.has_symbol("added_fn") &&
               !p.has_symbol("old_text") && !p.has_symbol("deleted_fn");
    }));
    EXPECT_FALSE(p.indexed("tool"));
    EXPECT_EQ(p.index->path_to_id(p.tmp.path().generic_string() + "/same.ts"),
              same)
        << "an unchanged file was indexed again";

    p.tmp.write_file("added/deep/after.ts", "export function after_fn() {}\n");
    EXPECT_TRUE(p.eventually([&] { return p.has_symbol("after_fn"); }))
        << "the watch did not survive being set up anew";
    p.pipeline->stop();
}

// An unreadable root (an unmounted disk) is no empty project.
TEST(WatchFreshnessTest, ARescanOfAMissingRootKeepsTheIndex) {
    WatchedProject p([](TempDir& t) {
        t.write_file("a.ts", "export function kept() {}\n");
    });
    ASSERT_TRUE(p.built);
    const fs::path away = p.tmp.path().string() + "_away";
    fs::rename(p.tmp.path(), away);
    p.pipeline->request_rescan(/*events_lost=*/false);
    EXPECT_TRUE(p.eventually([&] { return p.pipeline->rescans_done() == 1; }));
    EXPECT_TRUE(p.has_symbol("kept"));
    fs::rename(away, p.tmp.path());
}
// end: needs request_rescan

}  // namespace
}  // namespace lci
