#pragma once

#include <stdexcept>

namespace magpie::detail {

struct ExecutionFrame {
    const void* pool;
    ExecutionFrame* previous;
};

inline thread_local ExecutionFrame* current_execution_frame = nullptr;

class ExecutionScope final {
public:
    explicit ExecutionScope(const void* pool) noexcept
        : frame_{pool, current_execution_frame} {
        current_execution_frame = &frame_;
    }

    ~ExecutionScope() noexcept { current_execution_frame = frame_.previous; }

    ExecutionScope(const ExecutionScope&) = delete;
    ExecutionScope& operator=(const ExecutionScope&) = delete;

private:
    ExecutionFrame frame_;
};

[[nodiscard]] inline bool executing_pool(const void* pool) noexcept {
    for (auto* frame = current_execution_frame; frame != nullptr; frame = frame->previous) {
        if (frame->pool == pool) {
            return true;
        }
    }
    return false;
}

inline void require_external_control(const void* pool) {
    if (executing_pool(pool)) {
        throw std::logic_error("synchronous pool control inside its execution context");
    }
}

}  // namespace magpie::detail
