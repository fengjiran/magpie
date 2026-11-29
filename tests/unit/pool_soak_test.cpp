#include "../support/watchdog.hpp"

#include <magpie/shard_pool.hpp>
#include <magpie/thread_pool.hpp>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <thread>

namespace {

void check_submission_batch(magpie::ThreadPool& pool) {
    constexpr std::size_t producers = 4;
    constexpr std::size_t tasks_per_producer = 128;
    constexpr std::size_t task_count = producers * tasks_per_producer;
    std::array<bool, task_count> admitted{};
    std::array<std::atomic<unsigned>, task_count> visits{};
    std::atomic<unsigned> unexpected{0};
    std::array<std::jthread, producers> threads;
    for (std::size_t p = 0; p < producers; ++p) {
        threads[p] = std::jthread([&, p] {
            for (std::size_t i = p * tasks_per_producer; i < (p + 1) * tasks_per_producer; ++i) {
                try {
                    pool.submit([&, i] { ++visits[i]; });
                    admitted[i] = true;
                } catch (const magpie::QueueFullError& error) {
                    if (error.reason != magpie::QueueFullReason::TaskLimit) {
                        ++unexpected;
                    }
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    pool.drain();
    ASSERT_EQ(unexpected.load(), 0U);
    for (std::size_t i = 0; i < task_count; ++i) {
        ASSERT_EQ(visits[i].load(), admitted[i] ? 1U : 0U) << "task " << i;
    }
    const auto stats = pool.stats();
    ASSERT_EQ(stats.pending, 0U);
    ASSERT_EQ(stats.task_slots_used, 0U);
    ASSERT_EQ(stats.in_flight_submissions, 0U);
    ASSERT_EQ(stats.submitted, stats.completed);
    ASSERT_EQ(stats.completed, stats.worker_completed + stats.inline_completed);
    ASSERT_EQ(stats.rejected_shutdown + stats.rejected_queue_full, 0U);
    ASSERT_EQ(stats.rejected, stats.rejected_task_limit + stats.inline_completed);
}

void check_shard_rounds(magpie::ShardPool& pool, std::size_t epoch) {
    for (std::size_t p = 1; p <= 4; ++p) {
        std::array<std::size_t, 4> results{};
        const struct Round {
            std::size_t input;
            std::array<std::size_t, 4>& output;
        } round{epoch * 4 + p, results};
        ASSERT_EQ(pool.run_shards(p, [](const void* context, std::size_t slot) noexcept {
            const auto& work = *static_cast<const Round*>(context);
            work.output[slot] += work.input;
        }, &round), magpie::ShardRunResult::Completed);
        for (std::size_t slot = 0; slot < results.size(); ++slot) {
            ASSERT_EQ(results[slot], slot < p ? round.input : 0U);
        }
    }
}

}  // namespace

TEST(PoolsSoak, RepeatedSubmissionAndShardRounds) {
    unsigned seconds = 3600;
    if (const char* override_value = std::getenv("MAGPIE_SOAK_SECONDS")) {
        const std::string_view input(override_value);
        const auto result = std::from_chars(input.data(), input.data() + input.size(), seconds);
        ASSERT_EQ(result.ec, std::errc{});
        ASSERT_EQ(result.ptr, input.data() + input.size());
        ASSERT_GE(seconds, 1U);
        ASSERT_LE(seconds, 3600U);
    }
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(seconds);
    magpie::ThreadPoolOptions options;
    options.worker_count = 4;
    options.global_queue_capacity = 16;
    options.local_deque_capacity = 16;
    options.max_pending_tasks = 12;
    std::size_t epochs = 0;
    std::optional<magpie::test::Watchdog> lifecycle_watchdog;
    lifecycle_watchdog.emplace([] { std::fputs("soak startup stalled\n", stderr); });
    magpie::ThreadPool tasks(options);
    magpie::ShardPool shards({.worker_count = 3});
    lifecycle_watchdog.reset();
    for (; Clock::now() < deadline; ++epochs) {
        const magpie::test::Watchdog watchdog([&] {
            const auto stats = tasks.stats();
            std::fprintf(stderr, "soak epoch=%zu pending=%llu gate=%llu slots=%zu\n", epochs,
                         static_cast<unsigned long long>(stats.pending),
                         static_cast<unsigned long long>(stats.in_flight_submissions), stats.task_slots_used);
        }, std::chrono::seconds(30));
        ASSERT_NO_FATAL_FAILURE(check_submission_batch(tasks));
        ASSERT_NO_FATAL_FAILURE(check_shard_rounds(shards, epochs));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        // The watchdog reads epochs only on timeout and is joined before the increment.
    }
    lifecycle_watchdog.emplace([&] { std::fprintf(stderr, "soak shutdown epoch=%zu\n", epochs); });
    tasks.shutdown();
    shards.shutdown();
    const auto stats = tasks.stats();
    ASSERT_TRUE(stats.stopping);
    ASSERT_GT(epochs, 0U);
    ASSERT_EQ(stats.submitted, stats.completed + stats.discarded);
    std::printf("soak_seconds=%u epochs=%zu completed=%llu inline=%llu limited=%llu\n", seconds, epochs,
                static_cast<unsigned long long>(stats.completed),
                static_cast<unsigned long long>(stats.inline_completed),
                static_cast<unsigned long long>(stats.rejected_task_limit));
}
