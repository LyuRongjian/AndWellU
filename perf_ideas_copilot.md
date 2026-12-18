# AndWellU Android 性能分析与优化想法

> 只读代码分析，基于当前工作区实现；未运行构建、模拟器/真机命令或基准。收益是待验证的量级估计，不是测量结论。建议优先以现有性能计数器和 Android 系统 trace 找到瓶颈，再逐项 A/B。涉及 [Box86](https://github.com/ptitSeb/box86) / [Box64](https://github.com/ptitSeb/box64) 的项目家族机制时，具体采用 Box64 的 big-block / CALL-RET / DynaCache 资料；本仓库 Android ARM64 对应 Box64，而非 Box86 的 32-bit x86 host。

## 1）当前性能关键路径与最可能瓶颈

### 执行引擎、JIT 与 guest 内存

- Android 的目标后端是 AArch64：`PPCRecompiler_recompileFunction` 在 `__aarch64__` 下调用 AArch64 代码生成；只有显式选择 `SinglecoreInterpreter` 或命令行强制解释器才关闭 JIT。CafeOS/HLE 使用 Slim interpreter；LLE 才使用完整的带 MMU 解释器。[PPCRecompiler.cpp:300](src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp#L300)、[PPCRecompiler.cpp:764](src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp#L764)、[PPCInterpreterImpl.cpp:1279](src/Cafe/HW/Espresso/Interpreter/PPCInterpreterImpl.cpp#L1279)、[PPCInterpreterImpl.cpp:1286](src/Cafe/HW/Espresso/Interpreter/PPCInterpreterImpl.cpp#L1286)、[CafeSystem.cpp:980](src/Cafe/CafeSystem.cpp#L980)
- HLE 热路径不是软件 TLB：`memory_init()` 预留连续 4 GiB guest 地址空间，MMU 区间按需映射；`memory_virtualToPhysical()` 当前是 1:1，常用 pointer/template 访问直接做 `memory_base + guestVA`。AArch64 JIT 把 `memory_base` 放入寄存器，再用 guest 地址做直接 load/store，PPC 字节序在生成代码中处理。因此“新增 fastmem”不是优化点；应先保住现有直接映射，再对实测的访存、映射缺页或 GPU buffer 同步成本下手。[MMU.cpp:179](src/Cafe/HW/MMU/MMU.cpp#L179)、[MMU.cpp:320](src/Cafe/HW/MMU/MMU.cpp#L320)、[MMU.h:227](src/Cafe/HW/MMU/MMU.h#L227)、[BackendAArch64.cpp:1191](src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp#L1191)、[BackendAArch64.cpp:1938](src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp#L1938)
- JIT 有已提交的直接跳转表和异步 recompiler：guest 分支从表中取 host entry 并 `br`；未编译目标排队。当前 recompilation queue 由一个 worker 处理，每轮先 sleep 10 ms，然后 drain queue；invalidated ranges 由 `functionStorage` 查找并解绑。[PPCRecompiler.cpp:75](src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp#L75)、[PPCRecompiler.cpp:516](src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp#L516)、[PPCRecompiler.cpp:692](src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp#L692)、[BackendAArch64.cpp:1008](src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp#L1008)
- 一个值得最先验证的开销来自 JIT 代码中的诊断采样：生成的 `MACRO_B_TO_REG`、`MACRO_BL`、`MACRO_B_FAR` 路径每次都对 `profBranchCount` 做 load/add/store；每 256 次进入一次采样 thunk，持锁更新 branch-target `unordered_map`。`debug.andwellu.pcsample` 只开启额外的 block-duration trace，不会关闭宏路径计数/采样。此采样只覆盖这些生成宏，不代表所有 PPC 分支；是否是主要开销必须测量。[BackendAArch64.cpp:944](src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp#L944)、[BackendAArch64.cpp:1053](src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp#L1053)、[PPCRecompilerProfile.cpp:83](src/Cafe/HW/Espresso/Recompiler/PPCRecompilerProfile.cpp#L83)、[PPCRecompilerProfile.cpp:97](src/Cafe/HW/Espresso/Recompiler/PPCRecompilerProfile.cpp#L97)
- JIT 生命周期还存在内存风险：invalidating function 时解绑入口、删除 `functionStorage` range，但函数内有 `todo - free x86 code`；AArch64 cleanup 函数存在，需确认是否有别的调用路径。长时间运行或频繁生成/失效代码时应测 executable mapping / PSS，而不是假定代码缓存有上限。[PPCRecompiler.cpp:673](src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp#L673)、[PPCRecompiler.cpp:689](src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp#L689)、[BackendAArch64.cpp:1911](src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp#L1911)

### 线程、队列与同步

- CafeOS 模式下，scheduler 使用 1 或 3 个 native `OSSched[core]` 线程；guest thread 是这些线程上的 Fiber，不是每个 guest thread 一个 OS thread。multicore 的每次线程切换都经过全局 scheduler mutex，idle 核则用 run-queue semaphore 等待。这里优化空间应由 lock wait、唤醒率与调度延迟证明，不能仅凭线程数量推断。[coreinit_Thread.cpp:75](src/Cafe/OS/libs/coreinit/coreinit_Thread.cpp#L75)、[coreinit_Thread.cpp:93](src/Cafe/OS/libs/coreinit/coreinit_Thread.cpp#L93)、[coreinit_Thread.cpp:2140](src/Cafe/OS/libs/coreinit/coreinit_Thread.cpp#L2140)、[coreinit_Scheduler.cpp:8](src/Cafe/OS/libs/coreinit/coreinit_Scheduler.cpp#L8)
- Latte 由单独的 `LatteThread` 初始化 renderer、解析 GPU ringbuffer 并记录渲染命令；命令暂时耗尽时会短暂 busy-poll，再 yield 并继续处理计时/异步命令。CPU 提交、GPU 命令解析和 Vulkan 驱动调用可能因此串行化。[LatteThread.cpp:127](src/Cafe/HW/Latte/Core/LatteThread.cpp#L127)、[LatteCommandProcessor.cpp:214](src/Cafe/HW/Latte/Core/LatteCommandProcessor.cpp#L214)、[LatteCommandProcessor.cpp:241](src/Cafe/HW/Latte/Core/LatteCommandProcessor.cpp#L241)
- 存在 `LatteAsyncCommandQueue` 和 SlimRWLock；读回命令会在 LatteThread 上执行，等待者可通过 `LatteAsyncCommands_waitUntilAllProcessed()` 用 `_mm_pause()` 忙等。少见同步路径可评估用完成通知代替占用 CPU 的等待，但不能把依赖 renderer 线程执行的任务改成等待自身完成。[LatteAsyncCommands.cpp:53](src/Cafe/HW/Latte/Core/LatteAsyncCommands.cpp#L53)、[LatteAsyncCommands.cpp:108](src/Cafe/HW/Latte/Core/LatteAsyncCommands.cpp#L108)

### Vulkan、buffer cache、音频与帧节奏

- Vulkan 命令由 renderer thread 录制并提交；pipeline 编译已有 stable cache 和 thread pool，运行时 `async_compile` 可让部分非关键 draw 异步编译，异步路径可能跳过未就绪 draw；不能把“更多 async”视为免费优化。[VulkanRendererCore.cpp:340](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp#L340)、[VulkanRendererCore.cpp:405](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp#L405)、[VulkanPipelineCompiler.cpp:938](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.cpp#L938)、[VulkanPipelineStableCache.cpp:50](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineStableCache.cpp#L50)
- `VulkanRenderer::SwapBuffer` 默认让 CPU 等待前一帧 GPU command buffer 完成（`debug.andwellu.inflight` 可在 1..8 之间做实验，默认 1）；这可能限制 CPU/GPU overlap。`SubmitCommandBuffer` 还会管理多 command-buffer/fence 环并在环满时等待。是否有吞吐收益取决于实际 CPU/GPU 瓶颈。[VulkanRenderer.cpp:2349](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp#L2349)、[VulkanRenderer.cpp:3333](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp#L3333)、[VulkanRenderer.cpp:3351](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp#L3351)
- GPU buffer cache 已有 164 MiB heap、1 KiB page granularity、dirty-page queue 与 upload staging；`uploadPages()` 先 memcpy 到暂存区，再对拷贝页做 hash，代码本身标有“merge memcpy + hashPage”的 TODO。这里是比重写 guest 地址翻译更明确的内存带宽/CPU 优化候选。[LatteThread.cpp:140](src/Cafe/HW/Latte/Core/LatteThread.cpp#L140)、[LatteBufferCache.cpp:16](src/Cafe/HW/Latte/Core/LatteBufferCache.cpp#L16)、[LatteBufferCache.cpp:1272](src/Cafe/HW/Latte/Core/LatteBufferCache.cpp#L1272)、[LatteBufferCache.cpp:1282](src/Cafe/HW/Latte/Core/LatteBufferCache.cpp#L1282)、[LatteBufferCache.cpp:1746](src/Cafe/HW/Latte/Core/LatteBufferCache.cpp#L1746)
- Vulkan 分配侧已实现 chunked heaps、按 command buffer 延迟释放的 ring allocator，以及 staging/index 等专用 allocator；不应泛泛建议“换分配器”，而要先量化 chunk 扩容、flush、回收等待或碎片成本。[VKRMemoryManager.h:146](src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.h#L146)、[VKRMemoryManager.h:206](src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.h#L206)、[VKRMemoryManager.h:279](src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.h#L279)
- Android 音频走 Cubeb，48 kHz 输出；Cubeb callback 与生产端共享 mutex 和 `std::vector<uint8>`。callback 从 vector 头部复制后 erase，剩余样本需要移动；AX output 约每 2.9–3 ms 检查是否需要补块。音频优先关注回调尾延迟、锁等待和 underrun，而非只测总 CPU%。[NativeEmulation.cpp:46](app/src/main/cpp/NativeEmulation.cpp#L46)、[ax_out.cpp:414](src/Cafe/OS/libs/snd_core/ax_out.cpp#L414)、[CubebAPI.cpp:41](src/audio/CubebAPI.cpp#L41)、[CubebAPI.cpp:51](src/audio/CubebAPI.cpp#L51)、[CubebAPI.cpp:94](src/audio/CubebAPI.cpp#L94)、[CubebAPI.cpp:129](src/audio/CubebAPI.cpp#L129)、[ax_out.cpp:487](src/Cafe/OS/libs/snd_core/ax_out.cpp#L487)
- Android 默认启用 free-running guest vsync pacer；display-locked Choreographer driver 则通过 property 才启用。Java frame callback 当前不传 `frameTimeNanos` 给 native。两套机制之间可能出现节拍/排队差异，适合单独测抖动、漏帧和 latency，不应与 CPU/GPU throughput 优化混为一谈。[LatteTiming.cpp:94](src/Cafe/HW/Latte/Core/LatteTiming.cpp#L94)、[LatteTiming.cpp:112](src/Cafe/HW/Latte/Core/LatteTiming.cpp#L112)、[EmulationActivity.kt:230](app/src/main/java/dev/andwellu/emulator/emulation/EmulationActivity.kt#L230)、[NativeEmulation.cpp:288](app/src/main/cpp/NativeEmulation.cpp#L288)

## 2）优化想法清单（按潜在收益 / 成本排序）

以下量级以“对应瓶颈确实存在”为前提。`全帧`表示平均游戏帧耗时，不代表所有 SoC 上的 FPS 增幅；计时/统计工具本身也会扰动结果。

### A. 先消除或分层控制 JIT 分支采样开销（收益/成本比最高）

- **问题：** 热分支每次都访问全局 `profBranchCount`，每 256 个分支进入采样 thunk；thunk 持全局 mutex 并更新哈希表。采样开销可能与需要分析的 PPC 热路径争抢同一批 CPU cache line。
- **参考项目与机制：** V8 将运行时反馈和优化/诊断分开，并用 tiering 控制何时做昂贵工作；Sparkplug 强调 baseline 代码应足够快、可广泛使用，而非每条指令都承担完整优化/分析成本。[V8 Sparkplug](https://v8.dev/blog/sparkplug)、[V8 Maglev](https://v8.dev/blog/maglev)
- **AndWellU 适配：** 以编译开关或运行时 profile gate 让正式性能模式默认不发出 branch counter/thunk；诊断模式再启用。若持续采样是必要功能，改为 per-core/per-thread 无锁计数，批量归并到 profile dump；采样率只在 profiler 开启时生效。对应 AArch64 `macro()` 和 `PPCRecompilerProfile_SampleBranchTarget()`。
- **Android/SoC/GPU 无关性：** 纯 AArch64 代码生成和 CPU 访存/锁成本，不依赖 Vulkan GPU 或厂商扩展。
- **预期收益量级：** 分支密集、PPC CPU-bound 游戏的 PPC 执行线程约 1–5% CPU 有机会收回；全帧增幅可能为 0–5%，需测量，不保证。
- **成本/风险：** 低到中。profile 输出字段会缺失或语义变化；保留显式诊断模式并确保采样不会与执行状态产生数据竞争。
- **验证方式：** 同一固定场景仅切换 profile gate；比较每帧 PPC host CPU、`attemptEnters`、宏分支样本数与 p95/p99 frame time。开 profiler 的数据不用于宣称最终收益。

### B. 以采样热点优化 AArch64 JIT dispatch，而不是重写 fastmem

- **问题：** 动态分支通过 guest-PC 计算 jump-table 槽位、load host entry 并间接 branch；这已经是直接跳转表，并非 interpreter 逐条 dispatch，但极热的跨块跳转仍重复取表。固定跳转也走 jump table 路径。
- **参考项目与机制：** Box64 文档提供 big-block 与 CALL/RET 优化；允许在安全情形绕过 jump table，同时说明 dirty block 与 reclaim 需要额外保护。Dynarmic 的 block/address-space 设计、Dolphin 的 ARM64 PPC JIT 和 PPSSPP 的 JIT common infrastructure 都可对照 block dispatch/cache 实现。[Box64 DynaRec options](https://github.com/ptitSeb/box64/blob/main/docs/USAGE.md)、[Dynarmic ARM64 fastmem/address-space](https://github.com/yuzu-mirror/dynarmic/tree/master/src/dynarmic/backend/arm64)、[Dolphin JitArm64](https://github.com/dolphin-emu/dolphin/tree/master/Source/Core/Core/PowerPC/JitArm64)、[PPSSPP JitCommon](https://github.com/hrydgard/ppsspp/tree/master/Core/MIPS/JitCommon)
- **AndWellU 适配：** 先使用 branch-target profile 找高频、稳定目标；评估对同一已编译代码的 branch site 做 direct-link/inline-cache，miss 时回 jump table。每个链接必须可在 `PPCRecompiler_invalidateRange()` 中反向失效，且需要针对 self-modifying code、多核同时执行和跨函数 entry 做正确性验证。若 profile 表明取表不是热点，不做此改造。
- **Android/SoC/GPU 无关性：** ARM64 host 指令层面的优化，适用于 Android ARM64；代码布局/分支预测的绝对效果会随 CPU 微架构变化，但不需要 SoC 型号分支。
- **预期收益量级：** 仅对 branch/dispatch-bound 的 PPC workload 估计可减少 PPC 核心 3–10% 耗时；GPU-bound 游戏全帧可能无可见变化。
- **成本/风险：** 高。编译块链接、回收、重编译和异常退出必须保持一致；错误的 stale link 会跳入失效代码。
- **验证方式：** 对相同场景用 `simpleperf`/Perfetto 统计 JIT PC sample、间接分支与 cache miss；先比较热点函数的分支序列和执行时间，再测全帧。覆盖代码失效、patch、动态模块 unload 的功能测试。

### C. 让 JIT worker 事件驱动，并按收益管理编译队列

- **问题：** 单个 worker 每 10 ms 轮询一次 queue；首次访问就排队，没做冷热 admission；队列积压时可能延迟热点块编译，空队列时则不必要唤醒。编译时间还会与多核 guest 和 pipeline compiler 抢 CPU。
- **参考项目与机制：** V8 的 baseline/optimizing tiers 用执行热度决定投入昂贵优化的时机；FEX 将 frontend、IR、ARM64 backend 和共享 code-buffer 管理分层，便于独立测编译/缓存成本。[V8 Maglev](https://v8.dev/blog/maglev)、[FEX source outline](https://github.com/FEX-Emu/FEX/blob/main/docs/SourceOutline.md)、[FEX SharedCodeBufferManager](https://github.com/FEX-Emu/FEX/blob/main/FEXCore/Source/Interface/Core/SharedCodeBufferManager.h)
- **AndWellU 适配：** 用带 predicate 的 condition variable 唤醒 JIT worker；记录编译耗时、队列等待时长、块执行样本。先保证反复 interpreter miss 的目标优先，不建议直接对所有代码设高 hotness threshold（会延长解释器执行）。给编译线程设可量化的 work budget，避免与 Android 前台游戏/renderer 线程竞争过多。
- **Android/SoC/GPU 无关性：** 队列唤醒和编译调度与设备型号无关；worker 数量/时间预算可按系统负载而非 SoC 名称调节。
- **预期收益量级：** 热运行平均帧率约 0–3%；主要收益是启动/新区域首次进入时减少编译延迟和后台唤醒，降低 CPU 空转。
- **成本/风险：** 中。predicate、shutdown、invalidate race 需要覆盖；过分推迟编译会让 interpreter 执行更多 guest 指令。
- **验证方式：** 记录 JIT queue depth、queue wait/compile p50/p95、worker wakeup 次数；分别报告 cold boot、首次进入新区域和 warm run。

### D. 为 JIT code cache 加可回收预算与安全退役

- **问题：** range invalidation 的删除路径显式留下 `todo - free x86 code`，而 AArch64 cleanup 函数单独存在。代码缓存增长可能增加 Android 进程 executable memory / PSS，长时间运行还可能增加 I-cache 压力。
- **参考项目与机制：** Box64 的 DynaCache 有持久化缓存容量上限，CALL/RET 优化的选项还显式涉及 dynablock usage tracking，说明跳转链接和回收必须一起管理；FEX 将代码 buffer 管理抽成 SharedCodeBufferManager。[Box64 DynaCache / CALLRET](https://github.com/ptitSeb/box64/blob/main/docs/USAGE.md)、[FEX SharedCodeBufferManager](https://github.com/FEX-Emu/FEX/blob/main/FEXCore/Source/Interface/Core/SharedCodeBufferManager.h)
- **AndWellU 适配：** 统计 code bytes 与各块最后执行/编译时间，先做观测；再设计预算、冷块驱逐和 epoch/hazard-based retire。只有确认任一 PPC core 不再执行该 host block 后才能 `PPCRecompiler_cleanupAArch64Code()`，同时 unlink 全部入口并维护所有 reverse links。不要只加 LRU free。
- **Android/SoC/GPU 无关性：** 释放 native executable pages 可降低 Android PSS/地址空间压力，不依赖 GPU；实际收益取决于游戏代码动态生成和 invalidate 频率。
- **预期收益量级：** 稳态 FPS 通常 0%；长时运行降低可执行内存增长，减少低内存设备上的回收/崩溃风险；代码更紧凑时可能改善 I-cache。
- **成本/风险：** 高。use-after-free 风险直接导致跨核崩溃；Android 可执行内存分配/权限切换也必须符合 W^X。
- **验证方式：** 长时场景记录 RSS/PSS、可执行匿名映射、compiled bytes、invalidate/recompile 数；确认增长曲线有界，并用多核并发失效压力测试验证安全退役。

### E. 合并 buffer cache 的 copy/hash pass，减少临时缓冲区的重复读写

- **问题：** `uploadPages()` 为连续页扩容 `s_pageUploadBuffer`，从 guest RAM memcpy 1 KiB 页到暂存区，再遍历同一暂存区 hash，然后上传；现有 TODO 也指出可合并 memcpy 与 hash。GPU dirty-page tracking 已存在，优化应聚焦于真实上传页，而不是重建一个通用 MMU。
- **参考项目与机制：** WAMR fast interpreter 在生成 linear-memory pointer 前通过 `CHECK_MEMORY_OVERFLOW` 维护边界语义，Dynarmic 将 ARM64 fastmem 与 exception fallback 分开管理；两者都不是 memcpy/hash 融合的现成实现，这里借鉴的是“保留快路径、边界/回退语义显式”的工程约束。[WAMR fast interpreter](https://github.com/bytecodealliance/wasm-micro-runtime/blob/main/core/iwasm/interpreter/wasm_interp_fast.c)、[Dynarmic fastmem manager](https://github.com/yuzu-mirror/dynarmic/blob/master/src/dynarmic/backend/arm64/fastmem.h)
- **AndWellU 适配：** 对当前已判为需上传的页，在复制时同步计算 page hash，省去暂存区的第二遍读；另测相邻 dirty 页合并和上传批量阈值。保持 `snapshotData` 只上传 capture 的实际长度，不能将对齐 padding 发给 GPU；`WyBindFromSnapshot()` 明确以 `max(snapshot size, lookupRangeSize)` 预留，而 snapshot upload 以每个捕获页剩余的真实字节数上传。访存/alias/MMU 正确性不变。[WyAttribSnapshotCache.inl:370](src/Cafe/HW/Latte/Core/WyAttribSnapshotCache.inl#L370)、[WyAttribSnapshotCache.inl:425](src/Cafe/HW/Latte/Core/WyAttribSnapshotCache.inl#L425)、[LatteBufferCache.cpp:1904](src/Cafe/HW/Latte/Core/LatteBufferCache.cpp#L1904)
- **Android/SoC/GPU 无关性：** CPU memcpy/hash 和 Vulkan buffer upload 的减少是通用工作量，但 tile GPU / driver 的实际瓶颈会不同。
- **预期收益量级：** GPU-upload-heavy 场景的 buffer-cache CPU 子阶段约 2–10% 有机会改善；全帧约 0–5%，取决于上传量。
- **成本/风险：** 中。hash 必须逐字节与现算法一致，确保缓存页失效、streamout 和 snapshot 区分路径不变。
- **验证方式：** 使用现有 `dcSubStageNs[6..7]`、上传 bytes/count、`wyUpSite`，比较 hash/copy CPU ns、上传量、GPU timestamp 与帧时间；覆盖 RAM 更新和 streamout 场景。

### F. 以现有 inflight A/B 验证 CPU/GPU overlap，再调整 Vulkan 帧提交

- **问题：** 默认 `inflight=1` 会在 `SwapBuffer()` 等待先前帧完成，CPU 录制可能等 GPU；如果 GPU 已是瓶颈，增加深度不会让帧更快，反而可能增加排队和输入延迟。
- **参考项目与机制：** Android Frame Pacing/Swappy 按显示时序管理 presentation queue 与帧节奏，目标是减少不规则 presentation 和排队，而非无条件最大化 queued frames。[Android Frame Pacing](https://developer.android.com/games/sdk/frame-pacing)
- **AndWellU 适配：** 优先用已有 `debug.andwellu.inflight` 逐档测试 1、2、3，确认行为正确后再决定是否暴露设置或按观察到的瓶颈做自适应。同步审查 ring-buffer 的 `m_wyInflightDepth`、buffer lifetime、present semaphore 和 `WaitForNextFinishedCommandBuffer()`；不要直接删 fence 或把深度拉满。另分析 `SubmitCommandBuffer()` 的 idle/threshold 触发是否过早切碎 command buffer。
- **Android/SoC/GPU 无关性：** A/B 参数和 Vulkan 语义通用；吞吐收益由 CPU/GPU 平衡决定，不需要 GPU 型号白名单。
- **预期收益量级：** CPU-bound 且原本被 fence 限制时，吞吐可能改善 0–20%；GPU-bound 场景接近 0%，交互延迟可能增加约 1–2 帧。
- **成本/风险：** 中高。错误的 buffer ring 复用会造成 GPU 读写竞态；深队列会增加 latency、内存占用与热负载。
- **验证方式：** 记录 CPU `fenceTime`、GPU timestamp (`gpuExecuteNsAccum`)、command parse time、present interval、p95/p99 和触控到显示延迟；必须同时报告 FPS 与 latency。

### G. 控制 Vulkan pipeline compile 的前台争用与冷启动 hitch

- **问题：** pipeline stable cache loader 最多按物理 core 数启动 8 个 compiler thread；运行时 pipeline miss 在有扩展时可 async，否则可能 synchronous compile。移动端同时跑 CPU emulation、renderer 和 pipeline compile，线程数上限按物理核数不一定代表当前可用预算。
- **参考项目与机制：** V8 将 background optimization 与前台执行分开；重要经验是记录 cache hit/miss 和编译等待，而非盲目增大 worker 数。[V8 Maglev](https://v8.dev/blog/maglev)
- **AndWellU 适配：** 统计 stable cache hit、pipeline compile wall time、render thread 等待、因 pipeline 未就绪而 skip 的 draw；考虑有界 worker 数和前台优先级，冷场景可从上次 cache 预测高概率 pipeline。保持现在对 essential draws 的同步/异步判定，不因追求无 hitch 改坏 streamout 或持久纹理。
- **Android/SoC/GPU 无关性：** 有界队列、优先级和稳定缓存属于通用 Vulkan 层；实际 compile latency 受 driver 影响，所以比较的是各机自身前后差异。
- **预期收益量级：** 冷启动/首次场景 hitch 可明显减少；warm steady-state 平均 FPS 通常 0–2%，避免误报。
- **成本/风险：** 中。预测失误会占内存/CPU；缓存格式、驱动版本和 pipeline key 必须隔离。
- **验证方式：** 冷/热缓存分别运行，统计 pipeline compile p95、漏绘计数（`wySkPipe`/`wyK1N`）、frame-time spikes 和 compile worker CPU share。

### H. 将 Cubeb 输出队列改为预分配的 SPSC ring（仅当音频路径占比/underrun 证明有价值）

- **问题：** callback 持 mutex，从 vector 开头复制并 erase 已消费数据；生产端 `FeedBlock()` 再次加锁并插入数据。预留 capacity 避免了常规 realloc，但 vector erase 仍需移动尾部样本，callback 锁等待会影响音频 deadline。
- **参考项目与机制：** Android Oboe 的低延迟音频指南明确要求 callback 避免等待 mutex/锁、分配释放等阻塞操作；与 Cubeb 的 callback 驱动输出结合，固定容量 SPSC ring 可用读写索引和有序原子发布避免 callback 阻塞。[Android low-latency audio](https://developer.android.com/games/sdk/oboe/low-latency-audio)、[Cubeb](https://github.com/mozilla/cubeb)
- **AndWellU 适配：** 将 AX block producer 写入固定容量 circular buffer，Cubeb callback 按帧数取数据并补静音，保持当前目标 delay 和 overflow/drop 语义；先确认 `FeedBlock` 是否严格单生产者，否则选多生产者方案而非错误地套 SPSC。
- **Android/SoC/GPU 无关性：** 纯 CPU 音频队列与 Cubeb callback，Android API 级别有差异但不依赖 SoC/GPU 型号。
- **预期收益量级：** 整体游戏 CPU 约 0–2%；更主要是降低 callback tail latency、锁等待和 underrun。
- **成本/风险：** 中。溢出/欠载、声道/帧对齐和重采样后的 callback 请求大小需保持正确；错误内存顺序会出现音频破音。
- **验证方式：** 记录 callback duration p50/p99/max、mutex wait、buffer occupancy、zero-fill frame 数、drop 数和 underrun；确认音频质量与延迟没有回退。

### I. 只在 scheduler/idle trace 证实后收敛锁与轮询成本

- **问题：** global scheduler lock 在切 guest thread 时串行化 1/3 个 scheduler worker；GPU ringbuffer 暂无命令时执行 pause loop 后 yield。Multicore idle 已使用 semaphore，main core 还可按 alarm 时间缩短等待，因此不能简单把所有 wait 改成固定 sleep。
- **参考项目与机制：** Chromium/V8 的 background task runner 用任务队列唤醒 worker；Box64 文档区分 PAUSE 的 `YIELD`、`WFI`、`SEVL+WFE` 等等待行为，说明忙等策略要按等待长度与唤醒成本选择。[V8 platform](https://source.chromium.org/chromium/v8/v8/+/main:src/libplatform/default-platform.cc)、[Box64 PAUSE option](https://github.com/ptitSeb/box64/blob/main/docs/USAGE.md)
- **AndWellU 适配：** 为 scheduler lock、run queue wait、Latte ringbuffer wait、async-command wait分别统计 wait ns、wakeups、空转占比；只将明确长等待改为通知/事件，短等待保留轻量 pause。保留 alarm deadline、scheduler lock invariant 和 LatteThread 执行异步 GPU 命令的职责。
- **Android/SoC/GPU 无关性：** 逻辑不依赖型号；WFE/YIELD 的效果有 CPU 微架构差异，除非实测，不做 ISA 型号分支。
- **预期收益量级：** 低负载/guest idle 场景的空转 CPU 和能耗可降低数个百分点；游戏满载吞吐可能几乎不变。
- **成本/风险：** 高。lost wakeup、guest alarm latency、scheduler 顺序和 CPU/GPU handshake 都可能造成 hang 或帧率回退。
- **验证方式：** Perfetto 看线程 Running/Runnable/Blocked、run-queue wakeup 与 lock contention；记录 alarm latency、PPC thread run time、GPU idle time 与音频欠载，避免只看平均 CPU 使用率。

### J. 帧节奏只改为“可测的相位/刷新率同步”，不把它当吞吐优化

- **问题：** Android 默认 free-running pacer 与可选 Choreographer display-locked path 并存；适配 60/90/120 Hz 时，60 Hz guest timing、present queue 和音频时钟的关系可能造成 cadence 抖动。当前 Java callback 没有把 `frameTimeNanos` 传给 native，native 用本地时间做间隔过滤。
- **参考项目与机制：** Android Frame Pacing/Swappy 使用显示时序与 present queue 的 pacing 信息，目标是减少不规则 presentation 和排队，不是增加 PPC 指令吞吐。[Android Frame Pacing](https://developer.android.com/games/sdk/frame-pacing)、[Android system tracing](https://developer.android.com/topic/performance/tracing)
- **AndWellU 适配：** 传递 Choreographer 的帧时间戳并记录 guest vsync、swap、present completion 的相位误差；评估是否按屏幕刷新率分数倍数呈现（如 60 Hz 屏幕以 2 refresh 呈现约 30 fps guest），不改变 guest 的 59.94 Hz 模拟时钟除非同步模型完整证明。
- **Android/SoC/GPU 无关性：** 使用平台时间戳和显示刷新率，不依赖具体 SoC/GPU；不同 Android display pipeline 仍须分别做 trace。
- **预期收益量级：** 平均模拟帧率约 0%；可改善 p95 cadence/jitter、漏帧和输入到显示 latency。
- **成本/风险：** 中高。错误地把 host refresh 强行当 guest clock 会造成音频/帧率漂移或 callback 重复。
- **验证方式：** 记录每次 Choreographer frame time、guest VSYNC、`vkQueuePresentKHR` 与实际呈现时间；报告间隔直方图、missed refresh 和 latency，而非只报告平均 FPS。

## 3）不适用或高风险的想法

- **新增软件 TLB / 每次 PPC load 都查页表：不适用。** 当前 HLE guest 主路径已经是 4 GiB flat mapping + `memory_base + guestVA` 直接访问；软件翻译会增加热路径指令，还可能破坏 MEM1 alias。WAMR/Dynarmic 的 bounds/fallback 设计用于各自的线性内存/地址空间模型，不能据此把 AndWellU 现有 fastmem 换成通用 slow path。
- **完全去掉 jump table 或不做 invalidate：高风险。** 运行时 RPL/module 代码与动态改写需要保持入口一致；Box64 文档关于 dirty blocks 和 block-use tracking 的选项也说明 direct link 和 reclaim 不能分开实现。
- **增加 Vulkan queue depth、关闭 fences/barriers、全局关闭 accurate barriers：高风险。** 可能掩盖同步错误、复用仍被 GPU 使用的 upload buffer，造成偶发花屏/丢 draw；pipeline 未就绪时本就有启发式 skip 路径。
- **将 pipeline/JIT compiler worker 固定到“大核”、按 GPU vendor 选择算法：不符合目标。** Android big.LITTLE 迁移与热降频会使 pinning 变成型号/负载依赖，也可能抢占前台核心；优先做通用 profiling、预算和有界队列。
- **盲目提升异步编译、放宽 shader cache key 或跨设备复用 native pipeline cache：不适用。** Vulkan 驱动与设备能力差异会影响二进制兼容性；先使用 AndWellU 当前可移植的 stable cache / pipeline key 约束。
- **只看平均 FPS 或一次 run 的体感：无效验证。** 它会隐藏编译 hitch、呈现抖动、音频 callback miss、热降频和额外帧延迟。

## 4）推荐的验证 / 基准方法（Android 通用、可量化）

1. **固定 workload。** 准备可重复的存档/场景路径，分为 CPU-bound（shader/pipeline 已预热、低分辨率或简单场景）与 GPU-bound（固定原生分辨率的重绘场景）；另测 cold start 与 warm cache。每次只变更一个变量。
2. **记录帧时间分布。** 至少跑 3–5 次相同长度样本，报告平均、p50/p95/p99 frame time、每 1000 帧 missed refresh、present interval/jitter、触控到画面延迟；不要只报平均 FPS。
3. **用仓库已有监控分类瓶颈。** `LattePerformanceMonitor` 已汇总 GPU timestamp、command parse、fence wait、draw-call stage、buffer upload 与 snapshot counters；搭配 `PPCRecompilerProfile` 的编译块/branch target 统计。测性能时关闭会插入热路径采样的诊断 profiler，或明确标注启用状态。[LattePerformanceMonitor.h:101](src/Cafe/HW/Latte/Core/LattePerformanceMonitor.h#L101)、[LattePerformanceMonitor.h:152](src/Cafe/HW/Latte/Core/LattePerformanceMonitor.h#L152)、[LattePerformanceMonitor.cpp:159](src/Cafe/HW/Latte/Core/LattePerformanceMonitor.cpp#L159)、[LattePerformanceMonitor.cpp:168](src/Cafe/HW/Latte/Core/LattePerformanceMonitor.cpp#L168)、[PPCRecompilerProfile.cpp:171](src/Cafe/HW/Espresso/Recompiler/PPCRecompilerProfile.cpp#L171)
4. **系统级 CPU/GPU 观测。** 使用 Android Studio System Trace/Perfetto 和 `simpleperf` 记录 `OSSched[core=*]`、`PPCRecompiler`、`LatteThread`、pipeline compiler、Cubeb callback 的 Running/Runnable/Blocked 时间，查看频率变化、调度延迟、锁等待、CPU idle 与热降频。Android 官方文档推荐 Perfetto/system trace 观察线程调度、磁盘和系统活动。[Android tracing docs](https://developer.android.com/topic/performance/tracing)
5. **测内存和 cache。** 记录进程 PSS/RSS、executable anonymous mapping、JIT compiled bytes、buffer-cache heap 使用量、Vulkan staging/texture allocation 数；用长时间运行与动态代码 invalidate 场景确认增长有界。区分冷启动首次编译与持久 cache 命中。
6. **测音频 deadline。** 统计 callback p50/p99/max、buffer occupancy、生产/消费块数、零填充/丢块和音频输出延迟。ring buffer 试验必须保证 callback 无分配，并以 underrun=0 或不增加为验收条件。
7. **做跨设备和热态复验。** 同一 APK、相同刷新率/图形设置，在不同 Android ARM64 SoC 做设备内 A/B；先将温度/频率稳定，再重复冷/热两种测试。比较相对改变量和 bottleneck 分类，避免把某一 GPU driver 的单点结果当通用结论。
8. **验收门槛。** 对吞吐优化，目标可设为 CPU-bound 场景 p95 帧时改善至少 5% 且 p99 不退化；对 hitch 优化，目标为 pipeline/JIT compile spike 与 p99 减少；对 audio/pacing 优化，目标为 underrun/missed refresh 不增加且 latency 不回退。具体门槛应在测量前确定。

## 5）最优路线建议（分阶段）

1. **阶段 0：建立干净基线。** 用相同场景记录 perf monitor、Perfetto、PSS 与 p50/p95/p99；避免 profile sampler 污染性能数据，明确 CPU-bound、GPU-bound、compile-bound 或 pacing-bound。
2. **阶段 1：低风险且现有开关可测。** 先 gate JIT branch sampling 做 A/B；再测试现有 Vulkan `inflight=1/2/3` 与 pipeline cache cold/warm。前者可能直接减少常态 PPC 开销，后者能快速判断 fence 是否限制 CPU/GPU overlap。只把实测改善的机制固化为默认行为。
3. **阶段 2：按 profile 做局部高收益优化。** 若 branch dispatch 热，尝试受控 direct-link/inline-cache 并完善 invalidate；若 buffer upload/hash 占比高，融合 copy+hash；若 JIT queue 等待突出，再做事件驱动唤醒和编译预算。每次独立 A/B，跑正确性与多核场景。
4. **阶段 3：改善长时间运行与系统调度。** 在可执行内存增长证据充分后设计安全 code-cache retire；若 Perfetto 看到 scheduler/idle contention，再调整等待策略；只有 Cubeb callback 数据显示锁/移动成本时，才改 SPSC ring。
5. **阶段 4：最后做帧节奏整合。** 以 Choreographer 时间戳、guest VSYNC、Vulkan present 和音频时钟统一做 cadence 分析；此阶段主要降低抖动/延迟，不应承诺提升算力或平均 FPS。

**结论：** 最先验证的两个候选是 **AArch64 JIT 分支采样的常态开销** 与 **Vulkan 默认单帧 in-flight 导致的 CPU/GPU 等待**；代码已经给出可追踪的路径/实验开关。之后再看 JIT dispatch 和 1 KiB buffer-cache 上传路径。当前 guest 内存访问已经是直接映射，避免把时间投入到不存在的软件地址翻译瓶颈。
