// Bindings for models/races/flush-during-rewatch-race.kdl: a real DebouncedRebuilder with three threads on it.
//
// Its timer thread runs the callback, which stands for the rebuild and waits for the watch thread, as setting the watch
// up anew does. The watch thread puts one event into the queue. A third thread forces a flush.
//
// Threads that wait for each other in a circle never end. Each step therefore stops waiting for them at a time limit
// and the state shows how far they came, which is none of the model's; they and their rebuilder are then left behind.

#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <lci/indexing/debounced_rebuilder.h>

#include "model.h"
#include "parking.h"

namespace lci::model_driver {
namespace {

using test::Parking;
using FlushStep = DebouncedRebuilder::FlushStep;

/// For what has to happen. A scenario with a circle waits twice: in the step and when it is left behind.
constexpr std::chrono::seconds kLimit{5};
/// A parked thread goes on by itself after this, so it is longer than any scenario takes.
constexpr std::chrono::seconds kParkedLimit{30};
/// The queue lock counts as held when nobody gets it for this long.
constexpr std::chrono::seconds kQueueLimit{1};
/// For a flush that should be blocked, to show that it is not. Too short only delays the failure to a later step.
constexpr std::chrono::milliseconds kBlockedLimit{200};

constexpr FileID kLostEvents{1};  // starts the rebuild
constexpr FileID kLastEvent{2};   // what the watch thread reports

constexpr const char* kRebuilding = "rebuilding";
constexpr const char* kRewatched = "rewatched";
constexpr const char* kReporting = "reporting";
constexpr const char* kBetweenLocks = "between-locks";
constexpr const char* kGathering = "gathering";

/// Each thread writes down how far it came.
enum class Rebuild { NotStarted, Running, Rewatching, Over };
enum class Watch { Reporting, Queuing, Ended };
enum class Flush { Asked, Started, BetweenLocks, Gathering, Done };

class FlushDuringRebuild {
  public:
    FlushDuringRebuild() = default;
    FlushDuringRebuild(const FlushDuringRebuild&) = delete;
    FlushDuringRebuild& operator=(const FlushDuringRebuild&) = delete;

    /// A rebuild runs, and the watch thread has an event to report.
    void start() {
        for (const auto* point : {kRebuilding, kRewatched, kReporting,
                                  kBetweenLocks, kGathering}) {
            parking_.hold(point);
        }
        rebuilder_.set_flush_step_hook([this](FlushStep step) {
            const bool gathering = step == FlushStep::Gathering;
            reach(flush_, gathering ? Flush::Gathering : Flush::BetweenLocks);
            parking_.park(gathering ? kGathering : kBetweenLocks);
        });
        rebuilder_.set_callback([this](const std::vector<FileID>& files) {
            if (files == std::vector{kLostEvents}) {
                rebuild();
            } else {
                std::lock_guard lock(mu_);
                flushed_ = files;
            }
        });
        watch_thread_ = std::thread([this] {
            parking_.park(kReporting);
            reach(watch_, Watch::Queuing);
            rebuilder_.schedule_rebuild(kLastEvent);
            reach(watch_, Watch::Ended);
        });
        rebuilder_.schedule_rebuild(kLostEvents);
        if (!parking_.wait_parked(kRebuilding)) {
            throw std::runtime_error("the rebuild did not start");
        }
        // The last event is the flush's: the timer must not come first.
        rebuilder_.set_debounce(std::chrono::hours{1});
    }

    /// Lets every thread end. False when they do not: then they still use this object, and it must stay.
    [[nodiscard]] bool finish_all() {
        parking_.release_all();
        const bool ended = wait_for(kLimit, [&] {
            return rebuild_ == Rebuild::Over && watch_ == Watch::Ended &&
                   (flush_ == Flush::Asked || flush_ == Flush::Done);
        });
        if (!ended || !queue_answers()) return false;
        if (flush_thread_.joinable()) flush_thread_.join();
        return true;
    }

    void set_the_watch_up_anew() {
        release(kRebuilding);
        wait_for(kLimit, [&] { return rebuild_ == Rebuild::Rewatching; });
    }

    void finish_rebuild() {
        if (!parking_.wait_parked(kRewatched)) return;
        release(kRewatched);
        wait_for(kLimit, [&] { return rebuild_ == Rebuild::Over; });
    }

    void queue_the_event() {
        release(kReporting);
        wait_for(kLimit, [&] { return watch_ == Watch::Ended; });
    }

    void force_flush() {
        const bool free = rebuild_state() == "Over";
        flush_thread_ = std::thread([this] {
            reach(flush_, Flush::Started);
            rebuilder_.force_rebuild();
            reach(flush_, Flush::Done);
        });
        wait_for(kLimit, [&] { return flush_ != Flush::Asked; });
        wait_for(free ? std::chrono::milliseconds{kLimit} : kBlockedLimit,
                 [&] { return flush_ == Flush::BetweenLocks; });
    }

    void take_the_queue() {
        // The flush has only now got the callback lock if the rebuild ended after it asked.
        wait_for(kLimit, [&] { return flush_ == Flush::BetweenLocks; });
        if (!parking_.wait_parked(kBetweenLocks)) return;
        release(kBetweenLocks);
        wait_for(kLimit, [&] { return flush_ == Flush::Gathering; });
    }

    void gather() {
        if (!parking_.wait_parked(kGathering)) return;
        release(kGathering);
        wait_for(kLimit, [&] { return flush_ == Flush::Done; });
    }

    std::string rebuild_state() {
        std::lock_guard lock(mu_);
        switch (rebuild_) {
            case Rebuild::NotStarted: return "NotStarted";
            case Rebuild::Running: return "Running";
            case Rebuild::Rewatching: return "Rewatching";
            case Rebuild::Over: return "Over";
        }
        return "Unknown";
    }

    std::string watch_state() {
        std::lock_guard lock(mu_);
        switch (watch_) {
            case Watch::Reporting: return "Reporting";
            case Watch::Queuing: return "StuckAtTheQueue";
            case Watch::Ended: return "Ended";
        }
        return "Unknown";
    }

    std::string flush_state() {
        std::lock_guard lock(mu_);
        switch (flush_) {
            case Flush::Asked: return "Asked";
            case Flush::Started: return "Waiting";
            case Flush::BetweenLocks:
                // It has a lock, and that cannot be the callback lock while the rebuild runs.
                return rebuild_ == Rebuild::Over ? "Waiting"
                                                 : "HoldsALockWhileItWaits";
            case Flush::Gathering: return "Gathering";
            case Flush::Done:
                return flushed_ == std::vector{kLastEvent}
                           ? "Done"
                           : "DoneWithoutTheEvent";
        }
        return "Unknown";
    }

    std::string queue_state() { return queue_answers() ? "Free" : "Held"; }

  private:
    /// The callback, on the timer thread.
    void rebuild() {
        reach(rebuild_, Rebuild::Running);
        parking_.park(kRebuilding);
        reach(rebuild_, Rebuild::Rewatching);
        watch_thread_.join();
        parking_.park(kRewatched);
        reach(rebuild_, Rebuild::Over);
    }

    /// Whether somebody who needs the queue lock for a moment gets it. Asked on a thread of its own, which stays when
    /// it gets no answer; the next question is then about the same one.
    bool queue_answers() {
        if (!queue_probe_.valid()) {
            std::packaged_task<int()> ask(
                [this] { return rebuilder_.pending_count(); });
            queue_probe_ = ask.get_future();
            std::thread(std::move(ask)).detach();
        }
        if (queue_probe_.wait_for(kQueueLimit) != std::future_status::ready) {
            return false;
        }
        queue_probe_.get();
        return true;
    }

    template <typename Progress>
    void reach(Progress& progress, Progress now) {
        std::lock_guard lock(mu_);
        progress = now;
        changed_.notify_all();
    }

    /// False at the limit. A step goes on then: the states say what did not happen.
    bool wait_for(std::chrono::milliseconds limit,
                  const std::function<bool()>& condition) {
        std::unique_lock lock(mu_);
        return changed_.wait_for(lock, limit, condition);
    }

    void release(const char* point) {
        if (!parking_.wait_parked(point) || !parking_.release(point)) {
            throw std::runtime_error(std::string("no thread is held at ") +
                                     point);
        }
    }

    Parking parking_{kParkedLimit};
    std::mutex mu_;
    std::condition_variable changed_;
    Rebuild rebuild_ = Rebuild::NotStarted;
    Watch watch_ = Watch::Reporting;
    Flush flush_ = Flush::Asked;
    std::vector<FileID> flushed_;
    std::thread watch_thread_;  // joined by the rebuild
    std::thread flush_thread_;
    std::future<int> queue_probe_;
    // Last, so that its timer thread is gone before what the callback uses.
    DebouncedRebuilder rebuilder_{std::chrono::milliseconds{1}};
};

class FlushDuringRewatch : public Model {
  public:
    ~FlushDuringRewatch() override { leave(); }

    void reset(const std::string& fixture) override {
        if (fixture != "server-that-lost-file-events") {
            throw Unsupported("no fixture " + fixture);
        }
        leave();
        threads_ = std::make_unique<FlushDuringRebuild>();
        threads_->start();
    }

    void perform(const std::string& action, const std::string&) override {
        if (action == "set-the-watch-up-anew") {
            threads_->set_the_watch_up_anew();
        } else if (action == "finish") {
            threads_->finish_rebuild();
        } else if (action == "queue-the-event") {
            threads_->queue_the_event();
        } else if (action == "wait-for-the-callback") {
            threads_->force_flush();
        } else if (action == "take-the-queue") {
            threads_->take_the_queue();
        } else if (action == "gather") {
            threads_->gather();
        } else {
            throw Unsupported("no binding for " + action);
        }
    }

    std::string observe(const std::string& instance) override {
        if (instance == "c") return threads_->rebuild_state();
        if (instance == "w") return threads_->watch_state();
        if (instance == "q") return threads_->queue_state();
        if (instance == "f") return threads_->flush_state();
        throw Unsupported("no instance " + instance);
    }

  private:
    void leave() {
        if (threads_ && !threads_->finish_all()) {
            // Joining threads that wait in a circle would hang the run, so they keep what they use.
            static_cast<void>(threads_.release());
        }
        threads_.reset();
    }

    std::unique_ptr<FlushDuringRebuild> threads_;
};

}  // namespace

std::unique_ptr<Model> make_flush_during_rewatch() {
    return std::make_unique<FlushDuringRewatch>();
}

}  // namespace lci::model_driver
