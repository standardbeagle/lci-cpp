#pragma once

// Holds a thread at a named point until the test lets it go on.
//
// The points themselves are the product's hooks (MasterIndex::set_build_step_hook and the like). A hook calls
// park("name"), and the test decides with hold() which names stop a thread:
//
//   Parking parking;
//   index.set_build_step_hook([&](MasterIndex::BuildStep step) {
//       if (step == MasterIndex::BuildStep::Committing &&
//           parking.park("committing") == Parking::Leave::BreakOff)
//           throw std::runtime_error("out of memory");
//   });
//   parking.hold("committing");
//   ... start the build ...
//   parking.wait_parked("committing");   // false: no thread came in time
//   parking.release("committing");
//
// Every wait ends at the time limit, so a mistake in a test is a failure and not a hang. park() itself never throws,
// so it may be called while an exception unwinds; whoever calls it throws, or not.

#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

namespace lci {
namespace test {

class Parking {
  public:
    /// How a parked thread leaves: on its way, or with the failure that its hook throws.
    enum class Leave { GoOn, BreakOff };

    explicit Parking(std::chrono::milliseconds limit = std::chrono::seconds(30))
        : limit_(limit) {}
    Parking(const Parking&) = delete;
    Parking& operator=(const Parking&) = delete;

    /// The next thread to reach `point` stops there: one thread, once. A point can be held again as soon as it was
    /// released; while a thread stands there it cannot, and this throws.
    void hold(const std::string& point) {
        std::lock_guard lock(mu_);
        if (stands_at(point)) {
            throw std::logic_error("a thread is still parked at " + point);
        }
        spots_[point] = std::make_shared<Spot>();
    }

    /// Called at the point, by the thread to hold. Returns at once where nothing is held, and goes on by itself at
    /// the time limit.
    Leave park(const std::string& point) noexcept {
        std::unique_lock lock(mu_);
        const auto it = spots_.find(point);
        if (it == spots_.end() || it->second->state != State::Held) {
            return Leave::GoOn;
        }
        // This thread's own: the next hold() puts another spot in the map.
        const std::shared_ptr<Spot> spot = it->second;
        spot->state = State::Parked;
        changed_.notify_all();
        changed_.wait_for(lock, limit_,
                          [&] { return spot->state == State::Released; });
        spot->state = State::Released;
        return spot->leave;
    }

    /// Waits until a thread stands at `point`. False when none came within the time limit.
    [[nodiscard]] bool wait_parked(const std::string& point) {
        std::unique_lock lock(mu_);
        return changed_.wait_for(lock, limit_, [&] { return stands_at(point); });
    }

    /// Lets the thread at `point` leave. False when none stands there (any more).
    [[nodiscard]] bool release(const std::string& point,
                               Leave leave = Leave::GoOn) {
        std::lock_guard lock(mu_);
        if (!stands_at(point)) return false;
        *spots_[point] = Spot{State::Released, leave};
        changed_.notify_all();
        return true;
    }

    /// Lets every thread go on and forgets the points held so far. Call it before joining a thread that may be parked.
    void release_all() {
        std::lock_guard lock(mu_);
        for (auto& [name, spot] : spots_) spot->state = State::Released;
        changed_.notify_all();
    }

  private:
    enum class State { Held, Parked, Released };
    struct Spot {
        State state = State::Held;
        Leave leave = Leave::GoOn;
    };

    bool stands_at(const std::string& point) const {
        const auto it = spots_.find(point);
        return it != spots_.end() && it->second->state == State::Parked;
    }

    const std::chrono::milliseconds limit_;
    std::mutex mu_;
    std::condition_variable changed_;
    std::map<std::string, std::shared_ptr<Spot>> spots_;
};

}  // namespace test
}  // namespace lci
