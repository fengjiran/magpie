# magpie

magpie 是一个面向 C++20 的固定 worker 工作窃取线程池。默认采用 mutex/global/CV 正确性底座；M3 提供可选 MPMC，M4 提供可选 bounded Chase-Lev 工作窃取，M5 提供可选 EventCount 和退避。公共提交、拒绝、future、关闭与排空语义已实现；各平台和里程碑的验收状态以对应记录为准。

## 开发构建

需要 CMake 3.21 或更新版本，以及支持所需 C++20 标准库特性（含 atomic wait/notify）的编译器。工程检查 GCC 11+、Clang 14+、AppleClang 14+ 和 MSVC 19.34+；最低版本是配置检查边界，平台/编译器组合仍以 CI 和后续门禁的实际结果为准。Linux 与 macOS 是当前开发验证平台；Windows/MSVC 配置仅提供基础分支，尚未由 CI 或本机验证。多配置生成器（如 Visual Studio）通过 target compile definition 记录实际的 Debug/Release 配置。

```sh
cmake --preset release
cmake --build --preset release
python3 scripts/run_ctest.py --build-dir build/release --mode fast
```

三个基础构建目录和变体：

```sh
cmake --preset release       # Release，不启用 sanitizer
cmake --preset tsan          # RelWithDebInfo + ThreadSanitizer
cmake --preset asan-ubsan    # RelWithDebInfo + AddressSanitizer/UndefinedBehaviorSanitizer
```

候选后端另有 `*-mpmc`、`*-workstealing`、`*-eventcount` 与 `bench*` 系列 preset（见后文 M3–M6 各节）。Linux 的 TSan preset 应使用 Clang（`-DCMAKE_CXX_COMPILER=clang++`）：GCC 的 `-Wtsan` 对 `atomic_thread_fence` 不支持，工程保持 `-Werror`，不屏蔽诊断。

配置时默认构建测试（由标准 CMake 选项 `BUILD_TESTING` 控制）。GTest 仅作为测试依赖，优先使用精确版本 1.14.0 的已安装 CMake package；未找到时通过 CMake FetchContent 获取固定 release tag `v1.14.0`。生产库没有第三方运行时依赖。使用 `-DMAGPIE_BUILD_SHARED=ON` 可构建共享库；`MAGPIE_CACHE_LINE` 默认为 64，必须是 16 到 4096 之间的 2 的幂。Release 工程目标显式使用 `-O2`（MSVC 使用 `/O2`）；自有生产、测试与 consumer 目标启用 `-Wall -Wextra -Werror`（MSVC 使用 `/W4 /WX`），不向下游目标传播。

`fast`、`stress` 和 `soak` 均通过同一入口运行：

```sh
python3 scripts/run_ctest.py --build-dir build/release --mode fast
python3 scripts/run_ctest.py --build-dir build/release --mode stress
python3 scripts/run_ctest.py --build-dir build/release --mode soak
```

外层进程超时分别为 300 秒、3600 秒和 86400 秒。`soak` 默认连续运行一小时，反复验证两个池的任务守恒、限额和分片汇合。可设置 `MAGPIE_SOAK_SECONDS` 为 1–3600 秒做开发复跑，正式长时验证使用默认时长。

## 安装与消费

```sh
cmake -S . -B build/install -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build/install --parallel 2
cmake --install build/install --prefix "$PWD/build/magpie-prefix"
```

下游通过 `find_package(magpie CONFIG REQUIRED)` 使用 `magpie::magpie`，配置时可将安装位置传给 `CMAKE_PREFIX_PATH`。共享库构建使用 `-DMAGPIE_BUILD_SHARED=ON`。安装包含公共头、构建配置和 CMake targets。消费者应使用同一版本的头和库重新编译。

Magpie 使用 `.h` 头文件和 `.cpp` 实现文件。已有下游需要更新公共头的引用，如 `#include <magpie/thread_pool.h>` 和 `#include <magpie/shard_pool.h>`。

## ThreadPool 使用

API 示例、拒绝策略、future 异常、同步关闭禁令、统计口径和 M1 限制见 [`docs/thread-pool.md`](docs/thread-pool.md)。

Linux 自动 worker 数按调用线程的亲和集合及可见 cgroup v2 CPU 配额确定。需要限制池内存活任务数时，可设置 `max_pending_tasks`，让池在包装任务前完成限额检查。[资源与过载契约](docs/thread-pool.md)

面向 AetherMind RunTiles 的 [`ShardPool`](docs/shard-pool.md) 提供无分配同步派发、固定分片线程、Linux 严格绑核和 worker 初始化就绪确认。

三个开发 preset 显式构建单独的 `magpie_test_support`，仅该静态测试库包含确定性交错 hooks；生产目标 `magpie` 始终不编译或导出测试 hook ABI。生产构建使用 `-DBUILD_TESTING=OFF -DMAGPIE_ENABLE_TEST_HOOKS=OFF`。测试构建中的提交门、drain 归零和构造回滚交错测试由 `MAGPIE_ENABLE_TEST_HOOKS=ON` 启用。

## 验证环境边界

M2 benchmark 的构建、负载矩阵、采样口径、资源控制、基线冻结与 checksum 重跑见
[`docs/benchmarks.md`](docs/benchmarks.md)。使用 `cmake --preset bench` 与
`cmake --build --preset bench --parallel 2` 构建独立 opt-in harness。
macOS 数据只供开发；M2 完整矩阵与正式冻结仍待固定物理 Linux 验收。

- 完整最低版本、架构和验证状态见 [`docs/platform-matrix.md`](docs/platform-matrix.md)。
- M1 Linux worker 创建代码使用 `pthread_create`/线程属性；macOS、Windows 等 generic 后端使用 `std::thread`。macOS 本机验证的是 generic 后端；Linux pthread 后端已在 Linux 实际编译并随后续里程碑的池级 fast/stress 运行（见 [M5 milestone](docs/milestones/M5.md)）。
- Linux futex 是独立原生后端；其正确性门禁已于 2026-10-11 在 Linux x86_64（WSL2、真实内核与 futex syscall，GCC 14/Clang 18）完成验收，macOS 的 generic 测试不能替代它（见 [M5 milestone](docs/milestones/M5.md)）。ARM64 与固定物理 Linux 性能验收另行记录。
- GenMC 固定 v0.17.0 的 RC11 atomic/fence capability probe 已在本机实际通过；日志、版本和 DOT graph 归档在本机 `results/model/genmc-20261003T041133.472502Z/`（不随仓库跟踪）。它验证模型工具输入能力，不覆盖项目原语；项目原语（MPMC/deque/EventCount）的有界 RC11 投影运行入口与结果边界见 [`tools/model/README.md`](tools/model/README.md)，执行证据在各里程碑记录。
- ARM64 必须用实际 ARM64 主机或云机执行，x86_64 结果不能替代。

## 验证证据

每个里程碑的环境、revision、命令、结果和未关闭门禁记录在 `docs/milestones/Mx.md`；原始日志与性能数据归档在本机 `results/`（不随仓库跟踪）。新运行使用新的原始日志文件，不覆盖既有结果；提交报告时记录实际源码 revision、编译器、平台、构建变体和测试标签。M0、M1 与 M2 记录分别见 [`docs/milestones/M0.md`](docs/milestones/M0.md)、[`docs/milestones/M1.md`](docs/milestones/M1.md) 与 [`docs/milestones/M2.md`](docs/milestones/M2.md)。

许可证为 Apache-2.0，见 [`LICENSE`](LICENSE)。项目不承诺跨版本 ABI/符号兼容；发布说明将明确变更范围。

M3 的原语 API、候选构建和 weak try/关闭边界见 [docs/mpmc-queue.md](docs/mpmc-queue.md)，实际门禁状态见 [M3 milestone](docs/milestones/M3.md)。

M4 的容量、owner TLS、单元素窃取与 fallback 见 [工作窃取说明](docs/work-stealing.md)，构建可选 `release-workstealing` 等 presets；实际验证和未关闭门禁见 [M4 milestone](docs/milestones/M4.md)。

M5 的每 worker WaitSlot、generic/futex、退避、关闭期 CPU 与统计口径见 [EventCount 说明](docs/event-count.md)，可选 `release-eventcount` 等 presets。Linux futex 原生门禁已验收（M5 完成）；2026-11-05 起关停期允许重新停车并补齐 pending/gate 最终通知，见 [M5 milestone](docs/milestones/M5.md) 与 [M6 修复记录](docs/milestones/M6-review-fixes.md)。

M6 性能标定与正式验收进行中（gate 2/4/7 开放：多 worker 亚微秒扩展与 CPU 放大、低载精确 p99），生产默认仍 mutex/global/CV；候选切换以关闭对应门禁为前提。内置标定默认 BULK=32/STEAL=64/SPIN=1024/YIELD=8/VICTIM=1，可经 `MAGPIE_BULK_LIMIT/STEAL_CAP/SPIN_LIMIT/YIELD_LIMIT/VICTIM_TRIES`（空＝内置默认，枚举白名单校验见 `cmake/MagpieOptions.cmake`）构建覆写。证据与未关闭门禁见 [M6 milestone](docs/milestones/M6.md) 与 [M6 修复记录](docs/milestones/M6-review-fixes.md)。
