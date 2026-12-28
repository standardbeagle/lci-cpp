#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <httplib.h>

namespace lci {

/// The workers of one HTTP server. Starts with some and adds one whenever more
/// requests wait than workers are free, up to a limit. httplib's own pool adds
/// one only when it counts none as free, and it counts a worker as free until
/// that one has woken up: of three requests at once to two free workers, the
/// third waited for as long as the first two took.
class WorkerPool final : public httplib::TaskQueue {
  public:
    /// Refuses a request while `most_waiting` others wait.
    WorkerPool(size_t at_first, size_t most, size_t most_waiting)
        : most_(most), most_waiting_(most_waiting) {
        std::lock_guard lock(mu_);
        workers_.reserve(most_);
        while (workers_.size() < std::min(at_first, most_)) add_worker();
    }
    ~WorkerPool() override { shutdown(); }

    bool enqueue(std::function<void()> request) override {
        {
            std::lock_guard lock(mu_);
            if (ending_ || waiting_.size() >= most_waiting_) return false;
            if (waiting_.size() + 1 > free_ && workers_.size() < most_) {
                try {
                    add_worker();
                } catch (const std::system_error&) {
                    // No more threads to be had: those there are will do.
                    if (workers_.empty()) return false;
                }
            }
            waiting_.push_back(std::move(request));
        }
        wake_.notify_one();
        return true;
    }

    /// Returns once every request that was taken in has been answered.
    void shutdown() override {
        {
            std::lock_guard lock(mu_);
            ending_ = true;
        }
        wake_.notify_all();
        for (std::thread& worker : workers_) {
            if (worker.joinable()) worker.join();
        }
    }

  private:
    void add_worker() {
        workers_.emplace_back([this] { work(); });
        ++free_;
    }

    void work() {
        std::unique_lock lock(mu_);
        for (;;) {
            wake_.wait(lock, [this] { return ending_ || !waiting_.empty(); });
            if (waiting_.empty()) return;
            const std::function<void()> request = std::move(waiting_.front());
            waiting_.pop_front();
            --free_;
            lock.unlock();
            request();
            lock.lock();
            ++free_;
        }
    }

    const size_t most_;
    const size_t most_waiting_;
    std::mutex mu_;  // guards all below
    std::condition_variable wake_;
    std::deque<std::function<void()>> waiting_;
    std::vector<std::thread> workers_;  // changed by enqueue alone
    size_t free_{};  // not at work: as many requests need no new worker
    bool ending_{};
};

}  // namespace lci
