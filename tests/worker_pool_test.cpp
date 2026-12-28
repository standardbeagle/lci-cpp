#include "../src/server/worker_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>

namespace lci {
namespace {

using namespace std::chrono_literals;

TEST(WorkerPoolTest, ARequestDoesNotWaitForTwoThatCameWithIt) {
    // Many times: the free workers are still asleep when the third one comes.
    for (int round = 0; round < 50; ++round) {
        std::promise<void> go_on;
        const auto gate = go_on.get_future().share();
        auto third = std::make_shared<std::promise<void>>();
        WorkerPool pool(2, 8, 32);
        std::this_thread::sleep_for(2ms);
        EXPECT_TRUE(pool.enqueue([gate] { gate.wait(); }));
        EXPECT_TRUE(pool.enqueue([gate] { gate.wait(); }));
        EXPECT_TRUE(pool.enqueue([third] { third->set_value(); }));
        const auto got = third->get_future().wait_for(5s);
        go_on.set_value();
        pool.shutdown();
        ASSERT_EQ(got, std::future_status::ready) << "round " << round;
    }
}

TEST(WorkerPoolTest, KeepsToItsLimitsAndAnswersWhatItTookIn) {
    std::promise<void> go_on;
    const auto gate = go_on.get_future().share();
    std::atomic<int> at_work{0};
    std::atomic<int> answered{0};
    WorkerPool pool(1, 3, 2);
    const auto request = [&] {
        ++at_work;
        gate.wait();
        ++answered;
    };
    int taken = 0;
    // Three at work and two that wait; what comes too early is refused.
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (taken < 5 && std::chrono::steady_clock::now() < deadline) {
        if (pool.enqueue(request)) {
            ++taken;
        } else {
            std::this_thread::sleep_for(1ms);
        }
    }
    ASSERT_EQ(taken, 5);
    while (at_work < 3 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(at_work, 3);
    EXPECT_FALSE(pool.enqueue(request));
    go_on.set_value();
    pool.shutdown();
    EXPECT_EQ(answered, 5);
    EXPECT_FALSE(pool.enqueue(request));
}

}  // namespace
}  // namespace lci
