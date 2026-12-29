#pragma once

#include <algorithm>
#include <chrono>
#include <thread>

namespace lci {

/// Calls `done()` until it returns true or `timeout` has passed, sleeping
/// between calls: 1 ms at first, doubling, at most `max_interval`. Returns
/// whether `done()` did; it is called at least once, and once at the deadline.
///
/// How a caller waits for another process: what happens within milliseconds is
/// seen within milliseconds, what takes long costs at most one `max_interval`
/// more than it took.
template <typename Done>
bool poll_until(Done&& done, std::chrono::milliseconds timeout,
                std::chrono::milliseconds max_interval) {
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + timeout;
    std::chrono::milliseconds interval{1};
    while (!done()) {
        const auto now = Clock::now();
        if (now >= deadline) return false;
        // Rounded up: a remainder below a millisecond must not spin.
        std::this_thread::sleep_for((std::min)(
            interval,
            std::chrono::ceil<std::chrono::milliseconds>(deadline - now)));
        interval = (std::min)(interval * 2, max_interval);
    }
    return true;
}

}  // namespace lci
