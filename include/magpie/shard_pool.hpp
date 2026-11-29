#pragma once

#include "magpie/export.hpp"

#include <cstddef>
#include <memory>
#include <span>

namespace magpie {

struct ShardPoolOptions {
    std::size_t worker_count = 0;
    // Optional ordered list of distinct logical CPUs, one per worker. Linux only.
    std::span<const int> worker_cpus{};
    std::size_t worker_stack_size = 0;
    // Called on each worker, in index order, after any requested CPU binding.
    // Return true after setting and verifying the worker's environment.
    bool (*initialize_worker)(void* context, std::size_t worker_index) noexcept = nullptr;
    void* initializer_context = nullptr;
};

enum class ShardRunResult { Completed, InvalidArgument, Busy, Stopped };

class MAGPIE_EXPORT ShardPool {
public:
    using Callback = void (*)(const void* context, std::size_t shard_index) noexcept;

    // Requires a positive worker count. Returns only after all workers are ready.
    // Borrows worker_cpus and initializer_context for construction.
    explicit ShardPool(const ShardPoolOptions& options);
    ~ShardPool() noexcept;

    ShardPool(const ShardPool&) = delete;
    ShardPool& operator=(const ShardPool&) = delete;
    ShardPool(ShardPool&&) = delete;
    ShardPool& operator=(ShardPool&&) = delete;

    // P includes the caller (shard 0). Worker i runs shard i+1 for i < P-1.
    // Context is borrowed through completion. An overlapping call returns Busy.
    [[nodiscard]] ShardRunResult run_shards(std::size_t participants, Callback callback,
                                           const void* context) noexcept;
    // Closes admission, waits for any admitted round, and joins every worker.
    // Calling from this pool's callback or worker teardown throws std::logic_error.
    void shutdown();
    [[nodiscard]] std::size_t worker_count() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace magpie
