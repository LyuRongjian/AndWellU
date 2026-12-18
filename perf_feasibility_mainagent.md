# Odin 1080p@30Hz 可行性报告（主 Agent / 豆包版）

- 日期：2026-12-19
- 对象：AndWellU（Wii U 模拟器），仓库 `C:\Users\lvron\Desktop\AndWellU`，main，HEAD `45a21065`
- 设备：Odin（SDM845 / Adreno 630 / Android 10 / 1920×1080 横屏 / 包名 `dev.andwellu.emulator.debug`）
- 场景：PIKMIN 3 雪地开场对话场景（重场景，之前 Copilot 多轮优化卡在这里）
- 数据来源：Odin WiFi adb 实时采集（2026-12-19 06:55–06:56，亮屏，GPU 710MHz）+ simpleperf + 源码阅读

> 独立性说明：本报告与 `perf_feasibility_copilot.md` 由两个 agent 各自独立完成，互不参考。

---

## 0. 结论摘要

**硬目标**：Odin 上 PIKMIN 3 游戏场景稳定 **1080p 输出 30Hz**（帧预算 33.3ms）。

**现状（同一场景实测）**：13.7–14.1 fps，帧时间 70–73ms。帧时间由两个同时顶格的瓶颈决定：

| 侧 | 实测 / 帧 | 30fps 预算 | 需要降幅 |
|---|---:|---:|---:|
| GPU（710MHz，99% busy，命令缓冲时间戳） | ~71ms | ≤28ms | **−60%** |
| 渲染命令线程（单核 100%，cmd 计时） | ~58ms（另有等 guest ~14ms） | ≤26ms | **−55%** |
| guest CPU（3 个 OSSched 线程） | 合计 ~0.95 核（早期采样） | 需复核 | 第三位 |

**判决（定量推理见第 1、5 节）**：

1. **不降画质、不改渲染路径，纯靠优化手段达到 30fps：可能性中低，约 30–40%。** 因为需要 GPU 与命令线程**同时**各砍 55–60%，并且 SDM845 的 LPDDR4X 带宽天花板（29.9GB/s 理论）在 30fps 下会被当前附件流量（估算 24GB/s → 线性放大到 52GB/s）击穿，必须把每帧附件流量从 ~1.75GB 压到 ~0.6GB 以下。
2. **允许「动态分辨率 / 内部分辨率降档」兜底：可能性高，约 80%。** 1080p 只是输出/上屏（上屏链 ~5.4ms/帧 CPU，其中放大 quad ~1.6–1.8ms/帧），游戏内部本来就是 1280×720 再放大；把内部 RT 按 GPU 负载在 720p↔540p 档位自适应，GPU 成本近似按像素数缩放（0.56×），是几乎零正确性风险的保底路径，输出仍然是 1080p@30Hz。
3. **真·内部 1080p 渲染（像素 ×2.25）：不可行。** 当前 720p 内部 RT 已经 71ms/帧，×2.25 后 GPU 至少 150ms 起。
4. 这里「1080p 30Hz」按「**1920×1080 输出 + 30fps**」理解；该口径下 1080p 输出本身不是瓶颈（见 1.2）。

---

## 1. 目标口径与预算

### 1.1 实测帧时间拆解（2026-12-19 06:55，亮屏）

`[S]` 行（每秒统计）在 13.7–14.1fps 时：

| 字段 | 实测（ms/s 或 /s） | 折合 /帧 | 说明 |
|---|---:|---:|---|
| fps | 13.7–14.1 | — | 帧时间 ft 70–73ms（`[F]` 行） |
| gpu（命令缓冲 GPU 时间戳） | 962–1060 | 69–76ms | 与帧时间几乎相等 → GPU 是墙 |
| cmd（命令线程 parse+execute） | 782–833 | 56–60ms | 单核 100% |
| idle（命令线程等 guest） | — | ~14ms | `[F]` 行 idle 3.1–26.3ms，均值 ~14.4 |
| gpuclk / gpu_busy | 710MHz / 99% | — | max_gpuclk 787MHz |
| pass | 3410–3638 | ~250 | 每帧 250 个 render pass |
| attL = attS | 11.6–12.4 GB/s（各） | 合计 ~1.75GB | **上限估算**（见 1.3） |
| rt 榜首 1280×720 | 7.8–8.3 GB/s，1198–1282 次/s | ~87 次/帧，0.56–0.60GB | 游戏主 720p RT |
| rt 1024×2048 | 2.5–2.7 GB/s，634–672 次/s | ~46 次/帧，~0.19GB | 疑似 depth/阴影类大 RT |
| rt 640×368 | 1.4–1.5 GB/s，1092–1174 次/s | ~80 次/帧，~0.11GB | 小 RT，pass 极碎 |
| rt 864×480 | ~0.07 GB/s，45–48 次/s | ~3 次/帧 | 小头 |
| clrC | 602–645 | ~43–46/帧 | clear 次数 |
| dc（draw） | dcFirst 8805–9395/s + dcCont 6202–6645/s | ~1080–1150/帧 | 平均每 pass 仅 ~4 个 draw |
| upCpy | 16.9–17.1 | ~1.2ms | 纹理上传拷贝 |

`[P]` 行（上屏路径，CPU 侧 HLE 计时）：`clr=9.9ms/225`、`scanCpy=26.2ms/30`、`swapScan=12.6ms/15`、`quad=24.2ms/15`（每次 ~1.6ms，每秒 ~15 次 ≈ 1 次/帧）、`surfSync=5.8ms/9320`、`imgui=1.7ms/15` → 合计约 75ms/s ≈ **5.4ms/帧**；其中 1280×720 → 1920×1080 的放大 quad 约 1.6–1.8ms/帧，与 simpleperf 里 `copyToBackbuffer/DrawBackbufferQuad` 3.3%（≈1.9ms/帧）一致。GPU 侧只是一个全屏 quad，相对 71ms 的 GPU 时间很小（未单独拆分）。

> 更正：先前口头报的「quad ≈0.2ms/帧」是把 ms/秒 和「/15 次」读串了；正确是 ~1.6–1.8ms/帧。上屏整链 ~5.4ms/帧（占 33.3ms 预算约 16%），不是零，但也不是主墙。

> 采样注意：熄屏时系统 DVFS 把 GPU 压到 520MHz、busy 53–68%、只有 7–8fps；以上全部是**亮屏 710MHz** 的数据，不能拿熄屏数据当基线。

### 1.2 「1080p」在哪

- 输出面是 1920×1080（`SwapchainInfoVk`），游戏内部 RT 是 1280×720，最后一步 upscale。
- 上屏链（`[P]` 合计）~5.4ms/帧 CPU，其中 `quad` 放大 ~1.6–1.8ms/帧；simpleperf 里 `copyToBackbuffer/DrawBackbufferQuad` 只占 3.3%（≈1.9ms/帧）。→ **1080p 输出本身不是瓶颈**（占预算 ~16%），但也不是 0；优化它收益有限（最多 ~5ms/帧）。
- 想靠「内部真 1080p」满足 1080p 是反方向，见第 6 节。

### 1.3 数据可信度标注

- **实测硬数据**：fps、ft、gpu 时间戳、cmd、idle、gpuclk、gpu_busy、pass 数量、rt 分布、clrC、simpleperf 占比。
- **估算上限**：`attL/attS`、`rt=面积×bpp` 都是按「每 pass 全量 LOAD+STORE」算的**上限**（代码注释明说：上游硬编码 loadOp=LOAD / storeOp=STORE，见 `VulkanRendererCore.cpp:1806–1823`）。实际驱动可能少读/少写，但**这个数字本身就是最有价值的信号**：250 个 pass/帧里有大量全量 LOAD/STORE。
- **待证实**：纹理回读到底是谁在触发（哪个 texture、多少次、多少字节）；71ms 里 shader / 带宽 / 附件 load-store 各占多少（之前 Copilot 的采样方式会同步扰动，不能用来拆分）；GPU 99% busy 下是 compute/bandwidth 还是 tiler 的哪一段。

### 1.4 带宽天花板（最硬的约束）

- SDM845：LPDDR4X-3733，64-bit 总线 → 理论 **29.9 GB/s**。
- 当前估算附件流量 24 GB/s @13.9fps（1.75GB/帧）。若帧率线性提到 30fps：**52 GB/s = 理论峰值的 1.7 倍**，不可能。
- 即使考虑 tile 缓存吸收一部分、估算偏高，30fps 下每帧的附件读写也必须压到 **~0.6GB/帧以内**（29.9GB/s×60%÷30 ≈ 0.6GB）→ **每帧附件流量要砍约 3 倍**。这决定了「只优化 shader 或只优化 CPU」都达不到目标。

---

## 2. 瓶颈定量拆解

### 2.1 GPU（71ms/帧，99% busy @710MHz）

- **量**：~250 pass/帧、~1100 draw/帧（平均 4.3 draw/pass）、~44 clear/帧、附件估算 ~1.75GB/帧（~24GB/s）。
- **结构**：
  - 1280×720：~87 次/帧（≈ 0.58GB/帧）——几乎全是「全屏大小的 RT，整张 LOAD+STORE」，说明 720p 层叠了很多 post-process / 中间合成 pass。
  - 1024×2048：~46 次/帧（大尺寸，可能是 depth/阴影或分块缓冲）。
  - 640×368：~80 次/帧 —— 极小 RT + 超多 pass，典型的「每 draw 一个 pass」或 render-to-texture ping-pong。
- **为什么重要**：Adreno 是 tile-based（有 GMEM）。每个 render pass 的 begin/end = tiler 的 resolve + 全量 LOAD/STORE + barrier。250 pass/帧意味着每帧几百次 tiler 切换，**这和带宽、GPU 时间高度相关**。
- **未知**：GPU timestamp 只能精确到 command buffer 级；每类 pass 的 GPU 耗时未拆分。要回答「71ms 里哪类 pass 占多少」必须做低频分组采样或加 per-pass timestamp。

### 2.2 渲染命令线程（58ms/帧，单核 100%，另 idle ~14ms）

simpleperf（`JNISurfaceTextu`，即 `Latte_ThreadEntry→LatteCP_ProcessRingbuffer` 所在线程；1687 样本；与亮屏 cmd 每秒忙时接近）按 58ms/帧 折算：

| 热点 | 占比 | 折合 ms/帧 | 说明 / 代码锚点 |
|---|---:|---:|---|
| `LatteTextureReadback_UpdateFinishedTransfers` | 22.6% | **~13.1** | 回读完成 + `LatteTextureLoader_writeReadbackTextureToMemory` 的 memcpy 回 guest 内存（`LatteTextureReadback.cpp:102–161`）；`[F] async` 10–22ms/帧印证同一件事。触发点：`LatteRenderTarget_trackUpdates` 对 `enableReadback` 纹理调 `LatteTextureReadback_Initate`（`LatteRenderTarget.cpp:712–727`）；`LatteSurfaceCopy.cpp:168–182` 的 tiled→linear 也触发。 |
| `draw_execute`（first 15.5% + continued 3.1%） | 19.6% | ~11.4 | draw 提交：状态绑定、descriptor、vkCmdDraw（`VulkanRendererCore.cpp:2140 / 2446`） |
| buffer/attribute cache 一组 | Sync 7.4% + memcmp 6.5% + WyRecordAttribSnapshot 5.3% + WyCaptureAttribSnapshot 4.3% + WyBindFromSnapshot 3.8% | ~12–15（互相有重叠） | snapshot diff（memcmp）、属性快照捕获/记录/绑定；`WyInvalidateGpuSnapshotWrites` 0.7% |
| `SubmitCommandBuffer` | 8.3% | ~4.8 | 含 qglinternal：vkEndCommandBuffer 2.8%、vkResetCommandBuffer 4.0%（`VulkanRenderer.cpp:~2307–2344`） |
| `PPCTimer_*` | 8.2% | ~4.8 | **可疑**：PPCTimer_start 实际只在 CafeSystem.cpp:390 调用一次，大概率是 fp 调用图符号归因噪声，需要核实 |
| `copyToBackbuffer` / `DrawBackbufferQuad` | 3.3% | ~1.9 | 1080p 输出上屏，小头 |
| `LatteTexture_updateTextures` | 2.7% | ~1.6 | 纹理上传 |
| `LatteCP_readU32Deprc`（自旋） | 3.5% | 含在 idle | 等 guest |

结论：**CPU 侧不是「一个」热点，而是三块差不多的硬成本**：纹理回读 ~13ms、draw_execute ~11ms、buffer/attr cache ~12–15ms，加 submit/reset ~5ms。要把 58ms 砍到 26ms，需要 ~32ms 的减法，基本要求「三块都要砍掉一半」。

### 2.3 guest CPU（第三位，现在紧但不卡死）

- 3 个 `OSSched` 线程（core=1/0/2）合计 ~0.95 核（早期 7.8fps 状态下采样）；亮屏 13.9fps 下命令线程每帧 idle 等 guest ~14ms（占 20%）。
- 一旦 GPU 和命令线程都往 30fps 压，guest 需要从「0.95 核 / 71ms 帧」提到「~2 核 / 33ms 帧」的节奏（4×A75 大核 + 4×A55 小核，需要确认调度在大核上）。
- 因此：**guest 不是现在的第一瓶颈，但很容易成为下一个墙**，必须和 GPU/命令线程一起盯。

---

## 3. 可借鉴的外部项目（逐项说明适用/不适用）

| 项目 | 核心机制 | 能否用/怎么用 | 判断 |
|---|---|---|---|
| **PPSSPP**（Vulkan 后端） | VulkanRenderManager：**同 FBO 连续 draw 不拆 pass**（render pass 合并/延迟收尾）；乱序/延迟绘制提交；附件 load/store 按需，不无谓 LOAD；只在 guest 真要读时做纹理回读；GPU 命令放到独立线程 | 结构与 AndWellU 最像（都是「主命令线程 + Vulkan 录制 + 游戏 HP 式提交」）。**直接可抄**：①同 FBO 连续 pass 合并（目标 250→几十）；②LOAD/STORE 按需（省附件流量）；③减少纹理回读 | **高适用**：对应 2.1 的 G1/G2 与 2.2 的 C1 |
| **Vita3K** | Vulkan：pipeline cache 复用、descriptor 更新复用、renderpass 复用；纹理缓存/格式重解释；内存映射（memory mapping）；延迟 flush | 借鉴「pipeline/descriptor 复用、renderpass 缓存复用」减少每 draw 录制开销和 vkEnd/vkReset；「内存映射」减轻 guest 内存访问 | 中适用：对 draw_execute / Submit 的固定开销 |
| **Chromium / ANGLE / Dawn** | ANGLE Vulkan：renderpass 跟踪 + load/store 最小化、implicit resolve、pipeline cache、descriptor 池；Chromium GPU 进程：command buffer 批处理、GPU scheduler 多线程录制；Dawn：render pass encoder 按 barrier 合并；V8：内联缓存/tier-up | ①load/store 最小化的状态跟踪做法；②**把录制拆到第二个线程**（我们现在只有 1 个 CPU 线程做全部 parse+录制，CPU 大核有 4 个，guest 只占 ~1 核，可以做「并行录制」）；③V8 的 tier-up 对 guest JIT 有参考但不是本轮瓶颈 | 中高适用：多线程录制与 pass 合并 |
| **FEX-Emu**（ARM64 上跑 x86 JIT） | block linking / 直接跳转、tail-call 消除、TSO 内存模型去掉冗余 barrier、常驻代码缓存管理 | 本质是「guest 执行引擎提速」。我们 guest 线程当前 ~0.95 核且是第三瓶颈，只有在 GPU+命令线程降下来后才轮到它；到那时可借鉴 block linking / dispatch 优化 | 本轮**不适用**（列为下一阶段） |
| **WAMR** | 分层执行（fast interpreter / AOT / JIT 混合）、延迟编译、内存池分配器 | 分层/延迟编译可减少 JIT worker 抢占 CPU（当前 JIT 不是热点）；内存池化对 buffer/attr cache 的临时缓冲有意义 | 低—中适用，不是主打 |
| **SwiftShader** | CPU 多线程 tile-based 光栅化、shader JIT、批量延迟提交 | ①「用 CPU 补 GPU」不可行（CPU 已 1 核满 + guest 要 ~1 核）；②可借鉴「分块并行」用于**并行录制 / memcpy 回读 / 纹理上传解码**等可并行子任务 | 仅「并行化思路」适用，整体不适用 |
| **Yuzu / Ryujinx / Dolphin（补充）** | Yuzu：framebuffer cache、GPU 端 async readback（不阻塞命令线程）、pipeline 预热；Dolphin：EFB copy 延迟/合并、ubershader、dual-core | Dolphin 的「EFB copy 延迟/合并」与我们「纹理回读 13ms/帧」同构；Yuzu 的「GPU 侧 async readback」=> 把回读做成 GPU-GPU copy + 延迟或异步 | **中高适用**：直接打 2.2 的 C1 |
| **Cemu 上游（补充）** | 同源代码；新版本的 Vulkan 优化（renderpass、shader、纹理） | 直接对上游 git 历史做 diff 看这几年 perf 改动，能省很多试错 | 高适用（信息源） |

---

## 4. 候选方案清单（按优先级，含预计收益/成本/风险/锚点）

### P0 诊断（1–2 天）—— 先有数据再动手

| 编号 | 内容 | 产出 |
|---|---|---|
| D1 | **纹理回读画像**：在 `LatteTextureReadback_Initate` 按 texture（physAddr / 尺寸 / 格式 / 触发点：trackUpdates 还是 surfaceCopy）每帧计数 + 字节数；列 Top 10 | 回答「回读是谁、多频繁、多大」；决定 C1 怎么做 |
| D2 | **pass 构成画像**：每帧 pass 按 FBO(尺寸) / 是否 clear 开头 / draw 数 / 是否同 FBO 被拆开分桶；统计「同 FBO 相邻 pass 被拆的原因」 | 找 G2 合并空间与 G3 可删 pass |
| D3 | **GPU 分组计时**：按 pass 类型（或 64 pass 分组）低频采样 GPU timestamp；把 71ms 拆成 几大类 | 决定 GPU 侧先砍哪块（避免盲改） |

> 已有 base：`[S]` 行、`[F]` 行、`[P]` 行、`[O]` 行（`opTop=32: ~800ms/s` 等）。这些是已经有的，可直接用。

### P1 GPU 减负（目标 71→≤28ms，−60%）

| 编号 | 方案 | 预计收益 | 成本 | 风险 | 锚点 |
|---|---|---|---|---|---|
| G1 | **附件 LOAD/STORE 按需**：跟踪 RT 生命周期 —— 首次使用(不读旧值)→LOAD_OP_DONT_CARE；死写（无消费者）→STORE_OP_DONT_CARE；stencil 同理。上游现在硬编码 LOAD/STORE | 附件流量 −30~50%（对应 GPU −15~25ms） | 2–4 人日 | 中：需完整生命周期跟踪，错一步→画面花屏/某些场景错。之前单点试过「R16 DONT_CARE」无效，说明要**系统性**做而非只改一种格式 | `VulkanRendererCore.cpp:1806–1823`（att 估算注释）、`CachedFBOVk.cpp` |
| G2 | **同 FBO 连续 pass 合并**（PPSSPP 式）：连续 beginRenderPass 的 FBO 相同且中间只有状态切换时不结束 pass；250→目标 <100 | pass 数 −60%+ → GPU −10~20%；CPU draw_execute 也会降 | 2–4 人日 | 中：clear、feedback loop、depth-only 边界要处理对 | VulkanRendererCore.cpp 的 pass 管理；`[S] pass=` |
| G3 | **删无效 pass / clear 合并**：全屏 clear 后全屏覆盖、空 pass、被后续完全覆盖的中间 RT；44 clear/帧 的合并 | 视 D2（估计 −3~10%） | 1–3 人日 | 低—中 | `[S] clrC`、`[S] rt=` |
| G4 | **1024×2048（46 次/帧）与 640×368（80 次/帧）做针对性缩水/复用**（是否 shadow/depth 可降采样、是否 ping-pong 可合并） | 视 D2/D3 | 1–3 人日 | 中 | `[S] rt=` |
| G5 | **纹理上传/回读走 GPU-GPU copy**，去掉 CPU 往返与多余格式转换；回读改成 GPU copy + 异步，不阻塞命令线程 | CPU −13ms；GPU 不变或略增 | 2–4 人日 | 中：guest 内存语义 | `LatteTextureReadback.cpp` |
| G6 | pipeline cache / shader module / descriptor 复用，减少每 draw 重建 | CPU −2~4ms | 1–2 人日 | 低 | `VulkanRenderer.cpp` 录制路径 |
| G7 | **动态分辨率兜底**：内部 RT 1280×720↔960×540（按 GPU 负载切换，输出仍是 1920×1080） | GPU 近似 ×0.56 → 71→~40ms（若配合 G1/G2 会进 30ms 内） | 1–2 人日 | 低（画质略软，无正确性风险） | 参考 PPSSPP/Vita3K 动态分辨率 |

### P2 命令线程减负（目标 58→≤26ms，−55%）

| 编号 | 方案 | 预计收益 | 成本 | 风险 | 锚点 |
|---|---|---|---|---|---|
| C1 | **纹理回读降本**：先 D1 定位；能延后/合并/缩小尺寸的就做；合并 memcpy 与格式转换；必要时把回读 memcpy 放到 worker 线程并行 | −8~13ms | 2–5 人日 | 中（正确性/同步） | `LatteTextureReadback.cpp:102–161`、`LatteRenderTarget.cpp:712–727`、`LatteSurfaceCopy.cpp:168–182` |
| C2 | **buffer/attr cache 减负**：快照 diff 的 memcmp（6.5%）→ 脏标记/哈希；减少每 draw 重建/记录/绑定快照；批量上传 | −8~10ms | 3–6 人日 | 中高（顶点错位→画面错） | `VulkanRenderer.cpp` Wy*AttribSnapshot |
| C3 | **draw_execute 减负**：pipeline/descriptor 缓存命中、减少 vkCmdSet*、相邻同状态 draw 合并、减少每 draw 的 pass 状态查询 | −4~6ms | 2–4 人日 | 中 | `VulkanRendererCore.cpp:2140/2446` |
| C4 | **Submit/Reset**：vkResetCommandBuffer 每次 reset → 用 command pool reset / 多 buffer 复用；减少 command buffer 数量 | −2~3ms | 1–2 人日 | 低 | `VulkanRenderer.cpp:~2307–2344` |
| C5 | **核实 PPCTimer 8.2%**（疑似符号噪声）；若真实存在则优化 | 0~4ms | 0.5 人日 | 低 | `CafeSystem.cpp:390` |
| C6 | **并行化**：把回读 memcpy、纹理上传解码、部分录制拆到 worker 线程（参考 Chromium GPU scheduler / SwiftShader 分块并行） | −5~10ms | 3–6 人日 | 中高（并发正确性） | — |
| C7 | **guest JIT 提速**（第三阶段）：若 P1+P2 后 idle 变大（guest 变墙），再参考 FEX-Emu / PPSSPP 优化 JIT（block linking、dispatch） | 视测量 | — | — | `PPCCoreExec` |

### P3 「账本」（粗略线性推算，供判断可行性）

帧时间 ≈ max(GPU, 命令线程 busy + 等 guest 14ms)：

| 阶段 | GPU/帧 | 命令线程 /帧 | 帧时间 → fps |
|---|---:|---:|---|
| 现状 | 71ms | 58 (+14) ms | 72ms → 13.9fps |
| 做完 P1 一半 (G1+G2) | ~48ms | ~53 (+14) | ~67ms → 15fps |
| 做完 P1 全部 + C1 | ~32ms | ~42 (+14) | ~56ms → 18fps |
| 做完 P1 + P2 大半 | ~28ms | ~30 (+14) | ~44ms → 23fps |
| 再做 C6/C7 + 精细调优 | ~26ms | ~22 (+10) | ~32–34ms → **29–31fps** |
| **兜底 G7（动态分辨率 0.75× 线性）** | ~20ms | ~30 (+14) | ~44ms → 23fps（若只靠兜底） |
| 兜底 G7 + P2 大部分 | ~20ms | ~24 (+14) | ~38ms → 26fps |

→ **结论：纯优化要凑齐「GPU −60% + 命令线程 −55%」才刚好 30fps，任何一项打折就掉到 20 多帧；加动态分辨率兜底后余量才够。** 这就是我给「30–40%（无兜底） / ~80%（有兜底）」的原因。

---

## 5. 分阶段路线图与验收门槛

| 阶段 | 时间 | 内容 | 验收门槛（同场景、亮屏、记录 gpuclk） |
|---|---|---|---|
| 0 | 0.5–1 天 | D1–D3 诊断 | 出数据表：Top 10 回读、250 pass 的构成、71ms 的 GPU 分类 |
| 1 | 3–5 天 | G1（附件 LOAD/STORE）+ G2（pass 合并）任一小步 + C1 一小步 | 雪地 ≥18fps，GPU busy <90%，画面逐像素比对无回归 |
| 2 | 1–2 周 | G3/G4 + C2/C3 | ≥22fps |
| 3 | 1–2 周 | C4/C6 + 细调 | ≥28–30fps（GPU ≤28ms、cmd ≤26ms） |
| 兜底 | 随时 | G7 动态分辨率（配合前面任何进度） | 1080p 输出 ≥30fps |

每阶段必须记录：`[S]` 的 fps/cmd/gpu/pass/attL/attS/rt、gpuclk 与 max_gpuclk、电池温度；同场景同镜头；3 次中位数。

---

## 6. 保底 / 降级方案

| 编号 | 方案 | 画质影响 | 对达标的作用 |
|---|---|---|---|
| F1 | **动态分辨率**（内部 1280×720↔960×540，GPU 负载驱动；输出仍 1920×1080） | 轻度变软 | 高：GPU 成本 ×0.56，配合 P1/P2 容易进 30fps |
| F2 | 固定内部降档 960×540 / 1024×576 | 同上 | 高 |
| F3 | 关掉/降级某个重效果（必须等 D2 定位出哪个 pass 贵，不能盲猜） | 中 | 视数据 |
| F4 | 跳过部分 pass/隔帧渲染 | 明显卡顿 | 不推荐，违背体验 |

---

## 7. 不适用 / 高风险 / 别做

1. **真·内部 1080p 渲染**：像素 ×2.25，GPU 至少 150ms/帧，直接排除。
2. **靠 CPU 软渲染（SwiftShader 思路）补 GPU**：CPU 大核已 1 核满，guest 还要 ~1 核，没余量；只会更慢。
3. **指望提频**：710→787MHz 只有 +11%（71→64ms），远远不够。
4. **继续在熄屏下测**：DVFS 压到 520MHz，数据不可比。
5. **用带同步的采样去拆 GPU 时间**：之前 Copilot 的采样方式引入同步扰动，结论不可信；要用低频/异步 timestamp。
6. **单点小改动碰运气**（比如之前 R16 DONT_CARE 单点试过没收益）：必须按 D1–D3 的数据做系统性改造。
7. **大改 JIT / 换解释器 / 重写引擎**：本轮不是主瓶颈（guest 只占 1/3），投进去性价比低；留到 P1/P2 完成后再评估。
8. **动驱动（qglinternal）或改系统设置**：不归我们控制，不做。

---

## 8. 验证与测量方法

- 固定场景：PIKMIN 3 雪地开场对话，同镜头，等镜头稳定后再采 20–30 秒。
- 必记字段：`[S]`（fps、cmd、gpu、pass、attL、attS、rt、dcFirst、dcCont）、`[F]`（ft、idle、async、dcCpu）、`[P]`、`gpuclk` / `max_gpuclk`、电池温度 / 电量；至少要 3 个 1 秒样本取中位。
- 亮屏采；gpuclk 必须在 710（或记录实际值），不能把降频当成效果或退化。
- A/B：每次只改一项；改前/改后对比同指标；用 simpleperf 复测确认 CPU 热点是否真的消失。
- 正确性：同帧 screenshot 像素差、换场景/换镜头、长时间（3 分钟）不崩不花。
- 反向验证：用 `[O] opTop` 看 opcode 级时间是否如预期下降（0x32=IT_INDIRECT_BUFFER_PRIV 是当前榜首 ~800ms/s）。

---

## 9. 最后的判断（一句话版）

- **1080p 输出**：不是主墙（上屏整链 ~5.4ms/帧 CPU，其中 quad 放大 ~1.6–1.8ms/帧）。
- **30fps 的墙**：GPU（71ms/帧，99% busy，带宽和 250 个 pass 的 LOAD/STORE 是主因）+ 渲染命令线程（58ms/帧，三块硬成本：回读 13ms、draw_execute 11ms、buffer/attr cache 12–15ms）几乎同时顶格，各砍 55–60% 才够。
- **可行路径**：P0 诊断 → P1（G1 附件 LOAD/STORE + G2 pass 合并，参考 PPSSPP/ANGLE）→ P2（C1/C2/C3，参考 Dolphin EFB copy 延迟合并、Yuzu async readback）→ 组合后才有机会 30fps；同时准备 G7 动态分辨率兜底（PPSSPP/Vita3K 做法），保底把 1080p 输出 30Hz 做成。
- **概率**：无兜底 30–40%；有动态分辨率兜底 ~80%。