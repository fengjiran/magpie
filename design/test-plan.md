# test-plan：单元、确定性交错与池级验证

- 状态：**M5 原有 Linux futex 门禁已完成；M6 进行中，gate 2/7 开放，gate 4 本轮低载精确 p99 未通过。2026-11-05 新增 CV 发布窗口、关停最终归零回归和精确样本/归档测试；本轮结果见 M6 修复记录。ARM64 与 M7 release 用例仍待执行。**
- 上位：[magpie设计方案.md](magpie设计方案.md) §10；ADR-001/002/003。
- R1–R7 回归矩阵替代旧半批/overflow/共享字用例；旧反例保留在审核报告。

## 1. 边界

正确性测试只断言所有权、计数、契约、合法状态与活性。watchdog 是挂死兜底，不能当性能阈值。benchmark 不证明正确性。

design/validation/check_design.py 是无需库实现的辅助检查：提取文档骨架、编译、运行有限回归；不能替代库级线程池、Linux futex 或 ARM64 验收。报告必须区分编译检查、状态机调度、真实多线程和正式池实现。

## 2. 框架

正式库测试采用 GTest，CMake FetchContent 固定 release tag（沿用 v1.14.0 初值，升级单独记录），不跟 master。按模块拆二进制；backend 用 TEST_P。DeathTest 使用独立进程，TSan 不跑 fork/death。低影响文档修订不引入生产第三方依赖。

生命周期禁令 shutdown/drain 抛 logic_error，可正常断言；本池执行帧内析构 terminate 必须单独 death 测试，不能破坏测试 runner。

## 3. 分层与 CI

| 层 | 内容 | 触发 |
|---|---|---|
| T1 fast | 顺序、确定性缝、配置/API、有限状态 | pre-merge，release/TSan/ASan+UBSan |
| T2 stress | 百万次随机及竞争（后缀 Stress） | nightly；TSan缩放写报告 |
| T3 soak | 小时级压力（后缀 Soak） | weekend，ASan+UBSan |

ctest fast/stress/soak LABELS；外层超时 300/3600/86400s。watchdog 不用阻塞式 std::async future 析构收尾，否则超时后仍会挂死；采用独立测试子进程或能 dump 后退出的守护。ASan/UBSan 与 TSan 分开。

## 4. oracle 与模型

### 4.1 参照规格

DequeModel：有界 std::deque，try_push 满则不接收，pop 尾项，steal 首项。并发 steal CAS 竞争可返回 unavailable；记录输入、调用/返回、返回 id、成功认领位置和测试缝轨迹，不复刻旧半批钳制。

MPMC 弱 try 模型允许 enqueue/dequeue unavailable。成功认领的 position 定义顺序，已发布后继可与头部 unavailable 并存；consumer 未释放可阻止槽复用。严格 std::queue 只用于无并发暂停的单线程顺序测试。

### 4.2 判定

- 守恒：所有接受 id 在 executed/discarded 中恰出现一次，拒绝 id 不被消费；测试结束清空剩余任务。
- 顺序：仅在满足前提的受控场景断言 LIFO/FIFO；不把完成顺序当认领顺序。
- deque 稳定边界：owner 操作已完成并在测试门控下取得一致快照时验证 0≤bottom−top≤capacity。pop 中间态 bottom<top 合法，任意分离 load 快照不能强制断言。
- MPMC：slot 世代和成功 position 关系；不能用“已返回 enqueue 数−已返回 dequeue 数”当瞬时真实占用。
- pool：停止且完全 quiescent 后 submitted=completed+discarded、pending=0；rejected 含 CallerRuns 不减入恒等式。
- future：正常/异常/DiscardOldest broken_promise 分别断言。

多重集合正确不证明每个返回合法；历史检查与原子模型检查不可省略。

### 4.3 随机与 replay

固定种子 {0x9E3779B9,0x517CC1B7,20260929}，MAGPIE_TEST_SEED 覆盖。owner push/pop，2~3 thief；MPMC 2~4 producer/consumer。任务 id 生命周期与调用轨迹完整归档。

相同 seed 只复现 op 序列，不复现 OS 调度。确定性 replay 必须记录/驱动测试缝暂停与释放顺序，不能仅按 seed 逐项重跑。

### 4.4 证据层次

L1 随机守恒 + L2 确定性缝 + L3 小历史/弱内存有界模型。模型覆盖有限状态，不称全规模证明；TSan 捕捉数据竞争，不证明 atomics/lost wake。正式测试与文档辅助状态机各自归档结果。

### 4.5 测试缝唯一注册表

| 结构 | 暂停点 | 测试 |
|---|---|---|
| deque steal | 候选读取完成、CAS前 | StealAcrossOwnerPops / StealFromFullDequeDeterministic |
| deque pop | 最后项expected已读、CAS前 | LastElementCasFailureRestoresBottom |
| MPMC enqueue | position CAS后、seq发布前 | ProducerClaimStall |
| MPMC dequeue | position CAS后、seq释放前 | ConsumerClaimStall / ConsumerReservationMakesSlotUnavailable |
| pool MPMC publication | seq发布后、通知前 | ProducerHoleRecoveryNotifiesParkedWorker |
| pool local publication/full | 本地操作已返回；发布后/转投前 | LocalOverflowTaskConservation / LocalFullForwardsOnlyIncomingTask |
| pool receive | 保留执行项、发布剩余项完成后，执行前；参数为整批认领数 | BulkReceiveCapacityBound / GlobalBatchKeepsExecutionClaimDuringShutdown / StolenBatchKeepsExecutionClaimDuringShutdown |
| pool victim scan | 全扫描开始（worker index）；每victim探测前 | FullScanCoversAllVictims（逐worker排除自身，检查完整mask） |
| pool CV park | 锁外探测返回、取得停车 mutex 前 | LocalPublishBetweenProbeAndPark：发布/通知全部完成后才允许最后检查 |
| pool MPMC reject | 最终 unavailable 后、销毁/回退前 | RejectionRollbackZeroNotifiesWaitingDrainer |
| block_on_eventcount | 可选前置stop检查后、prepare前 | ShutdownBeforeRegistration |
| EventCount enter | waiters++后、Waiting写前 | ConcurrentNotifyRegistration |
| EventCount registration/leave | Waiting 发布后 / Idle 与注册计数注销后 | FullFinalScanBeforeEveryPark |
| pool global batch | 最后一项 MPMC claim 后、本地剩余项发布前 | BatchRemainderWakesParkedWorker |
| registered stop | stop检查false后 | ShutdownAfterRegisteredCheck |
| EventCount wait | epoch复查后、backend_wait前 | WakeBeforeKernelWait / SeparateWaitWords |
| backend_signal | CAS标记后、wake前 | WakeBeforeKernelWait / ConcurrentNotifyRegistration |
| submit | 已通过准入 CAS、pending++ 前，以及停止位发布并广播后 | ShutdownGateRace |
| shutdown gate wait | 已读取非零 gate、atomic wait 前 | GateZeroBeforeControllerWait：归零与通知先完成，再允许 wait |
| submit gate exit | 已结束发布或内联执行、在途数递减前 | FinalGateZeroWakesClosingWorkerWithoutPending |
| drain | 谓词观察到 pending>0、进入 condition wait 的锁交接前 | DrainNotifyRace |
| dec_pending | 1→0后、drain锁前 | DrainNotifyRace |
| worker create | 全部 WorkerCtx 已构造，先前 worker 已停在 wait，下一次创建前 | ConstructorFailureRollback |

release 默认剔除。新增缝必须登记测试，不用于生产回调。旧 deque spill 缝删除，不能继续测试已不存在的协议。

### 4.6 有界模型检查

deque：M4 core 投影容量2、owner+1/2 thief；R1固定交错容量8。完整双側 SC fence；关注普通pop、最后项、slot复用、失败候选。弱 try 不要求每次CAS失败都成功取项，但成功id必须正确。

EventCount：N=1/2/3，每worker最多一次注册，多个通知者，epoch/注册/Waiting/Signaled/Idle全协议；包含stop、复查后暂停、注销/重注册、EAGAIN/spurious、generic mutex与Linux比较等待各自模型。至少枚举两次注册生命周期，防旧notify落到新注册的盲区。有限 epoch 测试加入上限fail-fast，不用回绕等价简化而掩盖ABA。

MPMC：单独验证成功位置守恒与弱try历史；不能挂严格FIFO LinearizabilitySmoke 后用宽松解释消除报错。

## 5. 活性与失败现场

T1 watchdog 默认10s，T2 120s，T3由外层job限制；可按工具链调整并登记，不用benchmark结果自动改变时限。超时dump：pending/stopping/gate、队列position/seq、epoch/注册数/每槽状态、ExecutionFrame及线程堆栈，再终止子进程；不无限等待join。

所有 stop/drain、notification、构造回滚用例挂watchdog。多次重跑不能抹掉一次超时失败。

## 6. 正式用例清单（名称唯一来源）

| 文件 | 用例 |
|---|---|
| deque_test.cpp | PushPopSequential、TwoThreadPushSteal、StealAcrossOwnerPops、LastElementCasFailureRestoresBottom、StealFromFullDequeDeterministic、DifferentialRandomOps、LinearizabilitySmoke（100轮7操作、owner+2thief、real-time precedence、弱try）、SignedIndexBoundary |
| deque_stress_test.cpp | LastElementRaceAndSlotReuse（1M唯一ID、owner+3thief、容量4） |
| deque_death_test.cpp | DequeIndexLimit、NullTask（Release/ASan，TSan排除） |
| pool_workstealing_test.cpp | LocalOverflowTaskConservation、LocalOverflowDefaultCapacity、BulkReceiveCapacityBound、LocalFullForwardsOnlyIncomingTask、CrossPoolSubmitAndShutdownRejectChild、FullScanCoversAllVictims、IdleThiefExecutesLocalChildren、LocalPublishBetweenProbeAndPark |
| mpmc_queue_test.cpp | SingleThreadFifo、WrapAround、MultiProdMultiCons、ProducerClaimStall、ConsumerClaimStall、RelaxedQueueHistory、MpmcIndexLimit |
| mpmc_queue_stress_test.cpp | MultiProdMultiCons（1M ID） |
| mpmc_queue_death_test.cpp | MpmcIndexLimit、NullPointerPayload（Release/ASan，TSan排除） |
| pool_mpmc_test.cpp | ProducerHoleRecoveryNotifiesParkedWorker、DiscardDoesNotSkipUnpublishedHead、ConsumerReservationMakesSlotUnavailable、DiscardRetryExhaustionRollsBackNewTask、RejectionRollbackZeroNotifiesWaitingDrainer、DiscardUnderLoad |
| support/watchdog_probe.cpp / check_watchdog.py | 强制超时，精确状态marker和退出124，非fork/death，三个变体同测 |
| event_count_test.cpp | SeparateWaitWords、NotifyWithoutWaitersStillAdvancesEpoch、WakeBeforeKernelWait、ConcurrentNotifyRegistration、OldSignalCannotUndoNextRegistration、SpuriousReturnBalancesRegistration、RegistrationBalanced、GenericPredicateHandshake、GenericSpuriousWakeKeepsPredicate |
| event_count_death_test.cpp | EpochLimit、RegistrationContract（Release/ASan，TSan 排除） |
| event_count_linux_test.cpp | RealSignalInterruptsKernelWait、SpuriousWakeWithoutWordChange（Linux 原生） |
| pool_event_count_test.cpp | ShutdownBeforeRegistration、ShutdownAfterRegisteredCheck、ShutdownAfterEpochRecheck、FinalScanUnregistersBeforeUserCode、SpawnWhileIdleWakeup、DrainDuringShutdown、FullFinalScanBeforeEveryPark、GlobalBatchKeepsExecutionClaimDuringShutdown、StolenBatchKeepsExecutionClaimDuringShutdown、BatchRemainderWakesParkedWorker、FinalPendingZeroWakesClosingWorker、FinalPendingZeroBeforeKernelWait、FinalGateZeroWakesClosingWorkerWithoutPending |
| pool_test.cpp | SubmitAndDrain、StatsQuiescentIdentity、FutureException、ExceptionHandlerCannotSynchronouslyControlItsPool、PoolOwnedHandlerCaptureDestructorHasExecutionGuard、RejectionPoliciesCallerRuns、RejectionRollbackNotifies、DiscardedFutureBrokenPromise、SubmitAfterShutdownReportsReason、ShutdownGateRace、GateZeroBeforeControllerWait、DrainNotifyRace、CallerRunsControlGuard、WorkerControlGuard、WorkerSubmitsChild、WorkerFullQueueFallsBackToCallerRunsUnderAbortPolicy、CapturedDestructorControlGuard、ExecutedCaptureDestructorRunsInsideExecutionFrame、NestedExecutionControlGuard、ConstructorFailureRollback、ConstructorFailureDestroysPoolOwnedHandlerUnderGuard、OptionsValidation |
| pool_death_test.cpp | DestructorControlGuardDeath |
| pool_stress_test.cpp | ConcurrentProducersPreserveAcceptedTaskCount（1,000,000 个 task id 逐项校验恰执行一次）；M4 WorkerSpawnConservesUniqueIds（64 root ×16384 child） |
| api_compile_test.cpp | `TaskCallable` compile-time positive/negative assertions；AcceptsLvalueOnlyAndMoveOnlyCallables |
| consumer/async_contract.cpp | 独立生产 consumer：保留 shared_future 至池销毁后、正常/异常/丢弃 retirement、CallerRuns/Abort capture guard、pending-before-destruction、CopyOnly lvalue、只移动一次的 throwing-move、构造异常计数回退、void/reference/move-only results；10s watchdog，适用 libc++/libstdc++，无需 GTest ABI |
| bench/harness_test.cpp、bench/test_runner.py | M2 opt-in：直方图边界/overflow、保守 quantile、完成样本分组、静止计数失败、独立进程统计、配置身份、已登记原始样本缺失/损坏在执行前拒绝、旧聚合归档兼容、非法样本数/分位数返回证据不足、禁止覆盖 |
| bench/test_measurements.py | 精确 p99 与逐条原始样本一致；warmup 不写归档、已有归档拒绝覆盖；single-tail/mixed/CallerRuns 关停存量及计数 |
| validation/test_check_design.py | 缺失/空 CXX 返回进程退出码 2，无 PASS 输出；独立 fast 用例，不依赖 benchmark 开关 |

M3/M4/M5 原语与候选用例已实现；平台通过范围以各 milestone 的实际证据为准。提交门/DrainNotifyRace/部分构造失败交错在独立 `magpie_test_support` 中启用；production `magpie` 不编译测试 hooks。DeathTest 独立进程运行，TSan 不构建该 suite。

`ShardPool` fast 用例验证固定线程身份、变化的参与数、跨调用线程重复使用槽、浮点初始化可见性、Linux 单核亲和性回读、创建与初始化失败回收，以及关闭与活动轮次重叠。创建失败复用 `WorkerThread::start` 的 `before_worker_create` 测试钩子。生产库的 allocation 测试替换常规和对齐的 C++ 分配入口，在运行轮次期间计数。独立消费者同时验证静态与共享库链接。涉及 liveness 的并发用例由进程 watchdog 输出状态并强制退出。

M5 任务推进回归在批处理返回前暂停领取者，关闭后让另一 worker 完成窃取探测，验证独占执行项没有再次被认领；分别覆盖 global 和 victim 来源。剩余项通知回归强制“全局票据已认领、本地尚未发布→另一 worker 最后探测/注册→迁移发布”，在领取者执行项被外部 latch 占用时要求其余任务完成。全批再发布和遗漏剩余项通知的临时变异必须被拒绝；负例只存在验证归档，不进入生产。

R1/R2必须精确强制审核反例顺序。R3/R4在本地容量16/1024、全局滿、有限子任务递归下验证旧项仍保留、新项执行和pending守恒，不再依赖overflow缓冲。

R5：A通过W5后暂停，通知标记A，B恢复注册；B不能改A的word，放行A后比较失败。R6两侧：shutdown在prepare前已完成、或发生在注册stop检查后；均不得晚睡。

R7：外部CallerRuns、worker局部满fallback、异常回调、capture析构、跨池嵌套回到较早执行帧，分别验证guard。捕获析构中调用控制API的测试应捕获logic_error；throw逃出noexcept destructor按既定语言规则terminate。

关停停车：在 shutdown 的通知已完成后确认新注册，分别仅依赖最后 pending、最后 gate 通知使 worker 退出；主线程在任何额外 shutdown/析构前等待退出。最后项独占执行权回归改用完成的最后扫描作为 peer 观察点，不依赖关停忙等产生第二轮探测。临时变异删除锁内 victim 探测或任一最终通知必须失败，不能靠收尾广播救活。

2026-11-29 审核修复增加 `ShutdownReturnsWhileLateRejectedCaptureIsRetiring`，保持已关闭后被拒的 capture 析构停在 latch 上，同时要求 shutdown 返回。`FinalGateZeroWakesClosingWorkerWithoutPending` 让已准入任务先退休，待 worker 在关停后注册，再放行该提交者最后离门。`WorkerThreadLocalDestructorHasControlGuard` 和 `WorkerThreadLocalDestructorCannotJoinItsPool` 覆盖专属 worker 的原生 TLS 析构。`GlobalTaskRunsDuringLocalContinuationChain` 在全局环满且本地续链持续可用时验证第 32 个本地任务后的全局领取，以及全部任务守恒。

工业审计后续覆盖 `WorkerBudget` 的 Linux affinity、cgroup v2 层级与无效输入，`TaskLimitRejectsBeforeWrappingAndCountsCallableRetirement` 的构造和销毁窗口，以及回滚时任务槽归还。旧有 `FullScanCoversAllVictims` 用于紧凑 victim 环。静态和共享安装消费者移动安装前缀后通过 `find_package` 构建和运行。`PoolsSoak.RepeatedSubmissionAndShardRounds` 默认运行 3600 秒，每轮用独立 watchdog 检查任务 ID 守恒、拒绝分类、槽归零、分片结果和最终关闭。缩短运行只作为 smoke 记录。

async capture 的 retirement 必须在仍保留 future/shared_future 时检查，不能先 get/reset future 再检查，否则会掩盖标准库延迟销毁 callable 的差异。`bench/test_runner.py` 的 replay 回归使用冻结长窗口配置验证显式 smoke 永不获得正式资格，并拒绝旧版本错误标记 eligible 的 smoke 初始归档；mock 环境只验证分类逻辑，不作为 Linux 或性能证据。

构造回滚在至少一个worker已停车后强制下一次创建失败；通知并join后重抛原异常。所有victim已构造的阶段约束须白盒验证。

## 7. 后端同测与平台

generic/futex同套语义用例；Linux原生真实syscall前后窗口为独立必需结果，不能用generic+TSan替代。Linux每槽4字节ABI、EAGAIN/EINTR错误路径测试。运行backend和实际wake_threads可用性写日志。

macOS上的辅助检查只验证generic与内核比较状态模型，不能标记Linux测试通过。

## 8. sanitizer与ARM64

release / TSan / ASan+UBSan分开。TSan不做DeathTest，压力缩放注明迭代数；LSan用于Linux泄漏。模型检查独立于sanitizer。

W2.7内存序放宽要求ARM64物理机或云机实测，并保留工具链/日志；资源不可得就不合入该放宽。x86上成功不能替代弱内存证据。

## 9. 编写纪律

每TEST独立池/队列，无跨测试可变全局。随机只经公共generator；失败带seed和交错轨迹。确定性测试允许断言明确驱动的交错；其他并发测试不假定OS执行顺序。

所有权、用户代码进入点和注册/注销在测试中单独追踪，不能为方便oracle复制有缺陷算法。生命周期违规是契约测试，正常负载不得依赖异常逃生。

## 10. 门禁

工作项对应正式用例×工具变体全绿、模型输入/结果归档，才可关闭。M0 已有 build-info/静态共享 consumer 基础用例，GenMC atomic/fence capability probe 也已归档；这不覆盖 ThreadPool 协议。M1 已有真实池 fast/stress 用例与本机结果，Linux 平台、拒绝回退归零通知的精确交错和超时状态 dump 仍待收口；M3/M4/M5 原语用例已建立，实际通过范围见各里程碑。M2 benchmark smoke 检查 harness，不证明池协议或性能。benchmark 门槛、Linux、ARM64 或 soak 缺证据必须明确列为待验证，不以文档变更冒充完成。

M3 的 success oracle 同时校核所有 id 恰一次和 producer/consumer claim position→id 配对；false unavailable 不套严格 FIFO 空/满规格。新用例 watchdog 读取 atomics/最后 hook snapshot，原生全线程堆栈 dump 仍待平台补齐；快照不是同时刻不变量 oracle。详见 [M3 milestone](../docs/milestones/M3.md)。

M4 测试钩子从生产库剔除；non-template deque 的 hook-enabled 测试不链接另一个生产 deque 定义，避免类布局 ODR 冲突。上限初始化仅在测试中、quiescent边界执行；生产索引不重置。完整stack dump及Linux native仍未覆盖，watchdog提供独立atomic近似状态后退出124。实际结果见 [M4 milestone](../docs/milestones/M4.md)。
