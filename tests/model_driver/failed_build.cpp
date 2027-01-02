// Bindings for models/races/failed-build-race.kdl: a real IndexServer whose startup build throws and is held before it
// reports, while a /reindex takes its place.
//
// The /reindex is answered only once the old build has ended and the new one has started, so it is posted on a thread of
// its own.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>

#include <nlohmann/json.hpp>

#include <lci/config.h>
#include <lci/indexing/master_index.h>
#include <lci/server/server.h>

#include "model.h"
#include "parking.h"
#include "staging.h"
#include "test_socket.h"
#include "unique_temp.h"

namespace lci::model_driver {
namespace {

using test::Parking;
using BuildStep = MasterIndex::BuildStep;
using BuildSwapStep = IndexServer::BuildSwapStep;

constexpr const char* kReason = "disk on fire";  // why the startup build fails

constexpr const char* kReporting = "reporting";
constexpr const char* kStarting = "starting";
constexpr const char* kScanning = "scanning";

/// A server on a root of its own, with its startup build failed and not yet reported. Gone with everything it made.
class FailingStartupBuild {
  public:
    FailingStartupBuild() : home_(test::unique_temp_dir("lci_model_")) {
        try {
            start();
        } catch (...) {
            stop();
            throw;
        }
    }
    ~FailingStartupBuild() { stop(); }
    FailingStartupBuild(const FailingStartupBuild&) = delete;
    FailingStartupBuild& operator=(const FailingStartupBuild&) = delete;

    void report() {
        release(kReporting);
        wait_until([&] { return old_build() == "Over"; },
                   "the startup build to end");
    }

    void announce() {
        reindex_ = std::async(std::launch::async, [this] {
            auto client = test::make_test_http_client(server_->socket_path());
            client.set_read_timeout(kLimit);  // the scenario holds the answer
            const auto reply =
                client.Post("/reindex", "{}", "application/json");
            return reply ? reply->status : 0;
        });
        // A startup build that is over cannot hold the request up: it comes to its next step at once.
        wait_until(
            [&] {
                return server_->index().stop_requested() &&
                       (reporting_ || old_joined_);
            },
            "the /reindex to stop the startup build");
    }

    void start_new_build() {
        release(kStarting);
        if (!parking_.wait_parked(kScanning)) {
            throw std::runtime_error("the new build did not start");
        }
        if (reindex_.get() != 200) {
            throw std::runtime_error("/reindex was refused");
        }
    }

    std::string old_build() {
        if (old_joined_) return "Over";
        if (reporting_) return "Failing";
        // Its report is the last thing that it does.
        return error() == "OfOld" ? "Over" : "OverWithoutAWord";
    }

    std::string new_build() {
        if (scans_ > 1) return "Running";
        return server_->index().stop_requested() ? "Announced" : "NotAsked";
    }

    /// Whose failure a client reads in /status.
    std::string error() {
        auto client = test::make_test_http_client(server_->socket_path());
        const auto reply = client.Get("/status");
        if (!reply || reply->status != 200) {
            throw std::runtime_error("/status: no answer");
        }
        const auto reason =
            nlohmann::json::parse(reply->body).value("error", std::string());
        if (reason.empty()) return "None";
        return reason.find(kReason) != std::string::npos ? "OfOld"
                                                         : "OfAnother";
    }

  private:
    void start() {
        const auto root = home_ / "root";
        std::filesystem::create_directories(root);
        write_file(root / "a.go", "package corpus\n\nfunc Kept() {}\n");
        Config config;
        config.project.root = std::filesystem::canonical(root).string();
        config.index.watch_mode = false;
        server_ = std::make_unique<IndexServer>(config);
        server_->set_socket_path((home_ / "server.sock").string());
        server_->index().set_build_step_hook([this](BuildStep step) {
            if (step != BuildStep::Scanning) return;
            if (++scans_ == 1) throw std::runtime_error(kReason);
            parking_.park(kScanning);
        });
        server_->set_build_swap_hook([this](BuildSwapStep step) {
            if (step == BuildSwapStep::ReportingFailure) {
                reporting_ = true;
                parking_.park(kReporting);
                reporting_ = false;
            } else if (scans_ > 0) {  // start() comes by here too, before any scan
                old_joined_ = true;
                parking_.park(kStarting);
            }
        });
        for (const auto* point : {kReporting, kStarting, kScanning}) {
            parking_.hold(point);
        }
        if (!server_->start()) {
            throw std::runtime_error("the server did not start");
        }
        if (!parking_.wait_parked(kReporting)) {
            throw std::runtime_error("the startup build did not fail");
        }
    }

    void stop() {
        parking_.release_all();
        if (reindex_.valid()) reindex_.wait();
        server_.reset();  // joins the build
        std::error_code ignored;
        std::filesystem::remove_all(home_, ignored);
    }

    void release(const char* point) {
        if (!parking_.wait_parked(point) || !parking_.release(point)) {
            throw std::runtime_error(std::string("no thread is held at ") +
                                     point);
        }
    }

    std::filesystem::path home_;  // the root and, beside it, the socket
    Parking parking_{kLimit};
    std::atomic<int> scans_{0};            // builds that came to their scan
    std::atomic<bool> reporting_{false};   // the startup build is held
    std::atomic<bool> old_joined_{false};  // its thread has ended
    std::unique_ptr<IndexServer> server_;
    std::future<int> reindex_;  // the status it was answered with
};

class FailedBuild : public Model {
  public:
    void reset(const std::string& fixture) override {
        if (fixture != "server-with-a-failing-startup-build") {
            throw Unsupported("no fixture " + fixture);
        }
        server_.reset();
        server_ = std::make_unique<FailingStartupBuild>();
    }

    void perform(const std::string& action, const std::string&) override {
        if (action == "report") {
            server_->report();
        } else if (action == "announce-clean" || action == "announce-wipe") {
            server_->announce();
        } else if (action == "start-clean" || action == "start-after-failure") {
            server_->start_new_build();
        } else {
            throw Unsupported("no binding for " + action);
        }
    }

    std::string observe(const std::string& instance) override {
        if (instance == "old") return server_->old_build();
        if (instance == "new") return server_->new_build();
        if (instance == "e") return server_->error();
        throw Unsupported("no instance " + instance);
    }

  private:
    std::unique_ptr<FailingStartupBuild> server_;
};

}  // namespace

std::unique_ptr<Model> make_failed_build() {
    return std::make_unique<FailedBuild>();
}

}  // namespace lci::model_driver
