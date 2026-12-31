# AndWellU GPU 转译优化指南（三方共识稿）

> 参与方：主控（Doubao）、Qoder、AG。所有阶段完成后须三方共同确认通过才可合并（commit）。
> 背景实测（kpad 25079RPDCC / 天玑 9400+ / Mali-G925，BOTW 720p）：GPU 99% 绑定，55ms/帧；pass break≈31ms/f、self-dep 6726/s（67% 在 3 个 1280×720 FBO）、snapshot copy≈23.4ms/f（595 次/f）、attL=attS=107GB/s、passes 525/f。

## 0. 总原则

1. **不推倒重写、不换着色器编译器**。主战场是「状态 → Vulkan 渲染」层（对应 ANGLE 的 `ContextVk` 层），不是着色器/纹理转译器。
2. **正确性优先**，其次才是性能；任何改动必须经实测数据验证。
3. **每项改动带开关**（`debug.andwellu.*`，默认关闭或保持原行为），可回退。
4. **先探针、后改逻辑**：没有归因数据不做结构性改动。
5. **每个阶段须三方（主控 + Qoder + AG）确认通过后才合并**。

## 1. 参考项目取舍（三方逐项确认）

| 项目 | 抄什么 | 不抄什么 |
|---|---|---|
| ANGLE | 把 pass 边界当显式、可计量、有预算的一等资源：dirty bits 驱动 `syncState`、开新 pass 先 flush 并把开销归因到造成它的状态差、deferred clear 先合并再提交、render pass 生命周期管理 | 完整 GLES 状态机的代码量；其 framebuffer-fetch 的 copy 慢路径（Mali 优先查 `VK_EXT_shader_tile_image`） |
| Mesa | 方法论：单一分析层 + 通用 pass 流水线；抽共用的「附件读写集合 + 输出位图」分析层 | 不引入 NIR 本体/整套 NIR→ACO 后端；r600 32→52fps 不能直接类比 |
| Dolphin | shader UID 特化、后台预编译管线缓存、**ubershader 兜底**、跨会话缓存卫生 | 不指望它解决稳态帧率；GC/DSP 细节 |
| box64 | 发射前「整块属性传播」（块级 write-mask / 常量传播）→ 死 CR 位消除、CR 惰性物化、compare-branch 融合 | x86 专用假设、共享库 thunking |
| FEX-Emu | 后端按 ALU/Branch/Memory/Vector 模块化（便于加 peephole/位域匹配） | 推倒重做前后端解耦 |
| QEMU TCG | 仅「IR 可验证」纪律 | 多宿主通用 TCG 抽象层 |
| SwiftShader | 「把整段 draw 序列特化/合并成可复用单元」的思路 | CPU 软件光栅化、Reactor/LLVM/Subzero JIT |

**优先级（三方）**：① ANGLE 的 pass 边界/可计量归因；② Mesa 式共用附件读写分析层（地基）；③ dead-store elision / `STORE_OP_NONE` 等 Mali TBDR 收益；④ Dolphin 式 ubershader 兜底 + 预编译（治卡顿/冷启动，非稳态主攻）；⑤ 后续 CPU 侧 box64 式属性传播 + FEX 式 peephole。

**已确认误区**：Pipeline Cache 只治首次编译卡顿；Mali 上不要用 `dynamic rendering` 替代多 subpass；Mali 对 input-attachment 同像素反馈环路支持有限，subpass 路线须先证伪；`attL==attS` 只是估算，dead-store 需新建机制。

## 2. 阶段路线图与验收门槛

### Stage 0：设备能力探测（零代码）
- 查 kpad（Mali-G925）Vulkan 扩展/特性：`VK_EXT_shader_tile_image`、`VK_EXT_attachment_feedback_loop_layout`、`attachment_feedback_loop_dynamic_state`、`VK_EXT_attachment_store_op_none`、transient/lazily-allocated 支持等，产出能力表。
- 通过条件：扩展清单有 log 证据。

### Stage 1：S1b 探针 + 度量（当前起点）
- 新增总开关 `debug.andwellu.s1bprobe`（默认关），热路径只做 relaxed 计数，抽样突发内才格式化。
- **P1 self-dep 探针**：`CachedFBOVk::CheckForSelfDependency` 命中分支 + `VulkanRendererCore.cpp` `selfDependencyNeedsPassSplit` 置位处；按 FBO 槽统计 byReason{sameBase+nonIdentityView（假阳性）, sameBase+identityView（真依赖）, aspectMix, vtxShadow, unknown}；带 ps hash、`wyDepthROHandlesSelfDep`、`feedbackLoopHandlesSelfDependency`。每 60 帧一行 `[S1BSELF-SUM]`。
- **P2 snapshot 归因**：埋点就在 `VulkanRendererCore.cpp` L3697 与 L4368（0xFE000020 两处 `vkCmdCopyImage`），记录 site/fbo/tex/phys/尺寸/格式/是否同帧重复拷同一纹理；每 30 帧一行 `[S1BSNAP]`；`[CA] unk` 补调用点归因。
- **P3** 仅纯计数（整面对拷 768x720→720x720 等）。
- **P4 惰性硬门槛**：探针版 APK 在 bc2astc=0、其余同 S1 配置跑 20 帧，要求 `totalGpuMs/f` 差 ≤0.5ms、fps 差 ≤0.3、breakCnt 一致；否则降密度为纯计数、每 300 帧格式化。
- **P5 剪影属性实验**（零改码）：同次上机测 `fsovw=0` / `fsovwpp=0` / `clrdropcopy=0` 各一次 + 三关同开，各截图 + 采 `[S]` 行。
- 通过条件：P4 达标；产出 `[S1BSELF-SUM]`/`[S1BSNAP]` 数据并出结论（假阳性 ≥30% → 先修 self-dep 判定；<10% → 多 subpass/其他路线）。

### Stage 2：共用附件读写分析层（地基）
- 抽一个共用的「附件读写集合 + 输出位图」分析层，同时喂给 self-dep 判定、load 降级（`WySpirvPosEval`/`WySpirvDepthOnlyGuard`）、subpass 合法性（`WySubpassPp`），替换三套互不复用的手写白名单，根治 fail-open / 漏改调用点。
- 通过条件：既有 fail-open 用例回归通过；画面正确；帧时间不退化。

### Stage 3：Mali TBDR 附件/存储优化
- dead-store elision、`STORE_OP_DONT_CARE`/`VK_ATTACHMENT_STORE_OP_NONE_EXT`、`TRANSIENT_ATTACHMENT + LAZILY_ALLOCATED`（中间/depth 附件不再读取时不写回 DRAM）。
- 主指标：`attL/attS MB/f`（核心）、`passes/f`（从 525 压降）、`copyCnt/f`（从 595 压降）、`totalGpuMs/f`、`renderCpuMs/f`。

### Stage 4：按 Stage 1/0 数据分流
- 若 `VK_EXT_shader_tile_image` 可用 → 走 tile-order attachment read 路线（目标 snapshot→0）。
- 否则评估多 subpass（须先证伪 Mali input-attachment 自反馈支持问题）与 snapshot 减量。

### Stage 5：卡顿治理（低成本可感项）
- Dolphin 式 ubershader 兜底 + 管线预编译/后台编译缓存（仓库当前无 ubershader）；shader 层仅在证明是瓶颈后，在 SPIR-V 前做轻量 DCE/特化。

### Stage 6：CPU 侧（GPU 达标后）
- box64 式块级属性传播 → 死 CR 位消除 / CR 惰性物化 + compare-branch 融合；FEX 式后端按类模块化 + ARM64 peephole（NZCV 直出分支、`rlwinm/rlwimi`→UBFM/BFI，严格测 `mb>me` 边界）。

## 3. 每阶段统一门禁（Gate）

1. 设计评审：三方（主控 + Qoder + AG）一致。
2. 实现：带开关、默认不改变原行为；改完编译通过。
3. 上机实测（kpad，正确性截图 + 性能五元组）：
   - `totalGpuMs/f`、`wall`、`renderCpuMs/f`、`copyCnt/f`、`breakMs/f + break 直方图`
   - `attL/attS MB/f`、`passes/f`、`fps`
   - 正确性：场景截图对比、无花屏/剪影/黑块。
4. 三方确认通过 → 合并（commit + push）。未通过不得合并。
5. 禁止把伪桶（`breakMs`、`fe000021` self 伪桶）当可回收收益；收益一律看 `attL/attS MB/f` 与 `breaks/f`、`passes/f`、`copyCnt/f`。

## 4. 当前状态与下一步

- 已完成：S0（频/热/BC 现状）、S1（break/copy 归因基线）、S2（bc2astc=1 证伪，无收益，保持 0）；Stage 0 设备扩展探测；Stage 1 S1b 探针（commit `93dc3dd0`，≥三方确认）。
- Stage 1 结论更正：`[S1BSELF-SPLIT]` atSplit=0；S1 直方图 `self`/伪桶 `0xFE000021` 均为 `WyFboBrkSelfSnap`（自快照断 pass），不是 self-dep 判定。
- Stage 2′ 已三方重新排序：① 自快照同帧去重【已实测证伪，撤销：`[S1BSNAPWHY]` wrGen=495994/496000、`R17WgProf` trueWr=2606207/2606207 无假写 → 每次拷贝前确有真实颜色写】→ ② ROAA / `shader_tile_image` 取代自反馈快照（先按像素局部/空间邻域/跨 pass 三类分桶，检查自采样 UV 是否同像素）→ ③ `load_store_op_none` load 降级 → ④ 共用读写分析层、dead-store。
- 台账：S1b 探针（s1bprobe=1）成本 renderCpu +0.7~0.8ms（GPU 饱和下不影响吞吐），默认关闭。
- 工作区另有未提交改动：`GamePackageImporter.kt`（sdcafiine 布局兼容，已实测，待三方确认后一并提交）。

## 5. D 方案（PanVK-kbase 自定义驱动）实测结论：封存

- 设备临时安装 Mali-PanVK r11（`customDrivers/panvk-r11`，仅改 `settings.xml` 的 `<custom_driver_path>`），kpad 成功加载 `PanVK-G925-Immortalis MC12`（API 1.4），AFL 路径端到端点亮：全程 `copyCnt/f=0.0`、`breakCnt/f=0.0`，中文标题画面正确，30.07fps / 33.27ms/f。
- 点击「继续游戏」载入 23:07 自动存档约 1 分钟后在 `vkCmdDrawIndexed`（`VulkanRendererCore.cpp`，当时行 12250）SIGSEGV，崩在 `custom_vulkan.so+0xd2ed94`，未进入实机场景 → 按 Qoder 判据「跑通 BOTW 场景」未通过，**D 封存**（不并入 APK、不改默认驱动）。
- 数据有效性交叉校验：同机 `fps_trace` `[S]` 稳态，系统驱动 pass≈9400-10000/s、attL≈101000-107000、fps≈18；PanVK 标题 pass=1984/s（≈1/5）、attL=1060（≈1/100）、fps=30.1，证明 AFL 真正生效而非上游 bail-out。代码侧 `wy_getSelfFeedbackSnapshotDS*` 的拷贝路径均由 `!UseAttachmentFeedbackLoop()` 守卫（`VulkanRendererCore.cpp` 3292/3746/11305 附近），AFL 生效时不发快照 copy，`copyCnt/breakCnt=0` 属预期。
- 设备已恢复系统驱动（`<custom_driver_path>` 清空）与默认属性；PanVK 崩溃日志保留在设备 `files/log_panvk_crash.txt`，后续异步提 PanVK issue。

## 6. S1c 探针与实测数据（三维度确认，探针默认关闭）

- 实现：新增 `Renderer/Vulkan/WyS1cProbe.h`（`debug.andwellu.s1cprobe=1` 开启；默认关闭零行为变化）；`VulkanRenderer.h` 的 `WyTexBinding` 增加 4 个采样器标志字段（linear/aniso/lodBias/viewMips，建 descriptor 时一次写入）；`VulkanRendererCore.cpp` 增加：每个写颜色附件的 draw 记录 scissor 脏格（64×36 位图）+面积、每次自反馈快照拷贝（site0=多目标/影子，site1=单目标自快照）结算 dirty/overlap 并重置、`vkCmdBeginRenderPass` 结束一次 break episode（copies-per-break）、按 (target,frame) 统计快照数与当帧不同目标数、目标/其它绑定 `WyIsPpAltActive` 计数、UV/采样分类沿用 `WySubpassPp::AnalyzeFragSimpleSample`（需 `debug.andwellu.r17spvdump=1` 使 `m_wySubpassSpv` 保留）。每 300 帧输出一行 `[S1C]`。
- 口径修正（承接 S1 归因）：
  - `R17TS` 的 `break`（0xFE000021，`draw_endRenderPass(WyFboBrkSelfSnap)` → 下一次 `vkCmdBeginRenderPass`）把自快照 copy（0xFE000020）嵌套在内，`drawMs=total-copy-break` 会重复扣 copy；互斥口径下自快照 episode ≈ copy + 净断 pass。
  - `0xFE000022`（img vs memcpy 分列）n/a：自反馈快照路径全部是 `vkCmdCopyImage`，无 buffer memcpy。
- 实测环境：小米 kpad（25079RPDCC / 天玑9400+ / Mali-G925 MC12），系统驱动，720p，BOTW 日版 v208+DLC，读 23:07 初始台地自动存档到实机场景，稳态 bucket13-14（300 帧/bucket）：
  - `R17TS`：`copyCnt/f=510.0`、`copyMs/f=14.7-14.8`、`breakCnt/f=318.0`、`breakMs/f=24.2-25.6`、`drawMs/f=12.8-13.2`、`totalGpuMs/f=51.8-53.4`；overlay 21.2fps / GPU 99.5%；`R17M5` `renderCpuMs/f=22.7-23.3`（探针开启时；首轮无 r17spvdump 时 26.8-27.3，差值来自场景/时序而非探针方向，量级 <1ms）。
  - `[S1C]`：`snaps/f=510.0`（`s0=323/f` 多目标/影子 + `s1=187/f` 单目标自快照），`distinct=5.00 targets/f`，复制量 `1464 MB/f`（≈1.4 GiB/f，21fps 约 30 GB/s）。
  - `dirtyBp`：p50=10000、p90=10000、avg=9999（满值 10000）→ 两次快照间目标 100% 像素被重写；`overlapBp`：p50=1000、p90=1000 → 每像素恰好覆盖 1 次（无 overdraw、无局部脏区）。
  - `cpb`（copies per break episode）：n=95400/300f，p50=1、p90=3、max=3。
  - `spf`（每 target 每帧快照数）：p50=131、p90=186、max=186。
  - `ppAlt`：t=0、o=0（0%，parity 影子机制在此场景完全未启用）。
  - 采样器：`linSnap=18600/153000`（12.2% 快照含至少一个 linear/mip 过滤的自采样绑定），但 `aniso=0`、`lodB=0`、`viewMips>1=0`。
  - UV/采样分类：`direct=0`、`side_eff=1500`（0.98%）、`other/uv_not_input=151500`（99.02%）、`empty=0`。
- 判读（经 Qoder、AG、主控三方确认）：
  - 方案 A（脏区增量/coalescing 快照）：dirty=100% 且 overlap=1×，预期收益 ≈0，**放弃**。
  - 方案 B（同像素 `subpassLoad`/现有 subpass-pp 窄门）：现有分析器 99.02% `uv_not_input` 拒绝，**不能按 UV 路径推进**；但 `uv_not_input` 只否定了 `subpasspp` 的窄 gate，未测 `gl_LastFragCoord` 同像素读（`VK_EXT_shader_tile_image` 不吃 UV）→ 进入 (2) 前先补一行 `tileImage` 可用率计数。
  - 方案 F（快照降分辨率自动门控：全部自采样 linear 且 (viewMips>1 或 lodBias≠0)）：通过率 0%（aniso/lodB/mip 全 0），只保留隐藏开关，不默认启用。
  - `ppAlt` 覆盖率为 0，不作为当前主轴。
- 下一步（三方一致）：① 补 `tileImage` 可用率一行计数后再关闭 S1c；② 直接做 Stage (2) ROAA + 跨 subpass 单 spike 双变体（(i) 普通 sampler 读前一 subpass attachment 不开 ROAA；(ii) ROAA/attachment layout hint），对比 `(copyCnt/f, breakCnt/f, totalGpuMs/f, 截图)`；AG 硬性要求：spike 必须带 validation 或严格逐像素/邻域画面核对，验证无 AFL 下跨 subpass `SHADER_READ_ONLY` 任意 UV 采样是规范合法还是驱动碰巧不崩；若不合法，立刻把重心切到 `load_store_op_none` 扩面 + 削减其余约 27.5ms/f 渲染，并持续跟进 PanVK AFL。

## 7. S1d 统一普查（带宽/快照结构 + 设备能力表）实测与三方裁决

- 诊断项（`debug.andwellu.s1cprobe=1&r17ts=1&r17spvdump=1&r17m5=1`，默认关，仅诊断）：
  - `R17TS` 增互斥口径字段：`copyInMs/copyOutMs/brkInclMs/brkExclMs/totExclMs/passMs/ident`（`bit63` 标记 copy 落在 break 槽内）。
  - `S1C2` 增：`s0/s1/s2 MB/f`、depth 次数/字节、MRT>1 次数/均值/最大、array、`bpc(mean/max)`、`brk(in/out)`、`fcUv`（严格 `FragCoord±const`、无缩放、无显式 Lod 的同像素读）、`fmt[]`（VkFormat 分布）。
  - `[CENSUS]` 首次快照打印设备扩展/能力：扩展名修正为 `VK_KHR_load_store_op_none` / `VK_EXT_load_store_op_none`（首轮误查不存在的 `VK_EXT_attachment_store_op_none` 导致 `storeOpNone=0` 假阴性）；结构体 sType 用官方 `vulkan_core.h`：`VkPhysicalDeviceShaderTileImageFeaturesEXT=1000395000`、`VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT=1000342000`、`VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures=1000241000`，并打印结构体名。
- 实测（小米 kpad 25079RPDCC / 天玑9400+ / Mali-G925 MC12，系统驱动，BOTW v208+DLC，720p，初始台地，稳态 bucket10-11）：
  - `R17TS b10/b11`：`copyMs/f=19.09 copyCnt/f=508.0`；`breakMs/f=29.28/28.61 breakCnt/f=317.0`；`drawMs(legacy)=7.26/7.74`；`totalGpuMs/f=55.62/55.44`；`copyInMs/f=19.09 copyOutMs/f=0.00`；`brkInclMs/f=29.28/28.61`；`brkExclMs/f=10.19/9.53`；`totExclMs/f=36.54/36.36`（恒等式恒成立，非独立忙碌时间）；`passMs/f=26.35/26.83`；`ident=OK`。`R17M5 wallMs/f=55.74/55.71 renderCpuMs/f=24.4 fenceWait=0`，overlay 19.40FPS / GPU99.3% / 51.19ms/f。
  - `S1C2 fr=3623`：`s0=1128.5MB/f s1=328.7MB/f s2(depth)=0`；`mrt(gt1/f=506.0 avg=3.08 max=5)`；`array/f=1.0`；`bpc(mean=3007899 max=3686400)`；`brk(in=152395/152400 out=5/152400)`；`fcUv=0/152400`；`fmt: RGBA8_SRGB(43) 39000次/457MB、RGBA8_UNORM(37) 39000次/457MB、RG8(16) 55800次/327MB、R32F(100) 18300次/214MB、B10G11R11(122) 300次/2MB`。
  - `[CENSUS]`（修正后实机复测）：`exts(total=158) tileImage(VK_EXT_shader_tile_image)=1 roaa(ARM=1 EXT=1) sepDS=1 afl=0 storeOpNone(khr=1 ext=1 use=1)`；`reported_only VkPhysicalDeviceShaderTileImageFeaturesEXT(sType=1000395000) c=1 d=1 s=1`、`VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT(sType=1000342000) c=1 d=1 s=1`、`VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures(sType=1000241000) sep=1`；三者当前均未挂进 `vkCreateDevice` 的 pNext 链（`enabled=0`）。即 `storeOpNone` 实际可用且已启用（`VK_LOAD_STORE_OP_NONE: khr=1 ext=1 use=1`），首轮 0 为探针扩展名错误（误查不存在的 `VK_EXT_attachment_store_op_none`），已修正；**load/store op 消除路线前提成立、非死代码**。`afl=0`（系统驱动未广告 `VK_EXT_attachment_feedback_loop_layout`）。
- 三方裁决（Qoder + AG + 主控交叉确认）：
  - **真实帧时间口径**：`wall≈55.7ms/f` 为真帧时间；`passMs(26.35)+brkIncl(29.28)=55.63≈totRaw≈wall`。copy 全部落在 break 槽内（`copyIn=19.09` 嵌套于 `brkIncl=29.28`），`totExcl` 只是扣减恒等式，不是独立测量；`fenceWait=0` 排除队列空闲假象。**自快照 episode = brkIncl = 29.28ms/f（52.6%），其中 copy 19.09ms/f（34.3%）、纯断 pass 10.19ms/f（18.3%）**。此前「84%」与「47%」两版口径均作废。copy 存在场景/时序噪声（同 count 14.7→19.09ms），<2ms 差值不作判据。下轮补「首 begin→末 end union 式真实忙碌时间」与 copy 前后独立 TS，替代恒等式推断。
  - **主攻方向**：AG：① MRT 附件读写活性 + `STORE_OP_DONT_CARE/NONE`（`storeOpNone` 实际 khr/ext/use=1，需查 `STORE_OP_NONE` 实际生效面）；② `s0` 为何 321/f 打在 3~5 RT 的 G-buffer MRT 上（是否只读 1 张附件却打断整组 pass）；③ ROAA + 跨 subpass（三项 ROAA 全 1，可挂 device 链试用）。Qoder：ROAA/跨 subpass（同时吃掉 copy 19.09 + 纯断 pass 10.19）≈ 小格式快照精算 > pass 合并（`passMs/breakCnt≈0.083ms`，pass 已很小）；降快照频次不可行（`writeGen/wrGen` 已证每次拷贝前均为真实写，spf p50=130/f、5 目标）。**主控核对分歧**：Qoder 提的「RG8/R32F 按 aspect 通道数可省至 1/4」与实测 bpp 不符——`bpc` 已按 `GetBPP/8` 计，RG8 单次全屏拷贝=1280×720×2B≈1.76MiB（186 次/f=327MB/f），R32F 单次=1280×720×4B≈3.52MiB，均为该 VkFormat 的最小整面字节；`VkImageCopy` 不能只拷子通道，`dirtyBp=10000` 满屏也已无区域裁剪空间。故该条 R3d 需下一轮重新提方案并三方核验，不直接采纳。
  - **`fcUv=0`（0/152432）**：严格判据（`FragCoord±const`、无缩放、无显式 Lod）下 `VK_EXT_shader_tile_image` 同像素读为 0，**暂缓 tile_image 同像素路线**。仅否定严格判据结论，不否定「uniform 常量 + 全屏 scale/bias」等放宽判据后的同像素读；将来放宽需重新计数。
  - **S1d 提交**：两方同意以当前代码提交 S1d 普查诊断（默认关、纯诊断）；Qoder 附加条件：查清 `storeOpNone=0` 矛盾并打印结构体名——已修正探针并实机复测 `khr=1 ext=1 use=1`，条件满足。
- 下一轮待办（三方）：① union 式真实忙碌时间 + copy 独立时间戳；② ROAA/跨 subpass 单 spike（带 validation 或逐像素/邻域画面核对）；③ MRT 附件活性/单附件读触发整组 3~5 RT pass 打断的原因与消除；④ `STORE_OP_NONE/DONT_CARE` 实际生效面审计；⑤ `probeOverheadMs` 与 layout transition 计数；⑥ 720/900/1080 三点缩放实测；⑦ R3d 已由 Qoder 撤回（主控核对 bpp 后确认不成立）；遗留待核子问：核对 `GetBPP` 对 RG8/R32F 返回是否分别为 2/4 字节、快照 src 与 dst 是否同格式（若源窄格式而拷贝走宽格式才是可省点），本轮不改、仅记录。
