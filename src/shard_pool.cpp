#include "magpie/shard_pool.hpp"

#include "execution_scope.hpp"
#include "magpie/build_config.hpp"
#include "worker_thread.hpp"

#include <atomic>
#include <cstdint>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>

namespace magpie {

struct ShardPool::Impl {
    static constexpr std::uint32_t stop_generation = 2;
    static constexpr unsigned running = 1;
    static constexpr unsigned stopping = 2;

    struct alignas(MAGPIE_CACHE_LINE) Worker {
        Impl* pool = nullptr;
        std::size_t index = 0;
        Callback callback = nullptr;
        const void* context = nullptr;
        std::atomic<std::uint32_t> published{0};
        std::atomic<std::uint32_t> completed{0};
        std::atomic<bool> startup_done{false};
        std::exception_ptr startup_error;
        detail::WorkerThread thread;
    };

    Impl(const ShardPool* pool, const ShardPoolOptions& options)
        : owner(pool), worker_total(validate_options(options)),
          workers(std::make_unique<Worker[]>(worker_total)), startup_options(&options) {
        for (std::size_t i = 0; i < worker_total; ++i) {
            workers[i].pool = this;
            workers[i].index = i;
        }
        try {
            for (std::size_t i = 0; i < worker_total; ++i) {
                auto& worker = workers[i];
                worker.thread.start(&Impl::worker_entry, &worker, options.worker_stack_size,
                                    false, i);
                worker.startup_done.wait(false, std::memory_order_acquire);
                if (worker.startup_error) {
                    std::rethrow_exception(worker.startup_error);
                }
            }
        } catch (...) {
            stop_and_join_workers();
            throw;
        }
        startup_options = nullptr;
    }

    static std::size_t validate_options(const ShardPoolOptions& options) {
        if (options.worker_count == 0) {
            throw std::invalid_argument("ShardPool requires a positive worker_count");
        }
        if (!options.worker_cpus.empty() && options.worker_cpus.size() != options.worker_count) {
            throw std::invalid_argument("strict affinity requires one CPU per worker");
        }
        detail::WorkerThread::validate_strict_cpus(options.worker_cpus);
        return options.worker_count;
    }

    void initialize_worker(std::size_t index) const {
        detail::ExecutionScope scope(owner);
        const auto& options = *startup_options;
        if (!options.worker_cpus.empty()) {
            detail::WorkerThread::bind_current_cpu(options.worker_cpus[index]);
            detail::WorkerThread::verify_current_cpu(options.worker_cpus[index]);
        }
        if (options.initialize_worker != nullptr) {
            if (!options.initialize_worker(options.initializer_context, index)) {
                throw std::runtime_error("initializer failed for worker " + std::to_string(index));
            }
            // Initialize on the verified CPU and also verify the final mask before readiness.
            if (!options.worker_cpus.empty()) {
                detail::WorkerThread::verify_current_cpu(options.worker_cpus[index]);
            }
        }
    }

    static void worker_entry(void* argument) noexcept {
        auto& worker = *static_cast<Worker*>(argument);
        detail::current_worker_pool = worker.pool->owner;
        try {
            worker.pool->initialize_worker(worker.index);
        } catch (...) {
            worker.startup_error = std::current_exception();
        }
        worker.startup_done.store(true, std::memory_order_release);
        worker.startup_done.notify_one();
        if (worker.startup_error) {
            return;
        }

        std::uint32_t seen = 0;
        for (;;) {
            worker.published.wait(seen, std::memory_order_acquire);
            seen = worker.published.load(std::memory_order_acquire);
            if (seen == stop_generation) {
                return;
            }
            {
                detail::ExecutionScope scope(worker.pool->owner);
                worker.callback(worker.context, worker.index + 1);
            }
            worker.completed.store(seen, std::memory_order_release);
            worker.completed.notify_one();
        }
    }

    ShardRunResult run_shards(std::size_t participants, Callback callback,
                              const void* context) noexcept {
        if (participants == 0 || participants - 1 > worker_total || callback == nullptr) {
            return ShardRunResult::InvalidArgument;
        }
        unsigned idle = 0;
        if (!state.compare_exchange_strong(idle, running, std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
            return (idle & stopping) != 0 ? ShardRunResult::Stopped : ShardRunResult::Busy;
        }

        const std::size_t selected = participants - 1;
        for (std::size_t i = 0; i < selected; ++i) {
            auto& worker = workers[i];
            worker.callback = callback;
            worker.context = context;
            // A slot alternates 0/1 only when selected. Acknowledgement of its
            // previous publication prevents either waiter from missing a cycle.
            const auto previous = worker.published.load(std::memory_order_relaxed);
            worker.published.store(previous ^ 1U, std::memory_order_release);
            worker.published.notify_one();
        }
        {
            detail::ExecutionScope scope(owner);
            callback(context, 0);
        }
        for (std::size_t i = 0; i < selected; ++i) {
            auto& worker = workers[i];
            const auto published = worker.published.load(std::memory_order_relaxed);
            worker.completed.wait(published ^ 1U, std::memory_order_acquire);
        }
        if ((state.fetch_and(~running, std::memory_order_release) & stopping) != 0) {
            state.notify_one();
        }
        return ShardRunResult::Completed;
    }

    void shutdown() noexcept {
        const std::lock_guard lock(shutdown_mutex);
        if ((state.fetch_or(stopping, std::memory_order_acq_rel) & stopping) != 0) {
            return;
        }
        state.wait(stopping | running, std::memory_order_acquire);
        stop_and_join_workers();
    }

    void stop_and_join_workers() noexcept {
        for (std::size_t i = 0; i < worker_total; ++i) {
            workers[i].published.store(stop_generation, std::memory_order_release);
            workers[i].published.notify_one();
        }
        for (std::size_t i = 0; i < worker_total; ++i) {
            workers[i].thread.join();
        }
    }

    const ShardPool* const owner;
    const std::size_t worker_total;
    const std::unique_ptr<Worker[]> workers;
    const ShardPoolOptions* startup_options;
    // The running bit grants exclusive use of all slots. The stopping bit is permanent.
    std::atomic<unsigned> state{0};
    std::mutex shutdown_mutex;
};

ShardPool::ShardPool(const ShardPoolOptions& options) : impl_(nullptr) {
    impl_ = std::make_unique<Impl>(this, options);
}

ShardPool::~ShardPool() noexcept {
    if (detail::executing_pool(this)) {
        std::terminate();
    }
    impl_->shutdown();
}

ShardRunResult ShardPool::run_shards(std::size_t participants, Callback callback,
                                    const void* context) noexcept {
    return impl_ == nullptr ? ShardRunResult::Stopped : impl_->run_shards(participants, callback, context);
}

void ShardPool::shutdown() {
    detail::require_external_control(this);
    if (impl_ == nullptr) {
        throw std::logic_error("shard pool is not initialized");
    }
    impl_->shutdown();
}

std::size_t ShardPool::worker_count() const noexcept {
    return impl_ == nullptr ? 0 : impl_->worker_total;
}

}  // namespace magpie
