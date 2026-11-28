# AetherMind 0.3 同步分片池验证

2026-11-28 至 2026-11-29，本机 Linux x86_64（WSL2 `6.18.58.1-microsoft-standard-WSL2`）。源码基于 `251061c`，带本轮未提交改动。原始构建和测试日志、修改文件的 SHA-256、工具版本、模型退出码和反例图位于 `results/shard-pool-20261128/`。

新增独立 `ShardPool`，共用 Magpie 线程后端和执行上下文保护。同步派发预分配每 worker 槽，固定调用线程和 worker 到分片的映射。Linux 严格绑核和可核验的 worker 初始化是构造就绪条件。操作说明和 AetherMind 接入边界见 [同步分片池契约](../shard-pool.md)。

## 本机验证

| 变体 | 工具链 | fast | stress |
|---|---|---:|---:|
| Release，mutex/global/CV | GCC 14.2.0 | 21/21 | 3/3 |
| Release，MPMC/Chase-Lev/EventCount，Linux futex | GCC 14.2.0 | 22/22 | 3/3 |
| ASan+UBSan，mutex/global/CV | GCC 14.2.0 | 21/21 | — |
| TSan，mutex/global/CV | Clang 18.1.3 | 16/16 | — |

fast 包含真实 Linux worker 的 CPU 掩码回读、初始化回调改写掩码时的构造拒绝、浮点舍入模式、部分创建或初始化失败后 join、活动轮次与关停交错、固定线程映射与跨轮结果发布。Release 和 ASan+UBSan 的分配测试覆盖 1,000 轮，其中 P 在 1 至 4 间轮转。正对照记到一次 C++ 分配，正式轮次的常规及对齐 C++ 分配合计为 0。静态与共享库均在独立 CMake 消费者中运行分片。Clang TSan 自带 C++ 分配拦截，分配计数程序在其他两种构建中执行。

构建复用了已有 GTest v1.14.0 源。每项以仓库根目录为当前目录，`variant` 取 `release`、`release-eventcount`、`asan-ubsan` 或 `tsan`，TSan 配置追加 `-DCMAKE_CXX_COMPILER=clang++-18`。

```sh
cmake --preset "$variant" -B "build/shard-$variant" \
  -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST="$PWD/build/release/_deps/googletest-src"
cmake --build "build/shard-$variant" --parallel 2
python3 scripts/run_ctest.py --build-dir "build/shard-$variant" --mode fast
# Release 两种调度配置另运行 stress。
python3 scripts/run_ctest.py --build-dir "build/shard-$variant" --mode stress
```

沙箱内的首次 ASan+UBSan fast 在 LeakSanitizer 检查线程时失败，原始日志已归档。表中结果来自获准的沙箱外运行，泄漏检测保持启用。中间的分配计数构建失败也保留在归档中。最终结果见各变体的 `*-affinity-fast.log` 与两个 Release 的 `*-stress.log`。

## 有限 RC11 模型

GenMC `v0.17.0`（`29b03a6`）与 LLVM `19.1.7` 验证一个槽被不同调用线程重用两轮，以及关闭与第二轮汇合的顺序。正例完成 2 个执行且无错误，退出 0。将任务发布与完成确认各自改为 relaxed 的两个负例分别命中普通 `input`、`output` 访问竞态，均退出 42 并生成非空 DOT。模型以值谓词表示等待完成，真实停车和线程退出由 C++ 测试验证。[模型源码](../../tools/model/shard_pool/slot.c)

```sh
model_llvm="$PWD/build/tools/llvm19-root/usr/lib"
model_output="$PWD/results/shard-pool-20261128"
LD_LIBRARY_PATH="$model_llvm/x86_64-linux-gnu:$model_llvm/llvm-19/lib" \
  timeout 120s build/tools/genmc-v0.17.0-build/bin/genmc -rc11 \
  -dump-error-graph="$model_output/positive-shutdown.dot" \
  -- tools/model/shard_pool/slot.c
```

两个负例分别在 `--` 后添加 `-DBAD_PUBLICATION` 或 `-DBAD_COMPLETION`，将 graph 路径改为相应的 `*-shutdown.dot`。仓库中的模型保留原始 release/acquire 默认路径。

待验收项包括 AetherMind Runtime 的 RunTiles 接线与 GEMM 计时、固定物理 Linux 性能验证、ARM64 和其他平台运行。M6 性能门禁按原计划记录。
