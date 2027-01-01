// Bindings for models/races/half-written-index-race.kdl: a real IndexServer whose /reindex is held while it writes,
// then ends well or breaks off.
//
// The two generations differ in one file, old.go or new.go, each with a function of its own; same.go is in both. The
// index keeps its file list and its symbols apart, so a half-written generation shows as the two disagreeing.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include <lci/config.h>
#include <lci/core/reference_tracker.h>
#include <lci/indexing/master_index.h>
#include <lci/server/server.h>

#include "model.h"
#include "parking.h"
#include "test_socket.h"
#include "unique_temp.h"

namespace lci::model_driver {
namespace {

using test::Parking;
using BuildStep = MasterIndex::BuildStep;

constexpr std::chrono::seconds kLimit{30};
constexpr const char* kWriting = "writing";
constexpr const char* kMarked = "marked";

void write_file(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out(path);
    out << text;
    out.close();
    if (!out) throw std::runtime_error("cannot write " + path.string());
}

void wait_until(const std::function<bool()>& condition, const char* what) {
    const auto deadline = std::chrono::steady_clock::now() + kLimit;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error(std::string("timed out waiting for ") +
                                     what);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

/// A server on a root of its own, with its /reindex held half way. Gone with everything it made.
class HeldReindex {
  public:
    HeldReindex() : home_(test::unique_temp_dir("lci_model_")) {
        try {
            start();
        } catch (...) {
            stop();
            throw;
        }
    }
    ~HeldReindex() { stop(); }
    HeldReindex(const HeldReindex&) = delete;
    HeldReindex& operator=(const HeldReindex&) = delete;

    void commit() {
        release(kWriting, Parking::Leave::GoOn);
        wait_until([&] { return server_->is_ready(); }, "the build to succeed");
    }

    void break_off() {
        parking_.hold(kMarked);
        release(kWriting, Parking::Leave::BreakOff);
        if (!parking_.wait_parked(kMarked)) {
            throw std::runtime_error("the build did not reach its mark");
        }
    }

    void publish_mix() {
        release(kMarked, Parking::Leave::GoOn);
        wait_until([&] { return !server_->index_error().empty(); },
                   "the build to report its failure");
    }

    /// What the index holds, and whether requests see the mark on it.
    std::string index_state() {
        MasterIndex& index = server_->index();
        const auto files = index.load_snapshot();
        const auto symbols = index.ref_tracker().pin();
        const auto holds = [&](const char* file, const char* symbol) {
            return std::pair{
                files->file_map.contains((root_ / file).string()),
                !symbols->find_symbols_by_name(symbol).empty()};
        };
        const auto old_one = holds("old.go", "OldGeneration");
        const auto new_one = holds("new.go", "NewGeneration");
        constexpr std::pair kWhole{true, true};
        constexpr std::pair kNone{false, false};

        const bool marked = index.incomplete();
        if (marked != !search().has_value()) {
            return marked ? "MarkedButServed" : "RefusedWithoutMark";
        }
        if (old_one == kWhole && new_one == kNone) {
            return marked ? "Marked" : "Writing";
        }
        if (old_one == kNone && new_one == kWhole) {
            return marked ? "NewButMarked" : "New";
        }
        if (old_one == kNone && new_one == kNone) return "Empty";
        return marked ? "Broken" : "Visible";
    }

    /// What a client's search answers, or nothing when the server refuses it because the index is not ready.
    std::optional<std::string> search() {
        auto client = test::make_test_http_client(server_->socket_path());
        const auto reply = client.Post(
            "/search", R"({"pattern":"Generation"})", "application/json");
        if (!reply) throw std::runtime_error("/search: no answer");
        if (reply->status == 503) return std::nullopt;
        if (reply->status != 200) {
            throw std::runtime_error("/search: " + reply->body);
        }
        return reply->body;
    }

  private:
    void start() {
        std::filesystem::create_directories(home_ / "root");
        root_ = std::filesystem::canonical(home_ / "root");
        write_file(root_ / "same.go",
                   "package corpus\n\nfunc SameGeneration() {}\n");
        write_file(root_ / "old.go",
                   "package corpus\n\nfunc OldGeneration() {}\n");
        Config config;
        config.project.root = root_.string();
        config.index.watch_mode = false;
        server_ = std::make_unique<IndexServer>(config);
        server_->set_socket_path((home_ / "server.sock").string());
        if (!server_->start()) throw std::runtime_error("the server did not start");
        wait_until([&] { return server_->is_ready(); }, "the first build");

        std::filesystem::remove(root_ / "old.go");
        write_file(root_ / "new.go",
                   "package corpus\n\nfunc NewGeneration() {}\n");
        server_->index().set_build_step_hook([this](BuildStep step) {
            if (step == BuildStep::Committing &&
                parking_.park(kWriting) == Parking::Leave::BreakOff) {
                throw std::runtime_error("out of memory");
            }
            if (step == BuildStep::Marked) parking_.park(kMarked);
        });
        parking_.hold(kWriting);
        auto client = test::make_test_http_client(server_->socket_path());
        const auto reply = client.Post("/reindex", "{}", "application/json");
        if (!reply || reply->status != 200) {
            throw std::runtime_error("/reindex was refused");
        }
        if (!parking_.wait_parked(kWriting)) {
            throw std::runtime_error("the reindex did not start to write");
        }
    }

    void stop() {
        parking_.release_all();
        server_.reset();  // joins the build
        std::error_code ignored;
        std::filesystem::remove_all(home_, ignored);
    }

    void release(const char* point, Parking::Leave leave) {
        if (!parking_.release(point, leave)) {
            throw std::runtime_error(std::string("no build is held at ") + point);
        }
    }

    std::filesystem::path home_;  // the root and, beside it, the socket
    std::filesystem::path root_;
    Parking parking_{kLimit};
    std::unique_ptr<IndexServer> server_;
};

class HalfWrittenIndex : public Model {
  public:
    void reset(const std::string& fixture) override {
        if (fixture != "server-with-a-reindex-running") {
            throw Unsupported("no fixture " + fixture);
        }
        answer_.reset();
        reindex_.reset();
        reindex_ = std::make_unique<HeldReindex>();
    }

    void perform(const std::string& action, const std::string&) override {
        if (action == "commit") {
            reindex_->commit();
        } else if (action == "mark") {
            reindex_->break_off();
        } else if (action == "publish-mix") {
            reindex_->publish_mix();
        } else if (action == "ask" || action == "ask-the-mix") {
            answer_ = reindex_->search();
        } else {
            throw Unsupported("no binding for " + action);
        }
    }

    std::string observe(const std::string& instance) override {
        if (instance == "index") return reindex_->index_state();
        if (instance != "query") throw Unsupported("no instance " + instance);
        if (!answer_) return "Waiting";
        const auto has = [&](std::string_view text) {
            return answer_->find(text) != std::string::npos;
        };
        const bool one = has("SameGeneration") &&
                         has("OldGeneration") != has("NewGeneration");
        return one ? "OnOneGeneration" : "OnTheMix";
    }

  private:
    std::unique_ptr<HeldReindex> reindex_;
    std::optional<std::string> answer_;  // none: not let in
};

}  // namespace

std::unique_ptr<Model> make_half_written_index() {
    return std::make_unique<HalfWrittenIndex>();
}

}  // namespace lci::model_driver
