# 同步分片池

`magpie::ShardPool` 提供固定参与线程和同步汇合，公开头为 `<magpie/shard_pool.hpp>`。AetherMind Runtime 可以用它承接 `RunTiles`，并用 `ThreadPool` 测量普通任务提交和工作窃取的对照结果。

## 构造与就绪

- `ShardPoolOptions::worker_count` 是常驻 worker 数，必须大于零。AetherMind 的线程预算 T 含调用线程，T > 1 时创建 T−1 个 worker，T=1 走 Runtime 串行入口。
- Linux 上可传 `worker_cpus`，其中每个 worker 按下标对应一个独立的逻辑 CPU ID。当前支持 `cpu_set_t` 的 ID 范围。worker 在自己的线程上绑定并回读单 CPU 掩码，初始化回调返回后再次核对掩码。配置、系统调用或回读失败都使构造失败。空列表使用继承的亲和性。generic 后端对显式列表报告 `operation_not_supported`。[Linux pthread affinity 手册](https://man7.org/linux/man-pages/man3/pthread_setaffinity_np.3.html)
- `initialize_worker(context, worker_index)` 在对应 worker 上执行，返回 `true` 表示设置并核对完成。初始化按下标顺序进行，回调必须能独立完成。Runtime 可以在回调中建立并验证 round-to-nearest、渐进下溢和异常屏蔽。CPU 列表和初始化上下文只需存活到构造返回或抛出。
- 构造只在全部 worker 就绪后成功。若线程创建、亲和性或初始化失败，构造函数唤醒并 join 已启动 worker，然后传播异常。调用线程的 ISA 与浮点环境准入、物理核选择和运行期执行域由 Runtime 管理。

## 派发与汇合

```cpp
#include <magpie/shard_pool.hpp>

#include <array>

magpie::ShardPool pool({.worker_count = 2});
std::array<int, 3> results{};
struct Round {
    std::array<int, 3>& results;
};
const Round round{results};

const auto status = pool.run_shards(results.size(),
    [](const void* context, std::size_t shard) noexcept {
        static_cast<const Round*>(context)->results[shard] = static_cast<int>(shard);
    }, &round);
// Completed 时，results 的三项均可读取。
```

`P` 含调用线程。第 0 片在调用线程执行，第 `i+1` 片在 worker `i` 执行，范围为 `0 ≤ i < P−1`。未选中的槽维持原状态。`Completed` 表示本轮每片恰执行一次且全部汇合。P=1 只执行第 0 片。P=0、超过容量或空函数指针返回 `InvalidArgument`。

调用方借出上下文直至返回。`noexcept` 回调在可独立写入的分片存储中保留结果，退出前完成对本轮数据的访问。Magpie 预分配槽，派发无 Task 包装、队列入队或 future 共享状态分配。AetherMind 可按 `shard` 索引读取 tile ranges，写入自己的状态码和 scratch，汇合后按其规则处理错误或数值回退。

同一池只接受一轮。开放派发时，重叠调用和回调再入返回 `Busy`，Runtime 可在自己的再入分支沿用串行 RunTiles 协议。`shutdown()` 关闭派发，等待已接受轮次汇合，再通知并 join 所有 worker。对有效参数，派发关闭后的调用返回 `Stopped`。本池回调及本池 worker 的线程局部对象析构中调用 `shutdown()` 会抛 `std::logic_error`。在这些上下文中析构池会终止进程。池的 lifetime 由调用方保护，析构前所有外部成员调用均须返回。
