#include <lci/indexing/debounced_rebuilder.h>

#include <algorithm>
#include <utility>

namespace lci {

DebouncedRebuilder::DebouncedRebuilder(std::chrono::milliseconds debounce,
                                       std::chrono::milliseconds max_wait)
    : debounce_(debounce), max_wait_(max_wait) {
    timer_thread_ = std::thread(&DebouncedRebuilder::timer_thread_func, this);
}

DebouncedRebuilder::~DebouncedRebuilder() {
    shutdown();
}

void DebouncedRebuilder::set_callback(RebuildCallback cb) {
    std::lock_guard lock(mu_);
    callback_ = std::move(cb);
}

void DebouncedRebuilder::schedule_rebuild(FileID file_id) {
    std::lock_guard lock(mu_);
    pending_.insert(file_id);
    const auto now = std::chrono::steady_clock::now();
    if (!has_pending_) batch_started_ = now;
    const auto max_wait =
        max_wait_ > std::chrono::milliseconds{0}
            ? max_wait_
            : std::max(std::chrono::milliseconds{2000}, 4 * debounce_);
    deadline_ = std::min(now + debounce_, batch_started_ + max_wait);
    has_pending_ = true;
    cv_.notify_one();
}

void DebouncedRebuilder::force_rebuild() {
    flush_pending();
}

int DebouncedRebuilder::pending_count() const {
    std::lock_guard lock(mu_);
    return static_cast<int>(pending_.size());
}

void DebouncedRebuilder::set_debounce(std::chrono::milliseconds ms) {
    std::lock_guard lock(mu_);
    debounce_ = ms;
}

void DebouncedRebuilder::set_flush_step_hook(
    std::function<void(FlushStep)> hook) {
    flush_step_hook_ = std::move(hook);
}

void DebouncedRebuilder::shutdown() {
    {
        std::lock_guard lock(mu_);
        if (!running_) return;
        running_ = false;
        has_pending_ = false;
    }

    cv_.notify_all();
    if (timer_thread_.joinable()) {
        timer_thread_.join();
    }
}

void DebouncedRebuilder::timer_thread_func() {
    std::unique_lock lock(mu_);
    while (running_) {
        if (!has_pending_) {
            cv_.wait(lock, [this] {
                return has_pending_ || !running_;
            });
            if (!running_) return;
        }

        auto now = std::chrono::steady_clock::now();
        if (now < deadline_) {
            cv_.wait_until(lock, deadline_, [this] {
                return !running_ || !has_pending_ ||
                       std::chrono::steady_clock::now() >= deadline_;
            });
            continue;
        }

        // Deadline reached. Take the dispatch lock first, with mu_ released:
        // nobody may hold mu_ while a callback runs somewhere else (see
        // dispatch_mu_). Meanwhile a flush may have taken the batch, or a new
        // event moved the deadline, so look again.
        lock.unlock();
        std::unique_lock dispatch(dispatch_mu_);
        lock.lock();
        if (!running_) return;
        if (!has_pending_ || std::chrono::steady_clock::now() < deadline_) {
            continue;
        }

        // Collect pending files and fire callback.
        // pending_ is a hash set: its iteration order is randomized per
        // process, and the callback's file order reaches user-visible rebuild
        // output. Sort so a given pending batch always rebuilds in file-id
        // order.
        has_pending_ = false;
        std::vector<FileID> files(pending_.begin(), pending_.end());
        std::sort(files.begin(), files.end());
        pending_.clear();

        auto cb = callback_;
        lock.unlock();

        if (cb && !files.empty()) {
            cb(files);
        }

        dispatch.unlock();
        lock.lock();
    }
}

void DebouncedRebuilder::flush_pending() {
    std::vector<FileID> files;
    RebuildCallback cb;
    // Waits for a running callback without mu_, then gathers: whatever was
    // scheduled during that callback is in this batch.
    std::unique_lock dispatch(dispatch_mu_);
    if (flush_step_hook_) flush_step_hook_(FlushStep::BetweenLocks);
    std::unique_lock lock(mu_);
    if (flush_step_hook_) flush_step_hook_(FlushStep::Gathering);
    files.assign(pending_.begin(), pending_.end());
    std::sort(files.begin(), files.end());
    pending_.clear();
    has_pending_ = false;
    cb = callback_;
    lock.unlock();
    cv_.notify_all();
    if (cb && !files.empty()) {
        cb(files);
    }
}

}  // namespace lci
