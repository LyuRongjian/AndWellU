# AndWellU Odin / PIKMIN 3 1080p30 性能可行性报告

**范围**：只读评估，不改源码/资源；未构建、安装或在 Odin 上更改设置、启停进程。  
**代码基线**：`main`，`45a21065df5087b1da413d3a3a2528ca6104a7ff`。  
**目标设备**：Odin，SDM845 / Adreno 630 / Android 10，1920×1080 横屏，`dev.andwellu.emulator.debug`。  
**目标负载**：PIKMIN 3 雪地开场对话重场景；要求稳定 30 Hz，即每帧不超过 33.3 ms。  
**数据口径**：设备数据采用 2026-12-19 06:55 用户提供的亮屏实测。只读过滤了现有 adb logcat 最近 4000 行，没有检索到匹配的 `TextureReadback` / `SurfaceCopy#` 行；这不能证明游戏没有触发回读，只表示本次拿到的日志不能归因。文中所有优化收益、成本及成功概率均为方案估计，未在目标场景验证。

## 1. 判决摘要

### 结论

* **保持 PIKMIN 3 当前 1280×720 内部渲染与现有效果：不能把稳定 1080p 输出 30 Hz 作为可实现承诺。** 当前约 13.7–14.1 fps（70–73 ms/帧）；目标需要帧时间减半以上。GPU 已 99% busy，gpuclk 710/787 MHz，现有数据没有显示足以靠常规 CPU 微优化补出的 GPU 余量。
* **如果“1080p”限定为显示输出，而允许游戏内部降分辨率、保留最终 1920×1080 放大：有条件可试，但属低至中等把握的探索目标。** 最可能的路是对可安全缩放的主场景 render target 做 640×360～854×480 级内部渲染，结合消除已确认的阻塞回读及 attachment 带宽/命令提交优化。输出 quad 目前约 0.2 ms/帧，分辨率下调的收益必须来自游戏的渲染目标，而不是屏幕输出。
* **主观成功概率**（以同一重场景、热稳态、正确性不退化为条件）：保持 720p 内部画质 **<5%**；允许 480p 左右内部渲染并做针对性优化 **约 20–35%**；若仍有不可缩放的 1024×2048 等大目标或强制 CPU 读回，则概率更低。该概率是工程判断而非统计置信区间，首轮可逆原型实测后必须更新。

### 帧预算：目标与差额

| 路径 | 当前推算 | 30 fps 门槛 | 需要的改变 |
|---|---:|---:|---:|
| 整帧 | 70–73 ms/帧 | ≤33.3 ms/帧 | 总帧工作约减 **52–54%**，吞吐提升约 **2.1–2.2×** |
| GPU 时间戳 | 960–1060 ms/s，约 68–77 ms/帧（实测描述约 70 ms/帧） | 稳态约 ≤1000 ms/s，且 p95 GPU 工作应低于 33.3 ms/帧 | GPU 工作需约减 **51–56%**，取决于样本区间与计时窗口 |
| GPU 频率 | 710 MHz，最大 787 MHz；busy 99% | 频率本身不能代替工作量降低 | 即使理想线性升至最大频率，理论吞吐也仅约 **+11%**（约 15–16 fps），远不足 |
| Vulkan 命令线程 | 782–833 ms/s，折算约 57–61 ms/帧；采样称单核满载 | 单线程平均每帧工作需 ≤33.3 ms | 需要少 **24–28 ms/帧（约 42–45%）**；因原始统计窗口/CPU 占用口径不完全一致，应以 per-frame trace 复测 |
| guest / `OSSched` | 3 个 guest scheduler 线程合计约 1 核，另有约 14 ms/帧 idle 等项目 | 另须给 guest 执行、同步、显示留出预算 | 当前资料不足以反推出 guest 的独立每帧 CPU 工作量；必须分线程测，不可把它与命令线程数据简单相加 |
| 输出放大 | 1080p backbuffer quad 约 0.2 ms/帧 | 预算 33.3 ms | 只占约 0.6%，优化它不能解决主瓶颈 |

CPU 和 GPU 是并行工作的，不能把各行毫秒机械相加；但稳定吞吐受最慢的生产/消费阶段约束。当前两条关键路径都高于 33.3 ms，必须同时改善。13.1–14.0 fps @ 675 MHz 的旧测量及约 1000 ms/s GPU 时间戳也指向同一结论，而不是亮屏 710 MHz 的单次偶然低频。熄屏 520 MHz 的 7–8 fps 是 DVFS 改变后的数据，不用于评价目标负载的可行性。

## 2. 瓶颈拆解与证据等级

### GPU 与 render pass

1. `[S]` 每秒约 3400–3650 个 render pass，除以当前约 14 fps 是 **约 243–261 pass/帧**。`VulkanRenderer::draw_setRenderPass()` 在 `vkCmdBeginRenderPass`/dynamic-rendering 开始处递增 pass 数，并按 framebuffer extent × attachment 格式字节数累计 `wyAttLoadBytes`、`wyAttStoreBytes`；注释说明上游每个 color/depth attachment 都硬编码 `LOAD` / `STORE`。代码锚点：[VulkanRendererCore.cpp:1685](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp#L1685)、[VulkanRendererCore.cpp:1805](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp#L1805)。
2. `attL≈12 GB/s`、`attS≈12 GB/s`，合计约 24 GB/s 是**按面积、格式 bpp 和 LOAD/STORE 假设推出来的流量上限/模型值**，不是 Adreno 的实际 DRAM 读写计数。tile-based GPU 可在片上 tile memory 保留数据；pass 边界、layout、依赖、驱动策略都会影响真实回写。没有硬件 DRAM counter 或受控带宽测量前，不能据此宣称已达到 24 GB/s 内存带宽上限。
3. 目标尺寸计数约 87 次/帧（1280×720）、45 次（1024×2048）、80 次（640×368），已覆盖约 212 次/帧，其余 pass、864×480 少量目标、尺寸分类及同一目标重复中断未拆分。`rt` 尺寸聚合和 pass 累计能说明负载复杂，却不能解释每个 pass 为什么启动，也不能证明 250 pass 都是独立的 GPU 全屏工作。要定位组成，需按目标地址/尺寸、FBO 切换、pass split 原因、清除/完整覆盖、attachment 格式分桶。
4. 1024×2048 目标尺寸尤其需要关注：即使主 720p 目标下采样，它也不一定随之缩小。必须识别哪些目标是游戏主画面、阴影/持久纹理、临时中间面或 CPU 读回面，不能按尺寸一刀切。

### GPU 回读与 CPU 命令线程

代码确认有两种可能导致回读/等待的路径，但没有从现有设备数据锁定 PIKMIN 3 的纹理地址：

* **render-target 自动镜像**：texture 创建时 `LatteTexture_ShouldEnableReadback()` 决定 `enableReadback`；线性对齐纹理一律返回 true，其他列出小型 1D tiled CPU 数据纹理等特例。每次 render target 更新时，`LatteRenderTarget_trackUpdates()` 对 `enableReadback` 的纹理调用 `LatteTextureReadback_Initate()`。队列在后续 draw 后启动；Vulkan readback 将 image 复制至 host-visible 缓冲，命令缓冲提交后轮询/等待并将数据写回 guest RAM。锚点：[LatteTexture.cpp:1311](src/Cafe/HW/Latte/Core/LatteTexture.cpp#L1311)、[LatteRenderTarget.cpp:712](src/Cafe/HW/Latte/Core/LatteRenderTarget.cpp#L712)、[LatteTextureReadback.cpp:76](src/Cafe/HW/Latte/Core/LatteTextureReadback.cpp#L76)、[TextureReadbackVk.cpp:29](src/Cafe/HW/Latte/Renderer/Vulkan/TextureReadbackVk.cpp#L29)。
* **tiled → linear surface copy**：`LatteSurfaceCopy_copySurfaceNew()` 的目标为 `TM_LINEAR_SPECIAL` 时直接调用 blocking `LatteTextureReadback_ReadbackToLinearBlocking()`；一般 tiled source → linear destination 在 copy 末尾也会排队 readback。锚点：[LatteSurfaceCopy.cpp:39](src/Cafe/HW/Latte/Core/LatteSurfaceCopy.cpp#L39)、[LatteTextureReadback.cpp:163](src/Cafe/HW/Latte/Core/LatteTextureReadback.cpp#L163)。
* **归因状态**：simpleperf 中 `LatteTextureReadback_UpdateFinishedTransfers` 占命令线程样本约 22.6%，估为约 13 ms/帧，与 `[F] async=10–22 ms/帧` 相符；这是强热点证据，但它不能单独回答是哪一张纹理、由 `enableReadback` 还是 `LatteSurfaceCopy` 触发。阻塞等待还可能等的是 GPU 队列中的前序工作，并非纯 CPU copy 开销。`LatteTextureReadback_UpdateFinishedTransfers(true)` 在 async sync command 路径强制完成，Vulkan `ForceFinish()` 会等待对应 command buffer。需要记录回读地址、尺寸、tile mode、发起路径、每帧字节数、等待起止及 ForceFinish 调用点后再改语义。

命令线程的其余样本：`draw_execute` 约 19.6%（first/continuous 两类）、`SubmitCommandBuffer` 8.3%（其中 `vkResetCommandBuffer` 4.0%、`vkEndCommandBuffer` 2.8%）、`BufferCache_Sync` 7.4%、`memcmp` 6.5%、snapshot record/capture/bind 合计约 13.4%、`LatteTexture_updateTextures` 2.7%。这些比例来自 1687 个样本，属于热点排序，不是精确 wall-time 预算；不可把百分比乘每帧毫秒后当成准确可节省值。`PPCTimer_*` 的 8.2% 被认为有归因噪声，先校准采样和计时器。

buffer snapshot 路径已有 capture / immutable snapshot / 缓存上传机制；验证代码可见其 reserve 范围按 `max(snapshot size, lookupRangeSize)`，实际上传按捕获长度而非页面 padding。它适合削减 guest attribute 缓存 CPU 上传，不会直接消除像素着色或 attachment 流量。锚点：[WyAttribSnapshotCache.inl:355](src/Cafe/HW/Latte/Core/WyAttribSnapshotCache.inl#L355)。

### 尚未证明的量

* `[P] quad=22–24 ms/s` 是 HLE `quad` 操作累计 CPU 计时，不是每帧 22–24 ms；折算约 1.6–1.8 ms/帧。最终 1080p 放大本身约 0.2 ms/帧。监控定义见 [LattePerformanceMonitor.cpp:270](src/Cafe/HW/Latte/Core/LattePerformanceMonitor.cpp#L270)。
* `dc≈1070/帧`、`dcFirst/dcCont`、`upCpy≈17 ms/s` 和 attachment 统计分别涵盖不同路径/时间窗，不能相加为总帧时间。
* 需要确认 GPU timestamp 是否覆盖整个 command buffer 的开始到结束、是否包括等待/空隙，以及 FPS trace 的采样窗口是否同一秒。仓库现有计时点将 command-buffer timestamps 汇总为 `gpuExecuteNsAccum`，可用来比较 A/B，但不得误读为 Adreno 忙周期或显存带宽计数。

## 3. 候选方案（按优先级）

以下节省量是**达到指定前提时的预估区间**，互相有重叠，不可直接相加。人日指一名熟悉项目的工程师开发、测试与回归的粗估，不含跨大量游戏的完整认证。

| 优先级 / 方案 | 预计收益（每帧） | 成本 | 风险与正确性 | 代码锚点 | 前置依赖 |
|---|---|---:|---|---|---|
| **P0：按地址归因 readback，先做观测和安全判定** | 本身 0 ms；避免盲目优化。之后只消除可证明冗余的回读，理论上至多回收当前 async 等待估计的 10–22 ms/帧，实际端到端增益通常更小 | 1–2 人日 | 纯诊断较低风险；需避免日志 I/O 污染。禁止全局关闭 readback，CPU 可能依赖 GPU 新数据 | `LatteTexture_ShouldEnableReadback`、`LatteRenderTarget_trackUpdates`、`LatteSurfaceCopy_copySurfaceNew`、`LatteTextureReadback_UpdateFinishedTransfers` | 同场景可重复、记录地址/尺寸/tile/callsite/字节/等待时长；验证 guest RAM 消费点 |
| **P1：针对确认的冗余 readback 做去重/推迟/缩小数据范围** | CPU 等待目标约 5–15 ms/帧；如果触发的是必要 full-frame sync，收益接近 0 | 3–7 人日 | 中高：延迟 guest 可见 RAM 更新会造成花屏、错误游戏逻辑或不同帧数据；必须保留同步语义和失效处理 | 同上；Vulkan readback 实现在 `TextureReadbackVk.cpp` | 先明确 texture identity、消费时刻、每帧读回次数和同步边界 |
| **P1：主 720p 场景目标内部降分辨率，最终仍输出 1080p** | 若像素/填充/attachment 工作占主导：720p→960×540 减该目标像素面积 44%；→854×480 减 55%；→640×360 减 75%。估计 GPU 可省 15–40 ms/帧（范围极宽，必须测）；命令 CPU 省约 0–3 ms | 4–10 人日（先实现有限 title/profile 规则） | 高：分辨率重写对纹理拷贝、视口、采样、阴影、反馈回路及 CPU 读回有影响。当前 `LatteTextureReadback_Initate()` 明确拒绝 resolution-overwritten texture，不能把读回目标直接下采样。画质明显下降，细节/文字变糊 | `LatteTexture` 的 overwrite/effective-size 规则；Vulkan 主 render target 与 output quad `[VulkanRenderer.cpp:3610](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp#L3610)` | 先归类 1280×720 与 1024×2048 等各 RT；为 readback / copy 语义制定白名单；保留 1080p swapchain |
| **P1：对可证明完整覆盖的 render pass 使用更便宜的 load/store，减少无意义 pass 边界** | 若模型流量对应真实外存 traffic，GPU 省约 5–20 ms/帧；若 tile 数据片上保留或瓶颈是 shader，可能接近 0 | 5–10 人日 | 高：`LOAD`/`STORE` 是语义保证。仅可对全覆盖绘制、全屏 clear、不会后续读取/别名/读回的 attachment 采用 discard；错误会造成未初始化像素、反馈纹理损坏或跨帧错误。每个变体需 GPU correctness 回归 | `[VulkanRendererCore.cpp:1806](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp#L1806)`；pass 结束 `[VulkanRendererCore.cpp:1866](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp#L1866)` | 按 pass/FBO 测真实 attachment 生命期、clear/full coverage、tile cache/带宽证据 |
| **P2：降低命令录制/同步开销，合并可安全复用的状态和命令缓冲工作** | CPU 约 3–8 ms/帧；GPU 约 0–3 ms，属于辅助项，不足以单独达标 | 4–8 人日 | 中：不能越过 guest sync、texture transition、query 或 readback 边界；增加 in-flight 可能提高延迟和资源占用 | `[VulkanRenderer.cpp:2364](src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp#L2364)`、`SwapBuffer`/`WaitForNextFinishedCommandBuffer` | 区分 fence 等待与纯 submit/reset/end 开销；同一 APK 做 inflight=1/2 A/B；不能直接设为最大值 |
| **P2：按 simpleperf 证据优化 Draw/BufferCache/snapshot 热段** | 当前可见 snapshot/memcmp/BufferCache/Draw 热点合计占样本较多；合理期望实际命令 CPU 省 2–8 ms/帧，而不是把总占比全部变成收益 | 3–8 人日 | 中：上传长度、dirty tracking、streamout、RAM alias 与 buffer lifetime 必须不变。只优化已验证热点；snapshot 上传不可越界读/padding | `LatteBufferCache_Sync`、`LatteBufferCache.cpp::uploadPages`、`WyAttribSnapshotCache.inl`、`VulkanRendererCore.cpp::draw_execute` | 采样归因先校准；记录上传字节、cache hit/miss、CPU cycles 与 GPU timestamp |
| **P3：guest PPC JIT 直链、分支诊断开销收敛** | guest CPU 有望省约 0–5 ms/帧（取决于执行热点），对 720p GPU 时间戳几乎无直接收益 | 1–3 周 | 高：失效代码、自修改代码、多核 execution、反向 unlink 和计时器语义都要严格正确；`PPCTimer_*` 当前归因有噪声 | `BackendAArch64.cpp` 分支宏、`PPCRecompiler.cpp` invalidate/dispatch、`PPCRecompilerProfile.cpp` | 先在 guest 线程独立 simpleperf 确认该热点；不能拿它替代 GPU 工作削减 |
| **P4：利用现有开关做 `inflight=1/2` A/B，而非盲目增队列** | GPU 已忙时预期 0–3 ms/帧；若有未观测到的 fence serialization，可能更多 | 实验 0.5 人日；固化改动另计 | 2 帧排队可增 latency；资源环、fence、present semaphore 必须无误 | `VulkanRenderer.cpp::SwapBuffer`，现有 `debug.andwellu.inflight` | 同时看 GPU busy、fence time、present latency、正确性 |
| **不列为性能方案：继续优化 1080p 输出 quad** | 当前约 0.2 ms/帧，最多不足预算 1% | — | 收益不足以覆盖风险/成本 | `VulkanRenderer::DrawBackbufferQuad` | — |

### 读回分析的正确性边界

能删掉 13 ms 样本热点不等于帧时间必然减少 13 ms：GPU 时间戳可能因同步被提前暴露，readback 也可能是在等此前 GPU 队列；此外硬件仍要计算纹理。优先比较同一帧中 `async`、`gpuExecute`、`dcCpu`、FPS 的变化。若只把 wait 移到别处，甚至增加队列积压，就不是吞吐优化。

## 4. 其他模拟器 / JIT 的机制与可移植性

| 项目 | 实际机制 | 对 AndWellU 的可用性 / 不适用点 |
|---|---|---|
| **Chromium / ANGLE** | Chromium 将 GPU API 调用记录后批量提交；ANGLE 的 Vulkan backend 有 render-pass/framebuffer 状态与 pipeline 缓存，依据 attachment / dependency 管理 pass。 | 可借鉴 pass compatibility key、减少冗余切换、统计 render-pass split 和 barrier 原因。AndWellU 本身已批量录制 Vulkan 命令；更大的机会是识别可以 discard 的 LOAD/STORE、避免不必要分割。ANGLE 的 OpenGL 语义、驱动 workaround 不能直接移植；“renderpass cache”本身不减少像素着色。参考：[ANGLE Vulkan backend](https://chromium.googlesource.com/angle/angle/+/main/src/libANGLE/renderer/vulkan/)。
| **Dawn** | WebGPU 实现通过 `CommandBuffer` 记录工作，再由队列提交；Vulkan backend 复用 recording context、处理提交与资源生命周期。 | 可参考命令记录/资源重用、fenced deletion 的工程结构。当前 AndWellU 已有 command-buffer/fence 环和延迟资源释放，所以换成 Dawn 式抽象并不会凭空减少 250 个 pass 或 GPU 算术量。参考：[Dawn Vulkan QueueVk.cpp](https://dawn.googlesource.com/dawn/+/refs/heads/main/src/dawn/native/vulkan/QueueVk.cpp)。
| **V8 / Chromium JS** | V8 用运行时反馈和分层 JIT（Ignition、Sparkplug、Maglev、TurboFan）在编译成本与热代码质量间折中；对象形状与 inline cache 降低动态属性查找开销。 | 只适合 PPC guest CPU 的诊断/热点编译/单槽返回 inline-cache 借鉴；PPC→AArch64 已有 JIT，叠加完整多层 JIT成本很高。对 Adreno GPU timestamp、RT 带宽和 readback 等待几乎无直接作用。参考：[V8 Maglev](https://v8.dev/blog/maglev)、[V8 Fast Properties](https://v8.dev/blog/fast-properties)。
| **FEX-Emu** | x86/x86-64 on ARM64 的动态重编译器，采用翻译块、dispatch/cache 及块链接等方式减少 guest 控制流回到 dispatcher 的次数。 | 有助于设计 PPC JIT 直链与 invalidate/unlink 账本，但当前问题主要是 GPU 饱和，且 guest CPU 改动无法把 GPU 时间戳直接砍半。不能搬用 x86 flags/ABI/IR。参考：[FEX](https://github.com/FEX-Emu/FEX)、[FEX dispatcher](https://github.com/FEX-Emu/FEX/tree/main/FEXCore/Source/Interface/Core/Dispatcher)。
| **PPSSPP** | MIPS CPU JIT / block cache；图形侧提供后端、内部 rendering resolution 及 framebuffer/GE 语义相关选项。 | 值得借鉴可切换 internal resolution、按 GPU 成本做用户可控降级，并用图形回归测试。PSP 的 framebuffer/效果与 Wii U GX2 不同，不能照搬其“跳过缓冲访问”作为无害优化。分辨率缩放可减像素，但 AndWellU 必须优先排除 CPU readback 和 1024×2048 不随主画面缩放的目标。参考：[PPSSPP](https://github.com/hrydgard/ppsspp)、[FramebufferManagerCommon.cpp](https://github.com/hrydgard/ppsspp/blob/master/GPU/Common/FramebufferManagerCommon.cpp)。
| **Vita3K** | PS Vita 模拟器，CPU/GPU 需要跨架构实现，图形后端通过 host API 映射 guest 图形语义，并持续增加兼容性与缓存机制。 | 可借鉴“先识别 guest GPU workload/拷贝语义，再谈 host 优化”的原则；无公开、可直接移植且能降低本场景 Adreno 630 fill/attachment 成本的单一机制。其性能数据也不能作为 Odin 的预测值。参考：[Vita3K](https://github.com/Vita3K/Vita3K)。
| **WAMR** | fast interpreter 使用预解码/快速 opcode dispatch，并保留 linear memory 边界检查；可在解释执行与 JIT/LLVM 之间按配置取舍。 | 只适用于 AndWellU guest CPU 的解释器占比高、dispatch 被证实为热点时；PIKMIN 3 当前 GPU-bound 证据强，增加解释器或边界检查并不解决 GPU 时间。不能用 WASM linear-memory 方案替换项目已有直接映射。参考：[WAMR fast interpreter](https://github.com/bytecodealliance/wasm-micro-runtime/blob/main/core/iwasm/interpreter/wasm_interp_fast.c)。
| **SwiftShader** | Google 的 CPU 软件 Vulkan 实现，通过 CPU 多线程完成图形工作，以可移植性/正确性为目标，不是调用 Adreno 的加速层。 | 可作 Vulkan 行为/debug 的软件参照，**不能**作为此设备性能路径：当前 CPU 的 guest + command 已占约两核，软件光栅会把更多 GPU 像素工作压到 CPU，预期更慢。参考：[SwiftShader](https://github.com/google/swiftshader)。
| **Yuzu / Citra** | 常见可借鉴项是 shader/pipeline disk cache、异步编译和可选内部分辨率缩放；异步编译主要避免首次 shader 编译卡顿。 | 对冷启动 hitch 有帮助；本场景已处于稳定雪地场景且 GPU busy 99%，pipeline cache 不会消除每帧重复的 fragment/attachment 工作。跳过未就绪 draw 或“异步化”必要渲染可能变成漏绘，不应计入平均吞吐收益。
| **Dolphin** | PPC JIT 有 block cache/linking 与 downcount 优化；图形侧跟踪 EFB copy/readback，提供性能/兼容性取舍选项。 | guest JIT 链接可改善 CPU；EFB/readback 路径是调查 AndWellU 回读热区的类比。Dolphin 的 EFB 读回语义不等于 GX2 unified-memory/texture cache，不能用全局忽略 GPU→CPU 更新代替逐纹理证明。参考：[Dolphin JIT](https://github.com/dolphin-emu/dolphin/tree/master/Source/Core/Core/PowerPC)、[Dolphin JitBase.cpp](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/Core/PowerPC/JitCommon/JitBase.cpp)。
| **Cemu 上游** | 本仓库基于 Cemu/Latte 体系；texture cache、surface copy、render target、Vulkan pipeline 已具备相应抽象。 | 最优先的可复用经验是上游语义与现存机制，而不是外部模拟器“优化技巧”。对 attachment 的 discard、surface copy 或 resize 必须逐项符合 GX2 读写/alias 规则；不建议从其他主机抄 skip pass hack。
| **Box64** | x86-64→ARM64 动态重编译，dispatch、block linking、代码缓存及自修改代码失效协同设计。 | 为 guest JIT 控制流优化提供参考；不适用于 GPU pass、显存流量或同步 readback。必须连同反向失效、代码生命周期与多核安全实现，不能只加直跳。参考：[Box64](https://github.com/ptitSeb/box64)。

## 5. 分阶段路线图与量化验收

所有阶段均以相同存档/输入路径、雪地开场对话、亮屏、1080p surface、同一包和同一设置为准。先预热 shader/pipeline，再跑每组至少 3 次稳态样本；之后做 15–30 分钟热稳态复测。记录中位数、p95/p99，不以一段平均 FPS 下结论。

### 阶段 0：基准与归因（约 1–2 人日）

**工作**：不改用户设备设置；采集 `[F]` 的 `ft/idle/fence/async/dcCpu`、`[S]` 的 `gpu/pass/attL/attS/dc/upCpy/rt`，simpleperf 分别 profile `JNISurfaceTextu`、3 个 `OSSched`；按纹理地址记录两种 readback 发起路径及等待。剔除 trace 写盘时间和 profile 自身开销。

**门槛**：同场景 3 次 fps 中位数差异 ≤5%；能把 readback 的主要触发地址/尺寸/调用路径和每帧等待量关联起来；确认 250 pass 的尺寸与 split 组成；采样结果与每帧 trace 不矛盾。否则只继续测量，不实施语义优化。

### 阶段 1：读回与命令 CPU 原型（约 3–7 人日）

**工作**：仅对已确认的、同一帧可复用或不必立即对 guest 可见的读回尝试局部批处理/去重/缩小数据范围；对必要同步保留强制刷新。用现有 Vulkan `inflight=1/2` 做纯 A/B。针对 `draw_execute`、buffer/snapshot 上传和 submit/reset/end 的样本热点做单项实验。

**门槛**：在完全相同的图像/游戏状态上，命令 CPU ≤45 ms/帧并至少降低 15%；GPU timestamp 不增加、无额外 stall；texture readback 后 guest RAM hash/帧间一致；0 花屏/错误/崩溃，音频与输入延迟不退化。该门槛是阶段性，不等于达标。

### 阶段 2：分辨率与 attachment 成本（约 1–2 周）

**工作**：从白名单式 profile 实验开始，把可验证的主 1280×720 场景 RT 逐级缩到 960×540、854×480、640×360；1080p 输出链保持不变。并行评估全覆盖 attachment 的 discard load、最后一次使用后的 store discard 和可安全合并的 pass；逐个保留回滚开关。

**门槛**：候选配置 GPU timestamp p95 ≤30 ms/帧（给系统合成/同步留余量），命令线程 p95 ≤30 ms/帧；fps 中位数 ≥30，p95/p99 呈现间隔接近 ≤33.3 ms；目标 render target 确认按预期变小，而 readback/copy 纹理不被误缩。逐游戏场景截图比对，重点检查阴影、alpha、反馈、抗锯齿、UI 与帧间持久纹理。

### 阶段 3：热态稳定性 / 发布决策（至少 1–2 周含回归）

**工作**：以最佳画质/速度平衡配置在相同亮屏场景热稳态跑 15–30 分钟；复测几个需要 CPU 读回、超大离屏目标、多个 RT 的兼容性场景；记录设备温度、gpuclk/busy、CPU 线程频率、SurfaceFlinger 实际呈现间隔。

**门槛**：热稳态仍 ≥30 fps，连续 10 分钟 p95 帧时间 ≤33.3 ms，p99 不持续越过 40 ms，热降频后仍不掉到 30 以下；无 shader 缺失、读回差异、崩溃、明显输入延迟或音频 underrun。若只能冷机短时达标，判定目标失败。

## 6. 达不到时的保底/降级

1. **先将主场景内部渲染降到 854×480 或 640×360，输出仍 1920×1080**：可保住屏幕模式/视频输出刷新，但非原生内部画质。854×480 像素约为 720p 的 44%；640×360 约 25%。这是有较大 GPU 收益可能的最低风险产品方向，但只有被明确识别为主场景且无 CPU readback 的 RT 才能加入。超大 1024×2048 目标仍需单独判断，不能假设跟随主画面比例。
2. **动态分辨率**：按 GPU timestamp p95 / `gpuclk` 在 720/540/480/360p 档位间切换，迟滞至少数十帧，避免剧烈跳变；在负载下降后再缓慢升档。最终输出固定 1080p。实现成本约 1 周，额外风险是闪烁/画质呼吸、读回尺寸不匹配和内部 viewport 不一致。若不同 RT 无法安全统一 resize，则只在确认过的游戏 profile 使用静态低分辨率。
3. **降低图形效果**：只对能定位的昂贵效果做 profile-specific setting（如高成本阴影/后处理、额外采样、超大离屏面）；预估可省 0–10+ ms GPU，但必须知道具体 shader/pass。优先提供显式“兼容性/性能”选项，不能以全局丢 pass 实现。
4. **30 Hz 输出节奏但渲染低于 30 fps（重复帧）**：能让 Surface 以 30Hz 重复显示上一帧，不等于模拟器游戏场景达到 30fps，不能宣称达标。
5. **跳过非必要 UI / GamePad 渲染**：如果渲染当前只显示电视画面可考虑关闭非必要 secondary surface，但报告数据未证明 Pad pass 是主要成本，预期 GPU 收益很有限，且可能破坏游戏 UI / 输入提示。

## 7. 不适用 / 高风险 / 别做

* 不要把 1024×2048、640×368 等纹理按名字或尺寸直接降分辨率；先看 format、tile、用途、alias、读回与 copy 关系。
* 不要全局关闭 `enableReadback`、忽略 `LatteSurfaceCopy`、跳过 guest sync 或只为跑分丢弃 GPU draw。会破坏 unified-memory 可见性、CPU 生成纹理、反馈和后续帧持久内容。
* 不要把硬编码 LOAD/STORE 直接替换成 `DONT_CARE`/`DONT_STORE`。先证明完整覆盖和最后使用点，再按路径开白名单。
* 不要把 Vulkan in-flight 拉到最大、删除 fence、关 memory barrier 或提高 async compile 到会丢绘制。高延迟、资源环重用竞态和 silent corruption 均可能出现。
* 不要期待 V8/FEX/Box64/Dolphin JIT、ThinLTO、PGO、JIT code cache 回收、音频 SPSC、帧率提示、`Surface.setFrameRate` 提供 2× GPU 吞吐。前几者是 guest/host CPU 优化，后几项主要改善 hitch、抖动、音频或显示节奏。
* 不要采用 SwiftShader、CPU 光栅或额外软件 tile pass；当前设备 CPU 已经有重负载，可能让 command/guest CPU 更慢。
* 不要对 `PPCTimer_*` 的 8.2% 样本直接投入大型改造，也不要盲目重写 buffer cache；先证实采样计时噪声和上传量。
* 不要以熄屏/低亮度跑分推断性能；Odin 的 GPU DVFS 对结果影响已实测明显。也不要通过绑核、提权、固定高频等方式掩盖算法工作量或依赖未授权设备设置。

## 8. 验证方法：证明收益、排除降频假象

1. **固定用例与输出**：从同一雪地对话存档/输入回放开始；shader/pipeline 预热完成后记录至少 60 秒，重复 3–5 次，再做热稳态长测。记录 swapchain 1920×1080、应用内 fps/frame time、SurfaceFlinger 实际 present 时间戳；区分渲染 fps 和重复呈现 fps。
2. **逐项单变量 A/B**：同 APK / 同数据 / 同亮度 / 同温度区间，每轮只改一项（readback、分辨率、pass load/store、inflight）。记录平均、p50/p95/p99，不把同一秒的 `[S]` 数字与单帧 `[F]` 直接相加。每次都验证图像、guest 内存、音频、控制输入。
3. **GPU 指标**：记录 `[S] gpu` 的时间窗、时间戳 samples 数、`pass/attL/attS/rt`；目标是 frame GPU timestamp 实际降至 30fps 预算附近，而不是只看 busy 或 fps overlay。若有可用 Adreno/Perfetto GPU counter，再收集实际 external memory read/write 与 shader/tiler 利用率，用以验证 24GB/s 上限模型。
4. **CPU 指标**：simpleperf 记录命令线程和 `OSSched` 各线程的 cycles、instructions、running/runnable/blocked；核对 `dcCpu`、`async`、`fence`、submit/reset/end、BufferCache 和 snapshot。确认每条必须串行的线程在目标 30fps 下都不超过约 33 ms/帧（或累计 ≤1000 ms/s）。
5. **排除 DVFS/热状态混淆**：同亮屏条件记录 gpuclk、busy、温度和 CPU 频率；比较同一频率区间的 A/B，报告原始 GPU ms 和按频率归一化的工作量估计。若 GPU 降频后 fps 下降，不能把不同频率样本误判为代码回归；若低分辨率使 DVFS 自动降频但 GPU ms/frame 变少、fps 达标，这是有效收益，但需再热稳态确认不会反向降频。710 MHz 接近 787 MHz 上限的数据说明仅靠“让 GPU 多升频”不现实。
6. **观测工具开销**：性能宣称使用关闭高开销 profiler/log 的构建或运行状态；另跑一次带计数器定位。报告每次计数窗口和文件 I/O 开销，避免将 trace 写入 `/sdcard` 的阻塞误认为模拟器耗时。
7. **最终可复现标准**：同一配置热稳态 3 次，30 fps 以上；10 分钟窗口 p95 ≤33.3 ms、p99 无持续超预算；呈现间隔与模拟器渲染 fps 相符；GPU/CPU 频率、温度可解释；画质/游戏逻辑正确。任一项不满足都不能称为“稳定 1080p30”。

## 9. 总结

Odin 在当前 PIKMIN 3 雪地场景下，不是“少量 Vulkan 调参就能从 14 跳到 30”的状态：GPU 时间戳约占满每秒可用时间、gpuclk 已接近上限；命令线程单帧成本也明显超过 33.3 ms。保持 720p 内部场景和完整画质时，30Hz 基本不可行。若把目标解释为“1080p 显示输出”，允许降低内部渲染分辨率，并且能证实/修复 readback 等待、缩减真实外存 pass 成本，同时让串行命令线程低于预算，则可做一轮有回退的原型验证；目前仍是约 20–35% 的条件性机会，不是已证实结论。
