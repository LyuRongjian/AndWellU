# AndWellU Android 通用性能优化可行性分析报告

> 分析日期：2026-12-18（已纳入 Copilot 终稿，修订于 Copilot 完成 93 个步骤并完成源码行号校验之后）
> 代码基线：`main` @ `fdf04ae1`（`重构输入设置并完善硬解与横屏适配`），工作区代码未修改
> 分析性质：只读代码分析 + 外部模拟器/JIT 机制对照；未构建、未跑真机基准
> 约束：只采纳 **Android 通用、与 SoC / GPU 型号无关** 的方案；收益数字均为基于代码结构的待验证估计，不是实测结论

**参与分析：**

- **Qoder CN（GLM-5.4 高）**：只读分析，产出 `perf_ideas_qoder.md`
- **VS Code Copilot**：只读分析，产出 `perf_ideas_copilot.md`（终稿完成 93 个步骤，含源码行号、引用项目与文档结构校验）
- **MainAgent**：独立源码核对，并对两份建议做交叉校验、纠偏与优先级重排

---

## 0. 结论摘要

1. **性能仍有提升空间，但方向不是重写模拟器，也不是补一个“fastmem”。** 当前 AArch64 JIT 已使用 4 GiB 连续客体地址空间直接寻址（`memory_base + guestVA`），不需要软件 TLB；真正持续付费的开销集中在 **JIT 热路径常驻诊断代码、空闲忙等、全局锁和跨函数分发**。
2. **收益/成本比最高的第一项是关闭 JIT 热路径上的常驻 profiling 探针，并统一门控周期性诊断转储线程。** 每个跨函数 `b/bl/blr/bctr` 当前都无条件多出 6 条宿主指令读写一个三核共享计数器，并每 256 次进入带全局 mutex 的采样函数；同时 `PPCRecompilerProfile` 的转储线程实际每 10 秒无条件排序、写文件并输出大量 `Force` 日志（日志文字写的是 30 秒，与代码不符）。这部分是静态可确认的固定成本，改动小、可做成默认关闭的诊断开关。
3. **第二优先：消除或收敛空转与轮询。** GPU 命令线程在命令环为空时执行 `80 × pause + yield` 无限循环；JIT 编译线程每 10 ms 轮询一次队列；Vulkan 管线编译线程池在 Android 上没有降优先级（降优先级代码被 `#ifdef _WIN32` 包住）。这些在 CPU-bound 游戏里会与 3 个 PPC 线程抢核并转化为发热降频。
4. **已有可直接 A/B 的零代码实验：`debug.andwellu.inflight=1/2/3`。** 当前 `SwapBuffer` 默认等待上一帧 GPU 命令缓冲完成（in-flight 深度 1）；这个属性已经实现，可先测它对 CPU 发射与 GPU 执行重叠的影响，再决定是否改默认值或暴露设置项。
5. **中等成本、有明确价值的项目：** 间接跳转范围检查折叠、`PPCTimer` 全局自旋锁去锁、Vulkan 管线编译线程池预算、`uploadPages` 的 memcpy + hash 合并、Cubeb 输出队列 SPSC 环形缓冲、帧率提示与帧节奏追踪、构建 flags 核实（Release 已配置 IPO，Debug 为 `-O2`；不要直接照搬 PGO 收益数字）。
6. **架构级项目放到最后：** JIT 连续代码竞技场 + 真正释放失效代码 → 跨函数直链/返回边单槽内联缓存 → 周期计数器驻留宿主寄存器。它们需要共同满足失效安全、W^X 和多核并发约束，但也是调用密集游戏进一步收益 5–15% 的主要来源。
7. **解释器 computed-goto、CR0/NZCV 融合、调度锁快速路径** 只有在实际 profile 证明解释器占比高、CR 访存是热点、调度锁争用显著时才做；历史经验表明调度时序改动回归风险高。
8. **明确不做：** 用软件 TLB/softmmu 替换现有平坦映射；照搬 FEX/dynarmic/box64 的整体架构；绑核、`SCHED_FIFO`、大页、厂商扩展、按 SoC/GPU 分支；全局 `-ffast-math`；盲目加深 Vulkan 队列或关闭 fence。

---

## 1. 三方分析结果对比

### 1.1 三方分工与产物

| 来源 | 方法 | 主要产出 | 特点 |
|---|---|---|---|
| Qoder CN | 只读浏览仓库，按执行引擎、线程、GPU、音频、构建梳理 | `perf_ideas_qoder.md`：15 条想法 + 不适用清单 + 验证方法 + 分阶段路线 | 覆盖最广，补出了 `PPCTimer` 自旋锁、周期计数寄存器化、CR 状态、解释器 computed-goto、调度快速路径 |
| VS Code Copilot | 只读浏览仓库并查阅 V8、WAMR、FEX、Box64、Dynarmic、Dolphin、PPSSPP、Android 文档 | `perf_ideas_copilot.md`（终稿）：A–J 方案 + 不适用清单 + 验证门槛 + 路线 | 更强调先测量再改、Vulkan in-flight 现成开关、buffer cache 拷贝/哈希合并、Cubeb SPSC 队列、报告引用核对；终稿补充了 Box64/Box86 适用范围、Vulkan 分配器现状、snapshot 真实长度约束、Oboe 低延迟音频回调原则 |
| MainAgent | 独立读源码，逐条核对两份报告 | 本报告 | 补充“每 10 秒诊断转储线程”这一漏项；纠正范围检查作用路径、线程优先级平台差异、LTO 现状与微观架构论据 |

### 1.2 三方共识

- 现有 4 GiB 平坦地址映射 + AArch64 直接寻址是优势，**不应**引入软件 TLB/逐次页表查询。
- JIT 生成代码中的分支计数/采样探针是当前最明确的热路径固定开销。
- 跨函数分发依赖跳转表间接 `br`；直链/内联缓存有潜力，但必须同时设计失效与回收。
- GPU 命令线程空转、全局锁、10 ms 编译轮询、JIT 代码不复用，都是值得优先观测的对象。
- 帧节奏、音频、Vulkan 提交属于“降抖动/降延迟/长时稳定性”，不要和平均 FPS 吞吐混为一谈。
- 改动必须逐项 A/B，报告帧时间分布（p50/p95/p99）而不是只看平均 FPS。

### 1.3 主要差异与纠偏

| 议题 | Qoder 的说法 | Copilot 的说法 | MainAgent 核对结论 |
|---|---|---|---|
| 第一优先项 | JIT 热路径调用开销 + GPU 忙等 + 全局锁 | JIT 分支采样门控 + 现有 `inflight` A/B | **同意先门控 JIT 诊断代码**；并补上周期性 `ProfileDumpToFile` 线程与日志开销。GPU 忙等放第二梯队，因为改跨线程唤醒需谨慎验证时序 |
| 分支探针覆盖范围 | 视为调用/返回/间接跳转的主要开销 | 终稿明确提醒：采样只覆盖生成的 `MACRO_B_TO_REG`/`MACRO_BL`/`MACRO_B_FAR`，不代表所有 PPC 分支，是否为全帧主要开销必须实测 | 同意 Copilot 的限定：探针的固定指令成本可以静态确认，但全帧收益取决于调用密度和热点分布，A1 仍值得先做门控与 A/B，不应先验宣称是大瓶颈 |
| “每次调用/返回 12–16 条宿主指令” | 统一按 12–16 条估算 | 未给具体条数 | 需要区分路径：`bl` 大约 6 条探针 + LR 写回 + 查表/`br`；`blr` 返回走快速路径，**不做**范围检查；只有 `param2 != 0` 的函数指针调用才付范围检查。Qoder 的“范围检查折叠省 4 条”只作用于这条子路径，收益不要高估 |
| 诊断转储周期 | 提到 30 秒转储线程 | 未单独展开 | 代码是 `100 × sleep(100ms)`，**实际每 10 秒**无条件转储，日志却写 30 秒。转储包含拷贝/排序 map、追加文件、`LogType::Force` 日志，以及最多 40 条客体线程状态打印；日志的 `Force` 级别不受 `cemuLog_spam()` 完全抑制，应整体门控 |
| `PPCTimer` 自旋锁 | 重点提出，引用注释中 10.84% 的样本占比 | 未提及 | 源码确实每次取全局 `FSpinlock`；注释里的 10.84% 是此前诊断样本，且之后已经用 Q32 乘法替换了除法，**当前剩余占比需重测**。无锁仿射时基方案可行，但必须保持单调性和余数累计语义 |
| 构建优化 | Debug `-O2` 无 LTO，PGO 预期 5–15% | 未展开构建 | `defaultConfig` 对所有变体注入 `-O2`；根 `CMakeLists.txt:40-41` 又对 Release/RelWithDebInfo 打开 IPO。两者叠加后的最终优化级别需以 `compile_commands.json` 核实；不能笼统认定 Release 没有 LTO，也不能直接承诺 PGO 幅度 |
| Vulkan | 已存在异步管线编译，建议帧率提示、音频延迟调大 | 发现 `inflight` 默认 1、管线编译线程池最多 8 线程、buffer cache 拷贝/哈希合并、Cubeb SPSC 队列 | 核对代码均属实：`debug.andwellu.inflight` 已在 `VulkanRenderer.cpp:3333-3351` 实现；管线线程池在 `VulkanPipelineCompiler.cpp:1166-1176` 最多 8 线程，且降优先级代码仅在 `_WIN32` 下生效；`uploadPages` 的 TODO 在 `LatteBufferCache.cpp:1282` |
| 微观架构论据 | 提到栈操作干扰返回栈缓冲器、分支预测器历史 | 更强调 CPU/GPU 平衡与微基准 | 返回栈缓冲器属于具体 CPU 微架构效应，且不同 ARM 核差异大；不把它作为“Android 通用”方案的核心理由。用**生成指令数、共享缓存行争用、锁竞争**作为可移植论据 |
| 解释器与调度 | 建议 computed-goto、调度锁快速路径等 | 强调先测量、谨慎改时序 | 列为条件项：只有 profile 证明解释器长期热点或调度锁显著，才投入；否则先做低风险项 |

### 1.4 三方给出的“最优方法”差异

- **Qoder 的最优路线**：先去掉探针/忙等/范围检查 → 再做时基、构建、音频 → 代码竞技场 → 直链/内联缓存 → 周期计数寄存器化 → 最后按需改解释器/调度/CR。
- **Copilot 的最优路线**：先建立干净基线 → JIT 采样门控与 `inflight` A/B → 按 profile 选择直链或 buffer cache → 做长时稳定性与调度等待 → 最后整合帧节奏。
- **本报告采用**：保留 Qoder 的“先 JIT 热路径清理、后结构升级”主线，吸收 Copilot 的“先做零代码开关 A/B、先看瓶颈再改”原则，并把 MainAgent 发现的 **每 10 秒诊断转储** 并入 P0。暂不把帧节奏当成性能提升项，而是作为独立的抖动/延迟优化。

---

## 2. 外部项目可借鉴机制与边界

| 参考项目 | 成熟机制 | 可迁移到 AndWellU 的部分 | 不宜照搬的部分 |
|---|---|---|---|
| Chromium / V8 | 分层执行（Ignition → Sparkplug → Maglev → TurboFan）、反馈驱动编译、inline cache、事件驱动任务队列、W^X 代码区管理 | JIT worker 事件唤醒；返回边单槽 inline cache；代码竞技场与回收；诊断采样只在开启时付费 | 不需要为 PPC→AArch64 引入多级 JIT；当前 xbyak_aarch64 生成器不是主要瓶颈 |
| WAMR | 解释器预解码 + computed-goto；Fast JIT 与 LLVM JIT 分层 | 解释器占比高时做 computed-goto/预解码；轻量 JIT 思路 | 不宜再引入第二套 JIT 或重写解释器为多级 tiering，收益不抵成本 |
| FEX-emu | 自定义 IR、自研 AArch64 emitter、代码缓存管理、block linking、静态寄存器分配 | 跨函数直链设计；代码缓存预算/回收；热点分级 | 当前已有 IML + xbyak_aarch64 后端，不需要替换 emitter；FEX 的 x86 前端模型不适用 |
| Box86 / Box64 | DynaRec 多遍优化、FLAGS 归约、内部跳转直接链接、SMC 保护/校验 | 本仓库 Android ARM64 只对应 Box64，参考其 DynaRec/DynaCache/CALL-RET 机制：跳转直链必须配套 `invalidateRange` 和反向断链；可研究比较/分支局部融合 | 不照搬 Box86 的 32 位 x86 host 资料或 Box64 无 IR 四遍 DynaRec 整体架构；x86 标志位模型与 PowerPC CR 不同 |
| dynarmic | block cache、block linking optimization、fastmem/address space、IR 保留 NZCV | block linking 的失效思路；CR0 比较+分支融合的远期候选 | 其 TLB/信号 fastmem 模型在 AndWellU 已有的 4 GiB 平坦映射上加开销，不采用 |
| Dolphin / PPSSPP | JIT downcount 放宿主寄存器、JitBlockCache 链接、管线缓存、Android 帧节奏 | 周期计数寄存器化；生成代码反汇编统计；Android 帧率提示与延迟分析 | 单核/不同 CPU 前端细节不能直接移植；帧节奏优化不承诺平均 FPS |
| Android 平台接口 | Perfetto、simpleperf、SurfaceFlinger latency、`Surface.setFrameRate`、futex/condvar | 统一测量工具；`setFrameRate` 需按 API 级别做版本保护（minSdk 28，该接口 API 30+） | 不按 SoC/GPU 写白名单；不依赖厂商调度扩展；不假设所有设备的合成器实现一致 |

---

## 3. 关键代码事实（证据）

### 3.1 JIT 热路径

- **跨函数分支探针**：`BackendAArch64.cpp:950-964`（`MACRO_B_TO_REG`）、`1052-1066`（`MACRO_BL`）、`1082-1096`（`MACRO_B_FAR`）三处无条件生成 `ldr/add/str` 更新共享 `profBranchCount`，再 `and 0xFF` + `cbnz`，每 256 次进入采样 thunk。`PPCRecompiler.h:131` 中该字段是单个 `uint64`，生成代码用 32 位寄存器读写；三核并发写入同一缓存行，既是统计竞态也是缓存行乒乓。代码注释多处写 1/4096，实际掩码是 `0xFF`（1/256）。该采样只覆盖这三条生成宏，不等于所有 PPC 分支，是否是全帧主要瓶颈必须实测。
- **诊断转储线程**：`PPCRecompilerProfile.cpp:58-70` 在初始化时无条件启动，循环 `100 × 100ms` 后调用 `ProfileDumpToFile(false)`，即 **10 秒一次**；`171` 行之后的实现会加锁拷贝并排序 map、追加 `jit_profile.txt`、输出 `[ProfDump]` 等 `Force` 日志，还调用 `oe349o27_DumpThreadsAndCounters()`（遍历活跃线程队列并打印最多 40 条线程状态）等诊断函数。`debug.andwellu.pcsample` 只控制额外的 block 时长探针（`BackendAArch64.cpp:918-936`），**没有关闭分支探针与 10 秒转储**。
- **跳转表分发与范围检查**：`MACRO_B_TO_REG` 在 `944-1043`；`param2 != 0` 的间接跳转路径在 `969-1023` 做两次范围比较（`0x02000000 <= dst < 0x10000000`）与零表项检查；`BCLR`（`blr`）返回路径传 `param2 == 0`，已跳过范围检查。`MACRO_BL`/`MACRO_B_FAR` 在 `1067-1076`、`1097-1104` 查 `ppcRecompilerDirectJumpTable`（覆盖 `0x00000000..0x10000000`，按 4 MB 块惰性提交表项；`PPCRecompiler.cpp:568-588`）。函数内部基本块之间的直接跳转由同一 `CodeGenerator` 生成，不是所有跳转都查表；跨函数边才走跳转表。
- **周期扣减**：每个基本块开头 `MACRO_COUNT_CYCLES` 生成 `ldr/sub/str` 更新 `hCPU->remainingCycles`（`BackendAArch64.cpp:1121-1129`，由 `PPCRecompilerImlGen.cpp:3204-3218` 插入）；回边条件检查在 `BackendAArch64.cpp:889-896`。
- **代码生成与生命周期**：每个函数独立 `CodeGenerator(..., AutoGrow, allocator)`（`BackendAArch64.cpp:335-338`），超出初始容量时重新映射增长，生成后 `mprotect` 为可执行并清 I-cache（`BackendAArch64.cpp:1898-1904`）；`PPCRecompiler_deleteFunction` 里保留 `todo - free x86 code`（`PPCRecompiler.cpp:673-690`），失效路径 `PPCRecompiler_invalidateRange` 在 `692-712`。编译 worker 在 `PPCRecompiler.cpp:516-557` 先 `sleep_for(10ms)` 再排空队列。
- **客体内存**：`MMU.cpp:184,320` 与 `BackendAArch64.cpp:1191-1303` 使用平坦 4 GiB 映射 + `UXTW` 直接访存，无 TLB、无慢路径回退；本报告不把“新增 fastmem”列为优化项。

### 3.2 线程、锁与等待

- **GPU 命令线程空转**：`LatteCommandProcessor.cpp:216-246`，命令环为空时先执行 80 次 `_mm_pause()`，再检查一次，然后调用 `LatteThread_HandleOSScreen()`、`LatteTiming_HandleTimedVsync()`、`LatteAsyncCommands_checkAndExecute()`，最后 `std::this_thread::yield()` 并重新循环。只要没有命令，它就持续占一个可运行线程。
- **时基全局自旋锁**：`PPCTimer.cpp:147-188` 每次调用 `PPCTimer_getFromRDTSC()` 都持有全局 `FSpinlock sTimerSpinlock`；`124-131` 的注释提到 OSGetTime 每核约 1.2 万次/秒，以及此前定位到除法库函数的 10.84% 样本。除法已被 Q32 乘法替换，但锁仍在。
- **调度器**：多核模式使用 3 个宿主 `OSSched[core=N]` 线程 + boost fcontext 纤程；时间片切换经过全局递归调度锁，量子为 45000 条客体指令（`PPCScheduler.cpp:11`、`coreinit_Thread.cpp` 的 `__OSFiberThreadEntry`/上下文切换段）。空闲等待已有部分 semaphore 与有界等待优化；是否继续动锁必须以实际采样为准。
- **Vulkan 命令缓冲**：`VulkanRenderer.cpp:2332-2347` 的 `WaitForNextFinishedCommandBuffer()` 用无限等待 fence 等最旧命令缓冲；`3310-3361` 的 `SwapBuffer()` 默认 `inflight=1`，即等待上一帧命令缓冲完成，同时提供 `debug.andwellu.inflight`（1..8）。
- **Vulkan 管线编译线程池**：`VulkanPipelineCompiler.cpp:1139-1178`，线程数为 `2 + (coreCount - 3)`，上限 8；队列等待本身用条件变量（`ConcurrentQueue.h` 的 `pop()`），不会忙等，但 Android 上线程全部是默认优先级——降优先级代码只在 `#ifdef _WIN32` 下存在。

### 3.3 内存带宽、音频、帧节奏与构建

- **Buffer cache 上传**：`LatteBufferCache.cpp:1271-1291` 的 `uploadPages()` 先把 1 KiB 对齐页 memcpy 到 `s_pageUploadBuffer`，再遍历同一缓冲区逐页 `hashPage()`，随后上传；注释第 1282 行已写 `todo - improve performance by merging memcpy + hashPage()`。已有 `performanceMonitor.dcSubStageNs[7]`、`wyUpSite` 等计数器可用于判断占比。
- **音频**：`CubebAPI.cpp:88-103` 使用 `cubeb_get_min_latency` 结果与 `kBlockCount=24`；Copilot 核对到 callback 与生产端共享 mutex + vector，消费后从头部 `erase` 会移动剩余样本；AX 混音在主核调度线程的 idle 泵中按约 3 ms 节奏运行（`ax_out.cpp:487-562`）。
- **帧节奏**：`LatteTiming.cpp:94-112` 默认走 free-running pacer，Choreographer 显示锁定驱动由 `debug.andwellu.vsyncdriver=1` 开启；`EmulationActivity.kt:214-245` 当前没有把 `frameTimeNanos` 传入 native，也没有调用 `Surface.setFrameRate`（需 API 30+ 版本保护）。这部分是抖动/延迟与显示节奏问题，不应计入平均 FPS。
- **构建配置**：`app/build.gradle.kts:45-50` 为 `compileSdk 36 / minSdk 28 / targetSdk 35`；`defaultConfig` 注入 `-DCEMU_CXX_FLAGS=-O2`、`-DCEMU_NO_DEBUG_ASSERT=ON`、`ANDROID_STL=c++_shared`、仅 `arm64-v8a`；根 `CMakeLists.txt:40-41` 已对 Release/RelWithDebInfo 设置 `CMAKE_INTERPROCEDURAL_OPTIMIZATION ON`。最终优化级别取决于实际构建变体与 flags 追加顺序，需以 `compile_commands.json` 核实。

---

## 4. 候选优化可行性评估

> 收益量级：S = 大致 0–2%，M = 2–5%，L = 5–15%，均指对应热点路径或全帧的**待实测估计**；全帧收益会随 GPU-bound / CPU-bound 与热降频显著变化。

### 4.1 P0（低风险、先做）

| 编号 | 优化项 | 代码落点 | 参考机制 | 预期收益 | 风险/成本 | 建议 |
|---|---|---|---|---|---|---|
| **A1** | **JIT 诊断全链路默认关闭**：编译期门控分支探针；门控 `ProfileDumpThreadFunc`、10 秒转储、`OnAttemptEnter` 统计与热路径诊断计数；保留显式开关；启用时改用每核分行/无锁计数 | `BackendAArch64.cpp:950-964,1052-1066,1082-1096`；`PPCRecompilerProfile.cpp:35-70,97-197`；`PPCRecompilerProfile_InitInstanceData` | V8 只在需要时做反馈/诊断；发行版不挂默认统计；Chromium 将诊断与热路径隔离 | 每个跨函数分支稳定少 6 条宿主指令；消除共享计数器 RMW/缓存行争用；消除每 10 秒排序/写文件与大量 `Force` 日志。探针只覆盖生成宏而非所有 PPC 分支，CPU-bound 全帧约 0–5%（调用密集场景概率更高），必须 A/B 实测 | 低；统计文件默认不再产出，需在诊断模式保留 | **第一优先，默认关闭，属性可开；先测再定默认行为** |
| **A2** | **现有 `debug.andwellu.inflight=1/2/3` A/B** | `VulkanRenderer.cpp:3310-3361`（`WaitCommandBufferFinished`） | Dolphin/PPSSPP 分离提交、节奏与缓存生命周期；Android Frame Pacing 按显示时序管理队列 | 若 CPU 发射被 GPU 完成等待卡住，吞吐可改善 0–20%（待测）；GPU-bound 时接近 0%，延迟可能增加 1–2 帧 | 零代码；中高语义风险，只做实验后再决定默认值 | **零代码快速实验，不直接改默认值** |
| **A3** | **折叠 `param2 != 0` 间接跳转范围检查** | `BackendAArch64.cpp:969-1023` | dynarmic / V8 的无符号范围比较 | 仅在函数指针调用等 `param2 != 0` 路径少 2–3 条比较/分支；全帧 S 级 | 低；必须保留 OE349j 的 null-call 语义与 `blr` 快路径 | **A1 后做，配套回归** |
| **A4** | **JIT 编译 worker 事件驱动 + 降优先级** | `PPCRecompiler.cpp:516-557`；`PPCRecompilerProfile.cpp:58-70` | V8 后台编译线程低优先级；WAMR/FEX 编译与执行分层 | 减少首次进入新区域与热循环的 0–10 ms 编译延迟；平均 FPS 0–3%，主要是冷启动/卡顿改善 | 低；条件变量谓词、关闭与失效并发需处理 | **Phase 1 内做** |

### 4.2 P1（中等成本、按测量结果推进）

| 编号 | 优化项 | 代码落点 | 参考机制 | 预期收益 | 风险/成本 | 建议 |
|---|---|---|---|---|---|---|
| **B1** | **GPU 命令线程空闲等待：短暂自旋 → 有界 futex/条件变量等待，写入端唤醒** | `LatteCommandProcessor.cpp:216-246`；`TCL.cpp` 写端 | Dolphin/Yuzu 的 CommandProcessor 空闲 Wait；Chromium “先短自旋，再 futex 阻塞” | CPU-bound 时释放一个空转核，减少发热降频；持续帧率/功耗收益 M，平均瞬时 FPS 可能 S–M | 中；必须保留 OSScreen、定时 vsync、异步命令的截止时间检查，防止漏唤醒/延迟上升；需属性开关 | **Phase 2 首项，A/B 验证 GPU 延迟** |
| **B2** | **`PPCTimer` 去全局自旋锁：基准快照 + 无锁仿射换算** | `PPCTimer.cpp:147-188` | Linux timekeeping 的基准 + 乘数仿射；Chromium/V8 的单调时钟读取 | 每核约 1.2 万次/秒的锁竞争消失；多核时基读取 S–M | 中；需保证单调、余数累计与 shift factor 更新原子发布；写单元测试对比旧实现 | **Phase 2 做** |
| **B3** | **Vulkan 管线编译线程池预算与 Android 降优先级** | `VulkanPipelineCompiler.cpp:1139-1178`、`CompileThreadPool_Start` | V8 后台优化与前台执行隔离；Dolphin/PPSSPP shader/JIT cache | 冷启动/首次场景 hitch 减少；稳态平均 FPS 0–2% | 低–中；线程数降低可能延长冷缓存编译；需测 stable cache 命中与漏绘计数 | **Phase 2，先加指标再调线程数** |
| **B4** | **`uploadPages` 合并 copy + hash 单遍处理** | `LatteBufferCache.cpp:1271-1291`（TODO `1282`）；`WyAttribSnapshotCache.inl:370,425` | 数据局部性/单遍流式处理；WAMR/Dynarmic 对快路径保护条件的显式保留 | 上传密集场景的 buffer-cache CPU 子阶段 2–10%，全帧 0–5% | 中；hash 必须逐字节一致；`WyBindFromSnapshot()` 以 `max(snapshot size, lookupRangeSize)` 预留，但上传必须只发每页捕获的真实字节、不能带对齐 padding | **Phase 2，仅当 `dcSubStageNs` 显示上传占比高** |
| **B5** | **Cubeb 输出队列改预分配 SPSC 环形缓冲；延迟可配置** | `CubebAPI.cpp:41,51,94,129`；`ax_out.cpp:487-562` | 实时音频无锁 SPSC；Android Oboe 低延迟音频指南要求 callback 避免 mutex、分配等阻塞操作 | callback 锁等待/尾部延迟下降，欠载减少；整体 CPU 0–2% | 中；先确认单生产者；保持声道/帧对齐、溢出与静音语义 | **Phase 2，仅当 callback/underrun 数据支持** |
| **B6** | **Android 帧率提示 + 传递 Choreographer 时间戳** | `EmulationActivity.kt:214-245`；`LatteTiming.cpp:94-112` | Android Frame Pacing/Swappy；Dolphin/PPSSPP `setFrameRate` | 平均 FPS 约 0%；降低帧间隔方差/漏帧，改善 p95 节奏 | 低（API 30+ 版本保护）；合成器效果因设备而异 | **Phase 2 的节奏专项，不计入吞吐** |
| **B7** | **核实并统一构建优化 flags：Release `-O3`/IPO/ThinLTO、PGO（条件）** | `app/build.gradle.kts:108-132`；`CMakeLists.txt:40-41`；`compile_commands.json` | Chromium/V8 官方构建默认 ThinLTO + PGO | 可能 M 级全帧（LTO/PGO 叠加视实际构建类型）；若 Release 已有 IPO 则增量更小 | 中；链接时间、PGO profile 维护成本；不能污染语义优化 | **Phase 2 早期先核实 flags，再决定是否投入 PGO** |

### 4.3 P2（结构级，收益更依赖热点，风险中高）

| 编号 | 优化项 | 代码落点 | 参考机制 | 预期收益 | 风险/成本 | 建议 |
|---|---|---|---|---|---|---|
| **C1** | **JIT 连续代码竞技场 + 失效代码真正回收** | `BackendAArch64.cpp:335-338,1898-1904`；`PPCRecompiler.cpp:673-712`；xbyak 分配器 | V8 CodeRange；FEX/WAMR 代码缓存；dynarmic 连续块缓冲；box64 dynacache | 减少每函数 `mmap/mprotect/grow` 与 I-cache/TLB 碎片；长会话 executable PSS 有界；稳态 FPS 0–2%，并为 C2 铺路 | 中–高；Android 10+ W^X 约束，双映射或分页权限管理复杂；回收必须确保所有核不再执行旧块（epoch/quiescence） | **Phase 3 第一项** |
| **C2** | **跨函数直跳链接 + 返回边单槽内联缓存** | `BackendAArch64.cpp:944-1106`；`PPCRecompiler_makeRecompiledFunctionActive`；`invalidateRange` | FEX BlockLinking；box64 直接链接；dynarmic BlockLinking；Dolphin `LinkBlock`；V8 inline cache | 调用/分发密集场景 PPC 核心时间 3–15%；必须在 C1 的统一近地址代码区内才可用 26 位直跳 | 高；失效时反向断链、SMC、多核并发、重编译都必须正确；错误 stale link 会跳入失效代码 | **Phase 3，先做热点采样与反向链接账本** |
| **C3** | **周期计数器驻留宿主寄存器** | `BackendAArch64.cpp:1121-1129,889-896`；`PPCRecompiler.cpp:384-396` | Dolphin JIT downcount；dynarmic 寄存器化循环计数 | 每个基本块 `ldr/sub/str` 3 条变 1 条 `sub`；小块密集代码 S–M | 中；从 GPR 池让出 1 个寄存器（如 x23）可能增加溢出；HLE/离开路径必须同步回内存 | **Phase 3，与 C1/C2 独立 A/B** |

### 4.4 条件项（按 profile 触发）

| 编号 | 条件项 | 触发条件 | 预期收益 | 风险 |
|---|---|---|---|---|
| **D1** | 解释器 computed-goto + 预解码 | `attemptEnter`/采样显示解释器长期占用高（JIT-miss 热点多） | 解释器占比高的场景 M 级 | 中；需逐 opcode 对照验证 |
| **D2** | CR0 比较 + 分支融合 / NZCV 驻留 | 反汇编统计显示 CR 读写占生成指令比例高 | S–M | 高；涉及 IML 类型/两后端与 `mtcrf/mfcr` 语义 |
| **D3** | 调度锁快速路径（无可切线程时跳过锁与纤程切换） | Perfetto/simpleperf 证实 `pthread_mutex_lock` 与 `jump_fcontext` 样本显著 | S–M | 高；可能改变告警/调度时序，需多游戏长时回归 |

---

## 5. 推荐的最优路线

### 阶段 0：干净基线（约 0.5–1 天）

1. 固定同一 APK、同一存档、同一画面设置，区分：
   - CPU-bound 场景（低分辨率/简单场景，GPU 不是瓶颈）
   - GPU-bound 场景（固定分辨率重绘场景）
   - 冷启动 0–60 秒与热稳态 15 分钟
2. 测量前关闭所有诊断探针；记录：
   - 帧时间 p50/p95/p99、呈现间隔直方图（`SurfaceFlinger --latency` 或现有 `FPSTrace`）
   - `simpleperf` 每线程 CPU、指令数、cycles、branch-misses、`pthread_mutex_lock`/`jump_fcontext` 样本
   - Perfetto 的 `OSSched[core=*]`、`PPCRecompiler`、`LatteThread`、`compilePl`、Cubeb callback 运行/阻塞状态
   - 现有 `performanceMonitor` 的 GPU timestamp、`gpuTime_idleTime`、`dcSubStageNs[6..7]`、`wyUpSite`
   - 进程 PSS/RSS、可执行匿名映射数、VMA 数量、音频 underrun/zero-fill
3. 每组至少 3 次，报告中位数与最差值，预热温度/频率后再比较。

### 阶段 1：低风险快速收益（约 3–5 天）

按顺序做且每次独立 A/B：

1. **A1 诊断全链路门控**（最高优先）
   - 增加默认关闭的启动级属性（例如 `debug.andwellu.perfprofile`），在生成函数时决定是否发出探针，不在生成代码里加运行时 `if`。
   - 关闭时：不生成 `profBranchCount` 的 `ldr/add/str` 与 thunk；不启动转储线程；不执行 `OnAttemptEnter` 原子自增与周期性 `Force` 日志；`debug.andwellu.pcsample` 仍独立控制 block 时长探针。
   - 开启时：每核独立计数器/缓存行，或固定桶无锁统计；转储周期显式配置并修正日志中的 10 秒/30 秒不一致。
   - **验收：** 反汇编确认普通函数不含 `profBranchCount` 访问；采样中采样 thunk 占比归零；默认不生成 `jit_profile.txt` 写入；存档/多核正确性不变。
2. **A2 现有 `inflight` 实验**：`setprop debug.andwellu.inflight 1/2/3`，比较 CPU 发射等待、p95/p99、触控到显示延迟；只在 CPU-bound 且 p95 改善、延迟可接受时考虑改默认值或暴露设置。
3. **A3 范围检查折叠**：仅在 `param2 != 0` 路径合并不越界检查与零表项检查；为 OE349j 的 null-call/截断函数指针用例补回归。
4. **A4 JIT worker 唤醒与降优先级**：条件变量立即入队/退出，Android 上用 `setpriority(PRIO_PROCESS, gettid(), 10)` 一类**仅降低**优先级的通用接口；保留定时兜底以处理失效队列。

**阶段 1 预期：** 若游戏 CPU-bound 且函数调用密集，A1 是最确定的一项；A2 不保证收益但能快速确定是否受 GPU 同步限制。没有实测改善的开关不设为默认。

### 阶段 2：同步等待、内存与平台配置（约 1–2 周）

优先顺序：

1. **B1 GPU 命令线程退避等待**：保留短自旋，随后用有界 futex/条件变量等待；写入端发布后唤醒；超时必须仍能周期性执行 `HandleOSScreen`、定时 vsync、异步命令。先用属性开关，比较 GPU 空闲 CPU%、命令到达延迟、`FPSTrace`、帧时间与热稳态帧率。
2. **B2 `PPCTimer` 无锁化**：用单调计数器基准快照 + 仿射换算替代全局自旋锁；以原子发布/版本号保护系数更新，保留余数累计；写对比测试后再替换。
3. **B7 构建 flags 核实**：确认当前实际构建变体与最终 `-O2/-O3`、IPO/LTO 状态；Release 若已带 IPO，先测 `-O3`/ThinLTO 与 PGO 的真实增益，不把 Debug 的 `-O2` 当成发行版基线。
4. 按数据决定是否做 **B3/B4/B5/B6**：
   - B3 管线线程池：先记录 cold/warm compile p95、漏绘、CPU 占比，再降低线程数/降优先级。
   - B4 buffer cache：先看 `dcSubStageNs[6..7]` 是否值得单遍 copy+hash。
   - B5 音频：先测 callback p99、锁等待与 underrun；确认单生产者后换 SPSC ring。
   - B6 帧节奏：独立专项，传 Choreographer 时间戳、按 API 级别调用 `Surface.setFrameRate`；只按抖动/延迟验收。

### 阶段 3：JIT 结构升级（约 2–4 周，需前两阶段证明 CPU JIT 仍是主瓶颈）

1. **C1 代码竞技场与回收**：预留连续代码区、按页提交 RX；遵守 W^X（Android 10+ 的 RW/RX 双映射或分页权限策略）；实现安全回收（先统计 code bytes 增长，再引入 epoch/quiescence，不能直接 LRU free）。
2. **C2 直链 + 返回边单槽内联缓存**：在 C1 保证近地址范围与统一分配后，为热点 `bl/b` 做可回滚直链，为多目标 `blr` 做单槽缓存；所有链接登记到目标函数并在 `invalidateRange` 时反向失效。
3. **C3 周期计数寄存器化**：与 C1/C2 独立开关 A/B；确认寄存器分配器溢出率没有抵消收益，HLE/离开路径同步正确。

### 阶段 4：按 profile 触发的条件项

仅当阶段 0–3 的遥测证明对应瓶颈仍显著时，依次评估 D1 解释器分派、D2 CR/NZCV、D3 调度锁快速路径；每项独立提交、独立开关、覆盖多款游戏与 30 分钟以上稳定性回归。

---

## 6. 验证与验收方案

### 6.1 指标与工具（Android 通用）

| 目标 | 指标 | 工具/来源 | 验收参考 |
|---|---|---|---|
| 吞吐 | 平均 FPS、p50/p95/p99 帧时间、1% low | `dumpsys SurfaceFlinger --latency <layer>`、应用内 `FPSTrace` | 吞吐项以 p95 帧时间改善 ≥5% 且 p99 不退化且无正确性回归为候选门槛；实际门槛测前确定 |
| PPC JIT CPU | 每线程 cycles/instructions、`profBranchCount` 相关采样 | `simpleperf stat` / `simpleperf record -p <pid> -g` | 取消探针后采样 thunk 归零；PPC 线程 cycles 下降 |
| 调度/等待 | Running/Runnable/Blocked、锁等待、唤醒数、GPU idle 占比 | Perfetto + `performanceMonitor.gpuTime_idleTime` | GPU 空转 CPU% 明显下降，命令延迟与帧节奏不退化 |
| 编译/hitch | JIT queue wait/compile p95、pipeline compile p95、漏绘计数 | 应用内计数、现有 `wySkPipe`/`wyK1N` | hitch 减少，无新增漏绘 |
| 音频 | callback p50/p99/max、锁等待、underrun、zero-fill、drop | `CubebAPI` 计数、`FPSTrace` tag5 | underrun 不增加，延迟不退化 |
| 内存/代码缓存 | PSS/RSS、可执行匿名映射、compiled bytes、invalidate/recompile 次数 | `/proc/<pid>/maps`、`/proc/<pid>/status`、应用内计数 | 长时运行增长有界；VMA 数不持续增长 |
| 生成代码质量 | 每条 PPC 指令平均宿主指令数；跨函数调用/返回宿主指令数；周期更新占比 | 导出反汇编 + `objdump -d`（离线即可） | A1 后分支探针为 0；C2/C3 的指令数下降可量化 |

### 6.2 测量注意事项

- 测量性能时不要把 profiler 打开；带 profiler 的数据只用于定位，不用于宣称收益。
- 同一 APK、同一属性开关做 A/B，避免换包引入差异；代码生成类属性通常需要重启进程生效。
- 避免只报平均 FPS：移动端的热降频、编译 hitch、呈现抖动、音频欠载和额外帧延迟都会藏在平均值里。
- 跨设备只比较同一设备内前后相对变化；不要拿某台设备的绝对毫秒数当通用结论。
- 新机制优先挂在现有 `debug.andwellu.*` 风格开关下，保留一键回退默认路径。

---

## 7. 不适用或高风险做法

- **新增软件 TLB/逐次页表翻译或信号 fastmem 慢路径**：现有 HLE 主路径已经是平坦 4 GiB 映射 + `memory_base + guestVA` 直接访问；引入 TLB 只会增加 JIT 访存指令，信号恢复也不适合作为主路径。
- **整体替换为块级 JIT（dynarmic/box64/FEX 风格）**：需要重写 IML 生成、寄存器分配、后端与失效机制；应通过 C1/C2/C3 渐进获得收益，而不是重写整个执行引擎。
- **泛泛建议“换 Vulkan 分配器”**：仓库已经实现 chunked heaps、按 command buffer 延迟释放的 ring allocator，以及 staging/index 专用 allocator（`VKRMemoryManager.h:146,206,279`）；应先量化 chunk 扩容、flush、回收等待或碎片成本，再决定是否优化，而不是从零替换。
- **完全去掉 jump table 或不做失效跟踪**：运行时模块（RPL）与自修改代码仍需入口一致；直链与回收必须和失效账本一起实现。
- **线程绑核、`SCHED_FIFO`、提升 nice、大页 `MADV_HUGEPAGE`**：普通应用无权限或依赖厂商/内核配置；仅“降低优先级”可通用使用。不要按 SoC 型号写调度分支。
- **盲目增加 Vulkan in-flight/queue、关 fence/barrier、放宽 barrier**：可能复用仍被 GPU 使用的资源，产生花屏/丢绘制；任何深度调整都要同时测延迟与正确性。
- **全局 `-ffast-math` 或未经语义验证的激进浮点优化**：PowerPC 浮点舍入、denormal、单精度截断在本仓库有专门处理，不能用快速数学换错误结果。
- **把 AX 混音/系统事件搬离主核调度线程、随意改 45000 指令量子、并行 JIT 编译**：这些改动直接触碰本项目历史踩过的多核时序与并发雷区，除非有强证据否则不做。
- **按 GPU 厂商选择队列/扩展、跨设备复用 native pipeline cache、把所有管线都改成异步编译**：不满足 Android 通用/SoC GPU 无关约束，或可能跳过必要 draw。
- **微观架构特定说法当通用依据**：如返回栈缓冲器干扰、分支预测器历史，需在目标设备实测，不作为跨设备通用方案的核心论据。

---

## 8. 最终建议

**先做且只先做这四件事：**

1. **A1：JIT 诊断全链路门控**（分支探针 + 10 秒转储线程 + 热路径 `Force`/原子计数），默认关闭，属性可开。
2. **A2：用现有 `debug.andwellu.inflight` 做 1/2/3 A/B**，判断是否受 GPU fence 等待限制。
3. **B1：GPU 命令线程空闲等待改事件/有界等待**，验证长期帧率、温度与 GPU 延迟。
4. **B2 + A3 + A4：`PPCTimer` 去锁、范围检查折叠、JIT worker 事件唤醒/降优先级**，均为中等或低风险。

如果这些做完后 profiling 仍显示 PPC JIT 调用/分发占主导，再投入 **C1 代码竞技场与回收 → C2 直链/返回边内联缓存 → C3 周期计数寄存器化**。帧节奏、音频、Vulkan 管线与 buffer cache 优化按各自计数器证据穿插在阶段 2，不应抢占 A1 的优先级。

所有项目的收益都需要在同一 APK、固定场景、热稳态条件下实测确认；本报告提供的是代码证据、外部机制映射与可执行的分期路线，不是已经发生的性能结果。

---

## 附录：输入材料与关键代码索引

- 详细原始建议：`perf_ideas_qoder.md`、`perf_ideas_copilot.md`（只读分析草稿，均未提交）
- 关键源码索引：
  - JIT 探针/分发/周期/代码生成：`src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp`、`PPCRecompilerProfile.cpp`、`PPCRecompiler.cpp`、`PPCRecompiler.h`、`PPCRecompilerImlGen.cpp`
  - 线程/时基：`src/Cafe/OS/libs/coreinit/coreinit_Thread.cpp`、`src/Cafe/HW/Espresso/PPCTimer.cpp`
  - GPU 命令/渲染：`src/Cafe/HW/Latte/Core/LatteCommandProcessor.cpp`、`LatteBufferCache.cpp`、`src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp`、`VulkanPipelineCompiler.cpp`
  - 音频/帧节奏/构建：`src/audio/CubebAPI.cpp`、`src/Cafe/OS/libs/snd_core/ax_out.cpp`、`src/Cafe/HW/Latte/Core/LatteTiming.cpp`、`app/src/main/java/dev/andwellu/emulator/emulation/EmulationActivity.kt`、`app/build.gradle.kts`、`CMakeLists.txt`