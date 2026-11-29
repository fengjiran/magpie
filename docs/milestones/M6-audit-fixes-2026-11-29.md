# 2026-11-29 工业应用审核修复

基于 `29d204925405a0b9e65280c70f9bb9b8b5765c`，以本轮工作区修改完成验证。环境为 Linux x86_64、WSL2 `6.18.58.1-microsoft-standard-WSL2`，Release 和 ASan+UBSan 使用 GCC 14.2.0，TSan 使用 Clang 18.1.3。命令、源码与库哈希、原始输出和模型反例保存在 `results/audit-fixes-20261129T052717Z/`，审核前的库和日志仍可从 `results/audit-20261129T051142Z/` 的哈希索引核对。

| 触发条件 | 修复与依据 | 回归 |
|---|---|---|
| `ShardPool` worker 在线程局部对象析构中再次调用 `shutdown()` | 专属 worker 在原生入口设置持续到线程退出的身份标记，控制入口在取关停锁前检查该标记及嵌套的 ExecutionFrame。`ThreadPool` 的同步控制和析构共用该保护。 | `WorkerThreadLocalDestructorCannotJoinItsPool`、`WorkerThreadLocalDestructorHasControlGuard` |
| `ThreadPool` 关门后被拒绝的提交停在 capture 析构 | 同一 SC 原子字承载永久停止位和在途计数，准入 CAS 与关门 RMW 以同一修改序裁决。关闭后计数只下降，最后离门仍通知控制等待者及 worker。调用方继续保护所有成员调用使用的对象 lifetime。 | `ShutdownReturnsWhileLateRejectedCaptureIsRetiring`、`ShutdownGateRace`、`GateZeroBeforeControllerWait`、`FinalGateZeroWakesClosingWorkerWithoutPending` |
| 自续的本地任务长期压住全局任务 | 每连续领取 32 个本地任务后插入一次全局单项 dequeue。单项直接执行，因而可在本地仍有任务时领取。批接收仍在本地 pop 为空后进行。 | `GlobalTaskRunsDuringLocalContinuationChain`、既有批容量和迁移回归 |

使用冻结的审核前库验证，新关停回归均触发 watchdog 并退出 124。单 worker 的进度回归在旧库观察到全局任务在第 128 步后才执行，修复后为第 32 步。仅删除最后离门的 worker 广播时，`FinalGateZeroWakesClosingWorkerWithoutPending` 仍触发 watchdog，确认其余通知无法掩盖该缺陷。

复跑原审核的四 worker 续链探针。三种工作窃取配置分别运行三次，总任务均守恒。外部全局任务开始前观察到的本地步数从 14,035–19,201 降为 33–79。步数是此负载的调度证据。墙钟延迟仍取决于任务时长、MPMC 槽的可领取状态及调度竞争。

## 构建与运行验证

配置复用本机固定 GTest v1.14.0 源。每项在仓库根目录运行，`variant` 取下表配置，`preset` 默认与其相同。generic 配置使用 `release-eventcount` preset 并追加 `-DMAGPIE_EVENTCOUNT_BACKEND=generic`。TSan 追加 `-DCMAKE_CXX_COMPILER=clang++-18`。

```sh
cmake --preset "$preset" -B "build/audit-fixes-$variant" \
  -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST="$PWD/build/release/_deps/googletest-src"
cmake --build "build/audit-fixes-$variant" --parallel 2
python3 scripts/run_ctest.py --build-dir "build/audit-fixes-$variant" --mode fast
python3 scripts/run_ctest.py --build-dir "build/audit-fixes-$variant" --mode stress
CXX=clang++-18 python3 design/validation/check_design.py
git diff --check
```

| 配置 | fast | stress |
|---|---:|---:|
| release（mutex/CV） | 21/21 | 3/3 |
| release-mpmc | 21/21 | 3/3 |
| release-workstealing | 21/21 | 3/3 |
| release-eventcount（Linux futex） | 22/22 | 3/3 |
| release-eventcount-generic | 22/22 | 3/3 |
| tsan-eventcount | 17/17 | 3/3 |
| asan-ubsan-eventcount | 22/22 | 3/3 |

ASan+UBSan 在获准的沙箱外运行，泄漏检测保持开启。各配置的 fast 包含独立静态和共享消费者。

## 有界 RC11 模型

使用 GenMC v0.17.0（`29b03a6`）与 LLVM 19.1.7。16 个正例和 8 个指定负例满足 runner 判据。新增准入竞态正例有 1,352 个 complete executions、98 个 blocked executions。将门外拒绝计入 gate 的负例命中指定断言并生成非空 DOT。原最终 pending、最终 gate、退出重查及标准库 atomic wait 通知负例继续执行。模型覆盖有界投影，真实停车与退出由 Linux futex 和 generic 回归验证。

```sh
model_llvm="$PWD/build/tools/llvm19-root/usr/lib"
LD_LIBRARY_PATH="$model_llvm/x86_64-linux-gnu:$model_llvm/llvm-19/lib" \
  python3 tools/model/run_event_count_models.py \
  --genmc "$PWD/build/tools/genmc-v0.17.0-build/bin/genmc" \
  --output-dir "$PWD/results/audit-fixes-20261129T052717Z/event-models"
```

待验收项包括小时级 soak、ARM64、固定物理 Linux 的性能矩阵，以及 AetherMind Runtime 集成和真实 GEMM 测量。M6 gate 2、4、7 继续按原数值口径验收。
