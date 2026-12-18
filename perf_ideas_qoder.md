# AndWellU 只读性能分析（Android 通用方向）

> 分析日期：2026-12-18。基于 commit `fdf04ae1` 的工作区代码，只读分析，未改任何代码。
> 所有“预期收益”均为基于代码结构的估计，必须用第 4 节的方法实测确认；不同游戏负载差异很大。

---

## 1. 当前性能关键路径与最可能瓶颈（代码证据）

### 1.1 执行引擎：函数级 AArch64 JIT + 直接跳转表分发

| 事实 | 证据 |
|---|---|
| HLE 模式下默认用 JIT；≥4 核自动 3 线程多核，否则单线程 | `src/config/ActiveSettings.cpp:67-80`（`CPUMode::Auto` → `MulticoreRecompiler`/`SinglecoreRecompiler`） |
| JIT 以“函数”为编译单元（`PPCFunctionBoundaryTracker` 决定范围），不是以基本块为缓存单元 | `src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp:234-343`（`PPCRecompiler_recompileFunction`） |
| 分发靠一张覆盖 `0x00000000..0x10000000` 的指针表 `ppcRecompilerDirectJumpTable[ppcAddr/4]`，每个 PPC 指令地址一个槽 | `PPCRecompiler.cpp:59`（`RangeStore` 函数存储）、`568-588`（4MB 粒度提交跳转表块）、`BackendAArch64.cpp:1024-1041`（`blr/bctr` 都走表查找后 `br`） |
| 所有跨函数跳转（`bl`、`b`、`blr`、`bctr`、HLE 返回）都经跳转表间接跳转，**没有块内联链接（block linking）** | `MACRO_B_TO_REG` `BackendAArch64.cpp:944-1043`；`MACRO_BL` `1044-1077`；`MACRO_B_FAR` `1079-1106` |
| 每个 `bl/b/blr/bctr` 在生成代码里**无条件**插入“分支计数 + 1/256 采样”探针：`ldr/add/str` 共享计数器，采样时 `blr` 到带全局互斥锁的 C++ 函数 | `BackendAArch64.cpp:950-964`、`1052-1066`、`1082-1096`；`PPCRecompilerProfile.cpp:97-130`（`s_profMutex` + `unordered_map` 插入）；`PPCRecompiler.h:130-131`（`profBranchCount` 是 3 核共享的单一 `uint64`） |
| 每个 `blr/bctr` 还多出“目标地址合法性”双比较（`<0x02000000` / `>=0x10000000`）与零表项检查 | `BackendAArch64.cpp:969-1041` |
| 周期扣减：每个基本块开头 `ldr/sub/str` 三条访存更新 `hCPU->remainingCycles`；只在回边（循环）处做周期检查 | `PPCRecompilerImlGen.cpp:3204-3218`（`MACRO_COUNT_CYCLES`）、`3096-3121`（`PPCRecompiler_HandleCycleCheckCount`）、`BackendAArch64.cpp:1121-1129`、`889-896` |
| 宿主寄存器分配：x0-x24 为 GPR 池、v0-v31 为 FPR 池、x25-x30 固定（临时/实例/MEM_BASE/hCPU） | `BackendAArch64.cpp:21-27`、`PPCRecompiler.cpp:384-396` |
| 可进入段（enterable）和不确定流段边界处，所有活跃寄存器必须回到 `hCPU->gpr/fpr` 内存（设计断言：enterable 段无前驱） | `IMLRegisterAllocator.cpp:1297-1345`、`1657-1660` |
| CR 字段以 32 个字节存于 `hCPU->cr[]`：`cmp + cset + strb`，分支再 `ldrb + tbz` | `PPCState.h:50`；`BackendAArch64.cpp:854-882`（`compare`/`cjump`） |
| 内存访问：`MEM_BASE_REG + UXTW(ea)` 平坦寻址，无地址翻译；EA==PA 1:1 | `MMU.cpp:14,177-195,320-330`；`BackendAArch64.cpp:1191-1248`（`load`）、`1250-1303`（`store`）；解释器走 `PPCItpCafeOSUsermode`，`PPCInterpreterImpl.cpp:7-110` |
| 访问未映射地址没有慢路径回退：SIGSEGV 只做崩溃转储 | `Common/ExceptionHandler/ExceptionHandler_posix.cpp:500-519` |
| 编译线程单线程，每 10ms 轮询一次队列 | `PPCRecompiler.cpp:516-557` |
| 每个函数独立 `mmap(4096)` + 自动增长（超 4KB 再 mmap/munmap 一次）+ `mprotect` 为可执行 + 清 I-cache；生成的代码**从不释放**（`deleteFunction` 内 `todo - free x86 code`） | `BackendAArch64.cpp:335-338`（`CodeGenerator(DEFAULT_MAX_CODE_SIZE, AutoGrow, allocator)`）、`1898-1904`；`dependencies/xbyak_aarch64/xbyak_aarch64/xbyak_aarch64_code_array.h:56-75,122-132`；`xbyak_aarch64_gen.h:802-805`（`readyRE`）；`PPCRecompiler.cpp:673-690` |
| 失效路径：`invalidateRange` 在自旋锁内遍历删除，记录 `invalidationRanges`，再由编译线程重编译 | `PPCRecompiler.cpp:692-712`、`421-482` |

### 1.2 线程模型、锁与队列

| 事实 | 证据 |
|---|---|
| 3 个宿主线程 `OSSched[core=N]`，每个上面用 boost fcontext 纤程跑多个客体线程 | `coreinit_Thread.cpp:2093-2124`、`2005-2077`（`__OSFiberThreadEntry`）、`util/Fiber/FiberFContext.cpp:40-50` |
| 时间片 = 45000 条客体指令；每个时间片结束：`__OSLockScheduler()`（**全局递归 pthread mutex**）→ `__OSThreadSwitchToNext()` → 存/载整个 PPC 上下文 → 纤程切换；主核每次都被强制切到 idle 纤程做 `__OSCheckSystemEvents` | `PPCScheduler.cpp:11`；`coreinit_Thread.cpp:2064-2075`、`1889-1990`；`coreinit_Scheduler.cpp:14-23,110-117` |
| 客体 OS 互斥/条件/并发队列也全部用同一个全局调度锁 | `PPCConcurrentQueue.h:17-42`；`coreinit_Thread.cpp` 中 `__OSLockScheduler` 约 60 处调用 |
| 时间基准 `PPCTimer_getFromRDTSC()` 每次调用都拿全局自旋锁 `sTimerSpinlock`（已改为 Q32 定点乘法，但锁仍在），注释实测 OSGetTime 每核约 1.2 万次/秒 | `PPCTimer.cpp:147-188`、`124-131`；`util/helpers/fspinlock.h:13-24`（纯自旋，`_mm_pause`→`yield`） |
| 主核 idle 循环：默认 250µs 有界等待（`debug.andwellu.idlewait`），AX 混音、告警等在此线程按 3ms 节奏运行 | `coreinit_Thread.cpp:1785-1805`、`1824-1888`；`ax_out.cpp:487-562` |
| 没有任何线程优先级/亲和性设置（`setpriority`/`sched_setaffinity` 全仓库无命中） | grep 全仓库 |

### 1.3 GPU 命令处理与 Vulkan 提交

| 事实 | 证据 |
|---|---|
| GX2 客体线程通过 SPSC 环 `TCLGPUWriteRBWord` 提交 PM4；Latte 线程 `LatteCP_readU32Deprc` 取命令，**环空时忙等**：80 次 `yield` 指令 → 检查 → `LatteThread_HandleOSScreen`/定时器 → `std::this_thread::yield()` 循环 | `TCL.cpp:77-101`；`LatteCommandProcessor.cpp:216-246,1614+` |
| 写端环满时客体睡眠 0.5ms | `TCL.cpp:88-101` |
| 客体 `GX2SwapScanBuffers` 超前 5 帧时在客体调度队列里睡眠等待 flip（阻塞的是客体纤程，不占宿主核） | `GX2.cpp:53-126`、`GX2_Event.cpp:213-244` |
| Vulkan：N 个命令缓冲循环，每帧提交 `vkQueueSubmit` + fence，`vkGetFenceStatus` 轮询完成；呈现模式默认 FIFO/MAILBOX/IMMEDIATE 按配置 | `VulkanRenderer.cpp:2293-2347,2349-2392`；`SwapchainInfoVk.cpp:383-410` |
| 无 Android 帧率提示（`setFrameRate`/`ANativeWindow_setFrameRate` 全仓库无命中）；Choreographer 驱动的显示 vsync 仅在 `debug.andwellu.vsyncdriver=1` 时启用 | `EmulationActivity.kt:214-245` |

### 1.4 音频与帧节奏

| 事实 | 证据 |
|---|---|
| AX 混音在主核调度线程的 idle 泵中按 ≥2.9ms/3ms 节奏执行；每帧一次 `AXIst_QueueFrame` | `ax_out.cpp:489-535` |
| 输出用 cubeb，请求延迟为 `cubeb_get_min_latency`（最小值），块缓冲 `kBlockCount=24` | `CubebAPI.cpp:88-103`；`IAudioAPI.h:49` |

### 1.5 构建配置

| 事实 | 证据 |
|---|---|
| Debug 构建类型注入 `-O2`，无 LTO、无 PGO；带 `-fstack-protector-strong -D_FORTIFY_SOURCE=2 -funwind-tables` | `app/build.gradle.kts:112-132`；`app/.cxx/Debug/616h411s/arm64-v8a/compile_commands.json` |

### 1.6 最可能的瓶颈排序（按代码证据）

1. **CPU 侧 JIT 吞吐**（CPU-bound 游戏占绝大多数场景）：每次调用/返回 ~12-16 条宿主指令的开销（探针 6 条 + 范围检查 4 条 + 表查找/`br` 3-4 条），而一次 `bl` 在真机上是 1 条指令。调用密集的引擎（脚本/物理/动画）会放大。
2. **跳转表间接分发本身**：每个函数返回都是一次间接跳转，分支预测器在多目标 `br` 上需要历史；没有链接的直跳可用。
3. **GPU 线程忙等**（CPU-bound 时 GPU 线程空转占满一个核）：在 4 大核 + 3 小核的机器上，3 个 PPC 线程 + GPU + 编译线程 + Kotlin UI 超过大核数，空转直接偷走 PPC 的时间片，并转化为热降频。
4. **全局调度锁与时间基准自旋锁**：多核模式下每核每个时间片至少一次锁 + 每次 `OSGetTime` 一次自旋锁。
5. **JIT 编译期**：每函数 `mmap/mprotect` 系统调用 + 代码分散；长会话代码从不回收。
6. 构建：无 LTO/PGO 的交叉 TU 内联损失。

---

## 2. 优化想法清单（按 收益/成本 排序）

排序原则：先列“改动小、可 A/B、风险可控”的，再列“中等改动”，最后是需要架构级投入的。每条都标注了代码落点。量级说明：S = 1% 以内（但是常数级成本），M = 1-5%，L = 5-15%，XL = >15%；均为待验证的估计。

### 第一梯队：低风险、可立即 A/B

#### 2.1 把 JIT 热路径上的常驻分支探针改为编译期可选

- **问题**：每个 `bl`/`b`/`blr`/`bctr` 的生成代码里无条件带着“`profBranchCount` 读-改-写 + `and 0xFF` + 采样调用”（`BackendAArch64.cpp:950-964,1052-1066,1082-1096`）。`profBranchCount` 是所有核共享的**同一个 cache line**（`PPCRecompiler.h:130-131`），三核每个调用都写它，形成持续的 cache line 乒乓；1/256 采样还会 `blr` 进带 `std::mutex` 的 `unordered_map` 插入（`PPCRecompilerProfile.cpp:123-129`），并额外做一次 `str/ldr x30` 的栈保存。
- **参考项目与机制**：V8 的统计/插桩（`--prof`、`--log-all`、`--trace-*`）是运行时 opt-in，默认生成代码里没有统计调用；Dolphin 的 JIT 统计/分析同样是调试构建开关。共同点：热路径探针是 opt-in，而不是 opt-out。
- **AndWellU 适配方案**：
  1. 给 `AArch64GenContext_t` 加一个 `bool enableProfiling`（由 `PPCRecompilerInstanceData_t` 的一个标志决定），`macro()` 里三处探针用 `if (enableProfiling)` 包住；默认关，`debug.andwellu.pcsample`/新属性打开。也可以做成模板参数 `template<bool WithProfiling>`，让编译器把分支完全消掉。
  2. 若要保留长期统计：把计数器改为**每核一个**（`thread_local` 或按 `hCPU->spr.UPIR` 索引的 4 个 `uint64`，各占一条 cache line），采样写无锁的固定桶/哈希，去掉 `s_profMutex`。
- **Android/SoC/GPU 无关性**：完全无关，纯代码生成。
- **预期收益量级**：M（调用密集场景可能到 L）。每函数调用少 6 条指令 + 消除跨核 cache line 争用；按每次调用 50-200ns 的争用成本估算，几百万次/秒的调用对应数个百分点到两位数。
- **成本/风险**：低。纯删除生成代码；现有 `jit_profile.txt` 的 `macroJumps` 统计会变成 0（统计功能已由 `attemptEnter` 采样承担）。
- **验证方式**：`simpleperf stat -p <pid> -e instructions,cycles,cache-misses` 前后对比；固定场景 FPS 与 1% low；`perf` 中 `PPCRecompilerProfile_SampleBranchTarget` 的样本占比应归零。

#### 2.2 GPU 命令线程空闲时退避等待（替代忙等）

- **问题**：`LatteCP_readU32Deprc` 在环空时“80 次 `yield` → 检查 → `HandleOSScreen` → 定时器 → `sched_yield`”无限循环（`LatteCommandProcessor.cpp:216-246`）。CPU-bound 场景下 GPU 线程长期处于此状态，占满一个核；而 PPC 线程正在等这个核。手机上这还直接转化为功耗与热降频，使持续帧率下降。
- **参考项目与机制**：Linux futex 的通用模式是“短暂自旋后阻塞”（`futex_wait` 唤醒由写端 `futex_wake` 完成）；Chromium 的线程池 worker 空闲时阻塞在 `WaitableEvent` 而不是忙等；Yuzu 的呈现/命令线程用 `condition_variable` 等待新工作。核心模式都是 *spin briefly, then block*。
- **AndWellU 适配方案**：在 `TCL` 环里加一个 `std::atomic<uint32> futexWord`（或 `std::mutex + condition_variable`）。`LatteCP_readU32Deprc` 空转若干轮后用 `futex(FUTEX_WAIT_PRIVATE)` / `wait_for(100-500µs)` 等待；`TCLWriteCmd` 写完更新 `writeIndex` 后 `futex(FUTEX_WAKE_PRIVATE)` 唤醒。保留超时兜底（OSScreen/定时器需要周期性检查）。在写端无需改语义：`TCLWaitForRBSpace` 的 0.5ms 睡眠保持不变。
- **Android/SoC/GPU 无关性**：无关；Linux futex 在所有 Android 内核上可用，也可以直接用 bionic 的 `std::condition_variable`（底层就是 futex）。
- **预期收益量级**：M（CPU-bound 游戏的持续帧率 + 降频改善；即时帧率变化可能不大）。
- **成本/风险**：低-中。需要调参（自旋轮数/超时），否则 GPU 命令到达延迟变大；用 `FPSTrace` 现有指标（gpuTime_idleTime、gpuExecuteNs）验证延迟没有倒退。
- **验证方式**：`simpleperf` 看 LatteThread 的 CPU 占用；`/proc/<pid>/task/*/stat` 的 utime 对比；`dumpsys battery`/thermal 温度曲线（`dumpsys thermalservice`）下 15 分钟持续帧率。

#### 2.3 时间基准 `PPCTimer_getFromRDTSC` 去全局自旋锁

- **问题**：`PPCTimer_getFromRDTSC()` 每次调用都 `sTimerSpinlock.lock()`（`PPCTimer.cpp:156,186`），内部只是“读计数器 → 乘法 → 累加”。注释说明 OSGetTime 每核约 1.2 万次/秒，三核在同一个自旋锁上串行化；虽然单次很快，但自旋锁在多核争用下会让等待者持续占用执行资源并互相拖慢。
- **参考项目与机制**：Linux 内核 timekeeping 用“`cycle_last` + `mult` 仿射变换 + 单写者更新”（`timekeeping_get_ns`），读者不加锁；Chromium 的 `TimeTicks` / `QPCNow` 把换算系数预先算好，读时钟完全无共享状态；V8 的 `base::TimeTicks::Now()` 同理。
- **AndWellU 适配方案**：因为 `cntvct_el0` 单调且跨核一致（`precompiled.h:409-414` 的 `__rdtsc`），可以把 `_tickSummary` 的累加改成“基准快照 + 仿射变换”：
  - 单写者（或 CAS 的 128 位原子对）维护 `(baseVct, baseTick, frac)`，仅当“换算系数改变”（`s_oe349o55d_multFreq` 更新）时更新快照；
  - 读者：`now = baseTick + ((vct - baseVct) * mult >> 32) << (3 - shift)`，纯读、无锁、无写共享行；
  - `timerShiftFactor` 变化时同样只改快照。
  - 这样把每次调用的锁操作变成零。
- **Android/SoC/GPU 无关性**：无关。
- **预期收益量级**：S-M（每核 1.2 万次/秒的锁操作本身不多，但在多核争用时是放大器）。
- **成本/风险**：中。必须保持“单调、不回退、带余数累计”的语义（`rdtscDif<0` 的处理）；写单元测试对比旧实现 1e9 次调用的一致性。
- **验证方式**：`simpleperf` 中 `_rdtsc`/`FSpinlock::lock` 样本占比；AX 泵与告警精度（`FPSTrace` tag5 的音频帧节律）。

#### 2.4 后台线程优先级与编译线程唤醒方式

- **问题**：`PPCRecompiler_thread` 每 10ms 轮询一次队列（`PPCRecompiler.cpp:527`）；`ProfileDumpThreadFunc` 每 30s 转储。两个线程与 3 个 PPC 线程同优先级，在编译高峰（新区域进入）会和客体争大核；编译延迟上限 10ms 也会让新函数在解释器里多跑一会儿。
- **参考项目与机制**：V8 的优化编译走独立的后台任务队列（`OptimizingCompileDispatcher`），与执行线程分离；FEX 的 JIT 编译线程独立于执行线程；box64 按“块热度”决定何时编译。
- **Android/SoC/GPU 无关性**：无关，`setpriority(PRIO_PROCESS, tid, 10)` 降低优先级在所有 Android 上可用（提高优先级需要特权，不依赖）。
- **AndWellU 适配方案**：
  1. 编译线程、转储线程启动后 `setpriority(PRIO_PROCESS, gettid(), 5-10)`；
  2. `targetQueue` 改为 `std::mutex + std::condition_variable`（或 futex），`visitAddressNoBlock` 入队后 `notify`；保留 10ms 兜底唤醒用于失效检查。
- **预期收益量级**：S-M（主要是减少首次进入新区域时的卡顿，以及编译对客体线程的抢占）。
- **成本/风险**：低。
- **验证方式**：固定场景冷启动 60s 内的 1% low 帧时间；`simpleperf` 中 PPC 线程在编译高峰的 sched 切换次数。

#### 2.5 构建层：ThinLTO + PGO + 符号可见性

- **问题**：Debug 构建类型注入 `-O2`（`app/build.gradle.kts:117`），无 LTO，跨翻译单元（例如 `PPCRecompilerImlGen.cpp` 调 `IMLInstruction.h` 的访问器、`LatteCommandProcessor.cpp` 调各 `it*` 处理函数）不能内联；无 PGO，解释器大 switch、命令处理 switch 等的分支布局不是按真实热度排的。
- **参考项目与机制**：Chromium/V8 官方构建默认 ThinLTO + PGO（GN 参数 `use_thin_lto`、`chrome_pgo_phase`）；V8 的解释器与内置函数同样依赖 PGO 布局。
- **AndWellU 适配方案**：
  1. 对 `src/Cafe`、`src/Common`、`src/util` 加 `set_property(TARGET ... PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)` 或 `-flto=thin`；`c++_shared` 下注意只对 Cemu 自身目标开启；
  2. PGO：带 `-fprofile-instr-generate` 的调试包跑固定场景 5 分钟，`llvm-profdata merge` 后正式包 `-fprofile-use`（NDK 自带）；配置需 Android 通用，不要按 SoC 分 profile（控制流热度和 SoC 无关，但不要用 GPU-bound 场景生成）；
  3. `-fvisibility=hidden -fvisibility-inlines-hidden`（保持 `DLLEXPORT` 显式可见），减少符号查找与间接跳转；
  4. 对 `Espresso/`、`Latte/Core` 目标可单独试 `-O3`。
- **Android/SoC/GPU 无关性**：无关。
- **预期收益量级**：M（LTO 2-5%，PGO 5-15%，叠加取保守值）。
- **成本/风险**：中。LTO 链接时间上升；PGO 流水线要加进 gradle，profile 过期会退化；先用 `compile_commands.json` 验证 flag 真的传到编译器。
- **验证方式**：同一场景 A/B 的 `simpleperf` cycles/instructions；用 `-fprofile-generate` 数据看解释器与命令处理 switch 的分支预测命中率变化。

### 第二梯队：中等改动、收益明确

#### 2.6 直接分支内联链接（block linking）

- **问题**：`bl`（`MACRO_BL`）、`b`（`MACRO_B_FAR`）、`blr/bctr`（`MACRO_B_TO_REG`）全部走 `ppcRecompilerDirectJumpTable` 查表 + `br` 间接跳转（`BackendAArch64.cpp:1024-1106`）。在函数级 JIT 里，函数 A 调用已编译的 B 时，`bl` 仍然要 `mov imm → ldr [x27, #imm] → br`，且返回点同样查表。分支预测器对“多目标间接跳转”需要历史，冷启动和调用图复杂时预测失误多。
- **参考项目与机制**：FEX-emu 的 **BlockLinking**（`CONFIG_BLOCK_LINKING`）在块退出处把“查分发表”改成直接 `b` 到目标块入口，并在目标失效时断开；box64 的 dynarec 在块末尾保存 `x64_addr → block` 链接并在写保护触发时 `UnlinkNext`；dynarmic 的 `BlockLinkingOptimization` 把 IR 的 `LinkBlock` 终结符直接指向下一块；Dolphin 的 `JitBlockCache::LinkBlock` 在第二次执行同一条边时把块尾 `B` 指令补丁成直跳。
- **AndWellU 适配方案**：以“边”为单位的链接：在 `MACRO_BL`/`MACRO_B_FAR` 处生成 `b <trampoline>` + 3 条 NOP 预留；`PPCRecompiler_makeRecompiledFunctionActive` 在更新跳转表时，若目标地址已有编译函数，则把调用方跳转补丁为目标入口（用 `ADR`/26 位 `b` 偏移需要 ±128MB 范围，见 2.9 的代码竞技场才能保证在同一范围；当前每函数独立 mmap 时只能用 `ldr 字面量 + br`，再省一条）；
  - 在被链接方 `PPCRecFunction_t` 里记录“被谁链接”（`linkedFrom` 列表），`PPCRecompiler_deleteFunction` 时反补丁为查表路径；
  - 返回边（`blr`）无法静态链接，但可以在 `MACRO_B_TO_REG` 后增加“单槽内联缓存”：把上次目标直接 `b` 到上次入口，失败再走表（V8/inline cache 思路，box64 的 `blocklink` 同样是单槽）。这是 **多目标间接跳转** 变 **单目标直跳**，预测器友好。
- **Android/SoC/GPU 无关性**：无关。
- **预期收益量级**：M-L（调用密集代码 5-15%）。
- **成本/风险**：中-高。补丁需要 I-cache 同步（`__builtin___clear_cache`）并且必须与失效路径互斥（现在 `makeRecompiledFunctionActive`/`invalidateRange` 都在 `recompilerSpinlock` 内，可复用）。
- **验证方式**：统计链接命中率（在生成代码里留可选计数），`simpleperf` 中 branch-misses；固定场景 FPS。

#### 2.7 `blr/bctr` 快路径精简（折叠范围检查）

- **问题**：每个间接跳转先做两次比较（`< 0x02000000` → null stub，`>= 0x10000000` → null stub，`BackendAArch64.cpp:978-983`）再做表查找和零检查（`1033-1040`）。这是 OE349j 为调试崩溃加的防护，对正常代码是每返回 4 条比较/分支 + 额外分支预测压力。
- **范围检查折叠**：`sub tmp, dst, #0x02000000` → `cmp tmp, #0x0E000000`，一次减法一次比较即可判断 `0x02000000 <= dst < 0x10000000` (无符号)，两条指令替代四条；再把 `cbz` 零表项检查合并进同一个 stub（零表项与越界都跳 `leaveRecompilerCode_unvisited`）。
- **参考项目与机制**：把两次边界比较折叠为一次无符号范围比较是 JIT 的常用 bounds-check 手法（V8 的跳转表范围检查、dynarmic 的 dispatch 都属此类；LLVM 的 range-check 合并也是同一思路）。
- **Android/SoC/GPU 无关性**：无。
- **预期收益量级**：S-M。
- **成本/风险**：低。
- **验证方式**：同 2.1。

#### 2.8 周期计数器寄存器化

- **问题**：每个基本块头 `ldr/sub/str` 三条访存更新 `hCPU->remainingCycles`（`BackendAArch64.cpp:1121-1129`，由 `PPCRecompilerImlGen.cpp:3204-3218` 为每个基本块插入一条 `MACRO_COUNT_CYCLES`）；回边检查再 `ldr` 一次（`889-896`）。一个只有 5 条宿主指令的小块，周期更新就占 3 条。
- **参考项目与机制**：Dolphin JIT 把 `downcount` 驻留在宿主寄存器中递减，只在块退出/异常路径写回；dynarmic 的 IR 把 cycle 计数当作普通寄存器值传递，由后端决定是否常驻。
- **AndWellU 适配方案**：前后端约定一个固定宿主 GPR（例如从 GPR 池里拿 `x23`，并在 `PPCRecompiler.cpp:385-391` 的物理寄存器池里跳过它）持有 `remainingCycles`：`enterRecompilerCode` 入口加载，`leaveRecompilerCode`/`MACRO_LEAVE`/`MACRO_HLE`/周期检查出口写回；`MACRO_COUNT_CYCLES` 变成 `sub x23, x23, #imm` 一条指令；周期检查变成 `tbz x23, #31`。注意 HLE 函数会直接修改 `hCPU->remainingCycles`（`PPCRecompiler_virtualHLE`，`BackendAArch64.cpp:901-942`），调用 HLE 前后必须同步寄存器与内存值。
- **Android/SoC/GPU 无关性**：无关。
- **预期收益量级**：S-M（小块密集的代码更明显）。
- **成本/风险**：中。寄存器分配器要少一个 GPR；所有出口路径必须同步，否则时间片失效。
- **验证方式**：固定场景 FPS；用调试属性统计“时间片提前/延后结束”的次数，与修改前一致。

#### 2.9 JIT 代码竞技场（单一连续代码区）+ 函数对齐 + 可回收

- **问题**：每个函数独立 `mmap(4KB)`，超过后 `growMemory` 重新 mmap + copy + munmap（`xbyak_aarch64_code_array.h:56-75,122-132`），再 `mprotect` 为 RX 并清 I-cache（`xbyak_aarch64_gen.h:802-805`）；生成的代码**从不释放**（`PPCRecompiler.cpp:689` `todo - free x86 code`；`PPCRecompiler_cleanupAArch64Code` 全仓库无调用者）。后果：编译高峰期大量 mmap/mprotect 系统调用和权限切换带来的 TLB 失效；代码在地址空间里碎片化，取指 I-cache/TLB 局部性差；长会话或频繁失效的游戏代码只增不减。
- **参考项目与机制**：V8 `CodeRange`：单一连续代码区，按页分配，热代码按 cache line 对齐；FEX `CodeBuffer`：预分配大块可执行内存 + 块分配器，满了整体重置；box64 按客体地址范围组织 `dynablock` 代码缓存并可在写保护时释放；dynarmic 用单一连续代码缓冲，耗尽时整体失效重建。
- **AndWellU 适配方案**：
  1. 用 `MemMapper` 预留 64-256MB 连续 `PROT_NONE` 区域，按需提交 RW→RX，实现 bump 分配器 + 按大小分级的空闲链表，函数按 64 字节对齐；
  2. 后端 `AArch64Allocator` 直接向竞技场分配（`Allocator::alloc/free` 接口已存在，`BackendAArch64.cpp:71-106`）；xbyak 用 `DontSetProtectRWE` 构造，权限由竞技场统一管理；
  3. `PPCRecompiler_deleteFunction` 真正调用释放，使失效重编译不再泄漏。
- **Android/SoC/GPU 无关性**：无关。
- **预期收益量级**：S-M（编译期开销、TLB/I-cache 局部性、长会话稳定性）。
- **成本/风险**：中。要与失效路径配合；注意当前“每函数一个映射”在某些内核上可能触及 `vm.max_map_count`（内核会合并相邻同属性匿名映射，但 mprotect 后不再合并）。
- **验证方式**：`/proc/<pid>/maps` 的 VMA 数量与可执行映射数量；`simpleperf` 中 `mmap/mprotect` 系统调用数；长时间运行 RSS 增长曲线。

#### 2.10 解释器分派：computed-goto 与操作数预解码

- **问题**：JIT 未覆盖的代码走 `PPCInterpreterSlim_executeInstruction` → `PPCInterpreterContainer<>::executeInstruction`，一条巨型 `switch ((opcode >> 26))`（`PPCInterpreterImpl.cpp:440-470`），每个字段都在解释时重新从 `hCPU` 取。OE336/OE333 的注释说明实际游戏中仍有热点循环长期留在解释器（JIT-miss），所以解释器速度不是无关项。
- **参考项目与机制**：V8 Ignition 的 `Dispatch()` 用 computed goto + `InterpreterDispatchTable`（每条字节码独立 handler，尾部 `Dispatch` 到下一条）；WAMR 的 fast interpreter（`WASM_ENABLE_FAST_INTERP`）把操作码和操作数**预解码**成连续槽位，执行时不再解析 LEB；box64/PPSSPP 的解释器也采用 label-as-value 的 threaded dispatch。
- **AndWellU 适配方案**：
  1. 把 `switch` 改为 `static const void* table[64]` 的 computed goto（Clang 支持 `&&label`），每个 primary opcode 一个 handler，结尾直接 goto 下一条；
  2. 进一步：预解码“主 opcode + 扩展 opcode + 寄存器号”为一级索引，把 `case 31` 等扩展 opcode 的二级 switch 变为一级查表；
  3. 先只改 `PPCItpCafeOSUsermode` 实例（HLE 模式），LLE 实例不动。
- **Android/SoC/GPU 无关性**：无关。
- **预期收益量级**：M（解释器占比高的游戏 10-20%；纯 JIT 游戏接近 0）。
- **成本/风险**：中。大函数改写，必须保证与原 switch 逐条对应；可用 `__DEBUG_OUTPUT_INSTRUCTION` 对照跑同一存档比对轨迹。
- **验证方式**：`jit_profile.txt` 的 attemptEnter/解释器占比；固定场景 FPS。

#### 2.11 调度锁快速路径：无可切换线程时跳过锁与纤程切换

- **问题**：每个时间片结束都 `__OSLockScheduler()` + `__OSThreadSwitchToNext()`（存上下文、选线程、主核必切 idle 纤程再切回），哪怕该核只有一个可运行线程（`coreinit_Thread.cpp:2064-2075,1889-1990`）。多核模式下 3 个宿主线程争用一把递归 pthread mutex。
- **参考项目与机制**：Yuzu 的 `Kernel::Scheduler` 按 core 维护状态并在 `SwitchContext` 前判断是否需要切换；Dolphin（单核模型）在时间片用尽时只在有中断/事件时才退出 JIT；共同点是“无事可切就不切”。
- **AndWellU 适配方案**：在 `__OSFiberThreadEntry` 进入 `__OSLockScheduler` 之前读一个**每核原子计数**（已有 `CounterSemaphore`，但它带 mutex，需换成纯原子计数或新增一个）；若该核就绪队列只有当前线程且主核没有待处理系统事件，直接 `__OSThreadStartTimeslice` 本线程继续，不进锁、不切纤程。主核因为有 `__OSCheckSystemEvents`，只在距离上次检查 < N µs 时走快速路径。
- **Android/SoC/GPU 无关性**：无关。
- **预期收益量级**：S-M（每核每时间片省一次锁 + 两次纤程切换，估计每次 0.5-2µs；时间片本身 50-200µs）。
- **成本/风险**：中-高。改变了调度事件（告警、中断）的检查时机，OE 系列历史表明时序敏感；需要游戏级回归测试。
- **验证方式**：`simpleperf` 中 `pthread_mutex_lock` 与 `jump_fcontext` 的样本占比；多款游戏的 30 分钟稳定性。

#### 2.12 Android 帧率提示与呈现节奏

- **问题**：没有向系统声明期望帧率（`Surface.setFrameRate` / `ANativeWindow_setFrameRate` 无命中）；在 90/120Hz 屏上，60fps 内容在 MAILBOX/FIFO 下的呈现节奏取决于合成器策略，可能出现不均匀间隔。呈现模式选择在 `SwapchainInfoVk.cpp:383-410`，已对 FIFO 的阻塞做过针对 Android 的回退。
- **参考项目与机制**：Dolphin Android 和 PPSSPP 都调用 `Surface.setFrameRate(60, FRAME_RATE_COMPATIBILITY_FIXED_SOURCE)`（或 NDK 等价接口）提示合成器；Yuzu 同理。这是 Android 11+ 的通用 API，告诉 SurfaceFlinger 以哪个刷新率倍数呈现。
- **AndWellU 适配方案**：在 `EmulationActivity` 拿到 Surface 后调用 `surface.setFrameRate(60f, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT)`；若启用 `VsyncDriver`，按驱动频率设置；在 `SurfaceHolder.Callback.surfaceChanged` 里重设。
- **Android/SoC/GPU 无关性**：API 与 SoC 无关；实际效果取决于合成器实现（厂商差异），所以要量化验证。
- **预期收益量级**：S（帧间隔方差下降，平均 FPS 不变）。
- **成本/风险**：低。
- **验证方式**：`dumpsys SurfaceFlinger --latency <layer>` 帧间隔的 p50/p95/p99 和直方图。

#### 2.13 音频缓冲与 AX 泵节奏

- **问题**：cubeb 流使用最小延迟（`CubebAPI.cpp:88-103`），AX 泵以 2.9/3ms 节奏在主核调度线程上混音（`ax_out.cpp:489-535`）。手机上 CPU 抖动大，最小延迟容易欠载（咔哒声）；而把块加大又能减少每秒混音/唤醒次数。
- **参考项目与机制**：Dolphin 的音频后端使用固定延迟 + “audio stretching”（按视频时钟微调音频速率）消除漂移；PPSSPP 的音频线程用可配置延迟并按帧时钟对齐。
- **AndWellU 适配方案**：
  1. 把 cubeb 请求延迟改为约 10-15ms（`cubeb_stream_init` 的 latency 参数，当前传的是 `cubeb_get_min_latency` 的结果）；
  2. AX 泵的 `kWaitDuration` 与音频块大小对齐，减少空闲唤醒；
  3. 不做速率拉伸（复杂度高），先只做延迟对齐。
- **Android/SoC/GPU 无关性**：无关。
- **预期收益量级**：S（听感稳定性、主核空闲唤醒减少；FPS 基本无关）。
- **成本/风险**：低-中。延迟增加会影响音画同步，需给设置项。
- **验证方式**：`FPSTrace` tag5 的音频帧节律；长时间运行的欠载计数（在 `data_cb` 中统计静音填充次数）。

#### 2.14 CR 字段驻留宿主标志寄存器（高成本）

- **问题**：`cmp + cset + strb` 写 CR 字节，分支再 `ldrb + tbz`（`BackendAArch64.cpp:854-882`，`PPCState.h:50`）。同一基本块内的比较+分支由寄存器分配器保留在寄存器里（`cjump` 直接 `tbz regBool`），所以主要损失在跨块使用 CR 以及 `mtcrf`/`mfcr`/`cror` 等。
- **参考项目与机制**：Dolphin ARM64 JIT 直接用宿主 NZCV 保存 CR0 比较，分支用 `b.cond`，`mtcr`/`mfcr` 用 lazy CR 处理；dynarmic 在 IR 中保留 `NZCV` 寄存器。
- **AndWellU 适配方案**：IML 增加一种“标志寄存器”类型，`compare + cjump` 合并为 `cmp` 后直接 `b.cond`；只对 BO 使用 CR0 且比较与分支在同一基本块的模式启用，其余 CR 字段仍走内存。
- **Android/SoC/GPU 无关性**：无关。
- **预期收益量级**：S-M。
- **成本/风险**：高。涉及 IML 类型系统与两个后端。
- **验证方式**：生成代码指令数统计（`DumpRecompilerFunctionsEnabled` 导出后 `objdump -d`）。

#### 2.15 小项汇总

- `PPCInterpreter_getCurrentInstance` 带 `TLS_WORKAROUND_NOINLINE`（`PPCInterpreterMain.cpp:31-39`），HLE 热路径每次多一次函数调用；可逐个确认 Clang 对 TLS 的优化在纤维切换下是否安全后再放开。
- `memory_isAddressRangeAccessible` 线性扫描全部 MMU 范围（`MMU.cpp:305-318`），若在 HLE 文件/内存热路径中被频繁调用，可加区间表或按首地址位索引；先用 simpleperf 确认是否有样本。
- `PPCRecompiler_makeRecompiledFunctionActive` 在自旋锁内按 4 字节遍历整个函数范围（`PPCRecompiler.cpp:468-473`），大函数会延长锁持有时间；可改为只重置 `entryAddresses` 中仍为 visited 的地址。

---

## 3. 不适用或高风险的想法

| 想法 | 为什么不适用/风险 | 来源 |
|---|---|---|
| 用块级 JIT（dynarmic/box64/FEX 式）替换现有函数级 JIT | 需要重写 IML 生成、寄存器分配、两个后端、失效机制；其收益（更好的跨块寄存器驻留）可用 2.6/2.8/2.14 渐进获得，整体风险极高 | dynarmic / FEX / box64 设计 |
| 基于 SIGSEGV 的 fastmem 慢路径（只映射已用页，缺页回退） | 当前已是平坦 4GB 映射 + EA==PA，没有翻译开销；信号恢复在 Android 上成本高且收益为零。真正未映射区域的访问现在是崩溃转储（`ExceptionHandler_posix.cpp:500-519`），改为 DSI 异常模拟是功能而非性能 | Dolphin fastmem / FEX page-table 路径 |
| 大页（`MAP_HUGETLB`/`MADV_HUGEPAGE`） | 普通应用无权限，且依赖内核/厂商配置，与“SoC 无关”目标冲突 | — |
| 线程绑核、`SCHED_FIFO`、提升 nice | 普通应用无权限；只能“降优先级”（见 2.4） | — |
| 把 AX 混音/系统事件搬出主核调度线程 | 混音直接读客体内存，与客体并发需要加锁；OE349o55 的注释已说明主核泵的节奏直接决定告警/音频延迟，多核时序敏感 | Cemu 设计 |
| 提高/降低 `ppcThreadQuantum`（45000） | 直接改变客体线程切换频率，多款游戏的竞争条件依赖此时序（OE 系列多次因调度改动引入回归） | `PPCScheduler.cpp:11` |
| 多线程并行 JIT 编译 | 单一自旋锁 + `RangeStore` 非并发安全，编译冲突处理复杂；收益只在编译期，可用 2.4 的优先级调整替代 | — |
| `-ffast-math` / 全局 `-O3` | 浮点语义（PS/FS 舍入、denormal）有精确性要求（`BackendAArch64.cpp:1393-1442` 专门处理 stfs 截断） | — |
| Vulkan 多队列/异步计算队列 | 队列数量与能力随 GPU 厂商变化，与“SoC/GPU 无关”目标冲突 | — |
| 异步 pipeline 编译 | 已存在（`VulkanPipelineCompiler.cpp` 的 `g_compiling_pipelines_async`） | — |

---

## 4. 推荐的验证/基准方法（Android 通用、可量化）

### 4.1 场景与流程

1. **固定场景**：同一存档、同一入口（现有 MH3G 启动命令），用 `adb shell input` 宏或应用内输入回放固定操作；冷启动（前 60s）与稳态（15 分钟后）分开记录。
2. **A/B 方式**：优先把每个优化做成 `debug.andwellu.*` 系统属性开关（仓库已有此模式），同一 APK 用 `setprop` 切换，避免换包差异。
3. **重复**：每组 ≥3 次，报告中位数与最小值；帧时间用 p50/p95/p99 而不是只看平均 FPS。

### 4.2 指标与采集工具

| 指标 | 工具 | 说明 |
|---|---|---|
| 平均 FPS / 1% low / 帧时间分布 | `dumpsys SurfaceFlinger --latency <layer>`（呈现时间戳）、应用内 `FPSTrace` | 直接反映用户体感，不只看平均值 |
| 每核 CPU 占用与热点 | NDK `simpleperf record -p <pid> -g --duration 30` + `report`；`simpleperf stat -e instructions,cycles,branch-misses,cache-misses` | 需要 debuggable 包；重点看 3 个 `OSSched` 线程、`LatteThread`、`PPCRecompiler` 的分布 |
| 调度与频率 | Perfetto trace（`sched`、`freq`、`thermal`、`power`） | 看是否被小核调度、是否降频、GPU 线程是否空转 |
| 功耗/温度 | `dumpsys batterystats`、`dumpsys thermalservice` | 验证 2.2 的省电效果与持续帧率 |
| JIT 行为 | `jit_profile.txt`（attemptEnter 采样、编译块数）、`DumpRecompilerFunctionsEnabled` 导出 + `objdump -d` | 评估 2.1/2.6/2.7/2.8 的生成代码质量：每条 PPC 指令平均宿主指令数、每次调用/返回的指令数 |
| GPU 时间 | 现有 `m_gpuTsQueryPool`（`VulkanRenderer.cpp:2282-2310`） | 判断 CPU-bound 还是 GPU-bound，决定优先级 |
| 音频 | `data_cb` 静音填充计数 + `FPSTrace` tag5 | 2.13 的欠载指标 |
| 内存/VMA | `/proc/<pid>/maps`、`/proc/<pid>/status` | 2.9 |

### 4.3 离线微基准

- 对导出的 JIT 函数做反汇编统计：每 PPC 指令的宿主指令数（整体与分 opcode）、`bl/blr` 边的宿主指令数、每函数的周期更新指令占比。这是 2.1/2.6/2.7/2.8 的直接证据，不需要真机。
- 对 `PPCInterpreterContainer` 做独立 benchmark（宿主上运行一段固定 PPC 指令序列），对比 computed-goto 前后。

---

## 5. 推荐路线（分阶段）

**阶段 0（基线，约 1 天）**：建立第 4 节的采集脚本（simpleperf、SurfaceFlinger latency、Perfetto、FPSTrace），固定场景并保存基线数据；确认 CPU-bound/GPU-bound 比例。

**阶段 1（低风险，1 周）**：2.1（探针改可选）+ 2.7（范围检查折叠）+ 2.2（GPU 线程退避等待）+ 2.4（后台线程降优先级、条件变量唤醒）+ 2.12（`setFrameRate`）。全部可属性开关 A/B。预期：CPU-bound 场景 M 级提升，GPU 线程空转消失。

**阶段 2（中等，1-2 周）**：2.3（时基去锁）+ 2.5（ThinLTO，随后 PGO）+ 2.13（音频延迟对齐）+ 2.15 小项。预期：M 级。

**阶段 3（JIT 结构，2-4 周）**：2.9（代码竞技场，为 2.6 铺路）→ 2.6（直接分支链接 + 返回边单槽内联缓存）→ 2.8（周期计数寄存器化）。预期：调用密集游戏 L 级。

**阶段 4（按需）**：2.10（解释器 computed-goto，仅当 attemptEnter 比例高）+ 2.11（调度锁快速路径，需广泛回归）+ 2.14（CR 驻留 NZCV）。

每阶段结束都用阶段 0 的基线重测，并以“同一 APK 属性开关 A/B”作为是否保留的依据。

