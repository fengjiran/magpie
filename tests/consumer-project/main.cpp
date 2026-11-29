#include <magpie/build_config.hpp>
#include <magpie/build_info.hpp>
#include <magpie/shard_pool.hpp>
#include <magpie/thread_pool.hpp>

#include <array>
#include <cstring>

#if !defined(MAGPIE_EXPECT_BUILD_TYPE)
#define MAGPIE_EXPECT_BUILD_TYPE MAGPIE_BUILD_TYPE
#endif

int main() {
    static_assert(__cplusplus >= 202002L, "magpie consumers require C++20");

#if defined(MAGPIE_EXPECT_SHARED) && defined(MAGPIE_STATIC_DEFINE)
#error "shared-library consumers must not inherit the static-library definition"
#elif !defined(MAGPIE_EXPECT_SHARED) && !defined(MAGPIE_STATIC_DEFINE)
#error "static-library consumers must inherit the static-library definition"
#endif

    const magpie::BuildInfo info = magpie::build_info();
    if (info.version == nullptr || info.platform == nullptr || info.compiler == nullptr ||
        info.build_type == nullptr || info.sanitizer == nullptr ||
        std::strcmp(info.version, MAGPIE_BUILD_VERSION) != 0 ||
        std::strcmp(info.platform, MAGPIE_BUILD_PLATFORM) != 0 ||
        std::strcmp(info.compiler, MAGPIE_BUILD_COMPILER) != 0 ||
        std::strcmp(info.build_type, MAGPIE_EXPECT_BUILD_TYPE) != 0 ||
        info.cache_line_size != MAGPIE_CACHE_LINE) {
        return 1;
    }

    magpie::ThreadPoolOptions options;
    options.worker_count = 1;
    options.max_pending_tasks = 4;
    magpie::ThreadPool pool(options);
    auto result = pool.submit_async([] { return 7; });
    pool.submit([] {});
    pool.drain();
    pool.shutdown();
    if (result.get() != 7 || pool.stats().task_slots_used != 0 || !pool.stats().stopping) {
        return 2;
    }

    magpie::ShardPool shards({.worker_count = 1});
    std::array<int, 2> output{};
    const struct Round {
        std::array<int, 2>& output;
    } context{output};
    const auto round = shards.run_shards(2, [](const void* opaque, std::size_t shard) noexcept {
        static_cast<const Round*>(opaque)->output[shard] = 7;
    }, &context);
    shards.shutdown();
    return round == magpie::ShardRunResult::Completed && output == std::array{7, 7} ? 0 : 3;
}
