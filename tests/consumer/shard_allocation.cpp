#include "magpie/shard_pool.hpp"
#include "../support/watchdog.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>

#if defined(_WIN32)
#include <malloc.h>
#endif

namespace {
std::atomic<bool> tracking{false};
std::atomic<unsigned> allocations{0};

void record_allocation() noexcept {
    if (tracking.load(std::memory_order_relaxed)) {
        allocations.fetch_add(1, std::memory_order_relaxed);
    }
}
}  // namespace

void* operator new(std::size_t bytes) {
    record_allocation();
    if (auto* result = std::malloc(bytes == 0 ? 1 : bytes)) {
        return result;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t bytes) { return ::operator new(bytes); }

void* operator new(std::size_t bytes, std::align_val_t alignment) {
    record_allocation();
    const auto align = static_cast<std::size_t>(alignment);
#if defined(_WIN32)
    if (auto* result = _aligned_malloc(bytes == 0 ? 1 : bytes, align)) {
        return result;
    }
#else
    void* result = nullptr;
    if (posix_memalign(&result, align, bytes == 0 ? 1 : bytes) == 0) {
        return result;
    }
#endif
    throw std::bad_alloc();
}

void* operator new[](std::size_t bytes, std::align_val_t alignment) {
    return ::operator new(bytes, alignment);
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { ::operator delete(memory); }
void operator delete(void* memory, std::size_t) noexcept { ::operator delete(memory); }
void operator delete[](void* memory, std::size_t) noexcept { ::operator delete[](memory); }

void operator delete(void* memory, std::align_val_t) noexcept {
#if defined(_WIN32)
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}

void operator delete[](void* memory, std::align_val_t alignment) noexcept {
    ::operator delete(memory, alignment);
}
void operator delete(void* memory, std::size_t, std::align_val_t alignment) noexcept {
    ::operator delete(memory, alignment);
}
void operator delete[](void* memory, std::size_t, std::align_val_t alignment) noexcept {
    ::operator delete[](memory, alignment);
}

int main() {
    std::atomic<std::size_t> rounds{0};
    const magpie::test::Watchdog watchdog([&] {
        std::fprintf(stderr, "rounds=%zu allocations=%u\n", rounds.load(), allocations.load());
    });
    magpie::ShardPool pool({.worker_count = 3});
    std::array<std::size_t, 4> visits{};
    const struct Round {
        std::array<std::size_t, 4>& visits;
    } context{visits};
    tracking = true;
    // Keep GCC from diagnosing our malloc/free-backed replacements after inlining.
    void (*volatile deallocate)(void*) noexcept = ::operator delete;
    deallocate(::operator new(1));
    if (allocations.exchange(0) != 1) {
        std::fputs("allocation counter failed its positive control\n", stderr);
        return 1;
    }
    for (std::size_t i = 0; i < 1000; ++i) {
        const auto result = pool.run_shards(1 + i % visits.size(), [](const void* opaque, std::size_t index) noexcept {
            ++static_cast<const Round*>(opaque)->visits[index];
        }, &context);
        if (result != magpie::ShardRunResult::Completed) {
            return 2;
        }
        ++rounds;
    }
    tracking = false;
    if (allocations.load() != 0) {
        std::fprintf(stderr, "shard rounds allocated %u times\n", allocations.load());
        return 3;
    }
    return visits == std::array<std::size_t, 4>{1000, 750, 500, 250} ? 0 : 4;
}
