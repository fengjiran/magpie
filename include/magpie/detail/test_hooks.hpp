#pragma once

#if !defined(MAGPIE_ENABLE_TEST_HOOKS)
#error "magpie test hooks are available only in test-enabled builds"
#endif

#include "magpie/export.hpp"

#include <cstddef>
#include <cstdint>

namespace magpie::detail {

enum class PoolTestHookPoint {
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

struct PoolTestHooks {
    void (*on_point)(PoolTestHookPoint point, std::size_t index, void* context) noexcept =
        nullptr;
    int (*before_worker_create)(std::size_t index, void* context) noexcept = nullptr;
    void* context = nullptr;
    struct Snapshot {
        bool stopping;
        std::size_t gate, pending, enqueue_position, dequeue_position;
        std::uint64_t epoch = 0, registered_waiters = 0;
    };
    void (*on_snapshot)(const Snapshot& state, void* context) noexcept = nullptr;
};

MAGPIE_EXPORT void install_pool_test_hooks(const PoolTestHooks* hooks) noexcept;

}  // namespace magpie::detail
