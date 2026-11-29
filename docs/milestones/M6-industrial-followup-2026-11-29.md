# 2026-11-29 工业审计后续

基于 `29d204925405a0b9e65280c70f9bb9b9b8b5765c` 及工作区里的三项高优先级修复。环境为 Linux x86_64 WSL2，内核 `6.18.58.1-microsoft-standard-WSL2`。Release 和 ASan+UBSan 使用 GCC 14.2.0，TSan 使用 Clang 18.1.3。原始日志、源码哈希、模型和 A/B 工件归档于 `results/industrial-followup-20261129T054923Z/`。

| 审计问题 | 本轮交付 |
|---|---|
| 自动 worker 超出 CPU 可用集合 | Linux 使用调用线程 affinity 并考虑可见 cgroup v2 祖先配额。相同单 CPU `taskset` 探针由 20 个自动 worker 降为 1 个。配额解析以合成目录验证分数上取整、祖先限制、转义挂载路径和无效数据。 |
| 有界队列仍可能内联过多任务，分配早于过载判定 | 可选 `max_pending_tasks` 在构造前预留槽，覆盖构造到 callable 清理全程。`TaskLimit`、队列不可用与关闭的拒绝计数分开。原 `rejected` 继续包含已经内联或经丢弃策略接收的任务。 |
| 多 worker 的 victim 列表占二次空间 | 跳过 owner 的紧凑索引环从随机点遍历。短探测仍有限额，入睡前的最后一轮仍扫描全部 victim，选择器每 worker 只占常数空间。 |
| `cmake --install` 无 Magpie 工件 | 静态库和共享库均安装公共头、生成配置和可重定位的 `magpie::magpie`。独立消费者将暂存前缀移动后，经 `find_package` 编译并运行两个池。`ThreadPool`、`ThreadPoolOptions` 和 `Stats` 的布局改动要求使用配套头和库重新编译。 |
| 未注册长时测试 | `soak` 注册混合提交和分片回归，默认 3600 秒。手动 CI soak job 使用 ASan+UBSan futex preset。 |

## 回归结果

| 配置 | fast | stress |
|---|---:|---:|
| release（mutex/CV） | 24/24 | 3/3 |
| release-mpmc | 24/24 | 3/3 |
| release-workstealing | 24/24 | 3/3 |
| release-eventcount（Linux futex） | 25/25 | 3/3 |
| release-eventcount-generic | 25/25 | 3/3 |
| tsan-eventcount | 20/20 | 3/3 |
| asan-ubsan-eventcount | 25/25 | 3/3 |

Release mutex/CV 与 ASan+UBSan futex 各完成一次 60 秒 `soak` smoke。前者完成 1,623,490 项、限额拒绝 158,782 项。后者完成 2,527,301 项、限额拒绝 16,827 项。每批核对任务 ID、计数守恒、停机和分片结果。ASan+UBSan 在沙箱外运行，保留泄漏检测。

配置沿用固定 GTest v1.14.0。`variant` 取表中配置，`preset` 默认与其相同。generic 用 `release-eventcount` 并追加 `-DMAGPIE_EVENTCOUNT_BACKEND=generic`，TSan 追加 `-DCMAKE_CXX_COMPILER=clang++-18`。

```sh
cmake --preset "$preset" -B "build/industrial-followup-$variant" \
  -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST="$PWD/build/release/_deps/googletest-src"
cmake --build "build/industrial-followup-$variant" --parallel 2
python3 scripts/run_ctest.py --build-dir "build/industrial-followup-$variant" --mode fast
python3 scripts/run_ctest.py --build-dir "build/industrial-followup-$variant" --mode stress
MAGPIE_SOAK_SECONDS=60 python3 scripts/run_ctest.py \
  --build-dir "build/industrial-followup-$variant" --mode soak
CXX=clang++-18 python3 design/validation/check_design.py
```

## 模型证据

GenMC v0.17.0、LLVM 19.1.7 下，EventCount 模型 16 个正例和 8 个负例通过。任务配额正例探索 6 个 complete executions、2 个 blocked executions。提前归还任务槽的负例退出 42，在 `slots.c` 的存活包装上限断言报错并生成非空 DOT。模型覆盖有界容量和回滚，实际 callable、future、丢弃及关闭由 C++ 回归覆盖。

```sh
model_llvm="$PWD/build/tools/llvm19-root/usr/lib"
export LD_LIBRARY_PATH="$model_llvm/x86_64-linux-gnu:$model_llvm/llvm-19/lib"
model_output="$PWD/results/industrial-followup-20261129T054923Z"
genmc="$PWD/build/tools/genmc-v0.17.0-build/bin/genmc"
python3 tools/model/run_event_count_models.py \
  --genmc "$genmc" --output-dir "$model_output/event-models"
"$genmc" -rc11 -disable-mm-detector -disable-estimation -print-error-trace \
  -dump-error-graph="$model_output/task-budget-positive.dot" \
  -- tools/model/task_budget/slots.c
```

负例在 `--` 后追加 `-DRELEASE_BEFORE_RETIREMENT`，并指定独立的 graph 路径。实际命令均在上述环境运行，归档保留输出、退出码与反例图。

## W8 性能对照

使用同一 GCC `-O2` harness 分别链接本轮前后的冻结 Release futex 静态库。调用线程使用 CPU 0，8 个 worker 使用 CPU 2、4、6、8、10、12、14、16。两侧使用相同 65,536 个空叶任务、4096 个全局槽和外部 Abort。每点交错运行五对独立进程，每次预热 2 秒、测量至少 10 秒。命令见归档中的 `bench-pair*.sh`，库与 binary SHA-256 见 `bench-binaries.sha256`。

| 本地容量 | 版本 | worker 叶吞吐中位数 | 进程 CPU 纳秒/叶中位数 | 内联比例中位数 |
|---:|---|---:|---:|---:|
| 1024 | 前 | 2.673M/s | 974.0 | 65.44% |
| 1024 | 后 | 2.648M/s | 970.6 | 64.90% |
| 8192 | 前 | 6.744M/s | 1122.2 | 0% |
| 8192 | 后 | 6.639M/s | 1140.3 | 0% |

8192 槽的十次运行均没有内联。该场景 worker 吞吐中位数下降约 1.5%，进程 CPU 成本增加约 1.6%。对照比的是整轮修改，单点数据无法将差异归因到 victim 遍历或配额检测。本轮保持 M6 gate 2、4、7 开放。

正式小时级 soak、ARM64、远端 CI、物理 Linux 的 M6 性能矩阵和 AetherMind 真实 GEMM 端到端验收仍待完成。自动 CPU 配额支持范围为可见的 cgroup v2 层级。
