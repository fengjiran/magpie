#include "magpie/build_config.hpp"
#include "magpie/thread_pool.hpp"

#include "execution_scope.hpp"

#include "worker_thread.hpp"
#include "worker_budget.hpp"
#if defined(MAGPIE_USE_EVENT_COUNT)
#include "event_count.hpp"
#include "spin_wait.hpp"
#endif

#if defined(MAGPIE_USE_MPMC)
#include "magpie/mpmc_queue.hpp"
#endif

#if defined(MAGPIE_ENABLE_TEST_HOOKS)
#include "magpie/detail/test_hooks.hpp"
#endif

#include <algorithm>
#include <array>
#if defined(MAGPIE_USE_WORK_STEALING)
#include "magpie/chase_lev_deque.hpp"
#endif
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

// M6 标定参数，默认值与主设计 §16.2 一致；benchmark 变体经 CMake -D 覆写。
// 协议约束（ADR-001/003）不随标定变化：接收量仍钳 local_capacity，
// STEAL_CAP 是重复单项 steal 的次数上限，不是一次 CAS 的半批量。
#if !defined(MAGPIE_BULK_LIMIT)
#define MAGPIE_BULK_LIMIT 32
#endif
#if !defined(MAGPIE_STEAL_CAP)
#define MAGPIE_STEAL_CAP 64
#endif
#if !defined(MAGPIE_SPIN_LIMIT)
// 短突发场景 64 次 relax（几十 ns）过短：空闲 worker 反复进入
// 注册→全扫描→futex→唤醒→再扫描的昂贵循环（1.3 复现 95% 空返）。
// 1024 由 M6 标定 SPIN 轴与短突发复现共同支撑（p99/空载无劣化）。
#define MAGPIE_SPIN_LIMIT 1024
#endif
#if !defined(MAGPIE_YIELD_LIMIT)
#define MAGPIE_YIELD_LIMIT 8
#endif
#if !defined(MAGPIE_VICTIM_TRIES)
#define MAGPIE_VICTIM_TRIES 1
#endif

namespace magpie {
    namespace {
#if defined(MAGPIE_USE_WORK_STEALING)
        // 批接收 buffer 必须同时容纳全局 bulk 与 steal 的最大标定值。
        constexpr std::size_t kBatchCap =
                MAGPIE_BULK_LIMIT > MAGPIE_STEAL_CAP ? MAGPIE_BULK_LIMIT : MAGPIE_STEAL_CAP;
        constexpr unsigned kLocalTasksBeforeGlobalProbe = 32;
#endif
        constexpr auto kGateClosed = std::uint64_t{1} << 63;
        constexpr auto kGateCountMask = kGateClosed - 1;

#if defined(MAGPIE_ENABLE_TEST_HOOKS)
        enum class HookPoint {
            SubmitAfterGate,
            DrainPredicateFalse,
            PendingZeroBeforeDrainLock,
            WorkerBeforeWait,
            WorkerExit,
            BeforeWorkerCreate,
            ShutdownAfterStop,
            MpmcEnqueueClaim,
            MpmcDequeueClaim,
            MpmcPublished,
            MpmcRejectBeforeRollback,
            LocalPublished,
            LocalFull,
            BeforeVictimProbe,
            DequeStealBeforeCas,
            DequePopLastBeforeCas,
            BatchTransferred,
            BeforeFullScan,
            BeforeEventPrepare,
            AfterEventStopCheck,
            EventWaiterIncrement,
            EventRegistered,
            EventBeforeBackendWait,
            EventBeforeKernelWait,
            EventSignalBeforeWake,
            EventAfterLeave,
            EventAfterBackendReturn,
            CvAfterProbeBeforeParkLock,
            ShutdownBeforeGateWait,
            BeforeSubmitLeavesGate,
        };
#endif

        using detail::executing_pool;
        using detail::ExecutionScope;
        using detail::require_external_control;

        struct OwnerFrame {
            const ThreadPool *pool;
            void *worker;
            OwnerFrame *previous;
        };

        thread_local OwnerFrame *current_owner_frame = nullptr;

        class OwnerScope final {
        public:
            OwnerScope(const ThreadPool *pool, void *worker) noexcept
                : frame_{pool, worker, current_owner_frame} {
                current_owner_frame = &frame_;
            }

            ~OwnerScope() noexcept { current_owner_frame = frame_.previous; }

            OwnerScope(const OwnerScope &) = delete;

            OwnerScope &operator=(const OwnerScope &) = delete;

        private:
            OwnerFrame frame_;
        };

        [[nodiscard]] std::size_t normalize_capacity(std::size_t requested,
                                                     std::size_t slot_bytes) {
            constexpr std::size_t minimum = 16;
            if (requested < minimum || slot_bytes == 0) {
                throw std::invalid_argument("queue capacity must be at least 16");
            }
            const auto max_capacity = std::min(
                std::numeric_limits<std::size_t>::max() / slot_bytes,
                static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()));
            std::size_t capacity = 1;
            while (capacity < requested) {
                if (capacity > max_capacity / 2) {
                    throw std::length_error("queue capacity overflow");
                }
                capacity *= 2;
            }
            if (capacity > max_capacity) {
                throw std::length_error("queue allocation size overflow");
            }
            return capacity;
        }

        // 统计计数器：relaxed fetch_add、uint64 直接回绕。饱和守卫只保留在
        // 协议字段（pending/提交门/epoch），统计字段命不中 2^64 且不参与协议。
        void increment_stat(std::atomic<std::uint64_t> &counter) noexcept {
            counter.fetch_add(1, std::memory_order_relaxed);
        }

        void report_unhandled_exception(const char *context) noexcept {
            std::fprintf(stderr, "magpie: exception in %s\n", context);
        }

#if defined(MAGPIE_ENABLE_TEST_HOOKS)
        std::atomic<const detail::PoolTestHooks *> test_hooks{nullptr};

        void invoke_test_hook(HookPoint point, std::size_t index = 0) noexcept {
            const auto *hooks = test_hooks.load(std::memory_order_acquire);
            if (hooks != nullptr && hooks->on_point != nullptr) {
                hooks->on_point(static_cast<detail::PoolTestHookPoint>(point), index, hooks->context);
            }
        }

#define MAGPIE_TEST_HOOK(point, index) test_hook(HookPoint::point, index)
#else
#define MAGPIE_TEST_HOOK(point, index) ((void)0)
#endif
    } // namespace

    struct ThreadPool::Impl {
        ThreadPool *owner;
        struct TaskOwner;

        struct WorkerCtx {
            WorkerCtx(std::size_t worker_index, Impl *implementation)
                : index(worker_index), owner(implementation)
#if defined(MAGPIE_USE_WORK_STEALING)
              ,
            local(implementation->local_capacity
#if defined(MAGPIE_ENABLE_TEST_HOOKS)
                    ,
            &local_hooks
#endif
                    ),
            random_state((worker_index + 1) * 0x9e3779b97f4a7c15ULL)
#endif
            {}

            std::size_t index;
            Impl *owner;
            // 每 worker 统计独立一行（§13）：owner 独写，无跨核争用；
            // WorkerCtx 由 make_unique 逐个堆分配，行天然独立。
            struct alignas(MAGPIE_CACHE_LINE) WorkerStats {
                std::atomic<std::uint64_t> completed{0}; // 本 worker 执行完成
                std::atomic<std::uint64_t> stolen{0}; // 本 worker 成功窃取项数
                std::atomic<std::uint64_t> local_spills{0}; // 本 worker 本地满溢出次数
            } stats;

            static_assert(alignof(WorkerStats) >= MAGPIE_CACHE_LINE,
                          "per-worker stats must occupy its own cache line");
#if defined(MAGPIE_USE_WORK_STEALING)
#if defined(MAGPIE_ENABLE_TEST_HOOKS)
            detail::DequeTestHooks local_hooks{
                [](std::int64_t position, void *context) noexcept {
                    auto *ctx = static_cast<WorkerCtx *>(context);
                    ctx->owner->test_hook(HookPoint::DequeStealBeforeCas,
                                          static_cast<std::size_t>(position));
                },
                [](std::int64_t position, void *context) noexcept {
                    auto *ctx = static_cast<WorkerCtx *>(context);
                    ctx->owner->test_hook(HookPoint::DequePopLastBeforeCas,
                                          static_cast<std::size_t>(position));
                },
                this
            };
#endif
            ChaseLevDeque local;
            std::array<Task *, kBatchCap> batch{};
            unsigned consecutive_local_tasks = 0;
            std::uint64_t random_state;
            std::uint64_t random() noexcept {
                random_state ^= random_state >> 12;
                random_state ^= random_state << 25;
                random_state ^= random_state >> 27;
                return random_state * 2685821657736338717ULL;
            }
#endif
            detail::WorkerThread thread;
        };

        struct HandlerHolder {
            HandlerHolder(ThreadPool *pool, const std::function<void(std::exception_ptr)> &source)
                : owner(pool) {
                ExecutionScope scope(owner);
                callback = source;
            }

            ~HandlerHolder() noexcept {
                ExecutionScope scope(owner);
                callback = nullptr;
            }

            ThreadPool *owner;
            std::function<void(std::exception_ptr)> callback;
        };

#if defined(MAGPIE_ENABLE_TEST_HOOKS)
        void test_hook(HookPoint point, std::size_t index) noexcept {
            const auto *hooks = test_hooks.load(std::memory_order_acquire);
            if (hooks && hooks->on_snapshot) {
                std::size_t enq = 0, deq = 0;
#if defined(MAGPIE_USE_MPMC)
        const auto positions = global_queue.positions_for_test();
        enq= positions[0]; deq= positions[1];
#endif
        std::uint64_t epoch = 0, registered = 0;
#if defined(MAGPIE_USE_EVENT_COUNT)
        const auto event = event_count.snapshot();
        epoch= event.epoch; registered= event.registered;
#endif
            const auto gate = gate_state.load();
            hooks->on_snapshot({(gate & kGateClosed) != 0,
                                static_cast<std::size_t>(gate & kGateCountMask),
                                pending.load(), enq, deq, epoch, registered}, hooks->context);
        }
        invoke_test_hook(point, index);
    }
#endif

        static std::size_t checked_worker_count(std::size_t requested) {
            const auto count = requested == 0 ? detail::automatic_worker_count() : requested;
            if (count > std::vector<std::unique_ptr<WorkerCtx> >{}.max_size() ||
                count > std::numeric_limits<std::size_t>::max() / sizeof(WorkerCtx)) {
                throw std::length_error("worker count exceeds platform allocation limits");
            }
            return count;
        }

        explicit Impl(ThreadPool *pool_owner, const ThreadPoolOptions &source)
            : owner(pool_owner), options(copy_and_validate_options(source)),
              queue_capacity(normalize_capacity(options.global_queue_capacity, global_slot_size)),
              local_capacity(normalize_capacity(options.local_deque_capacity, sizeof(std::atomic<Task *>))),
              worker_total(checked_worker_count(options.worker_count)),
#if defined(MAGPIE_USE_MPMC)
              global_queue(queue_capacity
#if defined(MAGPIE_ENABLE_TEST_HOOKS)
                       , &queue_hooks
#endif
                       ),
#else
              queue_slots(queue_capacity),
#endif
#if defined(MAGPIE_USE_EVENT_COUNT)
              event_count(worker_total
#if defined(MAGPIE_ENABLE_TEST_HOOKS)
                      , &event_hooks
#endif
                      ),
#endif
              handler(pool_owner, source.exception_handler) {
            workers.reserve(worker_total);
            for (std::size_t i = 0; i < worker_total; ++i) {
                workers.push_back(std::make_unique<WorkerCtx>(i, this));
            }

            try {
                for (std::size_t i = 0; i < worker_total; ++i) {
                    MAGPIE_TEST_HOOK(BeforeWorkerCreate, i);
                    workers[i]->thread.start(&Impl::worker_entry, workers[i].get(),
                                             options.worker_stack_size, options.pin_to_cores, i);
                }
            } catch (...) {
                const auto original_error = std::current_exception();
                publish_worker_stop();
                join_started_workers();
                std::rethrow_exception(original_error);
            }
        }

        ~Impl() noexcept = default;

        [[nodiscard]] static ThreadPoolOptions copy_and_validate_options(
            const ThreadPoolOptions &source) {
            switch (source.rejection) {
                case RejectionPolicy::CallerRuns:
                case RejectionPolicy::Abort:
                case RejectionPolicy::DiscardOldest:
                    break;
                default:
                    throw std::invalid_argument("unknown rejection policy");
            }
            ThreadPoolOptions result;
            result.worker_count = source.worker_count;
            result.global_queue_capacity = source.global_queue_capacity;
            result.local_deque_capacity = source.local_deque_capacity;
            result.rejection = source.rejection;
            result.pin_to_cores = source.pin_to_cores;
            result.worker_stack_size = source.worker_stack_size;
            result.max_pending_tasks = source.max_pending_tasks;
            return result;
        }

        [[nodiscard]] bool is_worker_thread() const noexcept {
            return current_owner_frame != nullptr && current_owner_frame->pool == owner;
        }

        void destroy_task(Task *task) noexcept {
            if (task == nullptr) {
                return;
            }
            ExecutionScope scope(owner);
            retire_task(task);
        }

        void retire_task(Task *task) noexcept {
            delete task;
            if (options.max_pending_tasks != 0) {
                release_task_slot();
            }
        }

        void run_one(WorkerCtx *worker, Task *task, bool worker_execution) noexcept {
            {
                ExecutionScope scope(owner);
                try {
                    task->run();
                } catch (...) {
                    const auto error = std::current_exception();
                    if (handler.callback) {
                        try {
                            handler.callback(error);
                        } catch (...) {
                            report_unhandled_exception("exception handler");
                        }
                    } else {
                        report_unhandled_exception("task");
                    }
                }
                retire_task(task);
            }

            if (worker_execution) {
                increment_stat(worker->stats.completed);
            } else {
                increment_stat(inline_completed);
            }
            dec_pending();
        }

        void add_pending() noexcept {
            auto current = pending.load(std::memory_order_relaxed);
            for (;;) {
                if (current == std::numeric_limits<std::uint64_t>::max()) {
                    std::fprintf(stderr, "magpie: pending count overflow\n");
                    std::terminate();
                }
                if (pending.compare_exchange_weak(current, current + 1,
                                                  std::memory_order_release,
                                                  std::memory_order_relaxed)) {
                    return;
                }
            }
        }

        void dec_pending() noexcept {
            const auto old = pending.fetch_sub(1, std::memory_order_acq_rel);
            if (old == 0) {
                std::fprintf(stderr, "magpie: pending count underflow\n");
                std::terminate();
            }
            if (old != 1) {
                return;
            }

            MAGPIE_TEST_HOOK(PendingZeroBeforeDrainLock, 0);
            bool notify_workers;
            {
                std::lock_guard<std::mutex> lock(drain_mutex);
                drain_cv.notify_all();
                // Pair with stopping's publication under this existing mutex.
                // Otherwise both the final completer and a closing waiter may
                // miss each other's state even though stopping itself is SC.
                notify_workers = (gate_state.load(std::memory_order_seq_cst) & kGateClosed) != 0;
            }
            if (notify_workers) {
#if !defined(MAGPIE_USE_EVENT_COUNT)
                std::lock_guard<std::mutex> lock(queue_mutex);
#endif
                notify_queue_all();
            }
        }

        void submit(Task *task) {
            TaskOwner task_owner{this, task};
            GateGuard gate{this};

            if (!gate.admitted) {
                record_rejection(submit_stats.rejected_shutdown);
                task_owner.destroy();
                throw QueueFullError(QueueFullReason::ShuttingDown);
            }
            MAGPIE_TEST_HOOK(SubmitAfterGate, 0);

            add_pending();
#if defined(MAGPIE_USE_WORK_STEALING)
            if (is_worker_thread()) {
                auto &context = *static_cast<WorkerCtx *>(current_owner_frame->worker);
                if (context.local.try_push(task_owner.task)) {
                    task_owner.forget();
                    increment_stat(submit_stats.submitted);
                    MAGPIE_TEST_HOOK(LocalPublished, context.index);
                    notify_local_ready();
                    return;
                }
                increment_stat(context.stats.local_spills);
                MAGPIE_TEST_HOOK(LocalFull, context.index);
                // Only the incoming task is forwarded. MPMC failure then takes
                // the existing worker CallerRuns path, regardless of external policy.
            }
#endif
#if defined(MAGPIE_USE_MPMC)
            submit_mpmc(task_owner);
#else
            bool pending_reserved = true;
            Task *discarded_task = nullptr;
            bool queued = false;
            try {
                std::lock_guard<std::mutex> lock(queue_mutex);
                if (queue_size < queue_capacity) {
                    enqueue_locked(task);
                    queued = true;
                } else if (!is_worker_thread() &&
                           options.rejection == RejectionPolicy::DiscardOldest) {
                    discarded_task = dequeue_locked();
                    enqueue_locked(task);
                    queued = true;
                }
                if (queued) {
                    // Relinquish ownership before unlocking makes the published pointer visible.
                    (void) task_owner.release();
                }
            } catch (...) {
                task_owner.destroy();
                dec_pending();
                pending_reserved = false;
                throw;
            }

            if (queued) {
                pending_reserved = false;
                increment_stat(submit_stats.submitted);
                if (discarded_task != nullptr) {
                    increment_stat(submit_stats.rejected);
                    increment_stat(submit_stats.discarded);
                }
                notify_queue_one();
                if (discarded_task != nullptr) {
                    destroy_task(discarded_task);
                    dec_pending();
                }
                return;
            }

            increment_stat(submit_stats.rejected);
            const bool must_run_inline = is_worker_thread() ||
                                         options.rejection == RejectionPolicy::CallerRuns;
            if (must_run_inline) {
                (void) task_owner.release();
                pending_reserved = false;
                increment_stat(submit_stats.submitted);
                run_one(nullptr, task, false);
                return;
            }

            task_owner.destroy();
            if (pending_reserved) {
                dec_pending();
                pending_reserved = false;
            }
            increment_stat(submit_stats.rejected_queue_full);
            throw QueueFullError(QueueFullReason::QueueFull);
#endif
        }

#if defined(MAGPIE_USE_MPMC)
        bool publish_mpmc(TaskOwner &task_owner) noexcept {
            if (!global_queue.enqueue(task_owner.task)) { return false; }
            // The consumer may already have deleted Task. Only overwrite the owner
            // field; do not read/return the published pointer after successful try.
            task_owner.forget();
            increment_stat(submit_stats.submitted);
        // Publication precedes notification. CV retains its mutex handshake;
        // EventCount advances epoch and signals independently registered slots.
#if !defined(MAGPIE_USE_EVENT_COUNT)
        std::lock_guard<std::mutex> lock(queue_mutex);
#endif
        notify_queue_one();
        return true;
    }

        void submit_mpmc(TaskOwner &task_owner) {
            if (publish_mpmc(task_owner)) { return; }
            increment_stat(submit_stats.rejected);
            if (is_worker_thread() || options.rejection == RejectionPolicy::CallerRuns) {
                auto *task = task_owner.release();
                increment_stat(submit_stats.submitted);
                run_one(nullptr, task, false);
                return;
            }
            if (options.rejection == RejectionPolicy::DiscardOldest) {
                for (std::size_t retry = 0; retry < discard_retry_limit; ++retry) {
                    Task *dropped = nullptr;
                    if (!global_queue.discard_oldest(dropped)) { break; }
                    increment_stat(submit_stats.discarded);
                    destroy_task(dropped);
                    dec_pending();
                    if (publish_mpmc(task_owner)) { return; }
                }
            }
            MAGPIE_TEST_HOOK(MpmcRejectBeforeRollback, 0);
            task_owner.destroy();
            dec_pending();
            increment_stat(submit_stats.rejected_queue_full);
            throw QueueFullError(QueueFullReason::QueueFull);
        }
#endif

        void record_rejection(std::atomic<std::uint64_t>& reason) noexcept {
            increment_stat(submit_stats.rejected);
            increment_stat(reason);
        }

        void reserve_task_slot() {
            if ((gate_state.load(std::memory_order_seq_cst) & kGateClosed) != 0) {
                record_rejection(submit_stats.rejected_shutdown);
                throw QueueFullError(QueueFullReason::ShuttingDown);
            }
            auto used = task_slots_used.load(std::memory_order_relaxed);
            for (;;) {
                if (used == options.max_pending_tasks) {
                    record_rejection(submit_stats.rejected_task_limit);
                    throw QueueFullError(QueueFullReason::TaskLimit);
                }
                if (task_slots_used.compare_exchange_weak(used, used + 1,
                                                          std::memory_order_acquire,
                                                          std::memory_order_relaxed)) {
                    return;
                }
            }
        }

        void release_task_slot() noexcept {
            if (task_slots_used.fetch_sub(1, std::memory_order_release) == 0) {
                std::terminate();
            }
        }

        [[nodiscard]] bool try_enter_gate() noexcept {
            auto current = gate_state.load(std::memory_order_seq_cst);
            while ((current & kGateClosed) == 0) {
                if (current == kGateCountMask) {
                    std::fprintf(stderr, "magpie: submission gate overflow\n");
                    std::terminate();
                }
                if (gate_state.compare_exchange_weak(
                    current, current + 1, std::memory_order_seq_cst,
                    std::memory_order_seq_cst)) {
                    return true;
                }
            }
            return false;
        }

        void leave_gate() noexcept {
            MAGPIE_TEST_HOOK(BeforeSubmitLeavesGate, 0);
            const auto old = gate_state.fetch_sub(1, std::memory_order_seq_cst);
            if ((old & kGateCountMask) == 0) {
                std::fprintf(stderr, "magpie: submission gate underflow\n");
                std::terminate();
            }
            if (old == (kGateClosed | 1)) {
                gate_state.notify_all();
#if !defined(MAGPIE_USE_EVENT_COUNT)
                std::lock_guard<std::mutex> lock(queue_mutex);
#endif
                notify_queue_all();
            }
        }

        struct GateGuard {
            explicit GateGuard(Impl *implementation) noexcept
                : impl(implementation), admitted(impl->try_enter_gate()) {}
            ~GateGuard() noexcept {
                if (admitted) {
                    impl->leave_gate();
                }
            }

            GateGuard(const GateGuard &) = delete;

            GateGuard &operator=(const GateGuard &) = delete;

            Impl *impl;
            const bool admitted;
        };

        struct TaskOwner {
            Impl *impl;
            Task *task;

            ~TaskOwner() noexcept { destroy(); }

            void destroy() noexcept {
                if (task != nullptr) {
                    impl->destroy_task(task);
                    task = nullptr;
                }
            }

            void forget() noexcept { task = nullptr; }

            [[nodiscard]] Task *release() noexcept {
                auto *result = task;
                task = nullptr;
                return result;
            }
        };

        void shutdown() {
            require_external_control(owner);
            publish_worker_stop();
            MAGPIE_TEST_HOOK(ShutdownAfterStop, 0);
            for (auto state = gate_state.load(std::memory_order_seq_cst); state != kGateClosed;
                 state = gate_state.load(std::memory_order_seq_cst)) {
                MAGPIE_TEST_HOOK(ShutdownBeforeGateWait, 0);
                gate_state.wait(state, std::memory_order_seq_cst);
            }
        }

        void publish_worker_stop() noexcept {
#if !defined(MAGPIE_USE_EVENT_COUNT)
            std::lock_guard<std::mutex> lock(queue_mutex);
#endif
            {
                std::lock_guard<std::mutex> lock(drain_mutex);
                gate_state.fetch_or(kGateClosed, std::memory_order_seq_cst);
            }
            notify_queue_all();
        }

        void drain() {
            require_external_control(owner);
            std::unique_lock<std::mutex> lock(drain_mutex);
            while (pending.load(std::memory_order_acquire) != 0) {
                MAGPIE_TEST_HOOK(DrainPredicateFalse, 0);
                drain_cv.wait(lock);
            }
        }

        void join_started_workers() noexcept {
            for (auto &worker: workers) {
                worker->thread.join();
            }
        }

        static void worker_entry(void *argument) noexcept {
            auto *context = static_cast<WorkerCtx *>(argument);
            auto *implementation = context->owner;
            detail::current_worker_pool = implementation->owner;
            try {
                implementation->worker_loop(*context);
            } catch (...) {
                report_unhandled_exception("worker loop");
                std::terminate();
            }
        }

#if defined(MAGPIE_USE_WORK_STEALING)
        void notify_local_ready() noexcept {

#if !defined(MAGPIE_USE_EVENT_COUNT)
        std::lock_guard<std::mutex> lock(queue_mutex);
#endif
        notify_queue_one();
    }
        Task *transfer_batch(WorkerCtx &context, std::size_t count, bool &migrated) noexcept {
            // 剩余项全部回推至窃取者自己的本地 deque，推入失败 terminate。
            // 容量证明依赖三条不变量，缺一即失效（2.1 核实）：
            //  1. 批量领取前本地 pop() 空（pop 返回 nullptr ⟹ deque 空，含最后项
            //     CAS 失败 bottom 恢复 b+1 的守恒分支）；
            //  2. 领取量按本地容量钳制（min(BULK_LIMIT, local.capacity())），
            //     故 count−1 ≤ capacity−1；
            //  3. acquire_ready 内不运行用户代码、只有 owner 能 push 自己的
            //     deque（非 owner 提交走全局），接收期间无重入。
            // 若未来在 acquire_ready 中插入回调、允许非 owner push 或放宽 pop
            // 语义，必须同步更新此证明，否则此处会从「可证明的失败」退化为
            // 生产环境 terminate。活性说明：保留一项独占执行，避免两 worker
            // 反复转移整批而不执行任何任务。
            auto *task = context.batch[0];
            context.batch[0] = nullptr;
            for (std::size_t i = count; i > 1; --i) {
                if (!context.local.try_push(context.batch[i - 1])) {
                    std::fputs("magpie: deque batch capacity invariant\n", stderr);
                    std::terminate();
                }
                context.batch[i - 1] = nullptr;
            }
            migrated = migrated || count > 1;
            MAGPIE_TEST_HOOK(BatchTransferred, count);
            return task;
        }
        Task *steal_from(WorkerCtx &context, std::size_t victim, bool &migrated) noexcept {
            MAGPIE_TEST_HOOK(BeforeVictimProbe, victim);
            const auto limit = std::min<std::size_t>(MAGPIE_STEAL_CAP, local_capacity);
            std::size_t count = 0;
            while (count < limit) {
                auto *task = workers[victim]->local.steal();
                if (!task) {
                    break;
                }
                context.batch[count++] = task;
                increment_stat(context.stats.stolen);
            }
            return count ? transfer_batch(context, count, migrated) : nullptr;
        }
        Task *acquire_ready(WorkerCtx &context, bool full_scan, bool &migrated, bool allow_steal = true) noexcept {
            if (context.consecutive_local_tasks == kLocalTasksBeforeGlobalProbe) {
                context.consecutive_local_tasks = 0;
                // Local work can replenish itself indefinitely. Take a single
                // global item here because the local deque may still be full.
                Task *task = nullptr;
                if (global_queue.dequeue(task)) {
                    return task;
                }
            }
            if (auto *task = context.local.pop()) {
                ++context.consecutive_local_tasks;
                return task;
            }
            context.consecutive_local_tasks = 0;
            const auto count = global_queue.dequeue_bulk(context.batch.data(),
                                                         std::min<std::size_t>(MAGPIE_BULK_LIMIT,
                                                                               local_capacity));
            if (count) {
                return transfer_batch(context, count, migrated);
            }
            const auto victim_count = worker_total - 1;
            if (!allow_steal || victim_count == 0) {
                return nullptr;
            }
            if (full_scan) {
                MAGPIE_TEST_HOOK(BeforeFullScan, context.index);
            }
            const auto attempts = full_scan ? victim_count : std::min<std::size_t>(MAGPIE_VICTIM_TRIES, victim_count);
            auto slot = context.random() % victim_count;
            for (std::size_t i = 0; i < attempts; ++i) {
                // The compact ring skips the owner. A full traversal visits
                // each victim once without a per-worker permutation.
                const auto victim = slot < context.index ? slot : slot + 1;
                if (auto *task = steal_from(context, victim, migrated)) {
                    return task;
                }
                if (++slot == victim_count) {
                    slot = 0;
                }
            }
            return nullptr;
        }
#endif

#if defined(MAGPIE_USE_EVENT_COUNT)
        void event_worker_loop(WorkerCtx &context) noexcept {
            bool post_return = false;
            for (;;) {
                if (can_exit()) { return; }
                bool migrated = false;
                auto *task = acquire_ready(context, false, migrated);
                if (post_return) {
                    increment_stat(task ? event_probe.post_wake_hit : event_probe.post_wake_empty);
                    post_return = false;
                }
                // 用 != 而非 < 写上限：spin 单调递增，两者等价；!= 兼容 SPIN_LIMIT=0
                // 标定点且不触发 -Wtype-limits。
                for (unsigned spin = 0; !task && spin != MAGPIE_SPIN_LIMIT; ++spin) {
                    detail::cpu_relax();
                    task = acquire_ready(context, false, migrated, false);
                }
                for (unsigned retry = 0; !task && retry != MAGPIE_YIELD_LIMIT; ++retry) {
                    std::this_thread::yield();
                    task = acquire_ready(context, false, migrated, false);
                }
                if (!task) {
                    MAGPIE_TEST_HOOK(BeforeEventPrepare, context.index);
                    const auto key = event_count.prepare_wait();
                    event_count.enter(context.index);
                    // Terminal pending/gate transitions also notify. Rechecking
                    // the full exit predicate after registration covers a final
                    // notification completed before this worker's registration.
                    if (can_exit()) {
                        event_count.leave(context.index);
                        return;
                    }
                    MAGPIE_TEST_HOOK(AfterEventStopCheck, context.index);
                    task = acquire_ready(context, true, migrated);
                    increment_stat(task ? event_probe.pre_sleep_scan_hit : event_probe.pre_sleep_scan_empty);
                    if (task) {
                        event_count.leave(context.index);
                    } else {
                        MAGPIE_TEST_HOOK(WorkerBeforeWait, context.index);
                        post_return = event_count.wait_registered(context.index, key);
                    }
                }
                // Never notify (generic takes another slot's mutex) or run user
                // code while retaining this worker's registration.
                if (migrated) { notify_local_ready(); }
                if (task) { run_one(&context, task, true); }
            }
        }
#endif

        void worker_loop(WorkerCtx &context) {
            OwnerScope owner_scope(owner, &context);
#if defined(MAGPIE_USE_EVENT_COUNT)
            event_worker_loop(context);
#else
            for (;;) {
                Task *task = nullptr;
#if defined(MAGPIE_USE_WORK_STEALING)
                bool migrated = false;
                task = acquire_ready(context, false, migrated);
                if (!task) {
                    MAGPIE_TEST_HOOK(CvAfterProbeBeforeParkLock, context.index);
                    std::unique_lock<std::mutex> lock(queue_mutex);
                    for (;;) {
                        // Publication may have completed its notification after
                        // the unlocked probe. Include victims in the final check
                        // paired with wait, not only this worker's local/global.
                        task = acquire_ready(context, true, migrated);
                        if (task || can_exit()) {
                            break;
                        }
                        MAGPIE_TEST_HOOK(WorkerBeforeWait, context.index);
                        queue_cv.wait(lock);
                    }
                    if (!task) {
                        break;
                    }
                }
                if (migrated) {
                    notify_local_ready();
                }
#elif defined(MAGPIE_USE_MPMC)
                if (!global_queue.dequeue(task)) {
                    std::unique_lock<std::mutex> lock(queue_mutex);
                    for (;;) {
                        if (global_queue.dequeue(task)) { break; }
                        if (can_exit()) { break; }
                        MAGPIE_TEST_HOOK(WorkerBeforeWait, context.index);
                        queue_cv.wait(lock);
                    }
                    if (task == nullptr) { break; }
                }
#else
                {
                    std::unique_lock<std::mutex> lock(queue_mutex);
                    while (queue_size == 0 && !can_exit()) {
                        MAGPIE_TEST_HOOK(WorkerBeforeWait, context.index);
                        queue_cv.wait(lock);
                    }
                    if (queue_size == 0 && can_exit()) { break; }
                    task = dequeue_locked();
                }
#endif
                // All queue operations and the parking mutex are finished first.
                run_one(&context, task, true);
            }
#endif
            MAGPIE_TEST_HOOK(WorkerExit, context.index);
        }

        bool can_exit() const noexcept {
            return gate_state.load(std::memory_order_seq_cst) == kGateClosed &&
                   pending.load(std::memory_order_acquire) == 0;
        }

#if !defined(MAGPIE_USE_MPMC)
        void enqueue_locked(Task *task) noexcept {
            queue_slots[queue_tail] = task;
            queue_tail = (queue_tail + 1) % queue_capacity;
            ++queue_size;
        }

#endif

        void notify_queue_one() noexcept {
#if defined(MAGPIE_USE_EVENT_COUNT)
            event_count.notify_one();
#else
            queue_cv.notify_one();
            increment_stat(wakes);
#endif
        }

        void notify_queue_all() noexcept {
#if defined(MAGPIE_USE_EVENT_COUNT)
            event_count.notify_all();
#else
            queue_cv.notify_all();
            increment_stat(wakes);
#endif
        }

#if !defined(MAGPIE_USE_MPMC)
        [[nodiscard]] Task *dequeue_locked() noexcept {
            auto *task = queue_slots[queue_head];
            queue_slots[queue_head] = nullptr;
            queue_head = (queue_head + 1) % queue_capacity;
            --queue_size;
            return task;
        }

#endif

        ThreadPoolOptions options;
        const std::size_t queue_capacity;
        const std::size_t local_capacity;
        const std::size_t worker_total;
#if defined(MAGPIE_USE_MPMC)
        static constexpr auto global_slot_size = MPMCQueue<Task *>::slot_size;
        static constexpr std::size_t discard_retry_limit = 2;
#if defined(MAGPIE_ENABLE_TEST_HOOKS)
        detail::MpmcTestHooks queue_hooks{
            [](std::size_t position, void *context) noexcept {
                static_cast<Impl *>(context)->test_hook(HookPoint::MpmcEnqueueClaim, position);
            },
            [](std::size_t position, void *context) noexcept {
                static_cast<Impl *>(context)->test_hook(HookPoint::MpmcDequeueClaim, position);
            },
            this,
            [](std::size_t position, void *context) noexcept {
                static_cast<Impl *>(context)->test_hook(HookPoint::MpmcPublished, position);
            }
        };
#endif
        MPMCQueue<Task *> global_queue;
#else
        static constexpr auto global_slot_size = sizeof(Task *);
        std::vector<Task *> queue_slots;
#endif
#if defined(MAGPIE_USE_EVENT_COUNT)
#if defined(MAGPIE_ENABLE_TEST_HOOKS)
        detail::EventCountTestHooks event_hooks{
            [](detail::EventCountHookPoint point, std::size_t index, void *context) noexcept {
                auto *impl = static_cast<Impl *>(context);
                using P = detail::EventCountHookPoint;
                switch (point) {
                    case P::AfterWaiterIncrement: impl->test_hook(HookPoint::EventWaiterIncrement, index);
                        break;
                    case P::AfterRegistered: impl->test_hook(HookPoint::EventRegistered, index);
                        break;
                    case P::BeforeBackendWait: impl->test_hook(HookPoint::EventBeforeBackendWait, index);
                        break;
                    case P::BeforeKernelWait: impl->test_hook(HookPoint::EventBeforeKernelWait, index);
                        break;
                    case P::AfterSignalBeforeWake: impl->test_hook(HookPoint::EventSignalBeforeWake, index);
                        break;
                    case P::AfterLeave: impl->test_hook(HookPoint::EventAfterLeave, index);
                        break;
                    case P::AfterBackendReturn: impl->test_hook(HookPoint::EventAfterBackendReturn, index);
                        break;
                    case P::BeforeEpochCheck: break;
                }
            },
            this
        };
#endif
        detail::EventCount event_count;
        // 事件统计低频（每次 wake 探测），合并一行与高频统计隔离。
        struct alignas(MAGPIE_CACHE_LINE) EventProbeStats {
            std::atomic<std::uint64_t> post_wake_hit{0}, post_wake_empty{0};
            std::atomic<std::uint64_t> pre_sleep_scan_hit{0}, pre_sleep_scan_empty{0};
        } event_probe;
#endif
        std::vector<std::unique_ptr<WorkerCtx> > workers;
#if !defined(MAGPIE_USE_MPMC)
        std::size_t queue_head = 0;
        std::size_t queue_tail = 0;
        std::size_t queue_size = 0;
#endif
        mutable std::mutex queue_mutex;
        std::condition_variable queue_cv;
        // 统计布局向 §13 对齐：shared 行（submitted/rejected/discarded）必须同行，
        // pending、门、外联 inline 各单独行；per-worker 统计在 WorkerCtx。
        // Closing and admission share a modification order: after close, only
        // submitters already admitted can change the count.
        alignas(MAGPIE_CACHE_LINE) std::atomic<std::uint64_t> gate_state{0};
        alignas(MAGPIE_CACHE_LINE) std::atomic<std::uint64_t> pending{0};
        // Align the following region too: alignas(pending) alone permits a mutex
        // to occupy the unused bytes of pending's configured cache line.
        alignas(MAGPIE_CACHE_LINE) std::mutex drain_mutex;
        std::condition_variable drain_cv;

        struct alignas(MAGPIE_CACHE_LINE) SubmitLine {
            std::atomic<std::uint64_t> submitted{0};
            std::atomic<std::uint64_t> rejected{0};
            std::atomic<std::uint64_t> discarded{0};
            std::atomic<std::uint64_t> rejected_queue_full{0};
            std::atomic<std::uint64_t> rejected_shutdown{0};
            std::atomic<std::uint64_t> rejected_task_limit{0};
        } submit_stats;

        alignas(MAGPIE_CACHE_LINE) std::atomic<std::size_t> task_slots_used{0};
        alignas(MAGPIE_CACHE_LINE) std::atomic<std::uint64_t> inline_completed{0};
#if !defined(MAGPIE_USE_EVENT_COUNT)
        alignas(MAGPIE_CACHE_LINE) std::atomic<std::uint64_t> wakes{0};
#endif
        alignas(MAGPIE_CACHE_LINE) HandlerHolder handler;
    };

    QueueFullError::QueueFullError(QueueFullReason error_reason)
        : std::runtime_error(error_reason == QueueFullReason::QueueFull
                                 ? "queue unavailable"
                                 : error_reason == QueueFullReason::TaskLimit
                                       ? "thread pool task limit reached"
                                       : "thread pool is shutting down"),
          reason(error_reason) {
    }

    ThreadPool::ThreadPool(const ThreadPoolOptions &options)
        : task_limit_enabled_(options.max_pending_tasks != 0), impl_(nullptr) {
        impl_ = std::make_unique<Impl>(this, options);
    }

    ThreadPool::~ThreadPool() noexcept {
        if (executing_pool(this)) {
            std::terminate();
        }
        if (impl_ != nullptr) {
            try {
                impl_->shutdown();
                impl_->drain();
            } catch (...) {
                std::fprintf(stderr, "magpie: shutdown failed in destructor\n");
                std::terminate();
            }
            impl_->join_started_workers();
        }
    }

    void ThreadPool::submit_task(Task *task) {
        // 防御分支：构造函数抛出后对象不可用（析构不运行），正常生命周期中
        // impl_ 恒非空；保留以避免在不可达的未初始化状态下泄漏传入任务托管。
        if (impl_ == nullptr) {
            ExecutionScope scope(this);
            delete task;
            throw std::logic_error("thread pool is not initialized");
        }
        impl_->submit(task);
    }

    void ThreadPool::reserve_task_slot() {
        if (impl_ == nullptr) {
            throw std::logic_error("thread pool is not initialized");
        }
        impl_->reserve_task_slot();
    }

    void ThreadPool::release_task_slot() noexcept {
        impl_->release_task_slot();
    }

    void ThreadPool::shutdown() {
        require_external_control(this);
        if (impl_ == nullptr) {
            throw std::logic_error("thread pool is not initialized");
        }
        impl_->shutdown();
    }

    void ThreadPool::drain() {
        require_external_control(this);
        if (impl_ == nullptr) {
            throw std::logic_error("thread pool is not initialized");
        }
        impl_->drain();
    }

    std::size_t ThreadPool::worker_count() const noexcept {
        return impl_ == nullptr ? 0 : impl_->worker_total;
    }

    ThreadPool::Stats ThreadPool::stats() const noexcept {
        Stats result;
        if (impl_ == nullptr) {
            return result;
        }
        result.submitted = impl_->submit_stats.submitted.load(std::memory_order_relaxed);
        result.rejected = impl_->submit_stats.rejected.load(std::memory_order_relaxed);
        result.discarded = impl_->submit_stats.discarded.load(std::memory_order_relaxed);
        result.rejected_queue_full = impl_->submit_stats.rejected_queue_full.load(std::memory_order_relaxed);
        result.rejected_shutdown = impl_->submit_stats.rejected_shutdown.load(std::memory_order_relaxed);
        result.rejected_task_limit = impl_->submit_stats.rejected_task_limit.load(std::memory_order_relaxed);
        const auto gate = impl_->gate_state.load(std::memory_order_relaxed);
        result.in_flight_submissions = gate & kGateCountMask;
        result.stopping = (gate & kGateClosed) != 0;
        result.task_slots_used = impl_->task_slots_used.load(std::memory_order_relaxed);
        result.inline_completed = impl_->inline_completed.load(std::memory_order_relaxed);
        // per-worker 统计聚合：stats() 非热路径，聚合循环不进执行/提交热循环。
        std::uint64_t worker_completed = 0, stolen = 0, local_spills = 0;
        for (const auto &ctx: impl_->workers) {
            worker_completed += ctx->stats.completed.load(std::memory_order_relaxed);
            stolen += ctx->stats.stolen.load(std::memory_order_relaxed);
            local_spills += ctx->stats.local_spills.load(std::memory_order_relaxed);
        }
        result.worker_completed = worker_completed;
        result.completed = worker_completed + result.inline_completed;
        result.stolen = stolen;
        result.local_spills = local_spills;
        result.pending = impl_->pending.load(std::memory_order_relaxed);
#if !defined(MAGPIE_USE_EVENT_COUNT)
        result.wakes = impl_->wakes.load(std::memory_order_relaxed);
#endif
#if defined(MAGPIE_USE_EVENT_COUNT)
        const auto event = impl_->event_count.snapshot();
        result.wakes = event.wakes;
        result.epoch = event.epoch;
        result.registered_waiters = event.registered;
        result.notify_scan_slots = event.scan_slots;
        result.wait_calls = event.wait_calls;
        result.wait_returns = event.wait_returns;
#if MAGPIE_EVENTCOUNT_USE_FUTEX
        result.wake_threads = event.wake_threads;
        result.wait_syscalls = event.wait_syscalls;
        result.wait_eagain = event.eagain;
        result.wait_eintr = event.eintr;
#endif
        result.post_wake_hit = impl_->event_probe.post_wake_hit.load();
        result.post_wake_empty = impl_->event_probe.post_wake_empty.load();
        result.pre_sleep_scan_hit = impl_->event_probe.pre_sleep_scan_hit.load();
        result.pre_sleep_scan_empty = impl_->event_probe.pre_sleep_scan_empty.load();
#endif
        return result;
    }

#if defined(MAGPIE_ENABLE_TEST_HOOKS)
    namespace detail {
        void install_pool_test_hooks(const PoolTestHooks *hooks) noexcept {
            test_hooks.store(hooks, std::memory_order_release);
        }

        int test_worker_create_error(std::size_t index) noexcept {
            const auto *hooks = test_hooks.load(std::memory_order_acquire);
            if (hooks != nullptr && hooks->before_worker_create != nullptr) {
                return hooks->before_worker_create(index, hooks->context);
            }
            return 0;
        }
    } // namespace detail
#endif
} // namespace magpie
