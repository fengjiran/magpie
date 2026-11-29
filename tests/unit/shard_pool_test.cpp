#include "magpie/shard_pool.hpp"
#include "../support/watchdog.hpp"

#if defined(MAGPIE_ENABLE_TEST_HOOKS)
#include "magpie/detail/test_hooks.hpp"
#endif

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cfenv>
#include <cstdio>
#include <latch>
#include <stdexcept>
#include <system_error>
#include <thread>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace {

using magpie::ShardPool;
using magpie::ShardPoolOptions;
using magpie::ShardRunResult;

void noop(const void*, std::size_t) noexcept {}

TEST(ShardPool, FixedParticipantsAndVisibilityAcrossCallers) {
    std::atomic<std::size_t> current_round{0};
    const magpie::test::Watchdog watchdog([&] {
        std::fprintf(stderr, "round=%zu\n", current_round.load());
    });
    std::array<std::thread::id, 3> workers{};
    ShardPoolOptions options{.worker_count = workers.size()};
    options.initializer_context = &workers;
    options.initialize_worker = [](void* context, std::size_t index) noexcept {
        auto& ids = *static_cast<decltype(workers)*>(context);
        ids[index] = std::this_thread::get_id();
        return std::fesetround(FE_DOWNWARD) == 0 && std::fegetround() == FE_DOWNWARD;
    };
    ShardPool pool(options);
    EXPECT_EQ(pool.worker_count(), workers.size());
    for (std::size_t i = 0; i < workers.size(); ++i) {
        EXPECT_NE(workers[i], std::this_thread::get_id());
        for (std::size_t j = 0; j < i; ++j) {
            EXPECT_NE(workers[i], workers[j]);
        }
    }
    const auto run = [&] {
        struct Observation {
            std::thread::id thread;
            int rounding = -1;
            std::size_t cookie = 0;
        };
        const auto caller = std::this_thread::get_id();
        const auto caller_rounding = std::fegetround();
        for (const std::size_t participants : {4U, 2U, 1U, 3U, 4U, 4U, 2U}) {
            std::array<Observation, 4> observations{};
            const struct Round {
                std::size_t cookie;
                std::array<Observation, 4>& observations;
            } round{current_round.fetch_add(1) + 1, observations};
            EXPECT_EQ(pool.run_shards(participants, [](const void* context, std::size_t shard) noexcept {
                const auto& input = *static_cast<const Round*>(context);
                input.observations[shard] = {std::this_thread::get_id(), std::fegetround(), input.cookie};
            }, &round), ShardRunResult::Completed);
            EXPECT_EQ(observations[0].thread, caller);
            EXPECT_EQ(observations[0].rounding, caller_rounding);
            EXPECT_EQ(observations[0].cookie, round.cookie);
            for (std::size_t i = 1; i < participants; ++i) {
                EXPECT_EQ(observations[i].thread, workers[i - 1]);
                EXPECT_EQ(observations[i].rounding, FE_DOWNWARD);
                EXPECT_EQ(observations[i].cookie, round.cookie);
            }
            for (std::size_t i = participants; i < observations.size(); ++i) {
                EXPECT_EQ(observations[i].cookie, 0U);
            }
        }
    };
    run();
    std::thread second_caller(run);
    second_caller.join();
    run();
}

TEST(ShardPool, ValidatesRoundsAndWaitsForAnAdmittedRoundAtShutdown) {
    ShardPool pool({.worker_count = 3});
    struct Round {
        ShardPool& pool;
        std::latch worker_entered{1};
        std::latch caller_entered{1};
        std::latch release_worker{1};
        std::atomic<unsigned> busy{0};
        std::atomic<unsigned> guarded{0};
        std::atomic<bool> shutdown_returned{false};
    } round{pool};
    const magpie::test::Watchdog watchdog([&] {
        std::fprintf(stderr, "busy=%u guarded=%u shutdown_returned=%d\n",
                     round.busy.load(), round.guarded.load(), round.shutdown_returned.load());
    });
    EXPECT_EQ(pool.run_shards(0, noop, nullptr), ShardRunResult::InvalidArgument);
    EXPECT_EQ(pool.run_shards(5, noop, nullptr), ShardRunResult::InvalidArgument);
    EXPECT_EQ(pool.run_shards(1, nullptr, nullptr), ShardRunResult::InvalidArgument);

    const auto callback = [](const void* context, std::size_t index) noexcept {
        auto& state = **static_cast<Round* const*>(context);
        if (state.pool.run_shards(1, noop, nullptr) == ShardRunResult::Busy) {
            ++state.busy;
        }
        try {
            state.pool.shutdown();
        } catch (const std::logic_error&) {
            ++state.guarded;
        }
        if (index == 1) {
            state.worker_entered.count_down();
            state.release_worker.wait();
        } else {
            state.caller_entered.count_down();
            state.worker_entered.wait();
        }
    };
    auto* context = &round;
    ShardRunResult run_result = ShardRunResult::InvalidArgument;
    std::thread caller([&] { run_result = pool.run_shards(2, callback, &context); });
    round.worker_entered.wait();
    round.caller_entered.wait();
    EXPECT_EQ(pool.run_shards(1, noop, nullptr), ShardRunResult::Busy);

    std::array<std::thread, 2> closers{
        std::thread([&] { pool.shutdown(); round.shutdown_returned = true; }),
        std::thread([&] { pool.shutdown(); round.shutdown_returned = true; })};
    ShardRunResult rejected;
    do {
        rejected = pool.run_shards(1, noop, nullptr);
        std::this_thread::yield();
    } while (rejected == ShardRunResult::Busy);
    EXPECT_EQ(rejected, ShardRunResult::Stopped);
    EXPECT_FALSE(round.shutdown_returned.load());
    round.release_worker.count_down();
    caller.join();
    for (auto& closer : closers) {
        closer.join();
    }
    EXPECT_EQ(run_result, ShardRunResult::Completed);
    EXPECT_EQ(round.busy.load(), 2U);
    EXPECT_EQ(round.guarded.load(), 2U);
    EXPECT_TRUE(round.shutdown_returned.load());
    EXPECT_EQ(pool.run_shards(4, noop, nullptr), ShardRunResult::Stopped);
}

TEST(ShardPool, WorkerThreadLocalDestructorCannotJoinItsPool) {
    std::atomic<bool> cleanup_entered{false}, guarded{false};
    const magpie::test::Watchdog watchdog([&] {
        std::fprintf(stderr, "worker cleanup entered=%d guarded=%d\n",
                     cleanup_entered.load(), guarded.load());
    });
    ShardPool pool({.worker_count = 1});
    const struct Context {
        ShardPool& pool;
        std::atomic<bool>& entered;
        std::atomic<bool>& guarded;
    } context{pool, cleanup_entered, guarded};

    struct Cleanup {
        Context context;

        ~Cleanup() {
            context.entered = true;
            try {
                context.pool.shutdown();
            } catch (const std::logic_error&) {
                context.guarded = true;
            }
        }
    };
    EXPECT_EQ(pool.run_shards(2, [](const void* opaque, std::size_t index) noexcept {
        if (index != 0) {
            static thread_local Cleanup cleanup{*static_cast<const Context*>(opaque)};
        }
    }, &context), ShardRunResult::Completed);
    pool.shutdown();
    EXPECT_TRUE(cleanup_entered.load());
    EXPECT_TRUE(guarded.load());
}

struct Startup {
    std::atomic<unsigned> entered{0};
    std::atomic<unsigned> exited{0};
    std::size_t fail_index = 1;
};

bool record_worker_lifetime(void* context, std::size_t index) noexcept {
    auto& startup = *static_cast<Startup*>(context);
    struct OnExit {
        Startup& startup;
        ~OnExit() { ++startup.exited; }
    };
    static thread_local OnExit on_exit{startup};
    ++startup.entered;
    return index != startup.fail_index;
}

TEST(ShardPool, InitializerFailureJoinsStartedWorkersBeforeReturning) {
    Startup startup;
    const magpie::test::Watchdog watchdog([&] {
        std::fprintf(stderr, "entered=%u exited=%u\n", startup.entered.load(), startup.exited.load());
    });
    const ShardPoolOptions options{.worker_count = 3, .initialize_worker = record_worker_lifetime,
                                   .initializer_context = &startup};
    EXPECT_THROW((void)ShardPool(options), std::runtime_error);
    EXPECT_EQ(startup.entered.load(), 2U);
    EXPECT_EQ(startup.exited.load(), 2U);
}

#if defined(MAGPIE_ENABLE_TEST_HOOKS)
TEST(ShardPool, CreationFailureJoinsPreviouslyStartedWorkers) {
    Startup startup;
    const magpie::test::Watchdog watchdog([&] {
        std::fprintf(stderr, "entered=%u exited=%u\n", startup.entered.load(), startup.exited.load());
    });
    const magpie::detail::PoolTestHooks hooks{
        .before_worker_create = [](std::size_t index, void*) noexcept { return index == 1 ? EAGAIN : 0; }};
    magpie::detail::install_pool_test_hooks(&hooks);
    const ShardPoolOptions options{.worker_count = 3, .initialize_worker = record_worker_lifetime,
                                   .initializer_context = &startup};
    EXPECT_THROW((void)ShardPool(options), std::system_error);
    magpie::detail::install_pool_test_hooks(nullptr);
    EXPECT_EQ(startup.entered.load(), 1U);
    EXPECT_EQ(startup.exited.load(), 1U);
}
#endif

TEST(ShardPool, ValidatesWorkerConfiguration) {
    EXPECT_THROW((void)ShardPool(ShardPoolOptions{}), std::invalid_argument);
    const std::array cpus{0, 1};
    EXPECT_THROW((void)ShardPool({.worker_count = 1, .worker_cpus = cpus}), std::invalid_argument);
#if defined(__linux__)
    const std::array repeated{0, 0};
    const std::array negative{-1};
    EXPECT_THROW((void)ShardPool({.worker_count = 2, .worker_cpus = repeated}), std::invalid_argument);
    EXPECT_THROW((void)ShardPool({.worker_count = 1, .worker_cpus = negative}), std::invalid_argument);
#else
    EXPECT_THROW((void)ShardPool({.worker_count = 2, .worker_cpus = cpus}), std::system_error);
#endif
}

#if defined(__linux__)
bool current_mask_matches(int cpu) noexcept {
    cpu_set_t mask;
    CPU_ZERO(&mask);
    return pthread_getaffinity_np(pthread_self(), sizeof(mask), &mask) == 0 &&
           CPU_COUNT(&mask) == 1 && CPU_ISSET(cpu, &mask);
}

TEST(ShardPool, ReadsBackRequestedCPUOnEveryWorker) {
    const magpie::test::Watchdog watchdog([] { std::fputs("strict affinity test\n", stderr); });
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    ASSERT_EQ(pthread_getaffinity_np(pthread_self(), sizeof(allowed), &allowed), 0);
    std::array<int, 2> cpus{};
    std::size_t count = 0;
    for (int cpu = CPU_SETSIZE - 1; cpu >= 0 && count < cpus.size(); --cpu) {
        if (CPU_ISSET(cpu, &allowed)) {
            cpus[count++] = cpu;
        }
    }
    ASSERT_GT(count, 0U);
    ShardPoolOptions options{.worker_count = count, .worker_cpus = std::span(cpus).first(count)};
    options.initialize_worker = [](void* context, std::size_t index) noexcept {
        return current_mask_matches((*static_cast<decltype(cpus)*>(context))[index]);
    };
    options.initializer_context = &cpus;
    {
        ShardPool pool(options);
        struct Round {
            const std::array<int, 2>& cpus;
            std::array<bool, 2> matches{};
        } round{cpus};
        auto* context = &round;
        EXPECT_EQ(pool.run_shards(count + 1, [](const void* opaque, std::size_t shard) noexcept {
            if (shard != 0) {
                auto& state = **static_cast<Round* const*>(opaque);
                state.matches[shard - 1] = current_mask_matches(state.cpus[shard - 1]);
            }
        }, &context), ShardRunResult::Completed);
        for (std::size_t i = 0; i < count; ++i) {
            EXPECT_TRUE(round.matches[i]);
        }
    }

    if (count == 2) {
        struct AffinityChange {
            int replacement_cpu;
            bool applied = false;
        } change{cpus[0]};
        options.initializer_context = &change;
        options.initialize_worker = [](void* context, std::size_t index) noexcept {
            if (index == 0) {
                return true;
            }
            auto& changed = *static_cast<AffinityChange*>(context);
            cpu_set_t replacement;
            CPU_ZERO(&replacement);
            CPU_SET(changed.replacement_cpu, &replacement);
            changed.applied = pthread_setaffinity_np(pthread_self(), sizeof(replacement), &replacement) == 0;
            return changed.applied;
        };
        EXPECT_THROW((void)ShardPool(options), std::runtime_error);
        EXPECT_TRUE(change.applied);
    }
}
#endif

}  // namespace
