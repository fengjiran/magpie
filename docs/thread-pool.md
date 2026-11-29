# ThreadPool

`ThreadPool` 默认使用固定数量的 worker 和全局有界 FIFO mutex ring。M1 建立公共语义基线，M3/M4 提供 MPMC 和 Chase-Lev 候选，M5 提供 EventCount 及退避候选。候选须显式构建选择，公共所有权与生命周期契约沿用基线。

```cpp
#include <magpie/thread_pool.hpp>

magpie::ThreadPoolOptions options;
options.worker_count = 4;
options.global_queue_capacity = 4096;
options.rejection = magpie::RejectionPolicy::CallerRuns;

magpie::ThreadPool pool(options);
pool.submit([] { /* fire-and-forget work */ });
auto result = pool.submit_async([] { return 42; });
pool.drain();
int value = result.get();
pool.shutdown();
```

Linux 的 `worker_count == 0` 从调用线程的 `sched_getaffinity` 取 CPU 数，并用当前 cgroup v2 和可见祖先的最紧 `cpu.max` 继续限制。分数配额向上取整，最少一个 worker，以便利用剩余 CPU 份额。无法读取 affinity 时使用 `std::thread::hardware_concurrency()`，返回零时取 1。配额探测只在构造时运行，cgroup v1 或不可见祖先的 CPU 预算由调用方转成显式 worker 数。其他平台使用硬件提示。显式正数直接采用。[Linux cgroup v2 CPU 契约](https://docs.kernel.org/admin-guide/cgroup-v2.html#cpu)

全局和本地容量都至少为 16，向上取整到 2 的幂。默认全局构建只校验 `local_deque_capacity`，工作窃取候选为每个 worker 实际分配本地槽。

`submit_async` 返回 `std::future`，不保证任务一定由 worker 执行：CallerRuns 可能在它返回前完成 future。packaged callable 的用户异常保存在 future 中，不另行投递 `exception_handler`；调用方需要观察 future。`submit` 任务的异常交给 `exception_handler`；没有 handler 时写入 stderr。handler 自己再抛时，池记录诊断并继续清理和执行。多个 worker 和外部 CallerRuns 提交者可以并发调用 handler，因此 handler 的可变捕获状态必须由调用方保证线程安全。池不会用回调锁串行用户 handler。

异步 Task 直接拥有存储的 callable，并按 `F&` 调用；从提交参数构造一次，支持 CopyOnly lvalue 和 move-only rvalue。构造失败直接传播，尚未进入提交计数。保留 `future`/`shared_future` 不延长 callable 或其 capture 的 lifetime：正常执行、丢弃和拒绝时，它们在池的 ExecutionFrame 内随 Task 销毁，先于对应 pending 递减。future ready 可以早于 capture 销毁；返回结果本身及显式外部共享对象的 lifetime 由调用方管理。引用结果不延长被引用对象的 lifetime，不能返回指向 Task 自有 capture 的引用。

外部 submit 遇到全局队列无可用槽时应用配置的拒绝策略：

- `CallerRuns` 在提交线程执行新任务，并增加 `rejected` 与 `submitted`。
- `Abort` 销毁未接受任务，并以 `QueueFull` reason 抛出 `QueueFullError`。
- `DiscardOldest` 在同一个队列 mutex 临界区移除当前可取得的全局队头并接收新任务。被移除任务在解锁并通知 worker 后销毁；若它是 packaged task，其 future 以 `future_errc::broken_promise` 就绪。`rejected` 记录溢出策略触发次数，`discarded` 记录实际移除数。

worker 在全局 ring 无槽时提交子任务会内联执行新任务，即使外部策略配置为 `Abort` 或 `DiscardOldest`。这使单队列基线的 worker 子提交保持非阻塞。Task、异常 handler 以及 task/capture 销毁始终发生在队列 mutex 解锁后。

`max_pending_tasks` 默认为 0。设置为正数后，`submit` 和 `submit_async` 先预留任务槽，再构造存储的 callable、Task 和 future 共享状态。达到上限时抛 `QueueFullError(TaskLimit)`，适用于外部和 worker 的提交。已取得槽的任务继续使用所选队列策略。槽涵盖构造中、排队、执行和销毁中的 Task，直到 callable 清理结束才归还。调用表达式已经创建的参数、异常构造和调用方长期持有的 future 共享状态自行占用资源。按请求预算限流时还需约束单个 callable 的占用及应用自身的分配。

原有 `rejected` 仍统计触发拒绝处理的次数，包括已内联或已替换队头后接受的提交。`rejected_queue_full`、`rejected_shutdown` 和 `rejected_task_limit` 只统计各自原因实际抛出的拒绝，`inline_completed` 统计内联完成。`in_flight_submissions` 和 `stopping` 来自一次提交门快照，`task_slots_used` 包含已预留但尚未进入 gate 的任务，未启用上限时为 0。`pending` 维持 `drain()` 的原有语义。跨字段一致性应在已停止生产且所有成员调用返回后检查。

`shutdown()` 原子关闭提交门，等待关门前取得准入的提交完成发布、内联执行或拒绝清理。关门之后的拒绝清理在门外执行，已经入队的任务也可以在 `shutdown()` 返回后执行。`drain()` 在观察到 `pending == 0` 时返回，并发提交可再次增加 pending。析构依次执行 shutdown、drain 和 worker join。

池任务、异常 handler 和 task/capture 析构不能调用本池同步 `shutdown()` 或 `drain()`，也不能阻塞等待本池 future。控制调用抛 `std::logic_error`，违规析构线程池会 terminate。检查覆盖 worker、CallerRuns、异常 handler、被丢弃任务、捕获对象析构及专属 worker 的线程局部对象析构。外部调用方须在析构前停止发起新调用并等待所有调用结束，包括关门后被拒绝的提交。

Linux worker 使用 `pthread_create`。非零 `worker_stack_size` 小于 `PTHREAD_STACK_MIN` 或 pthread 属性设置失败时记录 warning 并退回默认栈。`pin_to_cores=true` 时按当前允许集合中的逻辑 CPU 轮转分配；线程创建成功后再调用 `pthread_setaffinity_np`，因此 cpuset 变化或 affinity 失败只会记录 warning 并保持该 worker 不绑核，不会把 best-effort pinning 变成构造失败。M1 不读取物理核拓扑。generic 后端用 `std::thread`，会报告并忽略 stack size 和 pinning。

M1 worker 用 `std::condition_variable` 停车。stopping 谓词在与等待相同的 queue mutex 下修改；提交门和 pending 归零只在停止已发布时通知该队列条件变量。drain 使用独立 mutex/condition predicate handshake。`wakes` 统计 M1 的 condition-variable 通知调用；`wake_threads` 为空，因为该 backend 不能报告操作系统实际唤醒的 worker 数。

测试 preset 构建单独的 `magpie_test_support` 静态库来驱动确定性交错。生产 `magpie` 目标不包含测试 hook 状态或符号。

M3 可通过构建选项选择全局 MPMC 候选，默认仍 mutex。候选的 QueueFull 表示当前 slot 不可取得，可能存在 producer 未发布或 consumer 未释放窗口；DiscardOldest 不跳过未发布头，删除旧项后新项仍可能因竞争拒绝。控制/ownership/callback/future 契约继续适用，详情见 [MPMC 使用说明](mpmc-queue.md)。

M4 opt-in 工作窃取候选已接入本地 deque，公共契约沿用此基线；owner 提交、容量与 CV 通知握手的差异见 [工作窃取说明](work-stealing.md)。默认构建仍为 mutex。

M5 可在工作窃取候选上选择 EventCount。它使用独立 WaitSlot 和 epoch 通知；2026-11-05 起，关停期允许等待，以最终 pending/gate 通知和注册后完整退出复查保证进度。统计不能把 backend 返回当作实际内核唤醒。配置、统计和原生验收边界见 [EventCount 说明](event-count.md)。
