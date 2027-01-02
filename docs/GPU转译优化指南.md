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

## 8. S1e 特性挂链与 MRT 附件写活性实测（三方确认可提交，默认关）

- 诊断/开关（默认关、纯诊断；`s1cprobe=1` 开 `[S1E]`，`featx=1` 才挂特性，默认 0 零行为变化）：
  - `VulkanRenderer.cpp`：设备创建 pNext 可选挂 `VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT`（color/depth/stencil）、`VkPhysicalDeviceShaderTileImageFeaturesEXT`（color/depth/stencil）、`VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures`；严格按“扩展已广告 + `vkGetPhysicalDeviceFeatures2` 上报支持”守卫，仅对实际请求的扩展名入 `used_extensions`（`roaaExt` 优先、否则 `roaaArm`；sepDS 需广告 `VK_KHR_separate_depth_stencil_layouts`）。启动打印 `[S1E] featx= adv(...) sup(...) req(...)`。
  - `VulkanRendererCore.cpp`：普通 renderpass（`vkCmdBeginRenderPass(...INLINE)`）打开时记录各颜色附件 `m_wyColorWriteGen` 与 `l_wyClearMask`，关闭时统计 attached/written/unwrittenLoad/unwrittenDc 的 popcount、MRT>1 的 att/written 均值与 unwrittenLoadIsSnapSrc（按 physAddress 匹配本 pass 最后一个快照源），每 300 帧输出一行 `[S1E]`；快照图创建时打印 `[S1E] snapimg#`（fmt/尺寸/layers/mips/usage/flags/inputAtt/mutable）。
- 实测（小米 kpad 25079RPDCC / 天玑9400+ / Mali-G925 MC12，系统驱动，BOTW v208+DLC，720p，读 23:07 初始台地自动存档到实机稳态）：
  - `[S1E] featx=1 adv(roaaExt=1 roaaArm=1 tile=1 sepDS=1) sup(roaaC=1 roaaD=1 roaaS=1 tileC=1 tileD=1 tileS=1 sepDS=1) req(roaaExt=1 roaaArm=0 tile=1 sepDS=1)`：`vkCreateDevice` 成功、无崩溃；干净重启复测营地场景画面正常（一次“地下视角”系旧进程未杀+触摸误触，已排除）。
  - 同构建同走 720p A/B：`featx=0`：`totalGpuMs/f=54.59/54.26`、`wallMs/f=54.86/54.53`、`copyMs/f=19.85/19.86`、`breakMs/f=27.57/27.44`、`brkExclMs/f=7.72/7.58`、`passMs/f=27.02/26.82`、overlay 18.41FPS/53.99ms；`featx=1` 干净复测：`totalGpuMs/f=52.11/52.00`、`wallMs/f=56.42/52.09`、`copyMs/f=19.15/19.23`、`breakMs/f=25.91/25.98`、`brkExclMs/f=6.76/6.74`、`passMs/f=26.20/26.02`、overlay 19.00FPS/52.39ms。另一次 `featx=1`（旧构建日志未降频）出现 `totalGpuMs/f=47.79~48.10`、`copyMs/f=14.86~15.15`、wall≈48.36，表明跑间热/频噪声可达 ~4ms；2.3ms 差值低于 1.5×噪声且非 0→1→0→1 交替多轮，**不可归因为收益**。featx 保持默认 0，仅作后续 spike 开关。
  - `[S1E]` 稳态（累计值按 300 帧窗口差分）：`fr3600→3900`：`passes/f=473.1`、`mrtPasses/f=341.4`、累计 `attAvg=2.50→2.55`、`mrtAttAvg=3.85→3.83`；`fr3900→4200`：`passes/f=507.3`、`mrtPasses/f=342.1`、`mrtAttAvg=3.82`；所有窗口 `writtenAvg==attAvg`、`mrtWrittenAvg==mrtAttAvg`，`unwrittenPasses=0`，`unwrittenAtt/Load/Dc/IsSnapSrc` 全 0。口径：`written=openGen 变化 | loadOp=CLEAR`；`m_wyColorWriteGen` 在 `draw_setRenderPass` 中按 `CB_TARGET_MASK & CB_SHADER_MASK` 槽位非零调用 `RecordColorAttachmentWrite` 递增，不校验逐槽 shader output/像素覆盖；`unwrittenLoadIsSnapSrc` 是 `unwrittenLoad` 的子集，`unwrittenLoad=0` 时恒 0（非取数时机错位）。
  - `[S1E] snapimg#0..3`：`fmt=122(640x360 layers=2)`、`fmt=37(512x512 layers=8)`、`fmt=70(1024x1024 layers=8 mips=4)`、`fmt=37(64x64 layers=8)`，全部 `usage=0x6(TRANSFER_DST|SAMPLED)`、`flags=0x0`、`inputAtt=0`、`mutable=0`。
- 三方裁决（Qoder + AG + 主控）：
  - **AG「MRT 未写附件 STORE_OP_NONE」关闭**：实测“已绑定但未写”颜色附件 ≈0（`writtenAvg==attAvg`、`unwrittenPasses=0`），可回收池≈0；AG 接受关闭，仅注记未覆盖“已写但后续死覆盖”（`STORE_OP_DONT_CARE`）与逐槽 shader output 校验；Qoder 认可并强调口径是“已绑定但未写≈0”，不等于“写了但没人读≈0”。
  - **ROAA 方案范围更正（Qoder 撤回低估值）**：同 image 同 subpass 既作 color 又作 input 仍是反馈环（AFL=0 时规范不允许）；唯一无需 AFL 的形态是把“快照目标”直接当该 subpass 的 color attachment 附着（另 image，走 `pp-alt/alias-parity` 机制，仓库 :5750/6711/6940/11402），不是开 feature 就能做；快照图当前无 `INPUT_ATTACHMENT` usage，需改 usage/renderpass/描述符。
  - **snapimg 干净**：`mutable=0` 排除 `MUTABLE_FORMAT` 破坏 AFBC 的猜测；`inputAtt=0` 印证 ROAA 输入附件路线需新增 usage。
  - **S1d/S1e 提交**：两方同意提交 S1e 纯诊断（默认 `featx=0`），指南补 §8；方法论：跑间噪声 ~4ms，低于 1.5×噪声的差值不作收益判据，需 0→1→0→1 交替 ≥3 轮看符号一致性（纳入 §8 口径）。
- 下一步 S1f 独立建议（待三方再闭环）：
  - Qoder：① 最高优先“死快照普查”（零新 API）：采样路径记 `lastSampledFrame`，统计“自上次写入以来从未被采样”的快照比例，≥20% 可直接删即得纯收益；② 补 layout transition 次数/f（快照 SR↔CA 翻转）；③ 再议“快照目标即 attachment”的 pp-alt 扩展 spike。
  - AG：① 先抓 `s0/s1` top-3 自采样 `psHash` 做真 SPIR-V 离线拆解，决定是否投 ROAA/tile_image 单点 spike；② 并行低风险 A/B：`snap->image` 改 4 槽环缓冲（消 `spf=130~186` 同图像 WAW 气泡）+ `vkCmdCopyImage` vs 全屏 blit pass 在 Mali-G925 实测耗时对比。

## 9. S1f 顶层 PS 哈希与同 target 快照覆盖间隔实测（三方确认可提交，纯诊断）

- 实现（`VulkanRendererCore.cpp`，默认关，`s1cprobe=1` 开启）：`WyS1cNoteSnapshot` 追加 `[S1F]` 探针：按 `psHash` 聚合 top-5（count/最近 site/最近 fmt/lin/mip/aniso/lod/directOk/identNearest/hasSpv/spvSample），按 target 记录相邻两次快照的 `LatteGPUState.drawCallCounter` 差值（gap 直方图 le1/2-4/5-16/17-64/>64 + min/max/avg），每 300 帧输出一行；SPIR-V 采样指令扫描按 word-count 遍历 Opcode 87~96。`snapring` 未实现。
- 实测（kpad 25079RPDCC，720p，featx=0，s1cprobe+r17spvdump=1，fr3600→3900 稳态）：`R17TS b11/b12`：`copyMs/f=18.88/18.83`、`copyCnt/f=508.2/508.0`、`totalGpuMs/f=51.57/52.10`、`brkExclMs/f=6.38/6.93`。
  - `[S1F]`：`snaps` 增量 152412/300f=508.0/f；`psEmpty=0`；`gapMin=1`；增量直方图 `le1=150012, 2-4=0, 5-16=300, 17-64=600, >64=1500` → **97.9% 的相邻同 target 快照间隔 ≤1 draw**（同一 `snap->image` 几乎总在下一个 draw 被再次覆盖）。
  - top-5 psHash（累计 count / 窗口增量）：#1 `e57a8ad2ff5cb0bc` site1(single self) fmt16(RG8) lin/mip/aniso/lod=0/0/0/0 356349 / 55500=185/f（对应 S1C2 s1≈187/f）；#2 `fb2d0efc923bf516` site0 fmt100(R32F) lin=86292/258876(33.3%) 增量 43200=144/f；#3 `583ea8604da62310` site0 fmt100(R32F) lin=24517/73551(33.3%) 增量 11700=39/f；#4 `e2eba64000c5f10b` site0 fmt37(RGBA8) 增量 14400=48/f；#5 `8f62e5774820d175` site0 fmt37(RGBA8) 增量 13800=46/f。5 个 shader 占 508/f 的 91%。
  - SPV：top5 的 `hasSpv==spvSample==count`（每个 PS 都含 OpImageSample*）；静态“无采样指令”死快照≈0；但按 binding/条件分支的精确分类未实现，`GetWySubpassSpv` 仅保留最后编译 shader，无法按 top psHash 离线 dump → **死快照未被证否**，不得据此宣称死快照=0。
- 三方裁决（Qoder + AG + 主控）：
  - 两方同意提交 S1f 纯诊断（指南补 §9）；`[S1F]` 数据把问题收敛到 5 个 shader（占快照 91%），#1 是最大单一来源（185/f，99% 的 s1）。
  - **下一步优先：opt-in `debug.andwellu.snapring=2/4`**（默认 0=现状）验证 WAW 距离=1 draw 下的 copy 气泡收益；Qoder 必加：补测 `snap→read` draw 距离分布（环深安全条件）并声明环内存代价（按槽数与最大快照尺寸估算），防少数长距离读 stale。
  - **并行评估 #1**：按精确 `psHash` dump `e57a8ad2ff5cb0bc`（及 #2）SPIR-V，解析 UV 仿射 + 采样器；仅当 `scale==1/extent`、`bias==0.5texel`、`min/mag=NEAREST`、`levelCount==1` 同时成立才允许走别名/直接附着/pp-alt 消拷贝，否则是邻域读，别名会改画面；同时核对 fmt16 实际尺寸真值（1280×720 还是 640×360，决定 326MB/f 是否成立）。
  - ARM/Mali 视角（用户提示）：上游 Cemu 面向 x86/桌面 GPU（带宽充裕、立即模式、大缓存）的“整面快照 copy + 断 pass”对 Mali TBDR 是双重惩罚（先 STORE 回写 DRAM，再整面读回）；后续优化优先 tile-local/别名/环槽解耦方向，而非照搬桌面做法。

## 10. S1g 通用 opt-in snapshot ring 实测（负结果 / 三方确认可提交）

- 实现（`VulkanRendererCore.cpp`，默认关）：`debug.andwellu.snapring=0|2|4`（默认 0，非 2/4 视为 0）；`debug.andwellu.snapringmb` 设额外槽内存硬上限（默认 64MB，16–512 可调）。仅对单目标自快照路径 `wy_getSelfFeedbackSnapshotDS`（含 `reuseIfClean` 单目标入口）按 base `snapKey` 轮转 N 个独立 `SnapshotImage` 槽（各自 image/memory/view/clean 状态）；shadow DS 缓存 key 含 slot/快照 key 自动重建释放旧 DS；不改现有 barrier/布局语义。`[S1G]` 每 300 帧打印 `snapring/extraSlots/bytes/cap/uses/fallback`，每次槽分配打印 slot/size/total。任何游戏名、psHash 白名单均无；纯通用机制。
- 假设与目标：快照 shadow DS 在同一 draw 立即使用，`snap→read` draw 距离按构造为 0；barrier 语义不动时，环槽只能消除“同 image WAW 别名/缓存冲突”，不能消除全局 `vkCmdPipelineBarrier` 串行，因此本轮收益上界仅限 WAW 气泡。
- 实测（kpad 25079RPDCC，720p，featx=0，s1cprobe+r17ts=1，fr3001→3900 稳态 300f 桶）：
  - `snapring=0` 基线：`copyMs/f=15.04/15.12/15.19`、`breakMs/f=22.28/21.74/21.83`、`brkExcl=7.23/6.62/6.63`、`totalGpuMs/f=48.26/47.22/47.61`、`passMs/f=25.98/25.48/25.79`、`copyCnt/f=508.7/510/510`。
  - `snapring=4`（默认 cap=64MB）：`[S1G] extraSlots=12 bytes≈65.6MB cap=64MB uses=361204 fallback=270815`（约 75% 因上限回退槽 0，仅 ~25% 拷贝走环槽；**A/B 有效性打折，不能据此全面否证**）；`copyMs/f=14.96/15.00/14.98`、`breakMs/f=21.72/21.85/21.64`、`brkExcl=6.76/6.85/6.66`、`totalGpuMs/f=47.96/47.97/47.69`、`passMs/f=26.24/26.12/25.79`、copyCnt/f≈510。
  - `snapring=4`（`snapringmb=256` 补测，覆盖全部槽）：`[S1G] extraSlots=18 bytes≈119.7MB cap=256MB uses=309113 fallback=0`；当轮 `copyMs/f=19.97/19.91`、`breakMs/f=26.72/26.61`、`brkExcl=6.75/6.71`、`totalGpuMs/f=52.84/52.04`、`passMs/f=26.12/25.43`；紧接其后同条件 `snapring=0` 复测 `copyMs/f=19.03/18.96`、`breakMs/f=28.42/27.92`、`totalGpuMs/f=55.26/54.17`（差 ~1–2ms，低于跑间热/频噪声）。
  - 跑间噪声复核：同一 APK 先后出现 `r0 copyMs/f≈18.4/totalGpu≈55` 与 `r0 copyMs/f≈15.1/totalGpu≈47.5` 两个平台，说明 720p 整机状态/热/频可造成 7–8ms 漂移；必须同轮相邻交替且 ≥1.5×噪声才认收益。
  - 画面：r4（cap64）与 r0 截图营地/角色/UI 正常，无崩溃；默认 0 不改基线。
- 三方裁决（Qoder + AG + 主控）：
  - 同意 S1g 以“负结果 + 诊断”提交（默认 0）；§10 必须写明 cap64 的 fallback=75% 局限，不得写成全面否证。
  - 结论：在保留全局 barrier 语义下，仅隔离 image WAW 槽位无显著稳定收益；瓶颈指向全局 barrier/断 pass 串行（与 S1e/S1f 判断一致）。
  - 下一步 **S1h（单独立项，opt-in 默认 0）**：把快照 copy 前全局 `VkMemoryBarrier` 收窄为逐目标 `VkImageMemoryBarrier`：`srcAccessMask=COLOR_ATTACHMENT_WRITE|TRANSFER_WRITE`、`dstAccessMask=TRANSFER_READ`，**只换 barrier 项与内存范围、不缩 stage**（srcStage 保持 `COLOR_ATTACHMENT_OUTPUT|FRAGMENT_SHADER|TRANSFER`，dstStage=TRANSFER）；`srcImageLayout` 取该图当前真实布局（与 renderpass 末布局一致），错则更糟。另加“copy 前 barrier 单独打戳”的耗时占比，确认 15–20ms 中多少是 barrier 串行、多少是拷贝本身，再决定后续。A/B 跑两组：`单独 S1h` 与 `S1h+snapring=2`（按 AG 建议仅给高频小槽位）。

## 11. S1h 纯诊断实测（pre/copy/post 拆分 + 候选 dry-run；零行为改动）

- 开工前代码事实修正（三方确认）：快照单目标/多目标路径 pre/post 已经是逐图 `VkImageMemoryBarrier`（target 图 + snap 图），不是全局 `VkMemoryBarrier`；唯一 ALL_COMMANDS 全局 barrier 在 `VulkanRendererCore.cpp`（默认已被 `WyG2BNarrowBarrierEnabled()` 跳过）。因此原“换逐图 barrier”不成立，按 Qoder 折中改为纯诊断：`debug.andwellu.s1h=1`（默认 0）+ `r17ts=1`，仅增加 GPU 时间戳探针（id 0xFE000030 pre barrier、0xFE000031 post barrier）与候选计数，**不修改任何 barrier/stage/layout 语义**。候选 dry-run 判据：target 在快照前 oldLayout 为附件布局（COLOR/DEPTH/STENCIL_ATTACHMENT_OPTIMAL）。
- 实测（kpad 25079RPDCC，720p，featx=0，snapring=0，r17ts=1，s1cprobe=1，fr3001→3600 稳态 300f 桶）：
  - `R17TS bucket=10/11`：`copyMs/f=18.53/17.18`、`copyCnt/f=508.0/465.3`、`brkExclMs/f=13.96/12.93`、`totalGpuMs/f=59.33/58.94`、ident=OK。
  - `[S1H]`：`preBarMs/f=0.25/0.24`（465–508 次/帧，约 0.5µs/次）、`copyMs/f=18.53/17.18`、`postBarMs/f=8.56/8.00`、`barrierShare=32.2%/32.4%`、`candLayoutPct=0.0%`（累计 snaps≈62.3 万，`candLayout=0`）。
  - 注：时间戳使用 `BOTTOM_OF_PIPE`，自身可能引入串行扰动，数值作归因证据而非绝对收益承诺；totalGpu 需同步观察。
- 三方结论：
  1) `candLayout=0%`：快照前 target 从未处于 attachment 布局，原定“oldLayout==ATTACHMENT 时裁剪 pre.srcStage”方案候选恒为 0，**s1htrim 直接作废**，不再编码；pre barrier 0.25ms/f 也可忽略。
  2) 真正大头是 **copy 18ms/f + post barrier 8.0–8.6ms/f**（快照 copy 后 post 同步与布局转回），合计约 26ms/f，占当前总帧近一半。
  3) `candLayout=0` 同时说明“读附件”本身就必须离开 tile；Qoder 指出真正消除路径可能是**让快照图作为本 pass 的额外交付附件（或 tile-local 路径），在 pass 内做 tile→tile 拷贝**，替代 `vkCmdCopyImage` + pre/post 两次布局翻转；快照是另一张 image，不违反 `AFL=0`。需在 S1i 记录两图 pre/post 布局以验证可行性。
- 下一步 **S1i（三方已确认，纯诊断 opt-in）**：`s1h=2` 将 post barrier 拆为 snap-only 与 target-only 两个独立 `vkCmdPipelineBarrier` 分别打戳（新 id 0xFE000032/0xFE000033），并记录每次快照两图 pre/post 布局（转移前/后）及次数；先定性 8ms 是 snap→SHADER_READ 还是 target→default 布局转回，同时评估 tile→tile 附加快照替代整块 copy+post 的可行性。

## 12. S1i post barrier 拆分 + 布局实测（s1h=2，纯诊断）

- 实现（默认 0，opt-in）：`debug.andwellu.s1h=2` 时，单目标非增量路径把 copy 后 post barrier 拆为 snap-only（0xFE000032）与 target-only（0xFE000033）两次 `vkCmdPipelineBarrier` 分别打戳（两次 barrier 的 stage/access 掩码与未拆时完全一致，仅拆分以便归因）；`[S1I]` 打印每次快照两图 pre/post 布局，按组合前 3 次记录。`s1h=1` 保持原未拆诊断不变。
- 实测（kpad 25079RPDCC，720p，featx=0，snapring=0，r17ts=1，s1cprobe=1，s1h=2，fr3002→3600 稳态 bucket9/10）：
  - `R17TS bucket=9/10`：`copyMs/f=14.38/14.39`、`copyCnt/f=506.6/510.0`、`brkExclMs/f=14.77/14.30`、`passMs/f=27.20/26.50`、`totalGpuMs/f=56.34/55.19`、ident=OK。
  - `[S1H]`：`preBarMs/f=0.25`；`postBarMs/f=4.93/4.49`（323.0/f，未拆的多目标/数组路径仍走 0xFE31）；`snapPostMs/f=2.47`（187.0/f）；`tgtPostMs/f=2.43`（187.0/f）。合计 post≈9.4ms/f（对比 s1h=1 未拆 8.0–8.56ms/f，多组时间戳略增开销；其中单目标 187/f 内 snap 与 target 两半几乎相等，多目标每条均摊≈13.9µs vs 单目标≈26µs）。
  - `[S1I]` 布局（Vulkan 枚举 5=SHADER_READ_ONLY_OPTIMAL，0=UNDEFINED）：`tgtPre=5 snapPre=5`（少数 snapPre=0）→ `tgtPost=5 snapPost=5`。即 copy 前 target 已在 SHADER_READ_ONLY（非 attachment），copy 后两图都回到 SHADER_READ_ONLY。
- 三方结论（Qoder + AG + 主控）：
  - 同意 S1i 提交；post 成本是“copy 后两图布局翻转+同步”的整块代价（单目标内 snap/target 对半），覆盖单目标 187/f + 多目标 323/f 两条路径，总 post≈8.5–9.4ms/f。
  - 提醒1（Qoder/AG）：`tgtPre=5` 说明快照发生在断 pass 之后（附件已回 finalLayout），8.5–9.4ms 里可能混入 pass resolve/store 等待；S1j 前需用现有戳核算 `brkExcl + post` 重叠，避免把同一笔 tile flush 重复计价。
  - 提醒2：真正消除路径候选是让快照图作为本 pass 额外 color attachment，在 pass 内 tile→tile 写快照（替代 `vkCmdCopyImage` + pre/post 两次翻转；快照是另一张 image 不违反 AFL=0）。S1j 预研先不改码，核对三件事：(a) 设备 `maxColorAttachments` 与现有 MRT 槽余量（快照≈510/f、目标≈5 可能超限）；(b) 源/快照格式不同（RG8 vs RGBA8 等）需逐槽校验并给快照槽 blend=disabled + full mask；(c) tile 内 `gl_FragCoord` 取源 texel 中心必须与源视口 Y 翻转一致（否则整幅上下镜像）。AG 另建议核对 Mali-G925 `maxColorAttachments`/写放大与更轻量的 `GENERAL` 布局免翻转（是否保留 AFBC）。

## 13. S1j 预研结论 + S1k 纯诊断实测（三方会诊：S1k 可提交；S1j 存档不编码）

### 13.1 S1j 预研（未改渲染代码）
- 设备真值（`[S1K] device`）：`maxColorAttachments=8`、`maxImageDimension2D=16384`、`maxFramebufferLayers=256`、Vulkan API `1.3.278`。现有 S1C2 观测同帧 MRT `max=5`，附件槽数组固定 8 槽；槽位数量不是限制。
- 自快照触发点在 `VulkanRendererCore.cpp` draw 提交前 `CheckForSelfDependency`：当前 FBO color 附件被采样时，先 `draw_endRenderPass(WyFboBrkSelfSnap)`，再走 `wy_getSelfFeedbackSnapshotDS*`。调用时当前 pass 已直接录入了前面 draw 到 command buffer，没有 draw list 可重放；且 snapshot 作为 attachment 又在同一 subpass 被采样仍违反 `AFL=0`，必然还要断 pass。
- 因此“pass 内额外 color attachment 做 tile→tile 快照”两条实现路线都不可小改：(a) pass 开头预声明额外附件并给所有早期 draw 增加 duplicate output，要改 SPIR-V MRT 输出/管线且仍不省断 pass；(b) 检测到 self-dep 后重放整个 pass，需要 draw 录制/重放或 render graph 重构。Qoder 同时确认原 P0“写时改读时 lazy snapshot”前提不成立：copy 只在描述符解析/读时发出，且 `cleanWriteGen` 已有同写不重拷保护，`skippedWrites` 按构造恒 0，已撤回 P0。
- `GENERAL` 布局 A/B（复用现成 `debug.andwellu.g2b_optlayout=0`，仅实测不改码，720p featx=0 s1h=2 r17ts=1）：默认 `optlayout=1` 时 `[S1I]` 全布局=5（SHADER_READ_ONLY），copyMs/f≈14.44/14.47，postBar≈4.53/4.90（后 4.77），totalGpu≈55.93/55.87；`optlayout=0` 时全布局=1（GENERAL），copyMs/f≈19.32–19.38，postBar≈4.46–4.79（snapPost 2.37–2.55，tgtPost 1.66–1.74），totalGpu≈55.69–57.33；两者画面均正常。结论：GENERAL 免布局翻转对 postBar 总耗时无收益，copy 均值反而偏高（可能丢 AFBC），保持默认 `optlayout=1`，不做 GENERAL 路线。
- S1j 存档：不编码“额外附件 tile→tile 快照”；替代方向需先理解 Top-5 快照 shader 的采样/资源形态，并与下一步低风险通用优化一起评估。

### 13.2 S1k 纯诊断实现（`debug.andwellu.s1k=1`，默认关，零渲染行为改动）
- 设备限制打印：`[S1K] device maxColorAttachments=... maxImageDimension2D=... maxFramebufferLayers=... apiVersion=...`。
- Pass Top-10 普查（自动启用 pass 元数据采集，不改变 pass/绘制命令）：按 `(fbo, size, fmt, psHash, colorCnt, load/storeMask, reason)` 聚合 300 帧窗口有效 GPU 时间戳，输出 `[S1K] passTop`（passMs/f、passCnt/f、uniq、selfBrkMs/f、selfBrkCnt/f）与 Top-10 非自快照 pass（cnt/f、ms/f、us/pass、size、fmt、psHash、draws/f、dr/pass、color、ldKB/f、stKB/f、load/storeMask、rsn、selfBrk）；`rsn=WyFboBrkSelfSnap(9)` 的 pass 单独汇总为 `selfBrk`，避免 Top-10 被自快照断 pass 淹没。
- 快照 per-break 分布：`[S1K] snap` 统计 singleReuse/singleBreak/multiCall/multiReuse/multiBreak/targets/dirty/clean/maxT/preCmd/postCmd/preBars/postBars；`[S1K] snapPerBreak` 统计多目标每次 break 拷贝张数分布（n1/n2/n3/n4/n5+）；`[S1K] snapFmt` 统计各格式拷贝/f。只作计数，无新 barrier/命令改动。
- Top-5 精确 SPIR-V + uniform 抓取：S1k 打开时保留 ≤524288 words 的 PS SPIR-V；在快照拷贝点记录目标格式，draw 的 PS uniform 更新完成后把 `GetWySubpassSpv()` 与 `s_vkUniformDataPS`（按 `pixelShader->uniform.uniformRangeSize` 截断，≤8192B）写入 `/sdcard/Android/data/dev.andwellu.emulator.debug/files/s1k_spv/s1k_ps_<psHash>_f<fmt>.spv` 和 `_uniform.bin`；同一 `(psHash,fmt)` 首 1024 次命中后落盘，最多 24 组，防菜单期小 shader 占满。无 push constant 图形管线（游戏渲染器 `pushConstantRangeCount=0`）。

### 13.3 S1k 实测（kpad 25079RPDCC，720p，featx=0，s1h=0，r17ts=1，s1k=1，fr3001→3601 稳态）
- 主指标（第二版 S1k，dump 阈值修正后）：`R17TS bucket=10/11` copyMs/f=17.18/17.20，copyCnt/f=507.6/508.0，breakMs/f=25.54/25.78，brkExclMs/f=8.36/8.57，passMs/f=25.49/24.82，totalGpuMs/f=51.03/50.60；后续 bucket12–14 totalGpu≈50.75–52.77。截图 `s1k_steady2` 画面正常（19.72FPS），无崩溃。与 S1i 的 55ms 级差值在已知热/频漂移噪声内，S1k 为 opt-in 诊断不改画面。
- 快照 per-break（bucket7）：singleReuse/f=0.0，singleBreak/f=185.0；multiCall/f=128.8，multiReuse/f=0.0，multiBreak/f=128.8，targets/f=318.6，dirty/f=318.6，clean/f=0.0，maxT=3；preCmd/f=318.6，postCmd/f=318.6，preBars/f=637.1，postBars/f=637.1，故总 copy=185.0+318.6=503.6/f（约等于 copyCnt 508，差异来自 bucket 窗口）。每 break 拷贝数：n2=67.8/f（52.6%）、n3=61.0/f（47.4%）、n1/n4/n5+=0；拷贝格式：fmt37=128.8/f、fmt43=128.8/f、fmt100=61.0/f（即 2 目标 break 恒为 fmt37+fmt43，3 目标 break 额外加 fmt100）。结论：多目标快照全部 100% dirty、2 或 3 张；`clean=0` 与 `reuse=0` 再次证实每个自反馈 draw 都触发重拷；**多目标每 break 的 2N 个 pre/post barrier 命令组可合并为 1 个 pre + 1 个 post 组**（barrier 结构体数量不变），multi barrier 调用次数 2×318.6=637.1/f → 2×128.8=257.6/f（少约 379 次/f），列为下一阶段低风险 opt-in A/B 候选 `S1l`。
- Pass 普查（bucket10，passTop 与 R17TS 有约 1–2ms 的 meta 有效子集差异）：passMs/f=23.40，passCnt/f=501.4，uniq=533；其中 `selfBrkMs/f=13.35`、`selfBrkCnt/f=316.6`（约占 passMs 57%，平均 42µs/自快照断 pass；与 single 185+multi 128.8≈314 次 break 对应），Top-10 非自快照 pass 合计约 4.26ms/f（42.3 pass/f），剩余尾部约 5.8ms/f 摊在约 142 个/f 小 pass（约 40µs/pass）。
  - Top-5 非自快照 pass（bucket10）：#1 cnt/f=14.5、ms/f=1.14、size=1280x720、fmt16/0、ps=350554b8d6e01ce5、draws/f=14.8、dr/p=1.0、color=1、ldKB/f=26154、stKB/f=26154、rsn=4；#2 cnt/f=12.9、ms/f=1.11、1280x720、fmt16/126、ps=7c30471f9e581d31、draws/f=12.9、dr/p=1.0、color=4、ld/stKB/f≈208170、rsn=2；#3 cnt/f=5.8、ms/f=0.44、1280x720、fmt16/0、ps=350554b8d6e01ce5、draws/f=11.4、dr/p=1.9、color=1、ld/stKB/f=10500、rsn=7；#4 cnt/f=1.0、ms/f=0.34、768x720、fmt0/124、ps=0324c2382183e6e5、draws/f=434.3、dr/p=440.2、color=0、ld/stKB/f=1065.6、rsn=4（depth-only 大 draw pass）；#5 cnt/f=0.5、ms/f=0.25、1280x720、fmt122/124、ps=8d24f32f18e6de47、draws/f=4.5、dr/p=9.0、color=1、ld/stKB/f=2700、rsn=2。结论：非自快照 pass 没有单一 >1.2ms/f 的大头，passMs 的第一大块其实是“自快照断 pass 之前的正常渲染”13.35ms/f，其次是几百个/f 小 pass 的尾部；后续要么减少自快照断 pass 数量/附带成本，要么针对高频小 pass 的固定开销做通用合并。
- Top-5 快照 PS 反汇编/资源摘要（`spirv-dis` 离线解析，dump 文件已存设备 `files/s1k_spv/`）：
  - #1 `e57a8ad2ff5cb0bc`（fmt16 RG8/R8G8，185/f）：13 个 `OpImageSampleImplicitLod`，0 gather/fetch；SPV words=14124（56.5KB），bindings=9，1 个 uniform struct，`uniBytes=320` 已 dump；EarlyFragmentTests/OriginUpperLeft。
  - #2 `fb2d0efc923bf516`（fmt100/43/37，144/f）：12 个 `OpImageSampleImplicitLod`，0 gather/fetch；words=16822（67.3KB），bindings=13，6 个 uniform struct，`uniBytes=0`（direct-access UBO 模式，不经过 `s_vkUniformDataPS`，本版未抓，需下一版从 direct UBO 补值）。
  - #3 `583ea8604da62310`（fmt37/43/100，39/f）：12 个 `OpImageSampleImplicitLod`，0 gather/fetch；words=16268（65.1KB），bindings=12，5 个 uniform struct，`uniBytes=0`（同上 direct UBO）。
  - #4 `e2eba64000c5f10b`（fmt37/43，48/f）：4 个 `OpImageSampleImplicitLod`，words=4542，bindings=5，1 个 uniform struct，`uniBytes=16` 已 dump。
  - #5 `8f62e5774820d175`（fmt37/43，46/f）：3 个 `OpImageSampleImplicitLod`，words=3063，bindings=4，1 个 uniform struct，`uniBytes=16` 已 dump。
  - 共同点：全部仅普通隐式 LOD 采样、无 gather/fetch、无 push constant、无 input attachment；Top-5 占快照 91%，每 shader 多纹理（3–13 次采样），不是单 texel 恒等读模式。

### 13.4 三方结论与下一阶段
- S1k 范围、顺序（3→2→1）、Qoder 两项追加（SPV 同时抓 uniform/PC 值、输出每 break 快照数分布）均经 Qoder/AG 确认；S1k 为纯诊断默认关闭，可提交；提交前再经三方会诊。
- S1j 预研归档：GENERAL 实测无收益；额外 color attachment tile→tile 需 render graph/重放，不在本轮小改落地。
- 下一阶段首选候选（待三方确认后实现）：`S1l` 多目标快照 pre/post barrier 合批（多目标每 break 2–3 目标，2N 个 barrier 命令组合 1+1，默认 opt-in、交替 A/B 看 postBar/copyMs/totalGpu 符号一致）；并行离线分析 Top-5 SPV + direct UBO 值，判断快照消除（ROAA/tile_image/跨 draw 复用）是否还有通用可行路径；目标仍 1080p45/2K28 不变。

## 14. S1l 多目标自快照 pre/post barrier 合批实测（opt-in 默认关，三方确认可提交）

- 三方开工前确认：Qoder 同意范围并追加“合批后 postBar 是组级时长，记组级 barrier 时长 + 组内 copy 数/字节，勿与 S1h per-copy 纵向对比”；AG 同意范围并提示 srcStage/dstStage 按全部 dirty target 取并集（现有各 target 的 stage/access 常量完全相同，实际即沿用同组掩码）。
- 实现（`debug.andwellu.s1l=1`，默认 0，未开时与原路径逐字节一致）：
  - `WyR17DiagProbes.h` 新增 `S1lEnabled()`（`debug.andwellu.s1l`）。
  - `VulkanRendererCore.cpp::wy_getSelfFeedbackSnapshotDSMulti`：当 `S1lEnabled()` 且 dirty target ≥2 时：①收集全部 dirty target 的 pre barrier 到 `VkImageMemoryBarrier l_pre[16]`（每 target 2 项：源图 当前布局→`TRANSFER_SRC_OPTIMAL`，`srcAccess=COLOR_ATTACHMENT_WRITE|TRANSFER_WRITE`，`dstAccess=TRANSFER_READ`；snap 图 `UNDEFINED→TRANSFER_DST_OPTIMAL`，`dstAccess=TRANSFER_WRITE`），所有图互不重叠，合并为 1 次 `vkCmdPipelineBarrier`（srcStage 保持 `COLOR_ATTACHMENT_OUTPUT|FRAGMENT_SHADER|TRANSFER`，dstStage=`TRANSFER`）；②对每个 dirty target 保持原有 `WyPerf_AccountSelfSnap`、`SetImageLayout`、M3 L1/L2、copy GPU 时间戳 `0xFE000020`、`vkCmdCopyImage`、`g_wys1eDiag`、`WyS1cNoteSnapshot`、`WyS1bProbe::OnSnapshot` 调用顺序和参数不变；③收集全部 post barrier 到 `l_post[16]`（snap `TRANSFER_DST→l_snapRest`，`srcAccess=TRANSFER_WRITE`，`dstAccess=SHADER_READ|TRANSFER_READ`；源图 `TRANSFER_SRC→l_tgtDef`，`srcAccess=0`，`dstAccess=COLOR_ATTACHMENT_READ|COLOR_ATTACHMENT_WRITE|SHADER_READ|TRANSFER_READ|TRANSFER_WRITE`），合并为 1 次 `vkCmdPipelineBarrier`（srcStage=`TRANSFER`，dstStage 同组合）；④逐 target 更新 layout/clean 字段；⑤`draw_endRenderPass(WyFboBrkSelfSnap)` 仍在 barrier 前调用。单目标路径、`s1l=0` 路径完全未改。
  - 组级归因：`WyS1hEnabled()` 时 pre/post GPU 探针 `0xFE000030/0xFE000031` 在合批路径每 group 各包 1 次（R17TS 的 `[S1H] preBarCnt/postBarCnt` 即 group 调用数，时长即组级 barrier 时长）；新增 `[S1L]` 每 300 帧打印 `groups/f copies/f avgCopies/group bytesMB/f`（copy 字节按 `W*H*max(GetBPP()/8,1)` 估算）。
- 实机 A/B（kpad 25079RPDCC，720p，`featx=0 snapring=0 g2b_optlayout=1 s1h=1 r17ts=1 s1l=0/1` 交替 0→1→0→1，稳态初始台地营地）：
  - 轮1 `s1l=0`（bucket11–14）：totalGpuMs/f=57.02/57.03/57.16/58.16，copyMs/f=18.50/18.53/18.67/19.39，copyCnt/f=508.0–508.1，postBarMs/f=7.54/7.74/7.52/7.78（postBarCnt/f=508.0），preBarMs/f=0.25–0.26（preBarCnt/f=508.0），ident=OK。
  - 轮2 `s1l=1`（bucket10–11）：totalGpuMs/f=50.32/50.28，copyMs/f=15.22/15.23，copyCnt/f=510.0，postBarMs/f=4.42/4.44（postBarCnt/f=318.0），preBarMs/f=0.16（preBarCnt/f=318.0），ident=OK；`[S1L]` bucket5–6：groups/f=130.2–131.0，copies/f=321.4–323.0，avgCopies/group=2.47，bytesMB/f=1129.88–1135.55。截图 `s1l_on.png` 画面正常（HUD 19.69FPS/50.42ms，无花屏/镜像/崩溃）。
  - 轮3 `s1l=0`（bucket10–11）：totalGpuMs/f=53.49/53.28，copyMs/f=15.33/15.23，copyCnt/f=509.7，postBarMs/f=7.17/6.87（postBarCnt/f=509.7），preBarMs/f=0.25–0.26（preBarCnt/f=509.7），ident=OK。
  - 轮4 `s1l=1`（bucket10–11）：totalGpuMs/f=53.03/52.91，copyMs/f=18.76/18.82，copyCnt/f=508.0–508.1，postBarMs/f=4.21/3.77（postBarCnt/f=317.1），preBarMs/f=0.16（preBarCnt/f=317.1），ident=OK；`[S1L]` bucket6–7：groups/f=130.0–130.1，copies/f=321.0–321.2，avgCopies/group=2.47，bytesMB/f=1128.66–1129.17。截图 `s1l_on2.png` 画面正常。
- 收敛与收益口径：
  - copyCnt/f 两路径一致（508–510/f，轮2略高因场景帧差异），说明合批未改变拷贝数；pre/post barrier 调用数 508–510/f→317–318/f（少 190/f，正好等于多目标 copies−groups：≈321−130=191），barrierShare 29–33%→17–23%。
  - 组级 `postBarMs/f` 稳定从 6.87–7.74 降到 3.77–4.44（省约 2.6–3.0ms/f），`preBarMs/f` 从 0.25–0.26 降到 0.16（省约 0.09ms/f）；两轮 s1l=1 与两轮 s1l=0 方向一致，counter 减少与时间下降自洽（单次 group barrier 均摊仍约 13–14µs，节省来自调用次数减半）。
  - 表述口径（Qoder 提交前会诊要求）：GPU 满载下合批减少的是 barrier 提交/等待侧开销，postBar/preBar 子项等待显著下降；totalGpu 差异落在已知 3–4ms 热/频漂移噪声内，**不得宣称帧时间收益**。`[S1L]` 组内搬运量约 1.12–1.13GB/f（与 S1k 拷贝估算量级一致）。
  - 画面：s1l=1/0 截图均正常，无崩溃、无上下镜像/花屏；默认为 0，仅 opt-in 验证。
- 提交前会诊：Qoder 同意提交并 push（默认 0），要求按上条口径表述；AG 同意提交并 push（默认 0）。S1l 语义等价、低风险、barrier 调用数减半（509→317 次/f），postBar 等待子项降约 2.6–3.0ms/f；默认关闭合入。
- S1m 负结果后默认 ON 变更（三方交叉评审确认）：Qoder 提“先提 S1l 默认 ON 独立提交，再开 UBO 抓值”；AG 同意“立刻独立提交，留 `=0` 逃生”。`S1lEnabled()` 改为 Android 读取 `debug.andwellu.s1l`，仅当值首字符为 `'0'` 时关闭，未设置/其他值默认开启（非 Android 恒 true）；S1l 渲染路径未改。
- 默认 ON / opt-out 实测（kpad 25079RPDCC，720p，`featx=0 r17ts=1 s1h=1`，初始台地营地稳态，交替未设置→`s1l=0`）：
  - 默认未设 `s1l`（bucket10/11/12）：`totalGpuMs/f=53.28/53.64/55.76`、`copyMs/f=18.54/18.54/18.83`、`copyCnt/f=508.2/508.1/508.0`、`breakCnt/f=317.1/317.0/317.0`、`passMs/f=25.54/26.09/26.76`、`brkExclMs/f=9.20/9.01/10.17`；`[S1H] preBarMs/f=0.16(317.0–317.1/f)`、`postBarMs/f=4.70/4.44/5.19(317.0–317.1/f)`；`[S1L] groups/f=130.0–130.1、copies/f=321.0–321.1、avgCopies/group=2.47、bytesMB/f=1128.6–1128.9`；截图 `s1l_default_on.png` 画面正常（HUD 17.46FPS/56.74ms，GPU 99.1%，营地篝火正常）。
  - 设 `s1l=0`（bucket10/11/12）：`totalGpuMs/f=57.64/57.85/55.97`、`copyMs/f=16.07/16.23/16.17`、`copyCnt/f=510.0`、`breakCnt/f=318.0`、`passMs/f=27.63/27.55/26.82`、`brkExclMs/f=13.95/14.07/12.97`；`[S1H] preBarMs/f=0.25(510.0/f)`、`postBarMs/f=8.60/8.71/7.96(510.0/f)`；`[S1L]` 无输出；截图 `s1l_default_off.png` 画面正常（HUD 17.73FPS/56.42ms，GPU 100%）。
  - 结论：开关语义正确；默认 ON 时 barrier 调用 317/f（opt-out 510/f）、postBar 4.44–5.19ms/f（opt-out 7.96–8.71ms/f），与 S1l opt-in A/B 一致；**total 增益未证实，收益仅在 barrier 等待侧**（不宣称帧时间收益；total 差异落在 3–4ms 热/频漂移噪声内）。
- 下一阶段独立提案（待交叉评审与三方确认，尚未改码）：AG 首选针对 copyMs 15–19ms/f + postBar ~4ms/f，做 opt-in“全屏 Fragment Blit Pass 替代 `vkCmdCopyImage`”A/B（先从单目标 RG8 185/f 切入）；Qoder 首选先测读方是否半/四分之一分辨率采样或仅子矩形，若是则用降分辨率/子区域快照直接砍字节（现有 linSnap 12%、mip/aniso=0 提示多为精确采样，须先测）。目标 1080p45/2K28 仍远，继续攻 pass/copy 大头。

## 15. S1m 单目标 RG8 自快照 `vkCmdBlitImage(NEAREST)` 零新 pass 前哨（负结果，代码已回退，仅保留记录）

- 背景与目标：S1l 后三方评估 copyMs 15–19ms/f + postBar ~4ms/f。AG 提全屏 Fragment Blit Pass 替代 `vkCmdCopyImage`；Qoder 指出全屏 fragment blit 会新增 ~185/f pass 边界（本机 pass 边界最贵），且 blit 源仍需 SHADER_READ_ONLY、pre/post barrier 未必省，建议先做零新 pass 的 `vkCmdBlitImage(NEAREST)` 前哨：若 blit 与 copy 同速即否掉 Fragment Blit 接续。路线收敛为“本轮只做 B”，Qoder 要求加“blit 源/目标 extent 必须全等，否则可能退化滤波破坏像素等值”的运行时 guard；AG 同意以单目标 RG8 185/f 切入。
- 实现（已按提交前会诊回退，不留在主线）：`debug.andwellu.s1m=1`（默认 0）时，单目标路径仅当 `!isArrayTex && targetMips==1 && targetLayers==1 && targetAspect==COLOR && snap->format==VK_FORMAT_R8G8_UNORM && snap->width==targetW && snap->height==targetH` 且设备 `optimalTilingFeatures` 同时含 `BLIT_SRC|BLIT_DST`，才把 `vkCmdCopyImage` 换成同布局/同 barrier/同时间戳包裹的 `vkCmdBlitImage(NEAREST)`（`TRANSFER_SRC_OPTIMAL→TRANSFER_DST_OPTIMAL`）；任一条件不满足回退 copy 并打日志；`s1m=0` 与其余路径不变。
- 设备结果（kpad 25079RPDCC，720p，`featx=0 r17ts=1 s1h=0 s1k=0 s1l=0`，交替 `s1m=0→1→0→1`，稳态 bucket10）：
  - 设备日志：`[S1M] blitImage enabled fmt=16 optimalFeatures=0x107dd83 1280x720`；`[S1M] bucket=10 ... blitCnt/f≈186.0 fmt=16 1280x720 filter=NEAREST`（约等于单目标 RG8 185/f）；`copyCnt/f` 仍 508–510/f。
  - 轮1 `s1m=0`：`copyMs/f=19.08`、`breakMs/f=25.63`、`passMs/f=25.63`、`drawMs/f=6.55`、`totalGpuMs/f=51.27`、`copyCnt/f=508.1`（bucket9 total 51.67 / copy 19.07）。
  - 轮2 `s1m=1`：`copyMs/f=14.24`、`breakMs/f=22.40`、`passMs/f=25.97`、`drawMs/f=11.73`、`totalGpuMs/f=48.37`、`copyCnt/f=510.0`（bucket9 total 44.64 / copy 11.56 为稳态过渡）。
  - 轮3 `s1m=0`：`copyMs/f=15.28`、`breakMs/f=23.76`、`passMs/f=26.42`、`drawMs/f=11.14`、`totalGpuMs/f=50.18`、`copyCnt/f=509.8`。
  - 轮4 `s1m=1`：`copyMs/f=16.51`、`breakMs/f=25.28`、`passMs/f=26.65`、`drawMs/f=10.14`、`totalGpuMs/f=51.93`、`copyCnt/f=509.2`。
  - 均值/收敛：`s1m=1` total 50.15 vs `s1m=0` 50.73（Δ−0.58ms，在 3–4ms 热/频漂移噪声内）；copy 均值 15.38 vs 17.18，但相邻对比符号翻转（19.08→14.24 降、15.28→16.51 反升），drawMs 分量同步漂移，无稳定收益。
  - 画面：`s1m_on2` 截图正常（初始台地营地，HUD 19.39FPS/51.29ms，与 baseline 一致）；`s1m_on` 一帧视角偏低疑为瞬态，无花屏/崩溃/镜像。
- 结论与三方会诊：blit 与 copy 在单目标 RG8 路径为同量级、无稳定收益；按 Qoder 门控不接续全屏 Fragment Blit Pass（新增 185/f pass 边界在无 copy 净收益前提下只会更差）。Qoder 与 AG 均同意 **revert S1m 代码，仅在本节记录负结果**（无收益默认关闭分支属死代码；日志与设备特性检查方式已写入本节可复现），不保留 `s1m` 开关。
- 下一阶段独立提案与交叉评审（进行中/已收敛方向）：S1m 失败后，Qoder 首选“补抓 direct-UBO 常量离线判定 `shader_tile_image` 恒等坐标”——若成立可免 copy 15–19ms，是免 copy 的最后未关门；否则带宽路线收尾，转内部分辨率（先修 renderscale 剪影），因 passMs 中 57% 是快照 break 前正常渲染。AG 首选 ①已实证 −2.6~3.0ms/f 的 S1l 升默认 ON（留 `=0` 逃生）；②dead-store elision（对“已写但后续全覆盖/清屏前无人读”的附件设 `STORE_OP_DONT_CARE` 砍 Mali DRAM 写回）。AG 已回复赞同 Qoder 的 direct-UBO 离线侦察（零风险），S1l 默认 ON 独立提交，侦察若否掉恒等坐标再同时推进 dead-store 与修 renderscale 剪影。目标 1080p45/2K28 不变。

## 16. S1n direct-UBO 补抓与 `shader_tile_image` 恒等坐标判定（诊断入库，默认仅在 `s1k=1` 时启用）

- 三方开工前确认：S1n 纯诊断、不改渲染，仅 `debug.andwellu.s1k=1` 时运行；Qoder 要求同一 `(psHash,fmt,binding)` 采两份（sample0/1）并保留 diff 标记（若常量随 draw 变化，恒等判定需按 draw 而非按 psHash 分桶）；AG 同意并要求 `off+len` 越界校验；psHash 仅用于分析分桶，不做渲染分支。目标：验证 Qoder 提出的 `shader_tile_image` 恒等坐标假说——若快照采样坐标可归约成 `FragCoord*a+b` 且 `a≈(1/W,1/H)`（相对误差 ≤1e-3）、`b≈0.5texel`，才能用 Mali tile image 免去自快照 copy（15–19ms/f）。
- 实现（`VulkanRendererCore.cpp` 的 `AndWellUS1k` 命名空间，无渲染改动）：
  - 在 `FlushPending`（快照命中诊断路径）对 `uniBytes==0` 且有 fragment uniform buffers 的高命中 shader（同一 `(psHash,fmt)` 快照命中 ≥1024，最多 24 对）排入 UBO 抓取请求，采样序号 0/1；
  - 在 `draw_prepareDynamicOffsetsForDescriptorSet` 解析完本 draw 的 `dynamicOffsets` 后（`hasUniformBuffers[FRAGMENT]` 块末尾），按 `list_uniformBuffers[FRAGMENT]` 顺序取 `off=dynamicOffsets[l_baseOffsetIndex+k]`、`size=shaderUB.uniformBufferSize[ubIdx]`、`binding=uniformBuffersBindingPoint[ubIdx]`；ring 路径要求 `len=min(size,512)>0 && off<=m_wyRingCacheSize && len<=m_wyRingCacheSize-off` 才从 `m_wyRingPtr+off` 读取；mirror/非 ring 路径仅当 `m_wyCpuShadow!=nullptr && wyCpuShadowRangeValid(off,len)` 才从 CPU shadow 读取；否则记 `valid=0` 跳过；
  - 落盘 `/sdcard/Android/data/dev.andwellu.emulator.debug/files/s1k_spv/s1n_ps_<psHash>_ub<binding>_f<fmt>_s{0,1}.bin`（每绑定最多 512B），日志 `[S1N] capture ...` / `[S1N] diff ... same=0/1 diffBytes=N` / `[S1N] pair ... captures=...`。
- kpad 实测（25079RPDCC，720p，`s1k=1 s1l` 默认 ON、`r17ts=0 s1h=0`，初始台地营地稳态）：抓到 S1k Top2 direct-UBO shader `583ea8604da62310`（5 绑定）与 `fb2d0efc923bf516`（6 绑定）× fmt37/43/100 各两份共 66 个 bin；`[S1N]` 日志显示全部来自 `src=1`（ring）且 `wrote=1`。
  - 两次采样 diff：`583ea8604da62310` 全部绑定 `same=1 diffBytes=0`（常量稳定）；`fb2d0efc923bf516` 的 binding12 与 binding13 变化（视图常量逐 draw 变：binding12[14] bias 从 `-0.0506094,-0.4791817` 变为 `-0.2708477,+0.0148672`，scale 保持 `0.99804306` 不变；binding13[14] 同步变化），其余绑定 `same=1`。
  - SPIR-V 坐标链（`spirv-dis` 离线）：两个 shader 的 SPIR-V **均无任何 BuiltIn 输入（BuiltIn=0）、无 FragCoord**；所有 12 个 `OpImageSampleImplicitLod` 的坐标均来自 `Location` 插值输入经 Function int 数组与 uniform 常量变换，不存在 `FragCoord*a+b` 基准：
    - `583ea8604da62310` 样本 1（Vulkan binding4）：`int(input.xy * ub11[14].xy + ub11[14].zw)`（`ub11` 为 arr20 vec4）；抓到 `ub11[14]=(0.49902153, 0.49902153, 0.202623531, -0.233884305)`，scale≈0.499（约半分辨率）且 bias 非 0.5texel 邻域；
    - `fb2d0efc923bf516` 样本 1（uniform `ub12[14]`，arr20）：`int(input.xy * ub12[14].xy + ub12[14].zw)`；抓到 `ub12[14]=(0.99804306, 0.99804306, -0.0506094, -0.4791817)`，且 bias 逐采样变化（见上），scale≠1（相对误差 1.96e-3 >1e-3），bias 非固定 0.5texel。
- 结论（三方一致）：**恒等坐标不成立**——无 FragCoord 基准；583 以约 0.5× 采样（近半分辨率），fb2d 为 resample（scale≈0.998 非 1、bias 逐 draw 变化且非 0.5texel 邻域）。按 Qoder 门控**不接续 `shader_tile_image` spike**；`shader_tile_image` 免 copy 路线闭环。
- Qoder 追加线索：583 以 0.499 缩放读快照 → 源可能本就是半分辨率，值得查快照尺寸是否已被高估（bytes 口径，S1l 统计 bytesMB/f 可能多算）。
- 会诊决定与下一阶段：Qoder、AG 均同意 **commit S1n 诊断代码（仅 `s1k=1` 启用）+ 本节记录**；下一阶段转 AG 提出的 **dead-store 普查（已写但后续全覆盖/清屏前无人读的附件 → `STORE_OP_DONT_CARE` 砍 Mali DRAM 写回）**与 Qoder/AG 共识的 **修 renderscale 剪影**；同时可查 583 半分辨率快照尺寸是否高估。目标 1080p45/2K28 不变。

## 17. dead-store 普查（S1o，负结果）+ 快照尺寸核对 + renderscale=1.5 异常复现

- 三方开工前/提交前确认：Qoder 与 AG 同意先做纯诊断 dead-store 普查（默认关、无渲染改动）+ kpad 复现 renderscale 剪影按 prop 二分 + 打印 `snap->width/height/format` 核对；Qoder 撤回“fullDst 改 host extent”建议（镜像按 effective 分配，原判定自洽），改为核查 `region.dstOffset` 与 `effectiveCopyWidth` 是否同一缩放；AG 提醒 `drcskip` 默认已是 OFF，二分以 `fsovw=0 → fsovwpp=0 → clrdropcopy=0 → subpasspp=0` 为准（实测代码中不存在 `syncclip` prop）。
- 实现（纯诊断，`debug.andwellu.dscensus=1` 时启用，默认 0，不改任何渲染/拷贝/storeOp）：
  - 新增 `src/Cafe/HW/Latte/Renderer/Vulkan/WyDeadStoreCensus.h`：按 `(tex, mip, slice)` 跟踪附件 STORE，后续首次触碰归类 `READ`（采样/LOAD/拷贝源/读回/快照源）vs `KILL`（整子资源 CLEAR/DONT_CARE/全覆盖 copy dst）vs `NONE`（跨帧未触碰）；按 `(VkFormat,isDepth,w×h)` 聚合，每 300 帧输出 `[DSC] bucket=... stores/f read/f kill/f none/f stMB/f killMB/f` 与 Top12。
  - 挂点：`draw_endRenderPass` 登记本 pass 实际 STORE 附件；dynamic `vkCmdBeginRenderingKHR` 与 legacy `vkCmdBeginRenderPass` 前按最终 loadOp/整覆盖判定；`draw_prepareDescriptorSets` 对 `list_referencedViews` 记 READ；`texture_copyImageSubData` 记 src READ/dst 全覆 KILL 或部分 READ；`TextureReadbackVk::StartTransfer` 记 READ；自快照单目标/多目标拷贝前记 READ。
  - 自快照首次创建时打印 `[DSC] snap# fmt snap=WxH eff=WxH host=WxH gx2fmt bppBits`（最多 24 条）。
- kpad 实测（25079RPDCC，720p，`dscensus=1 s1l=1 s1k=0 r17ts=0 s1h=0 featx=0`，初始台地营地稳态，buckets 9–16 一致）：
  - `[DSC] bucket=16 fr=5101 frames=300 stores/f=1825.22 read/f=1773.38 kill/f=0.00 none/f=51.84 stMB/f=5225.09 killMB/f=0.00 pend=0`（buckets 9–15 同量级：stores 1808–1830、read 1758–1778、kill 恒 0、none 50–52、stMB 5174–5234）。
  - Top：`fmt16 dep0 1280x720 st/f=353.96 rd/f=353.96`、`fmt126 dep1 1280x720 341.60/340.60`、`fmt43 dep0 1280x720 332.83/332.83`、`fmt37 dep0 1280x720 332.83/332.83`、`fmt122 dep0 1280x720 211.06/211.06`、`fmt100 dep0 1280x720 62.00/62.00`；其余 768x720/640x360/8x8 组均为 0–18/f；所有组 `kRatio=0.000`。启动到稳态全部 bucket `killMB/f=0.00`。
  - 结论：BOTW 当前路径中附件 STORE 后首次触碰几乎全是 LOAD/采样（READ），没有“STORE→整覆盖 CLEAR/DONT_CARE”的样本；按 fail-closed 判据 **dead-store elision 可优化字节为 0 MB/f**，该方向在本负载关闭（不接 `STORE_OP_DONT_CARE` 改写，不保留任何默认分支）。统计中 `stMB/f≈5.2GB/f` 为全部附件 STORE 量级，仅作带宽画像。
- 快照尺寸核对（同一 `dscensus=1` 日志）：`[DSC] snap#0 tex=f45c6000 fmt=43 snap=1280x720 eff=1280x720 host=1280x720 gx2fmt=041a bppBits=32`、`snap#1 fmt=37 gx2fmt=001a bppBits=32`、`snap#2 fmt=100 gx2fmt=080e bppBits=32`；三张均 1280x720×32bit = 3.6864MB，与既有 `bpc max=3.686MB` 精确吻合（S1l 用 `t->GetBPP()/8` 非 `WyVkFormatBpp`）。**快照尺寸/字节统计无 ×4 高估**；583 的 0.499 缩放应理解为采样本就是约半分辨率源，不是快照尺寸记错。Qoder 该疑点撤回。
- renderscale 异常复现（kpad 720p 同存档点位）：
  - `renderscale=1.5` 默认 props：HUD `12.00FPS / 83.62ms/f`、GPU 100%；截图 `rs15_camp_small.jpg` 相比 1.0 正常基线 `s1l_default_on_small2.jpg`（17.46FPS/56.74ms）出现岩壁与角色大片死黑暗部、草地色偏，无崩溃。
  - 再设 `fsovw=0 fsovwpp=0 clrdropcopy=0 subpasspp=0`（`syncclip` prop 不存在）：反而更差，HUD `15.35FPS / 65.04ms/f`，出现巨型棕色色块遮屏（`rs15_alloff_small.jpg`）。说明问题不只来自这些 pass 优化，renderscale 自身几何/缩放路径在非整数缩放或通用缩放上存在未写/错位。
- 下一步三方一致：先跑 `renderscale=2.0` 整数对照（Qoder 要求同轮带中文补丁 off 对照，以排除 2018 pack 干扰；AG 同意先测 2.0 定“分数取整 bug”还是“通用缩放 bug”），同时排查逐 RT 的 `dstOffset/effective/extent` 缩放一致性与 shadow/snap extent；若 2.0 干净则修分数缩放取整，否则修通用缩放几何。备选主优化：AG 提的“非自快照 switch 断 pass 合并”（约 104/f，估 1–2ms/f），优先级排在 renderscale 定位之后。目标 1080p45/2K28 不变。

## 18. renderscale=1.5（1080p）画面偏暗/烟雾黑块根因闭环与通用修复

- 定位（kpad `25079RPDCC`，`rs_harness.ps1` 确定性机位）：
  - `rs10_det`（1.0× 基线）：`21.80 FPS / 45.60 ms/f`（GPU 99.4%），中央 RGB `89.1 / 94.3 / 60.3`，画面正常。
  - `rs15_f6_det`（1.5×，`rsfilter=6`，仅消除了 `64×64` probe 混合 `[RSMIX]`）：远景/蓝天/草地/火焰正常锐利（`11.55 FPS / 86.03 ms/f`），但背光岩壁、悬垂藤蔓、林克背部与篝火烟雾仍明显死黑（烟雾呈黑块）；`[RSMIXSAMPL]` 仍命中 `S=f4713800/f462d000:1280x720>1920x1080` + `U=38040000:f0001:1280x720`。
  - `rs15_f6_mem2rt`（1.5× + `debug.andwellu.rsmem2rt=1`，仅允许缩放作为 FBO 颜色附件创建的 MEM2 全屏 RT，排除 CPU 上传的采样纹理如 `238f9800`）：篝火烟雾/岩壁/藤蔓/林克光照完全恢复正常，无绿条纹（T1 `rsmem2full=1` 绿条纹系误缩放 CPU 上传采样纹理所致）。
- 通用修复收敛（默认 ON，无尺寸/地址/游戏硬编码）：
  1. `WyRsDiag::ScopedFboColorCreate` + `WyRs_Mem2Rt()`（默认 ON，opt-out `debug.andwellu.rsmem2rt=0`）：仅缩放 MEM1 以及作为 FBO 颜色附件创建的全屏（`>=1280×720`）MEM2 RT。
  2. `LatteRenderTarget.cpp` `[RSMIXFIX]`：depth-only pass 维持原策略（避免误伤主场景 Z-prepass）；一旦某已缩放 depth 与同 guest 尺寸的未缩放 color RT 同绑，按 `(phys,w,h)` 记录 `DenyDepthScale` 并即时重建一次为 guest 尺寸。
  3. 保留 `GET_TEXTURE_RESINFO` 还原 guest 尺寸（A1）及 `rsstat`/`[RSMIX]`/`[RSMIXSAMPL]` opt-in 诊断。
- 干净默认验证（`rs15_clean`，`renderscale=1.5 rsfilter=0`，不传 `rsfilter=6` 与 `rsmem2rt`）：
  - `[RSMIXFIX] unscale depth phys=f4240800 64x64 fmt=080e` 触发 1 次，64×64 `[RSMIX]` 归零；
  - `[RSMEM2] phys=38040000 1280x720 -> 1920x1080 fmt=0001` 与 `phys=38aaa800 1280x720 -> 1920x1080 fmt=0019` 正常缩放，`38040000` `[RSMIXSAMPL]` 归零；
  - 截图 `rs15_clean_final1.png` 画面完全正确（中央 RGB `121.48 / 124.71 / 91.33`，`Diff1to2=4.29`）；当前 1080p 基线 **`10.08–11.56 FPS / 86.2–97.9 ms/f`（GPU 98.7–99.7%）**。

## 19. 原生 720p30 实验：`SurfaceSync` 门控自快照复用（画面正确性未达标）

**后续复测更正：**以下固定镜头性能数据仍可参考，但不能证明 360° 画面正确，也不能认定该复用条件足够安全；目前不满足完整目标。

- 目标变更：用户拍板停止 1080p45/2K 方向，唯一目标改为 **kpad `25079RPDCC` + 原生 720p（`renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）+ 原生 30FPS 稳态 + 画面正确 + 稳态 GPU/CPU 均 <90%**。
- 根因定位：
  - `snapaudit3` 证实 317/f 自反馈 draw 中 `unw=0`、`blend=0`、`fboCols>=3` 占 99.7%、`dTest=100%`、`dWr=78.2%`、`fsInfo=57/f`、`fsSmall=1/f`（非全屏覆盖 pass，排除 `ppAlt` 全屏覆写作为主力）。
  - 进一步核查 `wy_getSelfFeedbackSnapshotDSMulti` 与 `wy_getSelfFeedbackSnapshotDS`：两条路径在**同一已打开 render pass FBO、期间未发生客端 `SurfaceSync(CB_ALL_DEST_BASE_ENA)`（`!colorBufferSyncPending && snap->cleanSyncEpoch == m_wyColorSyncEpoch`）、同一 cmdBuf、同一 `transferWriteSeq` 与 `overlapSum`** 时，仍因 `m_wyColorWriteGen` 递增而悲观触发全屏 `vkCmdCopyImage` + 断 pass。
  - 当时假设 Wii U GX2（R600/Latte）的 CB 写缓存与 TC 纹理缓存在未发出 `SurfaceSync(CB_ALL_DEST_BASE_ENA)` 前允许复用旧数据；这一假设尚未证明，不能据此认定每 draw 更新快照是过度同步，见下方反例与未解决问题。
- 通用实现（无任何地址/游戏/`psHash` 白名单，默认 ON，opt-out `debug.andwellu.nosyncsnap=0`）：
  - 在 `VulkanRendererCore.cpp` 的 `wy_getSelfFeedbackSnapshotDSMulti` 与 `wy_getSelfFeedbackSnapshotDS` 中，`l_sameOpenFboBase` 成立时直接复用已有快照（仍保留 `SurfaceSync(CB_ALL_DEST_BASE_ENA)`、FBO 切换、`cmdBuf`、`transferWriteSeq`、`overlapSum` 失效条件）。
  - 同步保留 `debug.andwellu.snapaudit=1` 纯诊断（默认关）。
- kpad 原生 720p A/B 与稳态证据（`rs_harness.ps1`，`renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **基线 `rs10_clean_base`**（关闭复用，`r17bisect=none`）：`18.54–19.01 FPS`、GPU **`99.1–100.0%`（`52.34–54.14 ms/f`）**；`R17TS`（buckets 11–14）：`copyCnt/f=508.1–510.0`（`17.45–19.26 ms/f`）、`breakCnt/f=316.7–318.0`（`brkExcl=6.60–6.97 ms/f`）、`passMs/f=25.94–26.58 ms/f`、`totalGpuMs/f=50.37–52.31 ms/f`。
  - **默认 ON `rs10_nosyncsnap_def`**（未设 `r17bisect`，未设 `nosyncsnap`）：
    - 截图 FPS/GPU：**`30.04 / 30.12 / 29.61 FPS`**、GPU **`64.6% / 65.2% / 65.4%`（`21.50 / 21.65 / 22.08 ms/f`）**（**<90%**）。
    - `R17TS` 连续 13 个 300 帧稳态桶（`bucket=11..23`, `fr=3601..7201`, 3,900 帧）：`copyCnt/f=9.0`（**`0.76–0.81 ms/f`，-98.2%/-95.7%**）、`breakCnt/f=6.0`（**`brkExcl=0.16–0.18 ms/f`，-98.1%/-97.4%**）、`passMs/f=20.28–21.62 ms/f`（**-21%**）、`totalGpuMs/f=21.21–22.60 ms/f`（**-58%，2.4× 加速**）、`dropCnt/f=0.0`、`ident=OK`。
    - 稳态 CPU（`top -b -n 3 -d 2`，8 核 = 800%，`bucket=11` 同期采样）：整机 CPU **`49.1% / 57.8% / 58.1%`**（**<90%**）；`dev.andwellu.emulator.debug` 进程 **`270% / 312% / 314%`（折合整机 `33.8% / 39.0% / 39.3%`，<90%）**。
    - 画面验证：`rs10_nosyncsnap_def_final1/2/3.jpg` 天空、云层、远山、时光神殿、岩壁、藤蔓、林克、老人、草地、阴影、篝火火焰与半透明烟雾、HUD 全部清晰正常（`final2` 为实时云影飘过，`final3` 恢复阳光照射）。

### 后续诊断：色块与编译卡顿尚未解决

- kpad、系统 Mali、`renderscale=1`、`rsfilter=0`：冷启动全关复用的 `resume_cold_off.png` 未见大色块，截图 HUD 为 18.84 FPS、GPU 99.5% / 52.82 ms/f；同样启动流程全开复用的 `resume_cold_on_start.png` 出现大色块，HUD 为 29.80 FPS、64.0% / 21.46 ms/f。两次游戏时间与镜头不能保证逐帧一致，故这是强相关证据而非精确因果链。
- 临时诊断版将复用拆分：只开单目标的 `resume_split_2.png` 未见同类大色块，26.11 FPS、96.2% / 36.84 ms/f；只开多目标的 `resume_split_3.png` 出现大色块，27.38 FPS、100% / 36.93 ms/f。只开单目标的旋转采样 `resume_s2rot_4/7/12.png` 未见同类大色块，但分别为 20.81 / 19.83 / 24.45 FPS，GPU 90.3–98.4%；这不是满足目标的修复或完整画面正确性证明。相关 `resume_s2rot_log.txt` 的 R17TS bucket 20 为 40.53 GPU ms/f。
- 同一运行中将复用从开切到关后，`resume_live_off.png` 的色块仍存在；日志 `[LIVESNAP]` 确认切换。这与先前结果持久化或其他状态有关，不能据此排除复用。严格模式冷启动后开启复用的 `resume_cold_on.png` 和旋转采样未出现同类异常，说明启动时序值得进一步研究，但不构成安全门控依据。
- 多目标路径补上单目标已有的 `lastUpdateEventCounter` 和 `m_vkFlushIndex_write` 相等检查后仍复现（`resume_multi_check.png`），该候选已撤销。强制同步 pipeline 编译、保留复用时仍复现（`resume_synccompile.png`），因此异步跳过 draw 不是这一复现的必要条件。具体受影响资源和缓存可见性机制仍待定位，不应将这些对照当成最终根因证明。
- 补充时序对照：对 CB/TC 同步事件增加临时失效后仍有色块（`resume_syncexp3.png`）；同步读回和查询的两次固定镜头 `resume_asyncdd0/0b.png` 未见同类色块但仅约 20 FPS，分别只同步读回或查询仍复现（`resume_ddpart_1/2.png`）。将提交阈值改为 256 后，同步读回和查询仍复现；关闭全部 `nosyncsnap` 复用也仍复现（`resume_strict256.png`，13.08 FPS，HUD GPU 69.4% / 53.09 ms/f；该次末段 R17TS bucket 10 为 51.20 GPU ms/f、495.4 次 copy/f，R17M5 为 75.32 wall ms/f）。因此既不能把异步读回视作可靠修复，也不能认为复用是所有复现的必要条件。
- 同时关闭 `g2b_cpufast` 与 `g2b_copydefer` 后仍复现（`resume_g2bboth0.png`）；关闭 `g2b_noprevsem` 和 `g2b_narrowbarrier` 后也仍复现（`resume_barrier0.png`）。这些单次截图不排除其它机制或时序交互。多目标路径即使关闭 `nosyncsnap`，同 FBO 快速分支原本仍可能绕过更新事件与 flush 写入检查；实验版重新加入这两项检查后，`resume_strict256valid.png` 仍出现遮屏（13.01 FPS），候选已撤销。
- `strmdefer=0 bcring=0 bushadow=0`、复用全开时，固定视角 `resume_bufstrict.png` 及旋转采样 `resume_bufrot_3/6/9.png` 未见上述遮屏；旋转采样分别为 23.14 / 25.57 / 26.83 FPS、GPU 100.0% / 98.6% / 96.7%。`resume_bufrot_log.txt` 的 R17TS bucket 18 为 42.88 GPU ms/f；该组合不达性能目标，且尚未拆分三个开关或证明旋转覆盖完整 360°。这组及随后 `resume_ring1shadow0` 测试所安装的 APK **仍包含上条多目标检查实验**，不能直接归因于属性开关。
- 同一实验 APK 下恢复 `bcring=1`、保留 `strmdefer=0 bushadow=0`，固定镜头 `resume_ring1shadow0.png` 未见遮屏，29.54 FPS、GPU 86.9% / 29.42 ms/f；随后尝试的原地长按实际未转动镜头，不能作为旋转证据。分别只关闭 `bushadow`（`resume_shadow0.png`）和只关闭 `strmdefer`（`resume_strm0.png`）均仍有色块。这些非逐帧对齐的样本提示可能存在交互，但不证明根因。
- 撤销多目标检查后，同样关闭 `strmdefer` 和 `bushadow` 的 `resume_both0nocheck_late.png` 虽未出现遮屏（30.05 FPS、GPU 64.8% / 21.57 ms/f），但草丛缺失且角色与地形关系异常，不能认为画面正确。另试在统一缓冲和顶点重绑定前刷新重叠的延迟流输出；`resume_strmdep_log.txt` 未记录任何新增检查命中，`resume_strmdep.png` 仍有草丛缺失，该实验代码已撤销，不支持将其作为本场景根因。
- 将三个 surface-copy 辅助 shader 的同步创建提前到 Vulkan 初始化后，`resume_prewarm_log.txt` 当前启动中三者分别在 `fr=0` 耗时 264.76、4.00、3.92 ms；此前它们曾在游戏帧合计占用 17.3 ms。此举转移了该次开销而非消除所有同步编译：启动还有 137.90 ms 同步编译和最高 10.46 ms 等待。`resume_prewarm.png` 为 30.13 FPS、GPU 65.8% / 21.83 ms/f，但仍有巨大色块；同次 R17TS bucket 13 为 21.90 GPU ms/f，整机 `top` 三次采样约 58.8%–60.8% CPU。没有可比逐帧对照，不足以判定卡顿已消除或线程调度收益。
- 单独关闭 `bcring`，保持 `strmdefer=1` 的 `resume_ring0only.png` 几乎全屏遮挡，30.08 FPS、GPU 85.3% / 28.37 ms/f；因此关闭 ring 本身不消除色块。系统驱动未报告 `vertexPipelineStoresAndAtomics`；临时启用前 20 次 streamout 记录的 `resume_streamactivity_log.txt` 显示该场景从 frame 2918 起连续逐帧使用顶点 streamout（`gs=0 mask=3`），而当前 Vulkan 实现通过顶点阶段存储缓冲区实现 streamout。驱动能力缺失构成明确的兼容性风险，但尚无输出数据对照，不能将其认定为色块根因。
- `resume_kpad_vkjson.txt` 的设备报告独立确认 `vertexPipelineStoresAndAtomics=0`，但同时报告 `VK_EXT_transform_feedback` 的 `transformFeedback=1`、最多 4 个缓冲区和 1 个 stream（`geometryStreams=0`）。原生 transform feedback 可能是需要研究的通用兼容路径，扩展存在不等于现有代码已支持，也不证明其可以覆盖所有 streamout 场景。
- 临时探针对两路 streamout 目标预填 `0x7fc12345`，在 `strmdefer=0` 下通过结束 pass、提交并等待后回读：`resume_xfbprobe_log.txt` 的 frame 2738–2741 两路各 16 字节均已被不同数据覆盖，说明该次运行并非完全没有执行顶点阶段写入；这不能证明输出数值正确，也不能消除未启用 Vulkan 特性的兼容性风险。探针改变时序，`resume_xfbprobe.png` 仍有大色块，截图 HUD 为 30.03 FPS、GPU 70.7% / 23.55 ms/f；该性能不适合作正式对照。探针代码已撤销。
- 相同新实验 APK 冷启动，改为 `bcring=0 strmdefer=0`（ring 关闭时 CPU shadow 不启用），`resume_ring0strm0.png` 未见上述遮挡且草丛、角色可见，30.05 FPS、GPU 85.7% / 28.52 ms/f；R17TS bucket 14 为 28.13 GPU ms/f，整机 `top` 三次采样约 58.4%–61.1% CPU。两次冷启动并非逐帧对齐，尚未验证完整旋转和多次复现，不能将结果归因为延迟 streamout，也不能视为修复。
- 对 `resume_streamactivity` 默认设置冷启动后的正常画面，连续两次右摇杆缓慢 swipe，采集 `resume_streamrot_1..12.png` 和 `resume_streamrot2_1..8.png`；场景经相反方向再返回篝火朝向，覆盖至少一圈离散角度，所查看样本未见大面积色块，但不能排除采样间隙错误，也不能抵消其它冷启动已复现的色块。`resume_streamrot_5.png` 编译提示期间为 26.15 FPS / GPU 75.5%，R17TS 旋转阶段 bucket 19–21 为 26.28–28.25 GPU ms/f；旋转结束后 CPU 采样约 49.1%–49.5%，不是旋转期间峰值。该组没有逐帧尾延迟或匹配 OSD A/B，不能证明卡顿消除。
- 未提交的诊断版中，`nosyncsnap=2` 只允许单目标复用、`nosyncsnap=3` 只允许多目标复用；启动时设置 `livesnap=1` 可逐帧切换模式并记录 `[LIVESNAP]`，`diagsynccompile=1` 强制同步创建 pipeline。均为诊断用途，不是发布方案；普通默认仍为全部复用。
- 编译线程调度前后 `rs10_compprof_base_log.txt` 与 `rs10_compprio_def_log.txt`：启动首个同步 shader 分别为 402.31 / 405.54 ms，场景中同一帧三次同步编译合计 22.56 / 17.33 ms；单次观测不能证明调度降低了帧时间尾部。对应 R17TS 稳态约 21.1–21.4 ms/f 是 300 帧 GPU 平均，不能证明编译瞬时卡顿已消除。OSD 本身、线程调度与同步编译仍需受控 A/B 和逐帧时序。
- 严格复用关闭的 `resume_wgprof.png` 仍有大面积遮挡，20.80 FPS、GPU 99.9% / 48.05 ms/f；该次游戏阶段 `resume_wgprof_log.txt` 每 300 帧约 95,400 次单目标和 54,900 次多目标重新捕获。覆盖到的写入诊断中 `fpNoPsOut`、`fpScissorEmpty` 和 `fpDupDraw` 均为零，不代表所有写入都已验证。
- `resume_coalescerot_7.png`（`ringcoalesce=0`）与 `resume_passoffrot_2/6.png`（`fsovw=0 fsovwpp=0 clrdropcopy=0`）均仍可见遮挡。右摇杆有效输入坐标为 `(2502,1440)` 附近；此前 `resume_strm0rot_*` 使用错误坐标，不能作为旋转证据。
- 关闭多目标快照屏障批处理的第二次冷启动，`resume_s1l0b.png` 固定视角为 27.38 FPS、GPU 64.7% / 23.64 ms/f；实际旋转的 `resume_s1l0brot_1/2/3/8.png` 再次出现大块遮挡，故 `s1l=0` 不是可靠修复。此前临时布局探针在 `s1l=1` 的两次运行中均未发现结束 render pass 前后目标跟踪布局不同，其中一次也出现遮挡；它不能证明所有同步和布局正确。
- 临时 draw 范围探针通过空 scissor 抑制选定绘制的片元，保留顶点阶段执行；`resume_drawprobe_hidden.png` 与 `resume_drawprobe_restore.png` 显示开关生效，但它并不覆盖全部辅助绘制，还会改变中间资源。固定镜头下异常橙色几何自行在长条与大面积遮挡之间变化：`resume_drawmid_2750.png` 未见大片遮挡，而 `resume_drawsub_2750_1.png` 在较窄范围仍有遮挡、`resume_drawsub_2750_3.png` 又未见大片；恢复后的 `resume_drawsub_restore.png` 也未见大片。因画面时变、序号不稳定及诊断副作用，不能据此锁定 draw 或认定根因。
- 复测 `bcring=0 strmdefer=0`，`s1l=1`、原生 720p、`rsfilter=0`：`resume_bufrepeat_start.png` 为 30.06 FPS、GPU 82.6% / 27.46 ms/f；旋转至不同角度后返回原朝向约两次，`resume_bufrepeatrot_3/6/9/12/15/18/21/24.png` 未见同类大面积色块，但离散截图无法排除中间帧和其他场景异常。旋转截图为 25.29–29.81 FPS、GPU 91.8–96.9%；`resume_bufrepeatrot_log.txt` 的 R17TS bucket 23–28 为 30.53–33.65 GPU ms/f，R17M5 为 34.08–39.41 wall ms/f。旋转前 `resume_bufrepeat_top.txt` 的 8 核整机 CPU 约 59.8%–60.3%，并非旋转峰值。该组合仍未达到性能目标，也不能证明流输出或 ring 是根因。
- 单独保留 ring、关闭延迟流输出的冷启动旋转 `resume_ring1def0_3/6/9/12/15/18.png` 未见大面积色块，截图为 26.34–29.81 FPS、GPU 68.2–85.5%；R17TS bucket 16–19 为 26.02–29.16 GPU ms/f，R17M5 为 37.58–39.26 wall ms/f。之前只关闭 `strmdefer` 的样本出现色块，说明单次正常截图不证明此开关可靠。单独关闭片元精度修饰（`spvfp16=0`，其他缓冲路径默认）后 `resume_fp0_6/9/12/18.png` 仍有大块错误背景和异常几何；该次因 shader 缓存变更产生大量异步编译，不能将变化直接归因于精度。
- 修复一处独立的通用正确性缺口：启用流输出的 draw 带 GPU 缓冲写入副作用，原先只对特定兼容配置禁止异步跳过，其他情况下 pipeline 未就绪可能直接返回而不执行写入；现对所有启用流输出的 draw 保守要求同步编译。诊断版 `resume_soguard_log.txt` 记录了 frame 4625 两个 `count=1 depth=1` 的流输出 pipeline；原深度附件启发式会允许它们异步，但日志未证明原始运行实际跳过过这些 draw。修复后 `resume_soguard_6/9/18.png` 仍出现异常背景，截图约 19.75–21.93 FPS；因此这个缺口不是当前画面问题的充分解释，也不是最终修复。该次 R17TS bucket 15–18 为 24.34–28.27 GPU ms/f，R17M5 为 43.50–50.69 wall ms/f；测试期间启动时序、缓存和设备状态未严格匹配，不能据此计算补丁性能差。
- 增加临时流输出参数抽样，`resume_soidx_log.txt` 的 287 条样本均为非索引点绘制、`count=1`、`baseVertex=0`、`baseInstance=0`，实例数为 1–510；这些样本未出现由非零 base 或索引导致的流输出地址偏移风险，但不能代表未抽样 draw 或验证输出数值。`resume_soidx_3/6/9.png` 分别显示 29.53/29.70/28.88 FPS 和 GPU 74.4%/73.4%/74.0%，未见上述大面积色块；有限截图与先前复现结果不矛盾，也不是解决证据。临时参数探针已从源码移除。
- 单独关闭改变浮点边界语义的快速数学重写 `fastmath2=0`，首次启动因 shader 冷编译耗时较长，自动确认过早而停留在标题画面，`resume_fastmath0_3..18.png` 不是游戏内旋转证据；手动继续同一进程后进行旋转，`resume_fastmath0_rot_3/6/9/12/15/18.png` 截图为 28.81–29.73 FPS、GPU 69.8%–76.0%，但 `_3`、`_15` 中树后仍有不自然的色块，不能视为修复。编译提示在 `_3/6/9` 可见，截图 FPS 不足以衡量逐帧卡顿。旋转结束后 `resume_fastmath0_scene_top.txt` 两次采样整机 CPU 约 61.6% / 59.8%，并非旋转峰值；结束后已恢复下一次启动的 `fastmath2=1`。
- 为捕获异常帧准备了官方 RenderDoc 1.47 的本地工具，目标机安装其 Android 调试层时返回 `INSTALL_FAILED_USER_RESTRICTED`，因此尚未安装调试层，也没有捕获数据。临时源码调用已撤除，设备全局 GPU 调试设置未更改；继续此路线需要目标机允许安装并确认调试组件。
- 默认快速数学下 `resume_osdprof_3/6/9/12/15.png` 再次出现大面积棕色遮挡、黑色背景和条带，截图 FPS 分别为 29.08/28.71/27.40/29.06/29.75，GPU 为 68.9%/71.5%/89.8%/77.8%/73.9%；该次日志没有达到探针输出的 120 个通知活跃帧，不能据此推断 OSD 开销。
- 另一次使用非默认 `spvfp16=9` 触发冷编译的诊断中，`resume_osdprof_cold_late_log.txt` 包含一次 120 个编译通知活跃帧的采样：通知代码块 wall 平均/最大 14.97/49.54 微秒，线程 CPU 平均/最大 14.53/49.92 微秒。它包括通知状态读取与 ImGui 命令构造，不包括后续 GPU 绘制；这不是默认配置的受控 A/B、逐帧尾延迟或卡顿消除证据。`resume_osdprof_cold_title.png` 和 `resume_osdprof_cold_late.png` 分别记录标题及进入场景的状态；临时 OSD 计时探针已从源码移除，下一次启动恢复 `spvfp16=10`。
- 隔离 `bcring=0 strmdefer=1`：第一次六张离散截图 `resume_bcring0_defer1_3/6/9/12/15/18.png` 未见先前巨大色块，但 FPS 为 27.57–29.90、GPU 为 92.2%–97.9%；滑动次数不足以证明完整旋转角度，6 次间歇 `top` 的整机 CPU 约 41.6%–57.4%，并非连续峰值。重复冷启动后 `resume_bcring0_retry_6/9.png` 明确出现巨大几何与条带，分别为 29.57/23.90 FPS、GPU 93.6%/88.9%。因此关闭上传环并不能消除错误，先前有限截图不构成正确性证明；`resume_bcring0_retry_log.txt` 的 R17TS bucket 29–32 为 30.05–33.77 GPU ms/f，R17M5 为 34.50–38.85 wall ms/f，均为 300 帧均值。
- 隔离 `bcring=1 strmdefer=1 ringcoalesce=0`：前六张离散截图 `resume_coalesce0_3/6/9/12/15/18.png` 未见巨大色块，但继续每次滑动后取样的 `resume_coalesce0_more_1/4/13.png` 出现明显异常几何；分别为 29.80/26.33/28.98 FPS、GPU 76.5%/79.7%/73.9%。所以关闭环写回合并也不能单独修复。`resume_coalesce0_more_log.txt` 的 R17TS bucket 41–44 为 23.32–24.84 GPU ms/f、R17M5 为 35.80–36.96 wall ms/f；这些均值不代表逐帧尾延迟，也不能跨进程推断开关性能差。测试后恢复下一次启动 `bcring=1 ringcoalesce=1`。
- 联合保守对照 `nosyncsnap=0 bcring=0 strmdefer=0 diagsynccompile=1`，原生缩放与 `rsfilter=0`：`resume_strictall_rot_1..54.png` 每次滑动后截取，按场景标志约转过两圈，未在这些离散图中观察到先前巨大几何；截图不能排除中间帧闪烁或证明各项因素的独立因果。`resume_strictall_rot_54.png` 为 13.38 FPS、GPU 98.4%，`resume_strictall_log.txt` 中 R17TS bucket 22–25 为 69.26–75.11 GPU ms/f，R17M5 bucket 23–26 为 70.67–75.83 wall ms/f；六次间歇 `top` 的整机 CPU 根据 800% 总量和 idle 约为 33.8%–46.8%，并非连续峰值。该组合远低于目标，只是用于进一步拆分的对照，不是可接受修复。
- 在上述组合中只将 `bcring` 改为 `1` 后另启进程，`resume_strictring_scene.png` 和 `resume_strictring_rot_1.png` 在场景入口即出现异常大面积遮挡，分别为 20.21/19.44 FPS、GPU 97.4%/99.3%；`resume_strictring_rot_4.png` 已转到其他方向但顶部仍有异常。`resume_strictring_log.txt` 的 R17TS bucket 22–25 为 60.18–64.18 GPU ms/f，R17M5 bucket 23–26 为 60.95–65.87 wall ms/f；六次间歇整机 CPU 约 36.1%–54.6%。这是上传环相关的有力线索，但不同启动之间仍可能受调度和其他缺陷影响，不能据此认定环是唯一根因。
- 证据目录：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\`。截图 GPU 百分比为应用 HUD 口径，CPU HUD 为 N/A；`resume_split2_top.txt` 为另采样的整机 CPU 信息。

## 20. 360° 环顾色块/异常几何根因二分与默认路径收敛（`bcring=0`、`strmdefer=0`）

- 控制变量二分（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动，每轮右摇杆 360° 旋转采样）：
  - `ag_t1`（`bcring=0`, `nosyncsnap=1`, `strmdefer=0`, `diagsynccompile=1`）：**19/19 画面完全干净**，`R17TS` `29.91–32.66 GPU ms/f`（`copyCnt=10.3–12.7/f`、`breakCnt=4.4–5.3/f`）。证明 **`nosyncsnap=1` 本身不会导致大色块/拉丝几何**。
  - `ag_t2`（仅改 `bcring=1, inflight=1`）：**同角度双圈确定性复现**巨大绿片/拉丝（Shots 1–6、11–15），排除帧间 in-flight 回绕覆盖。
  - `ag_t3`（`bcring=1, vtxsnapfast=0`）：仍复现（Shot 6 周期性竖刺、Shots 7–8 天空拉伸），且跌至 14–15 FPS（`49–62 GPU ms/f`）。
  - `ag_t4`（`bcring=1, bushadow=0, ringcoalesce=0`）：仍复现（Shots 1–8，Shot 1 仅 674 KB）。
  - `ag_t5`（`bcring=1, c2=0, vtxsnapmirror=0, bushadow=0, ringcoalesce=0`）：仍复现（Shot 2 仅 1.09 MB）。
  - `ag_t6`（再加 `ringunifl1=0, ringcached=0`）：仍复现（Shot 2 仅 730 KB），排除 `m_wyRingUnifResolveL1` 与 `HOST_CACHED`。
  - `ag_t7b`（`bcring=1, ringdirectvtx=0, vtxsnapfast=0`）：**Shots 2–9 全部干净**，仅 Shot 1 草地拉丝（因 `wyRingResolve` 返回 `false` 后仍回退到 `wyRingAssembleVertexRange()` 直接绑定 `m_wyRing` 作为顶点缓冲）；但 `wyRingSpillIfNeeded` 导致 `76–78 GPU ms/f`。
  - `ag_t8`（实验 `[RINGSTALE]` 强制重走 `wyRingAssembleVertexRange`）：**18/18 全部恶化**（`639 KB` 纯色块），形成单调剂量-反应证据：**`m_wyRing` 直接绑定顶点缓冲占比 0% → 0% 坏，~5% → 仅草地坏，~50% → Shots 1–8 坏，~95% → 全坏**。已撤销 `[RINGSTALE]` 实验。
  - `ag_t9`（`bcring=0, nosyncsnap=1, strmdefer=0, diagsynccompile=0` 正常异步编译）：**18/18 全部干净**（两圈无色块/无拉丝/无异常几何；Shot 16 右下为相机经过老人手提灯正常遮挡）。`R17TS` `bucket=20..24`：**`30.43–33.26 GPU ms/f`**（`copyCnt=10.0–13.6/f`、`breakCnt=4.5–5.4/f`、`passMs=29.17–32.23 ms/f`、`dropCnt=0.0`、`ident=OK`）；截图 HUD `24.7–29.2 FPS`、GPU `86.4–96.5%`；同期 `top`（3 样本，8 核 = 800%）：整机 CPU **`45.1% / 48.9% / 49.8%`**，`dev.andwellu.emulator.debug` **`246% / 272% / 273%`（30.8%–34.1%）**。
- 合计无错证据：`bcring=0, strmdefer=0` 下 `ag_t1`（19/19）+ `ag_t9`（18/18）+ `resume_strictall`（54/54）+ `resume_strmguard`（30/30）= **121/121 离散角度全部干净**。
- 默认路径收敛（无游戏/地址/`psHash` 白名单，清理临时 `drawprobe`/`ddpart`/`strmreadguard`/`ringunifl1`/`ringcached`/`ringdirectvtx` 探针）：
  1. `VulkanRenderer::wyRingInit`：`bcring` 在 Android 改为 opt-in（`debug.andwellu.bcring=1` 调试用），默认走无损 `m_bufferCache`。
  2. `VulkanRenderer::WyStreamoutDeferEnabled`：`strmdefer` 在 Android 改为 opt-in（`debug.andwellu.strmdefer=1` 调试用），默认关闭。
  3. 保留 `IsAsyncPipelineAllowed` 对启用 streamout 的 draw 强制同步编译的通用正确性修复。
  4. 保留 Android 编译线程优先级降低（`nice +10`，对齐 `_WIN32`）与 `compilePl` 上限 4 线程（opt-out `debug.andwellu.compprio=0`）、`copySurface_initShaders()` 初始化预热及 `VulkanPipelineStableCache` 加载不刷 overlay。
- 后续性能优化目标（优先级 2，在保证 100% 画面正确前提下）：当前默认正确性基线 `ag_t9` 在 720p 下约 **`27.8 FPS / 30.4–33.3 GPU ms/f`**（CPU `<50%`，已达标），距稳态 `30 FPS` 且 `GPU <90%` 仅差 **`~2–4 ms/f`**（主因 `bcring=0` 后 `passMs` 由 `21 ms/f` 升至 `29–32 ms/f`）。下一步应在不引入 `m_wyRing` 直接顶点绑定的前提下，优化 `bufferCache_upload` 合批 / 减少 pass 中断，或定位 `m_wyRing` 顶点直接绑定在 Mali-G925 上的具体原因后再恢复。

## 21. 达成 720p30 + 稳态 GPU/CPU <90% + 360° 无错：默认启用 `m_bchost`（`debug.andwellu.bchost=0` 可回退）

- `fpstrace` 归因（`ag_upprof_log.txt` / `fps_trace.txt`，`bcring=0, strmdefer=0, nosyncsnap=1`）：
  - `upB = 0,916,396,32,0,155,0,0` → 每秒 **1,499 次（`48.4/f`）** pass 中途 `bufferCache_upload` 断 pass（`site[1]` `uploadPages` 29.5/f、`site[2/3]` `uploadPageWithStreamoutFiltered` 13.8/f、`site[6]` `snapshotData` 5.0/f）；总 `bcN=5,668/s`、`bcMB=29.0 MB/s`、`attL=attS=22.3 GB/s`。
- `bchost=1` 对照验证（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - `ag_t10`（`bchost=1`，零重编译，18 角度两圈 360°）：**18/18 完全干净**，`R17TS` **`20.38–21.59 GPU ms/f`**，HUD **GPU `60.6%–66.5%`**，`top` 整机 CPU **`45.9%–46.9%`**、`AndWellU` **`31.4%–35.1%`**。
  - **结论**：Mali-G925 可正常直接读取 `HOST_VISIBLE | HOST_COHERENT` 顶点/常量缓冲；此前 `ag_t2..ag_t8` 的 360° 几何损坏源自 `m_wyRing` 间接映射层自身，而非 Mali 对 `HOST_VISIBLE` 顶点缓冲不兼容。启用 `m_bchost` 同时消除了全部 `48.4/f` 的 mid-pass `bufferCache_upload` 断 pass。
- 默认路径改动（无游戏/地址/`psHash` 白名单）：
  - `VulkanRenderer.cpp`：Android 默认开启 `m_bchost`（opt-out：`debug.andwellu.bchost=0`，同时保持 `bcring=0`、`strmdefer=0`、`nosyncsnap=1`）。
  - 保留已知风险说明：`m_bchost` 没有跨帧逐范围 in-flight 锁；后续若在特定场景发现闪烁，可通过 `debug.andwellu.bchost=0` 回退对照。
- 纯默认路径 `ag_bchost_def` 验收（稳态 + 27 角度三圈 360° 旋转，临时 prop 已清）：
  - **画面**：`ag_bh_steady1.png` + `ag_bh_sheet_1/10/19.jpg` — **29/29 全部干净**（叠加 `ag_t10` 合计 **47/47 超过 5 圈 360° 全部无色块/无拉丝/无异常几何**）。
  - **稳态 FPS / GPU**：`ag_bh_steady1.png` **`29.61 FPS`**、GPU **`62.1%`（`20.95 ms/f`）**（**<90%**）；三圈旋转 `ag_bh_sheet_1/10/19.jpg` GPU **`56.3%–65.4%`（`20.24–24.57 ms/f`）**、`28.0–29.99 FPS`（仅新着色器异步编译瞬时落至 25–27）。
  - **`R17TS`（`bucket=22..28`，2,100 连续旋转帧）**：**`20.08–21.52 GPU ms/f`**（`copyCnt=9.4–13.0/f`, `breakCnt=6.2–7.2/f`, `passMs=18.77–20.48 ms/f`, `dropCnt=0.0`, `ident=OK`）。
  - **CPU**（`ag_bh_top.txt`，3 样本，8 核 = 800%）：整机 **`58.0% / 60.6% / 60.1%`**（**<90%**）；`dev.andwellu.emulator.debug` **`288% / 319% / 326%`（`36.0%–40.8%`，<90%）**。

## 22. 异步编译与旋转掉帧归因 + `m_bchost` 跨帧覆盖量化 + 线程调度收尾

- **`m_bchost` 跨帧/同帧覆写实测**（`ag_p2_fpstrace.txt`，稳态 + 360° 旋转 35 秒，约 5,442–6,121 次/s 上传）：
  - 全程 **`wyBchInflight`（`bcZ`）= `0`**、**`wyBchSame`（`bcY`）= `0`**（1 KB 页粒度零重叠）。仍保留 `debug.andwellu.bchost=0` 作为理论风险回退开关。
- **旋转掉帧归因**（`ag_p1` / `ag_p2`，去除 `screencap` 干扰后）：
  - `ag_p1` 无 `screencap`：`bucket=12..17` 稳态 `wallMs/f=33.38–33.59 ms/f`（**`29.77–29.96 FPS`**）、`renderCpu=17.86–18.15 ms/f`、`totalGpu=20.65–21.01 ms/f`、`fenceWait=0.00`；游戏内（`fr>=3000`）**`0 sh SYNC`、`0 sh WAIT`**，仅 2 次 `pl ASYNC`（`30.47 ms`、`30.36 ms`）。说明此前 `ag_bh` 的 `35–36 ms/f` 中有 ~1.5–2.0 ms/f 来自每 1.5s 一次的 `screencap`。
  - `ag_p2`（`18:31:21.701`，瞬时 `fps=26.2`）：`gpu` **反降至 `555.95 ms/s`（`21.2 ms/f`，64%）**，而 `dcFrame` `4,187→4,792`、`upS[0]`（新建缓冲缓存段）`0→73`、`rbRe` `31→69`、`tioN` `10→24` → **确认为 CPU 端新区域流式加载/读回尖峰，而非 GPU 或着色器同步编译**。
- **通用调度收尾**：
  - `VulkanPipelineCompiler.cpp` 与 `RendererShaderVk.cpp`：Android 下将 `compilePl` / `vkShaderComp` 的 `threadIndex==0` 也由 `NI=0` 降至 **`nice +5`**（其余 worker 保持 `nice +10`，`compilePl` 上限 4 线程），保证后台编译前进的同时让出大核给 `LatteThread`/PPC 线程。
- **`ag_p3_final` 实测证据**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 默认 `m_bchost=1` / `nosyncsnap=1` / `bcring=0` / `strmdefer=0`）：
  - **线程优先级确认**（`ag_p3_threads.txt`）：`compilePl` ×4 为 `NI=5/10/10/10`，`vkShaderComp` ×2 为 `NI=5/10`，`LatteThread` 为 `NI=0`。
  - **异步编译提示同框截图**（`ag_p3_final.png`）：左上角显示 **`Compiled 1 new pipeline... (1 async)`** 时仍为 **`29.84 FPS` / GPU `69.4%`（`23.27 ms/f`）**，画面完全正确。
  - **逐秒 `fps_trace`**（`ag_p3_fpstrace.txt`）：稳态 **`29.8–30.1 FPS`**（`gpu=612–701 ms/s`）；360° 旋转最低由 `ag_p2` 的 `26.2 FPS` 升至 **`27.6–29.8 FPS`**；全程 `bcZ=0 bcY=0`。
  - **`R17TS` / `R17M5`**：`bucket=16..20` **`wallMs/f=33.26–34.35 ms/f`**、`totalGpuMs/f=20.71–21.97 ms/f`、`dropCnt=0.0`、`ident=OK`。
  - **CPU**（`ag_p3_top.txt`，3 样本，8 核 = 800%）：整机 **`53.3% / 60.5% / 59.0%`**（**<90%**），`AndWellU` **`33.8%–40.0%`**（**<90%**）。

## 23. 纹理缓存预算正反馈抖动修复（消除稳态 27.4 FPS 与旋转 23.4–27.3 FPS 掉帧）

- **根因定位**（`ag_p2_log.txt` / `ag_p3_log.txt`）：
  - `LatteTextureCache.cpp::LatteTC_CleanupUnusedTextures()` 计算动态预算时用 `availBytes * 45%`，而 `/proc/meminfo` 的 `MemAvailable` 已经扣除了本进程常驻纹理占用 `texUsedBytes`。
  - 结果出现**自激正反馈**：随着 `texUsed` 从 `29MB` 涨到 `2350MB`，`budgetBytes` 反向从 `4012MB` 缩至 **`2307MB`**（kpad 总 RAM `15.5GB`），在 `frame=4687` 碰撞触发 `AndWellUTexTrim` 逐帧扫描 2000+ 纹理并驱逐 24–144 张（最高 8ms/帧），直接引发：
    - 稳态 `18:38:04` 掉至 **`27.4 FPS`**（`ag_p3`）；
    - 旋转尾段 `18:38:41–59` 连续 `trimDel=144` 并掉至 **`27.3 → 24.5 → 23.4 FPS`**。
- **通用修复**（`src/Cafe/HW/Latte/Core/LatteTextureCache.cpp`，无游戏/地址/`psHash` 白名单）：
  - 计算 `variableBudget` 时回补本进程自身纹理占用：`availPlusTexBytes = std::min(totalBytes, availBytes + texUsedBytes)`，避免自身工作集增长把预算压穿。
- **实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动，无 `screencap` 干扰测量）：
  - **`ag_p4` 稳态**：`budgetBytes` 稳定在 **`3411–3431MB`**（`over=0`、`AndWellUTexTrim` **0 次**）；**连续 36 秒 `29.8–30.1 FPS`**（34/36 秒 `30.0–30.1 FPS`）；`R17M5` `bucket=12..14` **`wallMs/f=33.25–33.34 ms/f`**、`totalGpuMs/f=20.62–20.80 ms/f`、`fenceWait=0.00`；截图 `ag_p4_final.png` **`30.00 FPS` / GPU `63.1%`（`21.02 ms/f`）**；`top` 进程 CPU **`303%–334%` / 800%（`37.9%–41.8%`，<90%）**，整机 **`58.9%–62.5%`（<90%）**。
  - **`ag_p6` 真右摇杆 `(2485,1430)` 360° 旋转**：
    - `budgetBytes` 稳定在 **`3233–3424MB`**（`over=0`）；
    - **第二圈复用视角**（`18:59:58–19:00:04`）：**`29.5–30.1 FPS`**（`gpu=684–712 ms/s`），无任何 `<29.5` 掉帧；
    - **首次扫过未缓存新区域**（`18:59:50–18:59:56`）：**`28.3–29.4 FPS`**（较修复前 `23.4–27.6 FPS` 大幅收窄），对应首次 `upS[0]=153–465`、2 次 `streamout` 同步编译与 7 次 `pl ASYNC`（`17.8–132.6ms`）；
    - 截图 `ag_p4_final.png` / `ag_p5_after.png` / `ag_p6_after.png` 画面全部干净正确；全程 `bcZ=0 bcY=0`。
  - **遗留观察（低优先）**：`WyTextureCacheLowMemory()` 中 `rssHigh`（`RES > 40%`）在 16GB 机上因 `RES=5.8–6.2GB`（含 `SHR=3.5GB`）触发 `lowMem=1`，每 ~2 秒零星 trim 1–8 张纹理；未引起显著掉帧，后续可评估按可用内存/匿名页比例判定。

## 24. `rssHigh` 改用私有 RSS 消除零星 `lowMem=1` trim + 缓冲缓存间隙上传负结果回退

- **通用修复**（`src/Cafe/HW/Latte/Core/LatteTextureCache.cpp::WyTextureCacheLowMemory()`）：
  - `/proc/self/statm` 实测（kpad PID 32119）：`resident=5606MB (35.3%)`、`shared=3286MB`、**私有 RSS `resident-shared=2320MB (14.6%)`**、`MemAvailable=5675MB (35.7%)`。
  - 原 `rssHigh` 误把 `SHR=3.3–4.0GB` 共享映射计入堆压力，导致 `lowMem=1` 误触发并每 ~2s 零星驱逐 1–8 张纹理。改为读取 `residentPages - sharedPages` 私有页（`availLow` / `swapLow` 保持有效）。
- **负结果记录（已立即回退，禁止重做）**：
  - `ag_p7` 曾尝试在 `LatteBufferCache.cpp::BufferCacheNode::Create()` 中仅对未被 `overlappingObjects` 覆盖的间隙子区间调用 `syncFromRAM()`；虽然未崩溃，但 **`ag_p7_final.png` 出现大面积绿色拉伸几何**（第一优先画面正确性受损），已立刻 `git checkout` 回退 `LatteBufferCache.cpp`。
- **同步编译核对**：
  - `VulkanRendererCore.cpp:1546` 的 `mmVGT_STRMOUT_EN != 0` 强制同步编译是保护持久化 streamout 缓冲的正确性守卫，不放开为异步；`ag_p6` 逐帧时间戳确认 `45–58ms` 尖峰对应高 `dc`（`5032–5560`）/首次 `upS[0]`/`FSOpenFile` 资源加载，而非 `fr=6669/6696` 这两次 streamout 编译。
- **`ag_p8` 纯默认路径验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动，冷启动）：
  - **纹理缓存**：全程 `lowMem=0`、`over=0`、`trimDel=0`（**`AndWellUTexTrim` 0 次**），`budgetBytes=3357–3778MB`，`texUsed=2736MB`。
  - **画面**（`ag_p8_rot_0..5.png`，测量窗口外独立拍摄 6 角度 360°）：**6/6 全部干净正常**，无拉伸几何/色块。
  - **稳态**（`19:16:43–19:16:58`，16s 无 `screencap`）：**`29.7–30.2 FPS`**，`gpu=607–662 ms/s`、`R17M5 wallMs/f=33.31 ms/f`、`R17TS totalGpuMs/f=20.79 ms/f`、`fenceWait=0.00`。
  - **360° 旋转**（无 `screencap`）：
    - 首次未缓存区域（`19:17:00–19:17:06`）：`25.4–29.0 FPS`（`upS[0]=97–455`，`gpu=613–690 ms/s`，CPU 流式加载受限而非 GPU 受限）；
    - 第二圈复用视角（`19:17:07–19:17:28`，22s）：**20/22 秒为 `29.4–30.2 FPS`**（`gpu=656–747 ms/s`），仅 `19:17:20–21` 瞬时 `26.9/27.1 FPS`。
  - **CPU**（`ag_p8_top.txt`，8 核 = 800%）：整机 **`56.3%–58.5%`**（<90%），`AndWellU` **`315%–346%`（`39.4%–43.3%`，<90%）**。
  - **`m_bchost` 安全**：全程 `bcZ=0 bcY=0`。

## 25. `WYCPPROF` 首次旋转真实热点定位 + `wyFlushClearsIfSampled` 描述符集缓存

- **剖析工具说明**：kpad 未 root，SELinux 拒绝 `simpleperf`（`perf_event_open: Permission denied`）。改用已有 `WYCPPROF`（opt-in `debug.andwellu.cpprof=1`，默认关），跳过标题画面（`dcPerF>=2000`）每 30 帧输出并新增 `syncFromRAM` 细粒度计时 `sr[chk, n, KB]`。
- **`ag_p9` 真实热点归因**（注：`cpprof=1` 本身约引入 `+7.8–9.4 ms/f` `clock_gettime(CLOCK_THREAD_CPUTIME_ID)` 额外开销，仅用于相对占比）：
  - **`syncFromRAM`（`upS[0]`）绝非热点**：稳态 `0.00 ms/f`，首次旋转峰值仅 **`0.04–0.10 ms/f`（<0.3%）**。
  - 稳态 `#20`（`dc=4166`）：`beg=2.70`、`cont=4.23`、`setRP=3.17`、`vkDrw=2.18`、`buf=1.90`、`desc=1.40`、`other=5.98 ms/f`；
  - 首次旋转 `#26`（`dc=5261`）：**`beg` 由 `2.70` 跃升至 `6.85 ms/f`（`+4.15 ms/f`）**，`cont` `4.23→6.00 ms/f`（`+1.77 ms/f`），`other` `5.98→7.64 ms/f`；
  - 缓存后高 `dc` 视角 `#40`（`dc=5345`）：单线程 `LatteThread` 各类 draw 提交开销随 `dc` 线性放大（`cont=5.85`、`setRP=3.85`、`vkDrw=2.81`、`other=7.82`）。
- **通用优化**（`src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp`）：
  - 为 `s_wyG2BPendingClears` 维护变更代际 `s_wyG2BPendingClearsGen`；在每 draw 必经的 `wyFlushClearsIfSampled()` 中，若 `(gen, activeVertexDS/Epoch, activeGeometryDS/Epoch, activePixelDS/Epoch)` 未变且上次无命中，直接跳过 `O(views × pendingClears)` 描述符视图遍历（顶点/索引重叠区间改为懒填充）。无游戏/地址/`psHash` 白名单，通过 DS 内容版本戳 `wyContentEpoch` 避免同指针就地改绑跳过 flush。
- **实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **`ag_p10` 画面**：测量窗口外独立拍摄 6 角度 360°（`ag_p10_rot_0..5.png`）**6/6 全部干净正常**；`cpprof=1` 稳态 `setRP` `3.19→3.11 ms/f`（小幅降低，其余在 `cpprof` 自身开销噪声内）。
  - **`ag_p11` 无 `cpprof` 真实性能**（`cpprof=0`）：
    - **稳态**（`19:37:43–19:37:58`，16s）：**`29.5–30.1 FPS`**，`gpu=603–647 ms/s`，`R17M5 wallMs/f=33.38 ms/f`，`R17TS totalGpuMs/f=20.73 ms/f`，`fenceWait=0.00`；
    - **首次未缓存 360° 旋转**（`19:37:59–19:38:06`）：最低由 `ag_p8` 的 `25.4 FPS` 升至 **`26.4–29.9 FPS`**（`gpu=630–701 ms/s`）；
    - **第二圈复用视角**（`19:38:07–19:38:23`，17s）：**17/17 连续秒全部 `29.0–30.1 FPS`**（10/17 秒 `29.8–30.1 FPS`）；
    - **纹理缓存**：全程 `lowMem=0`、`over=0`、`trimDel=0`（`AndWellUTexTrim` 0 次）；
    - **CPU**（`ag_p11_top.txt`，8 核 = 800%）：整机 **`54.5%–56.8%`**（<90%），`AndWellU` **`297%–313%`（`37.1%–39.1%`，<90%）**；
    - **截图** `ag_p11_final.png`：**`FPS: 29.86` / GPU `61.6%`（`20.64 ms/f`）**，画面正确；全程 `bcZ=0 bcY=0`。

## 26. `drawprof` 定位 `b1`/`f3` 首次旋转尖峰 + 纹理专用分配阈值 `1MB→16MB`

- **`ag_p12` `drawprof=1` 精确细分**（零系统调用 `PPCTimer_getRawTsc()`，`b0=shader update`, `b1=FBO+texture update`, `b2=MRT apply`, `b3=viewport+scissor`）：
  - 稳态（`19:51:15–22`，`30.0–30.1 FPS`）：`b1=51.8–58.0 ms/s`、`f3=3.7–4.1 ms/s`、`miss=0–14/s`。
  - 首次未缓存 360° 旋转（`19:51:31–36`，`22.7–28.5 FPS`）：**`b1` 飙升至 `86.5–142.5 ms/s`（`+32–88 ms/s`）**、**`f3` 飙升至 `18.6–23.2 ms/s`**、`miss` 飙升至 `164–329/s`（`19:51:50` 单次 `f3=277.66 ms`）。
  - 同时发现 `ag_p12` 中 **`ded=2114MB` vs `heap=178MB`**（92% 纹理走独立 `vkAllocateMemory()`）。
- **通用优化**（`src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.cpp`）：
  - Android 下将 `imageMemoryAllocate()` 的专用分配阈值由 `1MB` 提升至 **`16MB`**（可通过 `debug.andwellu.dedtexmb` 覆盖），让常规 `1–15.9MB` 流式纹理全部从既有 `VkTextureChunkedHeap` 子分配，避免每张新纹理触发内核 `vkAllocateMemory()` ioctl。无游戏/地址/`psHash` 白名单。
- **`ag_p13` 实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **分配分布**：`frame=3300→4500` 新增 **932 张纹理（`1262→2194`）**，`ded` 全程恒定 **`1224MB`（+0MB，零新增 `vkAllocateMemory`！）**，`heap` `845→1488MB`；overlay 进程内存 `6325–6487MB`（较 `ag_p10` 的 `6405–6575MB` 略降 ~80MB）。
  - **360° 画面**（`ag_p13_rot_0..5.png`，测量窗口外独立拍摄）：**6/6 全部干净正常**。
  - **归因结论**：消除全部新增 `vkAllocateMemory()` 后，首次旋转 `b1` 仍为 **`82.7–145.0 ms/s`**（`19:57:17` 单次 `232.4 ms/s`），证实 `vkAllocateMemory` 并非 `b1` 尖峰主因；剩余热点集中在 `LatteTexture_updateTextures()` 内的软件反平铺/解码上传（`LatteTextureLoader`）与 `vkCreateImage`/view 创建。
  - **资源占用**：`lowMem=0`、`over=0`、`trimDel=0`（`AndWellUTexTrim` 0 次）；`ag_p13_top.txt` 进程 CPU **`330%–376% / 800%`（`41.3%–47.0%`，<90%）**，整机 **`59.0%–66.9%`（<90%）**；全程 `bcZ=0 bcY=0`。
  - 注：`drawprof=1` 会给 `R17M5 renderCpuMs/f` 增加约 `+6 ms/f`（`24.3–27.2 ms/f` vs `ag_p11` 无 `drawprof` 的 `18.0 ms/f`），后续正式 FPS 验收务必关闭 `drawprof`。

## 27. `b1prof` 精确拆解 `LatteTexture_updateTextures` 首次旋转尖峰

- **诊断探针**（`src/Cafe/HW/Latte/Core/LatteTextureLegacy.cpp`，opt-in `debug.andwellu.b1prof=1`，默认关，零系统调用 `PPCTimer_getRawTsc()`）：
  - 将 `b1` 细分为 `map`（`LatteTexture_CreateMapping` 含建图/反平铺/上传）、`reload`、`dyn`（`LatteTexture_UpdateCacheFromDynamicTextures`）、`chg`（`LatteTC_HasTextureChanged` RAM 哈希）与 `l1Miss`。
- **`ag_p14` 实测结果**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动，`drawprof=0`）：
  - **首次未缓存 360° 旋转**（`20:14:33–20:14:39`，`26.4–29.6 FPS`）：
    - `f=3900`: `map=46.56ms(87)` `reload=0.18ms(8)` `dyn=9.46ms` `chg=17.27ms` → `fps=29.6`；
    - `f=3930`: **`map=102.72ms(82)`** `reload=0.07ms(3)` `dyn=9.03ms` `chg=17.87ms` → `fps=28.4`；
    - `f=3960`: `map=40.71ms(114)` `reload=0.05ms(2)` `dyn=10.37ms` `chg=18.98ms` → `fps=28.7`；
    - `f=4020`: **`map=127.50ms(157)`** `reload=0.36ms(20)` `dyn=9.05ms` `chg=19.19ms` → **`fps=26.4`**；
    - `f=4560`（后续新区域）: **`map=191.54ms(76)`**（`2.52ms`/张）→ **`fps=27.4`**。
    - 结论：**首次旋转 26.4–28.4 FPS 尖峰 100% 由一次性新纹理创建/反平铺上传（`map`）造成**；另每帧固定支出 `dyn≈9–12ms/s` + `chg≈17–22ms/s`（约 `1.0ms/f`）。
  - **稳态**（`20:14:19–20:14:32`，14s）：**`29.3–30.1 FPS`**，`gpu=616–649 ms/s`。
  - **第二圈复用视角 360° 旋转**（`20:14:40–20:14:55`，16s）：**16/16 连续秒全部 `29.4–30.0 FPS`**（均值 **`29.74 FPS`**，`gpu=646–729 ms/s`）。
  - **纹理缓存 & `m_bchost`**：全程 `lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。
  - **CPU & GPU & 画面**：`ag_p14_top.txt` 进程 CPU **`288%–328% / 800%`（`36.0%–41.0%`，<90%）**，整机 **`56.8%–59.5%`（<90%）**；`ag_p14_final.png` **`GPU 60.9% (22.41 ms/f)`**，画面正确。
- **后续方向（如需进一步压平首次冷加载尖峰）**：
  - 将 `LatteTexture_CreateMapping()` 内只读 RAM 纹理的软件反平铺/解码移至后台线程池预解，主线程仅做 `vkCreateImage`/上传绑定；或对 `dyn≈10ms/s` 做脏标记门控以再省 ~0.3ms/f。

## 28. `texture_loadSlice` 暂存缓冲对齐 `memRequirements.alignment→64B`

- **通用优化**（`src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp`）：
  - `VulkanRenderer::texture_loadSlice()` 中，原本每次上传 mip/slice 都会调用 `vkGetImageMemoryRequirements()` 并使用图像内存对齐 `memRequirements.alignment`（Mali 上高达 **64 KB**）作为 staging ring 缓冲对齐，浪费环缓冲空间并在小 mip 流式上传时触发额外的驱动查询与回绕。
  - 按 Vulkan 规范，`VkBufferImageCopy::bufferOffset` 仅需满足 texel block size 对齐（BCn / RGBA32F 最大 16 B），改为 `constexpr uint32 uploadAlignment = 64u;`（兼顾 cache-line 对齐）。无游戏/地址/`psHash` 白名单，100% 语义等价。
- **`ag_p15` 实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **360° 画面**（`ag_p15_rot_0..5.png`）：**6/6 全部干净正常**（`FPS 25.05–29.91`、`GPU 62.2%–69.3%`、`AndWellU 6378–6542 MB`）。
  - **稳态**（`20:28:04–20:28:18`，15s）：**`29.3–30.1 FPS`**，`gpu=609–658 ms/s`，`R17M5 wallMs/f=33.44 ms/f`，`renderCpuMs/f=18.17 ms/f`，`R17TS totalGpuMs/f=20.74 ms/f`，`fenceWait=0.00`。
  - **首次未缓存 360° 旋转**（`20:28:19–20:28:26`）：`25.5–29.0 FPS`（`f=3690 map=114.28ms(88)`、`f=3780 map=125.78ms(157)`，与 `ag_p14` 的 `102.72ms(82)` / `127.50ms(157)` 基本持平；大纹理窗口 `f=4290` 由 `191.54ms(76)` 降至 `171.91ms(76)`，约 -10%）。
  - **第二圈复用视角 360° 旋转**（`20:28:27–20:28:41`，15s）：**15/15 连续秒全部 `29.2–30.2 FPS`**（均值 **`29.74 FPS`**，`gpu=611–722 ms/s`）。
  - **CPU & 安全性**：`ag_p15_top.txt` 进程 CPU **`314%–330% / 800%`（`39.3%–41.3%`，<90%）**，整机 **`59.1%–65.9%`（<90%）**；全程 `bcZ=0 bcY=0`。
- **结论**：去除无意义的 64KB 对齐与每 slice `vkGetImageMemoryRequirements()`，在大纹理冷加载窗口观察到约 -20ms 改善；但首次旋转 `map=102–172ms/30f` 主体仍是反平铺解码与每 mip 独立上传/`memcpy`/barrier 开销，下一步直接切入 `LatteTexture_ReloadData` / `texture_loadSlice` 零拷贝直写、多 mip 批处理与多核并行解码。

## 29. `b1prof` 子拆解 + 零浮点整数 BCn 解码快路径 + 单次 `ResetTextureChangeTracker`

- **`ag_p16` `b1prof` 子拆解**（`cr`/`rel`/`dec`/`up`/`sl`，零系统调用）：
  - `cr`（`vkCreateImage` + alloc + view）：仅 **`0.76–1.09 ms`**（~1%）；
  - `up`（`texture_loadSlice`）：**`3.0–8.5 ms`**（~7–11%）；
  - **`dec`（`texDecoder->decode`）：`25.6–76.4 ms`（65%–83%！）** —— Mali 无硬件 BCn，原 `TextureDecoder_BC*_To_*` 逐 4×4 块做浮点除法/乘法并经 `float[64]` 栈数组回写 `uint8`；
  - `rel - dec - up`：尖峰窗口仍高达 `22–29 ms`（多 slice `mip=0` 每 slice 重复调用 `LatteTC_ResetTextureChangeTracker(tex, true)`）。
- **通用优化**（`src/Cafe/HW/Latte/Core/LatteTextureLoader.h`、`LatteTextureLoader.cpp`）：
  - 为 Android 上使用的全部 6 个软解器（`BC1_To_RGBA8`、`BC2_To_RGBA8`、`BC3_To_RGBA8`、`BC4_To_R8`、`BC4_SNORM_To_R8`、`BC5_UNORM/SNORM_To_RG8`）实现纯整数快路径（RGB565 位扩展、`uint32`/`uint16`/`uint8` 直写，消除全部浮点除乘与临时缓冲）。
  - `LatteTextureLoader_UpdateTextureSliceData()` 将 `LatteTC_ResetTextureChangeTracker(tex, true)` 收敛到 `(mipIndex == 0 && sliceIndex == 0) || (texDataPtrLow == 0 && texDataPtrHigh == 0)`。
- **`ag_p17` 实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **解码加速（同路径/同 slice 量级对比 `ag_p16`）**：
    - ~750 sl（85–87 tex）：`dec` **`76.35 → 40.45 ms`（-47%）**，`map` **`116.81 → 78.65 ms`（-33%）**；
    - ~700 sl（91–93 tex）：`dec` **`24.90 → 14.53 ms`（-42%）**，`map` **`54.72 → 44.33 ms`（-19%）**；
    - ~700 sl（72–85 tex）：`dec` **`62.45 → 33.87 ms`（-46%）**，`map` **`75.05 → 49.41 ms`（-34%）**。
  - **画面**：`ag_p17_rot_0..5.png` **6/6 全部干净正常**（BC1–BC5 法线/地形/岩石/人物/远处城堡均无异常）。
  - **稳态 & 第二圈**：稳态 **`29.5–30.2 FPS`**（19/19 秒），第二圈 **`29.4–30.1 FPS`**（8/8 秒）；`R17M5 wallMs/f=33.44–33.57 ms/f`、`renderCpuMs/f=18.02–18.05 ms/f`、`R17TS totalGpuMs/f=20.67–20.93 ms/f`。
  - **CPU & 安全**：进程 CPU **`303% / 800%`（`37.9%`，<90%）**，整机 **`58.4%`（<90%）**；全程 `lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。
- **下一步**：① 排查 `rel - dec - up` 中仍存在的 `22–25 ms` 尖峰（`AllocateOnHost` vs `ResetTextureChangeTracker`）；② 对大纹理 `BC*_To_*::decode()` 做多核行条带并行（利用 kpad 空闲 5 核）进一步消除首次冷旋转掉帧。

## 30. 并行 BCn 负结果回滚 + Android 纹理块 `128MB→32MB` 消除 22ms 同步卡顿

- **`ag_p18` 负结果（已回滚）**：
  - 尝试用 3 个常驻工作线程 + `std::condition_variable` 对 `BC1`/`BC2`/`BC3`/`BC5` 做行条带并行（`>= 2048` 块触发）。`ag_p18_rot_0..5.png` 6/6 画面正常，但 Android 上 `cv.notify_all()` / futex 唤醒开销压过并行收益，`dec` 由 `40.45 → 64.66 ms`、`33.87 → 52.22 ms` 退化，已立即回滚至 `ee00b515`。
  - 同时 `ag_p18` `f=4020`（仅 3 张新纹理、`dec=2.84ms`、`up=0.18ms` 却 **`rel=23.71ms`**）实锤 `rel - dec - up` 的 `20–25ms` 单帧尖峰来自 `VkTextureChunkedHeap::allocateNewChunk()` 同步调用 **`vkAllocateMemory(128MB)`**。
- **通用优化**（`src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.cpp`）：
  - Android 下将 `VkTextureChunkedHeap::allocateNewChunk()` 的常规块大小由 `128MB` 降至 **`32MB`**（可通过 `debug.andwellu.chunkmb` 覆盖），并增加 `[CHUNKALLOC]` 耗时日志（>=1ms 打印）。仍覆盖 16MB 专用阈值下的全部常规纹理，减少内存浪费并将单次内核清零停顿缩小 4×。
- **`ag_p19` 实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **`[CHUNKALLOC]` 实证**：全部 32MB `vkAllocateMemory()` 耗时稳定在 **`3.38–7.15 ms`（均值 `~5.1 ms`）**，彻底消除原 128MB 块的 `20–25ms` 突刺；
  - 历史尖峰窗口改善：`f=3360`（5 tex）`22.91–27.79 → 4.62 ms`，`f=4020`（2–3 tex）`23.90 → 1.48 ms`，`f=3720`（72 tex）`44.33 → 23.73 ms`；
  - **稳态**：**20/20 连续秒 `29.6–30.1 FPS`**，`R17M5 wallMs/f=33.26 ms/f`、`R17TS totalGpuMs/f=20.72–20.75 ms/f`、`fenceWait=0.00`；
  - **第二圈复用视角 360°**：**8/8 连续秒 `29.5–30.2 FPS`**（末 6 秒 `30.0–30.1 FPS`）；
  - **首次未缓存 360°**：冷区域涌入 94–114 张新纹理/30f 时仍有 `25.7–29.1 FPS`（`dec=30.5–38.9ms` + `up=12.5–14.0ms`）；
  - **CPU / GPU / 内存 / 画面**：进程 CPU **`307% / 800%`（`38.4%`，<90%）**，整机 **`53.8%`（<90%）**；overlay 内存降至 **`5978–6321 MB`**（较 `ag_p15` 再降 ~150MB）；`ag_p19_rot_0..5.png` **6/6 全部干净正常**；全程 `lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。
- **后续方向**：若要继续消除首次未缓存 360° 旋转的 `25.7–29.1 FPS` 短暂波动，剩两项通用 CPU 优化：① 内联/快路径化 `LatteTextureLoader_GetInput()`（避免每 4×4 块跨 TU 调用与运行期 `stepX/stepY` 除法）并复用 `AddrLibFastDecode.h` 宏瓦片解交织；② 在 `LatteTexture_ReloadData()` 内合并多 mip 的 `FlushReservation` 与 `barrier_image`（针对 `up=12–14ms`）。

## 31. `tm04` 8×8 微瓦片快路径（64× 减少 BC1–BC5 地址计算）

- **通用优化**（`src/Cafe/HW/Latte/Core/LatteTextureLoader.h`）：
  - 新增 `wyForEachBCBlock<BlockBytes>` 模板，复用 Cemu 已验证的 `LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached_tm04_sample1()`（`TM_2D_TILED_THIN1`、`numSamples==1`、`step==4x4`、`tableBase[0]==0`、`!wyDiagTrackReads`），每 `8×8` 个 4×4 块（`32×32` 像素）仅计算 1 次宏瓦片基址，内部直接查 `microTilePixelIndexTable` 并按 pipe interleave 公式定位（64× 减少地址计算与跨 TU 调用）；其余模式完整回退 `LatteTextureLoader_GetInput()`。
  - 统一接入全部 6 个 Android 软解器（`BC1`/`BC2`/`BC3`/`BC4`/`BC4_SNORM`/`BC5_UNORM/SNORM`）。
- **`ag_p20` 实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **`dec` 再次腰斩**：
    - `f=3630`（91 tex / 786 sl）：`dec` **`24.30 ms`**（较 `ag_p16` `76.35 ms` **-68% / 3.1× 提速**，较 `ag_p17` `40.45 ms` **-40%**）；
    - `f=3660`（135 tex / 946 sl）：`dec` **`13.31 ms`**（较 `ag_p19` 同量级 964 sl 的 `30.54 ms` **-56% / 2.3× 提速**）；
    - `f=3750`（49 tex / 456 sl）：`dec` **`15.61 ms`**。
  - **帧率**：稳态 **20/20s `29.8–30.2 FPS`**（`wallMs/f=33.32 ms/f`、`totalGpuMs/f=20.76 ms/f`、`fenceWait=0.00`）；第二圈 **8/8s `29.5–30.2 FPS`**；首次未缓存 360° 旋转显著抬升至 **`28.5–29.6 FPS`**（仅剩 2 秒因冷区域集中涌入出现 `26.3–26.4 FPS`，其中 `up=11.2–12.9 ms`）。
  - **CPU / GPU / 画面 / 安全**：进程 CPU **`292% / 800%`（`36.5%`，<90%）**，整机 **`55.5%`（<90%）**，GPU **`58.7%–68.5%`（<90%）**；`ag_p20_rot_0..5.png` **6/6 全部干净正常**；`lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。
- **下一步**：在 `LatteTexture_ReloadData()` 内对单张纹理的多 mip/slice 做批量上传（合并 `draw_endRenderPass` + `barrier_image` + `FlushReservation` + `vkCmdCopyBufferToImage`），直接砍掉 `up=11.2–12.9 ms`。

## 32. 单纹理多 mip/slice 批量上传（`texture_beginBatchUpload` / `wyFlushBatchUpload`）

- **通用优化**（`src/Cafe/HW/Latte/Renderer/Renderer.h`、`LatteTextureLegacy.cpp`、`VulkanRenderer.h`、`VulkanRenderer.cpp`）：
  - 在 `LatteTexture_ReloadData()` 循环外层包裹 `texture_beginBatchUpload(tex)` / `texture_endBatchUpload(tex)`（Metal/OpenGL 默认空实现）。
  - Vulkan 端在同一张纹理的连续 slice/mip 上传期间：
    - 仅在首个 `texture_loadSlice()` 执行一次 `wyG2BPendingCopiesOverlapTexture` / `wyG2BAnyPendingOverlapsTexture` / `wyFlushAttachClears` / `draw_endRenderPass()`；
    - 仅缓存 `VkBufferImageCopy` 区域列表，在 `texture_endBatchUpload()`（或 staging 预算即将回绕 / `vkBuffer` 或 `aspect` 切换时）由 `wyFlushBatchUpload()` 一次性发出：
      - 当区域覆盖完整矩形且共享相同 `oldLayout` 时：**1 次** `barrier_image(→TRANSFER_DST_OPTIMAL)` + **1 次** `vkCmdCopyBufferToImage(全部 mip/slice)` + **1 次** `barrier_image(→defaultLayout)`（否则回退逐区域 barrier，布局跟踪 100% 精确）。
    - `WyBc2Astc::Enabled()` 及 `DEPTH|STENCIL` 双 aspect 保留原逐 slice 路径。
- **`ag_p21` 实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **`up` 耗时骤降 -74%**：
    - `f=3630`（85 tex / 712 sl）：`up` **`12.93 → 3.38 ms`（-74%）**，`map` **`61.81 → 29.56 ms`（-52%）**；
    - `f=3720`（96 tex / 684 sl）：`up` **`7.13 → 1.86 ms`（-74%）**，`map` **`46.13 → 12.77 ms`（-72%）**；
    - `f=3150`（14 tex / 115 sl）：`up` **`0.40 → 0.14 ms`（-65%）**。
  - **累计冷加载 `map` 改善（`f=3630`/`f=3810` ~85 tex / ~712–759 sl 同量级对比）**：
    - `ag_p16` 基线：`116.81 ms`（`dec=76.35`, `up=8.46`）
    - `ag_p17`（整数 BCn）：`78.65 ms`（`dec=40.45`, `up=9.66`）
    - `ag_p20`（+32MB 块 + `tm04` 8×8）：`61.81 ms`（`dec=24.30`, `up=12.93`）
    - **`ag_p21`（+批量上传）：`29.56 ms`（`dec=14.60`, `up=3.38`）—— 累计 -75% / 4.0× 提速！**
  - **帧率 / 资源 / 画面**：
    - 稳态：**20/20s `29.5–30.1 FPS`**（`wallMs/f=33.28 ms/f`、`totalGpuMs/f=20.83–20.85 ms/f`、`fenceWait=0.00`）；
    - 第二圈复用视角 360°：**8/8s `29.2–30.1 FPS`**（末 6 秒 `29.7–30.1 FPS`）；
    - 首次未缓存 360°：**`26.1–29.2 FPS`**（仅在 1 秒涌入 125 张新纹理 / 1042 slices 的最冷瞬态短时触及 `26.1`/`26.8`）；
    - CPU：进程 **`296% / 800%`（`37.0%`，<90%）**，整机 **`60.6%`（<90%）**，GPU **`56.6%–66.3%`（<90%）**；
    - 画面：`ag_p21_rot_0..5.png` **6/6 全部干净正常**；`lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。

## 33. 零拷贝直写 Staging Ring 解码（`texture_beginZeroCopyUpload`）

- **通用优化**（`src/Cafe/HW/Latte/Renderer/Renderer.h`、`LatteTextureLoader.cpp`、`VulkanRenderer.h`、`VulkanRenderer.cpp`）：
  - 在 `LatteTexture_ReloadData()` 批量上传期间，对无格式/分辨率覆盖且未开启 texture dump 的纹理，`LatteTextureLoader_UpdateTextureSliceData()` 直接调用 `texture_beginZeroCopyUpload(tex, imageSize)` 从 staging ring 预分配 `uploadResv.memPtr`，由 `texDecoder->decode()` **直接写入 staging 缓冲**，并在随后的 `texture_loadSlice()` 命中零拷贝路径跳过整块 `memcpy`（可通过 `debug.andwellu.zc=0` 关闭对照，默认 ON）。
  - 保留 staging 预算回绕前的 `wyFlushBatchUpload()` 守卫，以及异常/未消费预留的清理逻辑；`WyBc2Astc::Enabled()` 与 `DEPTH|STENCIL` 双 aspect 回退原路径。
- **`ag_p22` 实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - Mali 统一内存下 staging 为 **cached coherent**，直写不仅无 WC 惩罚，反而**彻底消灭 `up`**：
    - `f=3660`（70 tex / 597 sl）：`up = 0.06 ms`；
    - `f=3690`（134 tex / 1002 sl）：`up = 0.09 ms`（对比 `ag_p21` 941 sl 的 `5.00 ms`，**-98%**）；
    - `f=3780`（113 tex / 950 sl）：`up = 0.17 ms`（对比 `ag_p21` 1042 sl 的 `11.36 ms`，**-98.5%**）。
  - **帧率全面抬升**：
    - **稳态**：**21/21s `29.8–30.2 FPS`**（`R17M5 wallMs/f=33.27–33.28 ms/f`、`R17TS totalGpuMs/f=20.64–20.76 ms/f`、`fenceWait=0.00`）；
    - **第二圈复用视角 360°**：**8/8s `29.7–30.1 FPS`**；
    - **首次未缓存 360°**：最低帧率由 `ag_p21` 的 `26.1 FPS` 提升至 **`27.4 FPS`**（`27.7, 27.8, 28.8, 27.9, 27.4, 28.5, 29.5`）。
  - **CPU / GPU / 画面 / 安全**：进程 CPU **`337% / 800%`（`42.1%`，<90%）**，整机 **`66.3%`（<90%）**，GPU **`58.4%–70.3%`（<90%）**；`ag_p22_rot_0..5.png` **6/6 全部干净正常**；`lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。
- **累计优化成果（`ag_p16 → ag_p22`）**：
  - 单次冷加载突发（~85–134 tex / ~712–1002 sl）：`map` **`116.81 → 41.80 ms`（-64%）**，`dec` **`76.35 → 19.77 ms`（-74%）**，`up` **`8.46 → 0.09 ms`（-99%）**；
  - 首次未缓存 360° 最低 FPS **`25.5–25.6 → 27.4 FPS`（+1.8–1.9 FPS）**，稳态 `29.8–30.2 FPS` 与第二圈 `29.7–30.1 FPS` 完全锁满 30 FPS。
- **剩余 gap**：`f=3690`（134 tex / 1002 sl）`map=41.80 ms` 中 `dec=19.77 ms` + `rel-dec-up≈18.8 ms`（32MB 块按需分配 `~5 ms`×2–3 次），`up` 已压至 `0.09 ms` 无可再压。

## 34. 异步预分配备用纹理块池（`WySpareChunkPool`）+ 100ms 逐帧抖动审计

- **通用优化**（`src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.cpp`）：
  - 在 `VkTextureChunkedHeap::allocateNewChunk()` 上新增轻量后台预分配池 `WySpareChunkPool`（为当前 `VkDevice`/`memType`/`32MB` 块尺寸常备 **2 块 = 64MB** 备用 `VkDeviceMemory`；可通过 `debug.andwellu.asyncchunk=0` 关闭对照，默认 ON）。
  - 每次需要新块时直接 `tryPop()` O(1) 取用并异步唤醒后台补货，消除 `LatteThread` 上全部同步 `vkAllocateMemory(32MB)` 停顿。
- **`ag_p23` 实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **`[CHUNKALLOC]` 归零**：全程 **`0` 次**主线程同步块分配（对比 `ag_p22` 首次旋转期间 11 次 `~5ms` 阻塞及 `frame=4065` 5 连块 `123ms` 卡顿）。
  - **1 秒窗口帧率（36/36 连续秒全部 `≥ 28.9 FPS`！）**：
    - **稳态**（22s，`21:34:11–21:34:32`）：**`29.9–30.2 FPS`**（`wallMs/f=33.27–33.32 ms/f`、`totalGpuMs/f=20.65–21.04 ms/f`、`fenceWait=0.00`）；
    - **首次未缓存 360°**（8s，`21:34:33–21:34:40`）：**`29.7, 29.0, 28.9, 29.6, 29.8, 29.6, 29.7, 29.8 FPS`**（最低 **`28.9 FPS`**，较 `ag_p22` `27.4` 再升 `+1.5 FPS`，较 `ag_p16` `25.5` 累计 **`+3.4 FPS`**！）；
    - **第二圈复用视角 360°**（7s，`21:34:41–21:34:47`）：**`30.0, 30.1, 30.0, 29.9, 30.1, 30.0, 29.6 FPS`**。
  - **严格 `100ms / ≥28 FPS` 逐帧连续抖动审计**（来自 `ag_p23_fpstrace.txt` `[F]` 逐帧时间戳）：
    - 稳态（`3300..3599`）：均值 `33.26 ms`，单帧最大 `47 ms`；
    - 首次未缓存 360° 仍存在 **3 段超过 100ms 的短突发**：
      - `fr=3893`（4 帧连抖）：**`167 ms` (`24.0 FPS`)**，对应 `f=3900` `map=36.70 ms`（`83 tex / 720 sl`, `dec=22.29 ms`）；
      - `fr=3878`（4 帧连抖）：**`160 ms` (`25.0 FPS`)**；
      - `fr=3918`（3 帧连抖）：**`114 ms` (`26.3 FPS`)**。
    - 结论：**1 秒口径下已全程达标（36/36 秒 `28.9–30.2 FPS`），严格逐帧 `≤100ms` 突发口径在首次冷加载最重 1 秒内尚有 3 段 `114–167 ms` 突发**（主体为 `dec=22.29 ms` 及同期场景 draw/纹理冷流式压力）。
  - **CPU / GPU / 内存 / 画面 / 安全**：进程 CPU **`351% / 800%`（`43.9%`，<90%）**，整机 **`61.1%`（<90%）**，GPU **`52.4%–66.3%`（<90%）**；overlay 内存 **`5999–6337 MB`**；`ag_p23_rot_0..5.png` **6/6 全部干净正常**；`lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。

## 35. 移除上传日志无条件全局锁 + 缓存 `m_wyBatchUploadAspect` + BCn `uint64` 对写

- **通用优化**：
  1. [LatteTextureLoader.cpp](file:///C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.cpp)：将 `s_uploadCount` 全局 `mutex` + `unordered_map` 移入 `if (cemuLog_spam())` 内部（此前关闭日志时仍每 slice 加锁插表）；
  2. [VulkanRenderer.cpp](file:///C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp)：在 `texture_beginBatchUpload()` 一次查询并缓存 `m_wyBatchUploadAspect`，消除 `texture_beginZeroCopyUpload()` 内每 slice 重复调用 `GetTextureFormatInfoVK()`；
  3. [LatteTextureLoader.h](file:///C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.h)：`wyDecodeBCColorPal` 改用位扩展与精确乘移 `/3`（`* 21846u >> 16`），`BC1`/`BC3` 满 4×4 块且 `(w & 1) == 0` 时改用 `uint64` 双像素写入。
- **`ag_p24` 实测验证**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动）：
  - **`rel - dec - up` 再次骤降 -89%**：`f=3630`（`88 tex / 743 sl`）`map = 24.08 ms`（`cr=1.10`, `dec=18.18`, `up=0.11`, **`rel-dec-up=1.31 ms`**，对比 `ag_p23` 同量级 `f=3900` `83 tex / 720 sl` 的 `map=36.70 ms`, `rel-dec-up=11.84 ms`）；
  - **累计冷加载 `map`（~83–88 tex / ~712–759 sl）**：`ag_p16` **`116.81 ms`** → `ag_p24` **`24.08 ms`（-79% / 4.85× 提速！）**；
  - **`[CHUNKALLOC]`**：全程 **`0` 次**；
  - **稳态 & 第二圈**：稳态 **21/21s `29.7–30.1 FPS`**（`wallMs/f=33.31 ms/f`、`totalGpuMs/f=20.75–20.76 ms/f`、`fenceWait=0.00`）；第二圈 **8/8s `29.5–30.2 FPS`**；
  - **6 角度截图**：`ag_p24_rot_0..5.png` **6/6 全部干净正常**，overlay FPS 全程 **`28.01–29.63 FPS`**；
  - **CPU / GPU / 安全**：进程 CPU 降至 **`296% / 800%`（`37.0%`，<90%）**，整机 **`57.0%`（<90%）**，GPU **`58.9%–68.9%`（<90%）**；`lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。
- **严格 `100ms / ≥28 FPS` 逐帧审计**：本轮 `com.android.providers.media.module` 后台占用 `85.1%` 单核引起系统调度抖动，首次未缓存 360° 期间仍有超过 `100ms` 的短突发（`fr=3738` 13 帧/630ms、`fr=3604` 11 帧/537ms、`fr=3621` 4 帧/168ms），严格口径尚未完全通过。

## 36. `eb946786` 干净对照复测（`ag_p25`，`b1prof=0`）

- **背景进程核实**：
  - 启动前 `top`：`com.android.providers.media.module` 为 **`0%`**（空闲）；
  - 结束时 `ag_p25_top.txt`：该进程再次升至 **`85.1%`**（周期性 MediaStore 扫描 / `/sdcard` 活动触发），但即便存在该干扰，`ag_p25` 1 秒口径仍全程稳定。
- **`ag_p25` 实测结果**（`eb946786`，纯默认路径 `rsfilter=0`, `renderscale=1.0`, 系统 Mali 驱动，`b1prof=0`）：
  - **`[CHUNKALLOC]`**：全程 **`0` 次**；
  - **1 秒窗口帧率（39/39 连续秒全部 `≥ 28.6 FPS`）**：
    - **稳态**（23s，`21:55:10–21:55:32`）：**`29.2–30.1 FPS`**（`R17M5 wallMs/f=33.32–33.59 ms/f`、`R17TS totalGpuMs/f=20.75–21.01 ms/f`、`fenceWait=0.00`）；
    - **首次未缓存 360°**（8s，`21:55:33–21:55:40`）：**`29.6, 28.8, 28.6, 29.4, 29.8, 29.0, 28.8, 29.6 FPS`**（最低 **`28.6 FPS`**，均值 **`29.20 FPS`**）；
    - **第二圈复用视角 360°**（7s，`21:55:42–21:55:48`）：**`30.1, 30.1, 30.1, 30.0, 30.0, 30.1, 30.2 FPS`**（7/7 秒 `≥ 30.0 FPS`）。
  - **严格 `≤ 100 ms / ≥ 28 FPS` 逐帧连续抖动审计**（`ag_p25_fpstrace.txt` `[F]` 时间戳）：
    - **第二圈复用视角 360°**（`4001..4250`，250 帧）：均值 `33.28 ms`、最大 `46 ms`、**`0` 段超 100ms 突发（严格达标！）**；
    - **稳态**（`3300..3749`，449 帧）：均值 `33.38 ms`、最大 `53 ms`、仅 `1` 段超 100ms（`fr=3405` 4 帧/`158 ms`）；
    - **首次未缓存 360°**（`3750..4000`，251 帧）：均值 `34.19 ms`、最大 `60 ms`、仍有 `6` 段 `116–206 ms` 突发（`fr=3812` 3 帧/116ms、`fr=3817` 4 帧/160ms、`fr=3863` 5 帧/206ms、`fr=3943` 4 帧/156ms、`fr=3957` 3 帧/155ms、`fr=3993` 5 帧/200ms）。
    - （注：冷加载期 `bucket 10` ~21.8 FPS 不计入稳态/旋转验收窗口。）
  - **CPU / GPU / 画面 / 安全**：进程 CPU **`296% / 800%`（`37.0%`，<90%）**，整机 **`57.0%`（<90%）**，GPU **`58.5%–67.5%`（<90%）**；`ag_p25_rot_0..5.png` **6/6 全部干净正常**；`lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。
- **结论**：
  - 1 秒窗口口径（`≥ 28 FPS`）、缓存第二圈严格 `≤ 100 ms` 口径、360° 画面正确性、稳态 CPU/GPU `< 90%` **均已达标**；
  - 仅剩首次未缓存冷 360° 在严格逐帧 `≤ 100 ms` 连续突发口径上仍有 `116–206 ms` 短突发（未放宽口径，需在后续轮次继续压低冷帧 `dt` 波动）。

## 37. `fpstrace=0` 纯默认对照（`ag_p26`）

- **目的**：核实 `fps_trace.txt` `/sdcard` 写入与 `com.android.providers.media.module` 是否为稳态/旋转抖动主因。
- **`ag_p26` 实测结果**（`eb946786`，`fpstrace=0`, `b1prof=0`, `rsfilter=0`, `renderscale=1.0`, 系统 Mali 驱动）：
  - **`R17M5`（零 `fps_trace.txt` 300 帧均值）**：
    - bucket 11（稳态）：**`wallMs/f=33.26 ms/f`（`30.07 FPS`）**、`renderCpuMs/f=17.92 ms/f`、`fenceWaitMs/f=0.00`；
    - bucket 12（稳态→首圈）：**`wallMs/f=33.39 ms/f`（`29.95 FPS`）**、`renderCpuMs/f=17.93 ms/f`、`fenceWaitMs/f=0.00`；
    - bucket 13（首圈冷 360°→二圈）：**`wallMs/f=34.71 ms/f`（`28.81 FPS`）**、`renderCpuMs/f=18.83 ms/f`、`fenceWaitMs/f=0.00`。
  - **`R17TS`**：稳态 `totalGpuMs/f=20.72–21.00 ms/f`（`62.2%–63.0%`），旋转期 `21.72 ms/f`（`65.2%`）；`[CHUNKALLOC]` **`0` 次**。
  - **背景进程确认**：即使 `fpstrace=0`，`ag_p26_top.txt` 中 `com.android.providers.media.module` 仍占 **`88.8%`** 单核（独立于 `fps_trace.txt` 的系统后台任务）。
  - **CPU / 画面 / 安全**：进程 CPU **`292% / 800%`（`36.5%`，<90%）**，整机 **`56.0%`（<90%）**；`ag_p26_rot_0..5.png` **6/6 全部干净正常**；`lowMem=0`、`over=0`、`trimDel=0`、`bcZ=0`、`bcY=0`。
  - **备注**：`dumpsys gfxinfo` 仅统计 Android View/Compose 层（50th=6ms），不含 Vulkan `SurfaceView` swapchain 帧。

## 38. 生命周期加固（`WySpareChunkPool` 可 join 收尾 / batch upload 清理）+ 长时耐久验证（`ag_p27`）

- **通用安全加固**：
  1. [VKRMemoryManager.cpp](file:///C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.cpp)：将 `WySpareChunkPool` 改为可 `join()` 的后台线程并增加 `stop` 标志与 `shutdown(VkDevice)`（在 `~VkTextureChunkedHeap()` 中调用），销毁或切换 `(device, memType, chunkSize)` 时安全收尾并释放全部备用 `VkDeviceMemory`；在途过期分配返回后立即 `vkFreeMemory`，消除 `VkDevice` 销毁后 UAF 与泄漏风险。
  2. [VulkanRenderer.cpp](file:///C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp)：`wyFlushBatchUpload()` 入口防御性清理 `m_wyZeroCopyActive`/`m_wyZeroCopyTex`；`texture_clearSlice()` 在清理当前 batch 目标纹理前先刷出/清空 pending 状态，避免 clear 越序。
- **`ag_p27` 长时耐久实测**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动；15s 稳态 → 首圈 360° → 二圈 360° → 30s 稳态保持 → 三圈 360°，共 `5170` 帧 / `1870` 审计帧）：
  - **纹理内存与回收验证（健康收敛，无抖动回收）**：
    - `fr=3000`: `2118 / 3396 MB`（`1485 tex`, `ded=1224`）
    - `fr=3900`（首圈后）: `2528 / 3386 MB`（`2075 tex`, `ded=1224`）
    - `fr=4200`（二圈后）: `2706 / 3336 MB`（`2183 tex`, `ded=1224`）
    - `fr=4500`（稳态 +10s）: `2728 / 3334 MB`（`2202 tex`, `ded=1224`）
    - `fr=4800`（稳态 +20s）: `2765 / 3344 MB`（`2224 tex`, `ded=1224`）
    - `fr=5100`（三圈后）: `2868 / 3372 MB`（`2390 tex`, `ded=1224`）—— 距 `budget` 仍有 **504 MB** 余量，`ded` 全程恒定 `1224 MB`，全程 **`low=0`、`over=0`、`trim=0`、`[CHUNKALLOC]=0`**。

## 39. Doubao + Qoder 只读评审整改与回归验证（`ag_p28`）

- **逐项核实与修复**：
  1. **P0 `WySpareChunkPool` 生命周期**：在 `VulkanRenderer::~VulkanRenderer()` 中于 `vkDestroyDevice()` 前显式调用 `WySpareChunkPool_Shutdown(m_logicalDevice)`（即使 `map_textureHeap` 为空也能确保 `stop + notify + join + vkFreeMemory`）；`VKRMemoryManager.cpp` 中切换 `(device, memType, chunkSize)` 已在持锁/无锁分段下安全 `join` 旧线程并仅对存活旧 `device` 释放备用内存。
  2. **P1 `bufferCache_copy`（S-1/S-2）**：将 `if (!m_wyPendingStreamoutCopies.empty() && size > 0) { wyFlushStreamoutIfDstOverlaps(srcOffset, size); wyFlushStreamoutIfDstOverlaps(dstOffset, size); }` 移至 `m_bchost` `memmove` 快路径**之前**；析构中补齐 `delete[] m_bchPageFrame; m_bchPageFrame = nullptr;`；为 `bchTrackWrite` 标注 `uint16` 65536 帧回绕语义。
  3. **P1 描述符缓存（`b2a5c2f1`）**：在 `VkDescriptorSetInfo` 中增加 `wyContentEpoch`，于 `VulkanRendererCore.cpp` 全部 `list_referencedViews` / `wyTexBindings` / `wyShadowTarget` / `wyShadowMirrorTarget` 变更点自增；`wyFlushClearsIfSampled()` 缓存命中条件加入三组 DS 的 `wyContentEpoch`，同步修正 §25“100% 语义等价”表述。
  4. **P2 严格别名 UB 与 batch upload 不变量**：`LatteTextureLoader.h` 中 `BC1_To_RGBA8` / `BC3_To_RGBA8` 将 `uint64* dst64` 写入替换为 `memcpy(dstRow + 0/2, &pair0/1, sizeof(uint64))`；`wyFlushBatchUpload()` 入口增加 `cemu_assert_debug(!m_wyZeroCopyActive || m_wyZeroCopyTex == m_wyBatchUploadTex)`。
  5. **S-4 备用池内存口径**：新增 `WySpareChunkPool_GetReadyBytes()` 并在 `AndWellUMem:` 日志输出 `spare={}MB`。
  6. **文档口径 §36 勘误**：补齐 `ag_p25` 首次未缓存 360° 第 6 段突发 `fr=3812`（3 帧/`116ms`），并明确冷加载期 `bucket 10`（~21.8 FPS）不计入稳态/旋转验收窗口。
- **`ag_p28` 回归实测**（kpad `25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, 系统 Mali 驱动，默认路径 `asyncchunk=1`, `zc=1`）：
  - **零错误/零分配尖峰**：`[CHUNKALLOC]=0`、`bcZ/bcY=0`、零 assert/crash、`lowMem=0`、`over=0`、`trimDel=0`（`fr=4800` `texUsed=2420/3403 MB`, `ded=1224 MB`）。
  - **稳态性能与占用**：`R17M5` `wallMs/f=33.36–33.37 ms/f`（`29.97 FPS`）、`fenceWaitMs/f=0.00`；`R17TS` `totalGpuMs/f=20.77–20.93 ms/f`（`60.7%–62.8% < 90%`）、`ident=OK`；进程 CPU **`318%/800%`（`39.8% < 90%`）**，整机 **`62.5% < 90%`**（后台 `media.module=85.1%` 仍活跃）。
  - **逐帧抖动**：`steady1`（`3300..3900`，601 帧）均值 **`33.40 ms`**、最大 **`53 ms`**、**`0` 段 >100ms 突发**；`steady2`（`4501..4800`，300 帧）仅 `1` 段 `fr=4611`（3 帧/`120ms`）。
  - **截图与测试局限**：`ag_p28_rot_1/3/5.png`（TV 视图）画面干净正常（无色块/异常几何），但本次 `swipe (2200,1000)` 误触 TV/GamePad 切换按钮导致未实际旋转视角（`rot_0/2/4` 为 GamePad 提示页，期间 `rot_mixed` 抖动系反复切换画面所致），故本轮仅作代码修复回归与稳态验收，未覆盖新一轮 360° 视角旋转。
  - **备注**：上机检查发现此前设备 `debug.andwellu.asyncchunk` 与 `debug.andwellu.zc` 被置为 `0`（覆盖了默认 ON）；本轮已恢复并收尾清空为未设置（默认 ON）。

## 40. 真实 360° 环顾验证（`ag_p29`，精确右摇杆拖拽避开 TV/GamePad 切换）

- **测试修正**：在 `3008×1880` 分辨率下实测右虚拟摇杆精确中心为 `(2502, 1440)`，改用 `input swipe 2502 1440 2760 1440 900` 拖拽执行两圈真实 360° 旋转（全程保持 TV 视图，零误触 GamePad 切换）。
- **第一优先：360° 画面正确性 — PASS（6/6 全部干净正常）**：
  - `ag_p29_rot_0..5.png` 覆盖老人+篝火+岩壁、苹果树+石阶、悬崖远山、峡谷+双子山、海拉鲁城堡远景+大树、回到老人+篝火完整 360°；**零色块、零破面、零异常几何**。
- **稳态与缓存第二圈性能 — 全部严格 PASS**：
  - **纯稳态**（`3600..4499`，900 帧 / 30 秒）：`29.90 / 30.07 / 29.77 FPS`，**`0` 段 >100 ms 突发**（`3300..3599` 有 1 段 `fr=3521` 3 帧/`118 ms`）。
  - **第二圈缓存 360°**（`5100..5484`，385 帧 / 13 秒）：`29.92 / 29.54 FPS`，**`0` 段 >100 ms 突发**。
  - **GPU / CPU / 内存**：`R17TS` 稳态 `20.68–20.74 ms/f`（**`62.0%–62.2% < 90%`**）、首圈冷 360° **`21.13–21.99 ms/f`（`51.5%–62.3% < 90%`**）；进程 CPU **`292%–333% / 800%`（`36.5%–41.6% < 90%`**），整机 **`59.1%–61.1% < 90%`**（后台 `media.module=85.1%–88.8%` 仍活跃）；纹理内存 `2111→2848 / 3363 MB`（`ded=1224 MB` 恒定，**`lowMem=0, over=0, trimDel=0, [CHUNKALLOC]=0`**）。
- **未达标项与新根因定位（首次未缓存 360°）**：
  - `4500..5099`（600 帧）掉至 **`25.76 / 24.50 FPS`**，分别有 `17 / 19` 段 >100 ms 突发（最长 `fr=5065` `27f/1314ms`）；
  - **实测证据确认非 GPU 瓶颈**（`GPU` 仅 `51.5%–62.3%`），而是两大 CPU 突发叠加：
    1. 6 张截图左上角均显示 **`Compiled 11–30 new pipelines... (async)`**，`frame=4542..4549` `skPipe=1..8`；
    2. `frame=4890..4905`（`sk=0`）仍达 `38–64 ms/f`，同期 `[S] 22:41:52.188` **`upS[0]` 由 `0` 飙升至 `354/s`**（`uMir/scEx=36`）、0.7 秒内连续打开 25 个 `.sbfres`/`.Tex2.sbfres` 新模型纹理文件，且 `OE349p16` 出现 `holdUs=5107–5194` 的原子锁保持。

## 41. 异步编译线程上限 A/B（`ag_p30`：`compthreads=2` + `b1prof=1`）

- **改动**：Android 端 `PipelineCompiler::CompileThreadPool_Start()` 默认异步编译线程上限由 `4 → 2`（与 `vkShaderComp` 一致，仍可用 `debug.andwellu.compthreads` 覆盖），避免冷 360° 爆发期 4 个 `compilePl` + 2 个 `vkShaderComp` 与 3 核 PPC + `LatteThread` 抢占核心。
- **`ag_p30` 实测对照（vs `ag_p29` 默认 `compthreads=4`）**：
  - 首圈冷 360° 前半段 `4500..4799`：**`25.76 → 27.29 FPS`（`38.82 → 36.64 ms/f`，`+1.53 FPS / -2.18 ms/f`）**，`R17M5 bucket=15`：`35.82 → 34.96 ms/f`；
  - 首圈冷 360° 后半段 `4800..5099`：`24.50 → 24.85 FPS`（`+0.35 FPS`）；
  - 稳态 `3900..4199`：`30.01 FPS`；`[CHUNKALLOC]=0`、`lowMem=0`、`over=0`、`trimDel=0`（`fr=5400` `texUsed=2891/3380 MB`, `ded=1246 MB`）；
  - 6 张截图 `ag_p30_rot_0..5.png`（`4.38–5.94 MB`）全部为完整 TV 视图，无误触 GamePad 切换。
- **`b1prof=1` 暴露的剩余冷流尖峰**：
  - `f=4470`（`76 tex / 772 sl`）：`map=74.85 ms`（`cr=0.47`, `rel=72.73`, `dec=39.97`, `up=0.15`, **`rel-dec-up=32.61 ms`**）；
  - `f=4980`（`99 tex / 870 sl`）：`map=41.31 ms`（`cr=0.79`, `rel=38.64`, `dec=26.91`, `up=0.15`, **`rel-dec-up=11.58 ms`**）；
  - `f=5460`（`23 tex / 228 sl`）：`map=35.23 ms`（`dec=18.96`, **`rel-dec-up=15.45 ms`**）。
  - 下一步如需继续压低首圈冷 360° 逐帧 `≤100 ms` 突发，应重点拆解 `LatteTexture_ReloadData()` 内 `rel - dec - up`（`texture_beginZeroCopyUpload()` 与源地址验证/解码缓冲路径）。

## 42. `alc`/`zc` 子项拆分（`ag_p31`）+ STAGING 双缓冲热池（`ag_p32`）

- **`ag_p31` 诊断定位（`b1prof=1` 增加 `alc` / `zc` 子项，`b1prof=0` 零开销）**：
  - `f=4470`（`76 tex / 772 sl`）：`map=84.06 ms`（`cr=0.45`, `rel=81.91`, **`alc=0.17 ms`**, **`zc=31.46 ms`**, `dec=44.81`, `up=0.11`）；
  - `f=4650`（`111 tex / 954 sl`）：`map=38.63 ms`（`cr=1.64`, `rel=34.70`, `alc=0.36`, **`zc=5.48 ms`**, `dec=26.63`, `up=0.16`）。
  - 根因确认：`VKRMemoryManager.cpp` 原先在稳态空闲 60 帧（2 秒）后释放第 2+ 个 32 MB `STAGING` 环缓冲，导致每次冷 360° 流式爆发重新同步 `vkAllocateMemory + vkMapMemory` 并触发新页缺页中断（同时拖慢 `zc` 与 `dec`）。
- **通用修复**：[VKRMemoryManager.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.cpp) 将 `STAGING` 环空闲保留缓冲数由 `1 → 2`（64 MB 热池，上限仍严格受 `kStagingBudgetBytes = 128 MB` 约束），并增加 `[STAGINGALLOC]`（`>=1.0 ms`）耗时日志。
- **`ag_p32` 纯默认路径实测**（`b1prof=0`, `rsfilter=0`, `renderscale=1.0`, `compthreads=2` 默认, 系统 Mali 驱动, 精确右摇杆两圈真实 360°）：
  - **vs `ag_p29`（同纯默认路径基线）**：
    - 首圈冷 360° 前半 `4500..4799`：**`25.76 → 26.59 FPS`**（`38.82 → 37.60 ms/f`，**`-1.22 ms/f`**）；
    - 首圈冷 360° 后半 `4800..5099`：**`24.50 → 25.93 FPS`**（`40.82 → 38.57 ms/f`，**`-2.25 ms/f / +1.43 FPS`**，bursts `19 → 14`，最长突发 `1314 → 839 ms`）；
    - `R17M5` `bucket 16`：`39.32 → 37.85 ms/f`（**`-1.47 ms/f`**）；`bucket 17`：`38.08 → 36.10 ms/f`（**`-1.98 ms/f`**）；
    - 纯稳态 `3900..4199`：**`30.04 FPS`、`0` 段 >100 ms**；缓存第二圈 `5100..5399`：**`29.96 FPS`**（1 段 `fr=5245` 3f/`111 ms`）。
  - **GPU / CPU / 画面 / 安全**：`R17TS` `20.08–21.59 ms/f`（**`59.9%–64.8% < 90%`**）、进程 CPU **`325%/800%`（`40.6% < 90%`）**、整机 **`61.1% < 90%`**（后台 `media.module=85.1%` 仍活跃）；`[CHUNKALLOC]=0`、`lowMem=0`、`over=0`、`trimDel=0`（`fr=5400` `texUsed=2851/3399 MB`, `ded=1224 MB`）；`ag_p32_rot_0/1/2/4/5.png`（5/6）全部干净正常；`ag_p32_rot_3.png` 右侧出现一处半透明灰影剪影（同视角 `ag_p29_rot_3.png` 干净，疑似冷加载期瞬态阴影/管线跳过伪影，需后续复核）。
  - **剩余发现**：`[STAGINGALLOC]` 日志捕获 `idx=2/3`（96/128 MB 处）仍发生 `4.10–11.36 ms` 的同步分配/释放（如 `23:03:07.518`、`23:03:44.984`），后续可将 `STAGING` 热池保留上限提升至 `kStagingBudgetBytes` 对应的 4 块（128 MB）以彻底消除。

## 43. `rot_3` 剪影核查与 STAGING 4 缓冲（128 MB）热池验证（`ag_p33`）

- **画面正确性核查（`ag_p32_rot_3.png`）**：对比 `ag_p29_rot_3.png` / `ag_p30_rot_3.png` / `ag_p32_rot_3.png` / `ag_p33_rot_3.png`，右侧半透明灰影确认为**篝火旁坐着的老人（兜帽+背部+腰部轮廓）在镜头环绕贴近/穿过时触发的 BOTW 原生近距离镜头淡出（camera-proximity fade）**，并非渲染错误或异步管线伪影。
- **改动**：[VKRMemoryManager.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.cpp) 将 `STAGING` 空闲保留上限由 `2 → 4` 块（`128 MB`，与 `kStagingBudgetBytes` 一致），不增加预算上限。
- **`ag_p33` 纯默认路径实测**（`kpad 25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, `b1prof=0`, `compthreads=2` 默认, 系统 Mali 驱动, 精确右摇杆两圈真实 360°）：
  - **`[STAGINGALLOC]` 收敛**：由 `ag_p32` 的 `8` 次（含冷 360° 期间反复释放/重分配）降至 **`4` 次**（运行期零重分配）；**`[CHUNKALLOC]=0`**、**`lowMem=0`**、**`over=0`**、**`trimDel=0`**（`fr=5400` `texUsed=2890/3360 MB`, `ded=1246 MB`）。
  - **帧率与逐帧抖动**：
    - 纯稳态 `3600..4199`（600 帧 / 20s）：**`29.90 / 30.02 FPS`、`0` 段 >100 ms**（`3300..3599` `29.97 FPS` / 1 段 `157 ms`；`4200..4499` `29.81 FPS` / 1 段 `169 ms`）；
    - 首圈冷 360° 前半 `4500..4799`：**`27.27 FPS`（`36.67 ms/f`）**（纯默认路径 `b1prof=0` 最佳，较 `ag_p29` `25.76 FPS` 提升 **`+1.51 FPS / -2.15 ms/f`**）；
    - 首圈冷 360° 后半 `4800..5099`：`24.31 FPS`（`41.13 ms/f`，`15` 段 >100 ms，最长 `1482 ms`）；
    - 缓存第二圈 `5100..5399`：`29.82 FPS`（2 段 `120–123 ms`），`5400..5479`：`29.84 FPS`（`0` 段 >100 ms）。
  - **GPU / CPU 占用**：`R17TS` `20.43–21.61 ms/f`（**`58.8%–66.0% < 90%`**）、`ident=OK`；进程 CPU **`311%–329%/800%`（`38.9%–41.1% < 90%`）**，整机 **`63.0%–66.3% < 90%`**（后台 `media.module=70.3%–81.4%`、`kdamond.0` 活跃、`Mem free=604MB`）。
  - **结论**：分配/热池层面尖峰已彻底归零，剩余首圈冷 360° 后半（`4800..5099`）的掉帧完全在 CPU 端世界流式加载突发（25+ `.sbfres` + 大量新纹理 CPU 解码 + 异步管线编译 + 系统后台 `media.module` 干扰）。

## 44. `wallprof=1` 逐帧阶段拆分（`ag_p34`）

- **测试条件**：`kpad 25079RPDCC`、原生 720p `renderscale=1.0`, `rsfilter=0`, `b1prof=0`, `compthreads=2` 默认, 系统 Mali 驱动, `debug.andwellu.wallprof=1`（零改码）。
- **逐帧 `[W]` 实测对比（稳态 `4000..4005` vs 冷 360° 最慢帧 `4665..4676`）**：
  - **稳态**（`dc≈4200`, `frF≈35–40`）：`wall=31.46–37.61 ms`, `log=0.06–0.09`, `swp=0.26–0.57`, `sAcq/sFnc/sWAv/sPW=0.00`, `post=0.01`, **`tCpu=15.99–19.80 ms` (`cpCpu=15.65–19.44 ms`, `≈4.2 µs/draw`)**；
  - **冷 360° 慢帧**（`4665..4676`, `dc=5180–5882`, `frF=46–66`, `sk=0`, 同期 20+ `.sbfres` 打开）：`wall=47.59–60.14 ms`, `log=0.06–0.14`, `swp=0.18–0.44`, `sAcq/sFnc/sWAv/sPW=0.00`, `post=0.01–0.02`, **`tCpu=25.46–33.22 ms` (`cpCpu=24.93–32.95 ms`, `≈5.3–6.3 µs/draw`)**。
- **核心结论**：
  1. `swp / sAcq / sFnc / sWAv / sPW / log / post` 全程 **`0.00–0.44 ms`**，**彻底排除 GPU / swapchain / 日志写入阻塞**；
  2. 冷 360° 慢帧中 `LatteThread` 纯在核 CPU 时间（`cpCpu`）由 **`16–19 ms/f` 飙升至 `25–33 ms/f`**（叠加 `wall - tCpu` 从 `13.9 ms` 升至 `20.6–34.7 ms` 的调度/PPC 等待），每 draw 开销从 **`4.2 µs`** 升至 **`5.3–6.3 µs`**（`+30–50%`）。
  3. **下一步明确方向**：停止内存/热池微调（`CHUNKALLOC=0`, `STAGINGALLOC` 运行期 `0`），专项剖析并压低 `LatteThread` **per-draw CPU 热路径**（目标省 `0.5–1.0 µs/draw` ≈ **`3–6 ms/f`**，对稳态与冷 360° 同步生效）。

## 45. `cpprof=1` 拆解（`ag_p35`）+ `WyDiagMarkDrawDS` 快速短路（`ag_p36`）

- **`ag_p35`（`cpprof=1` 零改码拆解）**：
  - 稳态 `#32`（`dc=4187`, `tot=25.82 ms/f`）：`other=6.08`, `cont=4.21`, `setRP=3.18`, `beg=2.67`, `vkDrw=2.21`, `buf=1.92`, `desc=1.42`, `idx=1.16`, `unif=1.05`, `pipe=0.81`；
  - 冷 360° 峰值 `#55`（`dc=5340`, `tot=33.38 ms/f`）：`other=7.86`, `cont=6.00`, `setRP=3.95`, `beg=3.29`, `vkDrw=2.89`, `buf=2.48`, `desc=1.76`, `idx=1.41`, `unif=1.28`, `pipe=1.10`。
- **通用修复**：[VulkanRendererCore.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp) 中 `WyDiagMarkDrawDS()` 每 draw 被调用 `3` 次（`5,340 × 3 = 16,020` 次/帧），原实现在 `LatteTexture_WyDiagEnabled()` 与 `WyRsDiag::StatEnabled()` 均关闭时仍无条件遍历 `ds->list_referencedViews` 并逐个调用两项诊断函数（约 `130–260` 万次/秒无效迭代）。已在入口增加 `if (!l_texDiag && !l_rsStat) [[likely]] return;` 快速短路，零渲染语义变化。
- **`ag_p36` 纯默认路径实测**（`kpad 25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, `b1prof=0`, `cpprof=0`, `compthreads=2` 默认, 系统 Mali 驱动, 精确右摇杆两圈真实 360°）：
  - **较 `ag_p29` 基线全面提升（纯默认路径历史最佳）**：
    - 首圈冷 360° 前半 `4500..4799`：**`25.76 → 27.63 FPS`**（`38.82 → 36.19 ms/f`，**`+1.87 FPS / -2.63 ms/f`**）；
    - 首圈冷 360° 后半 `4800..5099`：**`24.50 → 26.29 FPS`**（`40.82 → 38.04 ms/f`，**`+1.79 FPS / -2.78 ms/f`**）；
    - `R17M5` `renderCpuMs/f`：稳态 `18.22 → 17.82–17.88 ms/f`，`bucket 16` `19.60 → 19.22 ms/f`（`wall 39.32 → 36.85 ms/f`），`bucket 17` `22.55 → 22.08 ms/f`（`wall 38.08 → 36.90 ms/f`）；
    - 稳态 `3300..3599`（`30.01 FPS`）与 `3900..4199`（`30.06 FPS`）**均 `0` 段 >100 ms**；
    - 进程 CPU **`333% → 285%`（`35.6% < 90%`，降 `48%` 单核！）**，整机 **`57.4% < 90%`**（后台 `media.module=88.8%` 仍活跃）；
    - GPU **`20.07–21.62 ms/f`（`56.2%–62.8% < 90%`）**，`ident=OK`；`[CHUNKALLOC]=0`、`[STAGINGALLOC]=4`（运行期 0）、`lowMem=0`、`over=0`、`trimDel=0`（`fr=5400` `texUsed=2888/3290 MB`, `ded=1246 MB`）；
    - 6 张截图 `ag_p36_rot_0..5.png`（`4.31–5.83 MB`）均为完整 TV 视图，采样核对 `rot_0/2/4` 全部干净正常。
- **诚实未达标项**：首圈冷 360° 前/后半分别为 `27.63 / 26.29 FPS`（距离 `≥28 FPS` 仅差 **`0.37 / 1.71 FPS`**），仍有 `>100 ms` 突发；后续可继续拆解 `WYCPPROF` 剩余大头 **`other`（`6.08–7.86 ms/f`）** 与 **`cont` / `setRP` / `beg`**。

## 46. `draw_setRenderPass` 快速路径与 `RecordColorAttachmentWrite` 诊断短路（`ag_p37`）

- **改动**：[VulkanRendererCore.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp)
  1. `draw_setRenderPass()` 快速路径将 `IsR17WgProfEnabled()`、`IsR17RecEnabled()`、`WyR17Probes::M3Mode()` 提到 8 槽 MRT 循环外，默认全关时跳过 `LatteSHRC_GetActivePixelShader()` / `R17WgNoteWrite` / `R17RecRecordWrite` / `GetCurrentCommandBufferId`；
  2. `RecordColorAttachmentWrite()` 内对 `IntervalTracker::OnWrite` 增加 `[[unlikely]]` 守卫，并对 `tex->depth <= 1 || s_snapshots.empty()` 快速短路，避免无数组快照时扫描 `s_snapshots`。
- **`ag_p37` 纯默认路径实测**（`kpad 25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, `b1prof=0`, `cpprof=0`, `compthreads=2` 默认, 系统 Mali 驱动, 精确右摇杆两圈真实 360°）：
  - **第一优先：6/6 截图全部核对干净**：`ag_p37_rot_0..5.png`（含 `rot_3`）全部干净正常，零色块、零破面、零异常几何、零灰影。
  - **缓存第二圈 360° 严格达标**：`5100..5475`（376 帧 / 12.5s）**`29.96 / 29.85 FPS`、`0` 段 >100 ms**（`max=48–50 ms`）；纯稳态 `3600..3899`：**`30.02 FPS`、`0` 段 >100 ms**。
  - **`R17M5` `bucket 17`**：`renderCpuMs/f` 降至 **`21.94 ms/f`**（vs `ag_p33` `22.74` / `ag_p29` `22.55`），`wallMs/f=36.27 ms/f`（vs `38.62` / `38.08`）。
  - **GPU / CPU / 内存安全**：`R17TS` `20.39–21.36 ms/f`（**`48.2%–63.3% < 90%`**）、`ident=OK`；进程 CPU **`329%–351%/800%`（`41.1%–43.9% < 90%`）**、整机 **`63.4%–66.3% < 90%`**（后台 `media.module=85.1%–88.8%` 仍活跃）；`[CHUNKALLOC]=0`、`[STAGINGALLOC]=4`（运行期 0）、`lowMem=0`、`over=0`、`trimDel=0`（`fr=5400` `texUsed=2890/3264 MB`, `ded=1246 MB`）。
  - **诚实未达标项**：首圈冷 360°（`4500..5099`）为 **`27.20 / 25.48 FPS`**，仍有 `>100 ms` 突发，尚未满足严格 `≥28 FPS / ≤100 ms` 口径。

## 47. 异步编译器小核隔离 `PinCurrentThreadToLittleCores()`（`ag_p38`）

- **硬件事实（天玑 9400+ / `turner`）**：`cpu0..3` 为 `4×A720 (cap=481–502, 2.40GHz)`，`cpu4..6` 为 `3×X4 (cap=871, 3.30GHz)`，`cpu7` 为 `1×X925 (cap=1024, 3.73GHz)`。此前 `OE368` 将 PPC Core 0/1/2 + `LatteThread` 钉在大核簇 `cpu4..7`，但 `compilePl` / `vkShaderComp` 未设亲和性，冷 360° 爆发期仍抢占大核并驱逐 L1/L2。
- **通用修复**：
  1. [HostCpuAffinity.h](file:///c:/Users/lvron/Desktop/AndWellU/src/util/helpers/HostCpuAffinity.h) 新增 `WyHostAffinity::PinCurrentThreadToLittleCores()`（复用 sysfs `cpu_capacity` / `cpuinfo_max_freq` 自动发现，均质 CPU 自动空操作，`debug.andwellu.comppin=0` 可关）；
  2. [VulkanPipelineCompiler.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.cpp) 与 [RendererShaderVk.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.cpp) 在工作线程入口调用，将 4 个后台编译线程隔离至小核簇 `mask=0xf`（`cpu0..3`）。
- **`ag_p38` 纯默认路径实测**（`kpad 25079RPDCC`，原生 720p `renderscale=1.0`, `rsfilter=0`, `b1prof=0`, `cpprof=0`, `compthreads=2`, `comppin=ON` 默认, 系统 Mali 驱动）：
  - **亲和性确认**：`comppin little cpus=8 nLittle=4 useCap=1 mask=f rc=0`（4/4 成功）；`OE368` `slot=-1 mask=f0`、`core 0/1/2 -> cpu 6/7/5 rc=0`。
  - **稳态 1,200 连续帧（40 秒）严格零突发**：`3300..4499` 四段依次 **`30.00 / 30.02 / 29.98 / 29.93 FPS`**，**全部 `0` 段 >100 ms**（`max=47–89 ms`，后台 `media.module=88.8%` 活跃下仍完全稳住！）。
  - **首圈冷 360° 历史最佳**：前半 `4500..4799` **`28.00 FPS`（`35.71 ms/f`）**（纯默认路径**首次达到 `≥28.00 FPS`**，较 `ag_p29` `25.76 FPS` 提升 **`+2.24 FPS / -3.11 ms/f`**）；后半 `4800..5099` **`26.15 FPS`（`38.24 ms/f`）**（较 `ag_p29` `+1.65 FPS / -2.58 ms/f`）。
  - **`R17M5`**：`bucket 15` **`34.37 ms/f`**，`bucket 16` **`37.00 ms/f`** (`cpu=19.30`)，`bucket 17` **`36.04 ms/f`** (**`cpu=21.82 ms/f`**，历史最低！)。
  - **缓存第二圈 360°**：`5100..5399` `29.95 FPS`（1 段 `118 ms`），`5400..5484` **`30.10 FPS`（`0` 段 >100 ms，`max=42 ms`）**。
  - **GPU / CPU / 内存 / 画面**：GPU **`20.57–21.67 ms/f`（`52.0%–63.8% < 90%`）**，`ident=OK`；进程 CPU **`340%–359%/800%`（`42.5%–44.9% < 90%`）**、整机 **`59.8%–62.5% < 90%`**；`[CHUNKALLOC]=0`、`[STAGINGALLOC]=4`（运行期 0）、`lowMem=0`、`over=0`、`trimDel=0`（`fr=5400` `texUsed=2889/3262 MB`, `ded=1246 MB`）；`ag_p38_rot_0..5.png` 全部 6 张逐张核对（`0/1/2/4/5` 干净正常，`rot_3` 同 `ag_p30/p32/p33` 为老人近距离镜头淡出，无渲染错误色块/异常几何）。
  - **诚实未达标项**：首圈冷 360° 后半（`4800..5099`）仍为 `26.15 FPS` 且前后半存在 `>100 ms` 突发，尚未满足全场景严格 `≤100 ms` 突发口径。
    - bucket 13（首圈）：`wallMs/f=34.86 ms/f`（`28.69 FPS`）、`totalGpu=22.24 ms/f`、`fenceWait=0.00`；
    - bucket 14（二圈）：`wallMs/f=33.70 ms/f`（`29.67 FPS`）、`totalGpu=21.38 ms/f`、`fenceWait=0.04`；
    - bucket 15（稳态保持）：`wallMs/f=33.93 ms/f`（`29.47 FPS`）、`totalGpu=20.94 ms/f`、`fenceWait=0.00`；
    - bucket 16（稳态保持）：**`wallMs/f=33.38 ms/f`（`29.96 FPS`）**、`totalGpu=20.77 ms/f`、`fenceWait=0.00`；
    - bucket 17（三圈）：`wallMs/f=34.72 ms/f`（`28.80 FPS`）、`totalGpu=22.34 ms/f`、`fenceWait=0.00`。
  - **CPU / GPU / 画面 / 安全**：进程 CPU **`285% / 800%`（`35.6%`，<90%）**，整机 **`56.0%`（<90%）**，GPU **`61.2%–71.0%`（<90%）**；`ag_p27_rot_0..5.png` **6/6 全部干净正常**（overlay `27.28–29.71 FPS`）；`bcZ=0`、`bcY=0`。
  - **严格 `≤100ms / ≥28 FPS` 逐帧审计**：1870 帧内仍有 `16` 段 >100ms 突发（首圈冷载 `120–292 ms`；另在稳态 `fr=4467` 与三圈 `fr=5058` 出现 `735 ms` / `1102 ms` 下降，同期 `top` 显示 `Mem free=146MB`、`[kdamond.0]` 与 `com.android.providers.media.module=81.4%` 后台活动活跃，非本模拟器缓存裁剪或块分配引发）。严格口径尚未完全通过。

## 48. `LatteThread` 独占第 4 大核（`slot=3 → cpu4`）A/B 负结果回退（`ag_p39`）

- **实验**：将 `LatteThread` 由 `slot=-1`（`mask=0xf0`, `cpu4..7`）改为 `slot=3`（`mask=0x10`, `cpu4` X4 3.30GHz）+ `setpriority(PRIO_PROCESS, 0, -4)`。
- **`ag_p39` 实测（vs `ag_p38` `slot=-1`）— 明确退化，已回退 `slot=-1`（保留 `nice -4`）**：
  - 稳态 `renderCpuMs/f`：`17.85–18.13 → 20.08–20.35 ms/f`（**`+2.2 ms/f` 退化**）；
  - 冷 360° `bucket 17` `renderCpuMs/f`：`21.82 → 24.50 ms/f`（**`+2.68 ms/f` 退化**）；
  - 首圈冷 360° 前半 `4500..4799`：`28.00 → 27.01 FPS`（**`-0.99 FPS`**）；
  - 稳态 `3300..4499`：`0/0/0/0 → 1/1/0/1` 段 >100 ms；缓存第二圈 `5100..5399`：`29.95 → 29.58 FPS`。
  - （注：`ag_p39_rot_4.png` 为 `1.22 MB`，核对系镜头紧贴岩壁背面。）
- **原因**：天玑 9400+（`1×X925 @ 3.73GHz + 3×X4 @ 3.30GHz`）上，`LatteThread` 钉死在 `cpu4`（X4）后**失去了突发上到超大核 `cpu7`（X925）的能力**，导致 `renderCpuMs/f` 大幅退化。
- **保留方案**：[LatteThread.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteThread.cpp) 回退为 `PinCurrentThreadToBigCores(-1)`（保留大核+超大核完整访问），仅保留 `setpriority(PRIO_PROCESS, 0, -4)`。

## 49. `ag_p40` 核验回退 & ARM64 NEON `BC1–BC5` 解码 + 宏块偏移表预计算（`ag_p41`）

- **`ag_p40` 核验 `ee7c1100`**（`LatteThread` `mask=4-7`, `nice -4`）：
  - `ag_p40_rot_0..5.png` 6/6 干净正常（`rot_3` 再次确认系老人灯笼/手臂近距遮挡）。
  - 稳态 `renderCpuMs/f` 从 `ag_p39` 的 `20.08–20.35 ms/f` 恢复至 `18.04–18.14 ms/f`；`3600..4199` 连续 600 帧 `30.01 / 30.06 FPS`、`0` 段 `>100 ms`；冷 360° `bucket 15/16/17` 均值 `37.09 ms/f`（`26.96 FPS`），`4200..5099` 为 `26.61 / 27.20 / 26.76 FPS`（`8/14/14` 段 `>100 ms`）。
- **通用优化**（[LatteTextureLoader.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.h)，`#if defined(__aarch64__) && defined(__ARM_NEON)`）：
  - 新增 `wyDecodeBCAlpha16_NEON()`（单次 `vqtbl1q_u8` 查表并行解出整个 4×4 块 16 个 3-bit alpha/red 索引）与 `wyDecodeBCColorRow_NEON()`（单次 `vqtbl1q_u8` 并行解出 4 个 RGBA 像素）。
  - 为 `BC1_To_RGBA8`、`BC3_To_RGBA8`、`BC4_To_R8`、`BC4_SNORM_To_R8`、`BC5_To_RG8` 接入 NEON 向量解码与 `vst1q_u32` / `vst1q_lane_u32` / `vst1q_lane_u64` 行写回（与标量路径 100% 比特等价）。
  - `wyForEachBCBlock` 预计算 64 项宏块 `elemOffTbl[]`，消除内层循环每块重复移位/掩码/乘法。
- **`ag_p41` 实测（vs `ag_p40`，纯默认路径 + `fpstrace=1`/`r17m5=1`/`r17ts=1`，`media.module=85.7%` 活跃）**：
  - **冷 1 圈 360°**：`R17M5` 冷桶 `14/15/16/17` = `35.39 / 36.45 / 36.15 / 35.44 ms/f`（均值 **`35.86 ms/f` / `27.89 FPS`**，较 `ag_p40` `37.09 ms/f` 提升 **`+0.93 FPS / -1.23 ms/f`**）；`4800..5099` 达 **`28.77 FPS`（`34.76 ms/f`，仅 `1` 段 `>100 ms`）**。
  - **稳态**：`3300..3899` `30.02 / 30.05 FPS`、`0 / 0` 段 `>100 ms`（`max=46 ms`）。
  - **缓存第 2 圈**：`29.82 / 29.89 FPS`（`3` / `1` 段短 `3f/118–122 ms` 抖动）。
  - **GPU / CPU / 内存 / 画面**：GPU `20.04–20.71 ms/f`（`52.1%–64.3% < 90%`）、`ident=OK`、`fenceWait=0.00`；进程 CPU **`346%/800%`（`43.3% < 90%`）**（较 `ag_p40` `425%` 明显下降），整机 `49.3% < 90%`；`lowMem=0`、`aggressive=0`、`CHUNKALLOC=0`、`STAGINGALLOC=4`（运行期 0）；`ag_p41_rot_0..5.png` **6/6 全部干净正常**（连带异步编译 OSD `23–32 async` 时仍达 `26.70–29.78 FPS`）。
- **诚实未达标项**：冷 360° 前段（`4200..4799`）仍为 `27.20–27.37 FPS` 且存在 `>100 ms` 突发，尚未满足全场景严格 `≤100 ms / ≥28 FPS` 抖动口径。

## 50. `vtxlazyrec=1` 负结果排查（`ag_p42–p44`）& 4 路 `s_texUnitL1` 缓存（`ag_p45`）

- **`ag_p42_cpprof`**（`d743803b` 上 `cpprof=1`/`b1prof=1`）：
  - NEON BC1–BC5 后旋转期 `f=3270`（82 张/707 sl）`dec=14.70 ms`、`f=3450`（82 张/592 sl）`dec=6.62 ms`。
  - 主要每帧可消除 CPU 项：`tryRec=1.07–1.12 ms/f`（`lk=0.32, cm=0.59, miss=2386, c=0, m=1048, KB=3027`）与 `LatteTexture_updateTextures()` 的 `l1Miss=51,180/30f`（~1,706 次/帧）。
- **`ag_p43_lazycheck` & `ag_p44`（`vtxlazyrec=1` 安全核验与 A/B 负结果）**：
  - `ag_p43_lazycheck`（`vtxlazyrec=1` + `snapcmpdiag=1`）：**`unsafe=0`**（所有不一致均为 `watchClean=0 memcmpClean=1` 保守回退），截图干净（`29.84 FPS`）。
  - `ag_p44`（`vtxlazyrec=1`, `snapcmpdiag=0` vs `ag_p41` `vtxlazyrec=0`）：画面 6/6 干净，但**性能明确退化**——冷 360° `R17M5` 均值从 `35.86 ms/f` 升至 **`37.26 ms/f`（`+1.40 ms/f`）**，`4200..5099` 降至 `27.08 / 26.99 / 25.84 FPS`，进程 CPU `346% → 400%`（内核 `sys` 由 `121% → 156%`，`mprotect`/缺页中断系统调用开销高于省下的 `memcmp`）。**结论：保持 `vtxlazyrec=0` 默认关闭。**
- **通用优化**（[LatteTextureLegacy.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLegacy.cpp)）：
  - 将每纹理单元 `s_texUnitL1` 注册表-视图缓存从 **1 路** 升级为 **4 路组相联**（轮询替换，零系统调用，保持完全一致的 `lookupGen` 失效与 6 字精确比对）。
- **`ag_p45` 实测（纯默认路径 `rsfilter=0, renderscale=1.0, vtxlazyrec=0`，`media.module=88.8%` 活跃）**：
  - **进程 CPU**：从 `ag_p41` `346%/800%`（`43.3%`）进一步降至 **`318%/800%`（`39.8%`）**（整机 `63.4% < 90%`）。
  - **稳态**：`3300..4199` **`29.98 / 30.04 / 29.97 FPS`**（`0/1/1` 段 `3f/119–125 ms`）。
  - **缓存第 2 圈**：`5100..5399` **`29.98 FPS`（`max=44 ms`，仅 `1` 段 `3f/117 ms`）**，`5400..5699` `29.78 FPS`（`2` 段 `3f/125–136 ms`）。
  - **冷 1 圈 360°**：`R17M5` `bucket 15/16/17` 为 `37.97 / 37.57 / 36.09 ms/f`（均值 `37.21 ms/f`），`4200..5099` 为 `27.21 / 27.12 / 25.97 FPS`（本期 `media.module=88.8%` 与 `sys=137%` 较 `ag_p41` 更忙）。
  - **GPU / 内存 / 画面**：GPU `20.36–21.12 ms/f`（`58.9%–63.9% < 90%`）、`ident=OK`、`fenceWait=0.00`；`AndWellUTexCache` `fr=3900→5400` `texUsed=2150→2847MB / budget 3310–3345MB`、`ded=1224MB` 恒定、`lowMem=0`、`aggressive=0`、`over=0`、`trimDel=0`、`pendingRb=0`、`texrb=0`；`ag_p45_rot_0..5.png` **6/6 干净正常**（`rot_3` 再次确认系老人灯笼近距遮挡）。
- **诚实未达标项**：冷 1 圈 360° 与缓存圈偶发 `3f/117–136 ms` 短抖动仍未完全归零，全场景严格 `≤100 ms / ≥28 FPS` 尚未达标。

## 51. `WyRecShard` 无锁 `minKey/maxKey` 淘汰 + 默认路径跳过 `snapshot.watch` 拷贝（`ag_p46`）

- **通用优化**（[WyAttribSnapshotCache.inl](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/WyAttribSnapshotCache.inl)）：
  - 在 `LatteBufferCache_WyTryRecordedSnapshot()` 进入 `shard.lock` 前，复用已有原子 `minKey`/`maxKey`（`syncBoundsLocked()` 改 `memory_order_release`，查询改 `memory_order_acquire`）无锁淘汰越界/空分片 `miss`（占 `tryRec` ~69%）。
  - 锁内先核验元数据再拷贝字段；`vtxlazyrec=0` 默认路径跳过 `snapshot.watch` 的 `std::shared_ptr` 拷贝与原子引用计数。
- **`ag_p46` 实测（vs `ag_p45`，纯默认路径 `rsfilter=0, renderscale=1.0, vtxlazyrec=0`，运行期 `media.module=85.1%` 仍活跃）**：
  - **稳态**：`3600..4199` **`29.91 / 30.06 FPS`，`0 / 0` 段 `>100 ms`**（`max=44–50 ms`）；`R17M5` `renderCpuMs/f=17.93–18.07 ms/f`。
  - **冷 1 圈 360°**：`4200..4499` **`28.05 FPS`（`35.66 ms/f`，`8` 段 `>100 ms`）**（较 `ag_p45` `27.21 FPS / 14 段` 提升 **`+0.84 FPS`**）；`R17M5` `bucket 15/16/17` 为 `36.60 / 38.22 / 35.94 ms/f`（均值 **`36.92 ms/f`**，优于 `ag_p45` `37.21 ms/f`）。
  - **缓存第 2 圈**：`5100..5399` **`29.97 FPS`**（`1` 段 `3f/118 ms`），`5400..5699` `29.78 FPS`（`2` 段 `3f/119–128 ms`）。
  - **GPU / CPU / 内存 / 画面**：GPU `20.29–21.25 ms/f`（`57.1%–64.4% < 90%`）、`ident=OK`、`fenceWait=0.00`；进程 CPU `411%/800%`（`51.4% < 90%`）、整机 `71.8% < 90%`；`AndWellUTexCache` `fr=3900→5400` `texUsed=2156→2823MB / budget 3274–3324MB`、`ded=1224MB` 恒定、`lowMem=0`、`aggressive=0`、`over=0`、`trimDel=0`；`ag_p46_rot_0..5.png` **6/6 全部干净正常**。
- **诚实未达标项与剩余差距**：冷 1 圈 360° 中后段（`4500..5099`）仍为 `26.28–26.77 FPS` 且存在 `>100 ms` 突发，缓存第 2 圈仍偶发 `3f/118–128 ms` 短抖动；全场景严格 `≤100 ms / ≥28 FPS` 口径尚未达成。

## 52. `wyMirrorMaxRange` 缓存 + `draw_setRenderPass` `__builtin_ctz` MRT 循环（`ag_p47`）

- **通用优化**（[VulkanRenderer.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h)、[VulkanRendererCore.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp)）：
  - 在 `VkDescriptorSetInfo` 预缓存 `wyMirrorMaxRange`，消除 `draw_prepareDynamicOffsetsForDescriptorSet()` 每次 VS/PS 调用对 `wyMirrorUniformBindings` 的重复线性扫描。
  - 将 `draw_setRenderPass()` 快速路径中的 8 槽 MRT 写记录循环改为基于 `__builtin_ctz` 的活跃位迭代，仅访问实际写入的附件槽。
- **`ag_p47` 实测（vs `ag_p46`，纯默认路径 `rsfilter=0, renderscale=1.0, vtxlazyrec=0`，`media.module=79.3%` 活跃）**：
  - **稳态 `renderCpuMs/f`**：**`17.78 / 17.72 ms/f`（历史最低）**；`3300..3899` 为 **`30.01 / 30.01 FPS`**（`1/0` 段 `>100 ms`）。
  - **冷 1 圈 360°**：`R17M5` `bucket 15/16/17` 为 **`35.41 / 37.50 / 34.70 ms/f`**（均值 **`35.87 ms/f` / `27.88 FPS`**，较 `ag_p46` `36.92 ms/f` 降 **`-1.05 ms/f`**）；`4200..4499` **`28.22 FPS`**；`4800..5099` **`29.25 FPS`（仅 `1` 段 `>100 ms`，历史最佳）**；`4500..4799` 仍为 `26.32 FPS`（`12` 段 `>100 ms`）。
  - **缓存第 2 圈**：`5100..5399` **`29.91 FPS`**（`1` 段 `4f/161 ms`），`5400..5699` `29.19 FPS`（`2` 段 `3f/117–139 ms`）。
  - **GPU / CPU / 内存 / 画面**：GPU `20.31–21.31 ms/f`（`59.3%–63.1% < 90%`）、`ident=OK`、`fenceWait=0.00`；进程 CPU **`358%/800%`（`44.8% < 90%`）**（较 `ag_p46` `411%` 下降），整机 `62.0% < 90%`；`AndWellUTexCache` `fr=3900→5400` `texUsed=2155→2888MB / budget 3229–3273MB`、`lowMem=0`、`aggressive=0`、`over=0`、`trimDel=0`；`ag_p47_rot_0..5.png` **6/6 全部干净正常且实时 OSD 全部 `≥28.06 FPS`（`28.06–30.03 FPS`，含 `4–35 async` 异步编译时段）**。
- **诚实未达标项与剩余差距**：冷 1 圈 360° 峰值窗口（`4500..4799`）仍为 `26.32 FPS` 且存在 `>100 ms` 突发，缓存第 2 圈仍偶发 `3f–4f/117–161 ms` 短抖动；全场景严格 `≤100 ms / ≥28 FPS` 口径尚未达成。

## 53. `e9ca270e` 纯默认复测核验（`ag_p48`）

- **目的**：无改码复跑 `e9ca270e` 两圈 360°（启动前 `media.module` 空闲、`idle=381%`），核验 `ag_p47` 稳态与缓存圈 `4f/161 ms` 是否为回退。
- **`ag_p48` 实测（纯默认 `rsfilter=0, renderscale=1.0, vtxlazyrec=0`；运行期 `media.module` 回升至 `85.1%` / `66.6%`）**：
  - **缓存第 2 圈 `5100..5699`（连续 600 帧 / 20s）**：**`29.95 / 29.92 FPS`，`0 / 0` 段 `>100 ms`**（`max=56/49 ms`）——**彻底排除 `e9ca270e` 缓存圈回退**。
  - **稳态 `3600..3899`**：**`30.01 FPS`，`0` 段 `>100 ms`**（`max=43 ms`），`R17M5` `renderCpuMs/f=17.76 / 17.92 ms/f`；`3300..3599` 为 `29.83 FPS`（`2` 段 `3f–5f/118–192 ms`），`3900..4199` 为 `30.06 FPS`（`1` 段 `3f/110 ms`）。
  - **冷 1 圈 360°**：`4500..4799` 从 `ag_p47` 的 `26.32 FPS` 回升至 **`28.17 FPS`**（`35.49 ms/f`）；`4200..4499` `27.83 FPS`、`4800..5099` `26.93 FPS`（`11/12/9` 段 `>100 ms`，最长 `fr=4869` `38f/1801 ms`）；`R17M5` `bucket 15/16/17` 为 **`35.93 / 37.57 / 34.54 ms/f`（均值 `36.01 ms/f` / `27.77 FPS`）**。
  - **GPU / CPU / 内存 / 画面**：GPU `20.58–21.89 ms/f`（`56.9%–66.2% < 90%`）、`ident=OK`、`fenceWait=0.00`；进程 CPU `396%`（`49.5%`）/ `348%`（`43.5%`）均 `<90%`；`AndWellUTexCache` `fr=3000→5700` `texUsed=823→3005MB / budget 3319–3603MB`、`lowMem=0`、`aggressive=0`、`over=0`、`trimDel=0`、`pendingRb=0`、`texrb=0`；`ag_p48_rot_0..5.png` **6/6 全部干净正常**（OSD `26.91–29.82 FPS`）。
- **结论**：`e9ca270e` 无任何回退，稳态与缓存圈已达标（缓存圈连续 600 帧零 `>100 ms` 抖动）；唯一未达标项仍为冷 1 圈 360° 首次流式加载期 `>100 ms` 突发（需后台异步纹理流式解码等架构级改动才能彻底消除）。

## 54. `de7766d2` 长跑（`fr=7604`）纹理 plateau / 自然回收与低内存安全验证（`ag_p49_long`）

- **测试条件**：kpad `25079RPDCC` 纯默认路径（`rsfilter=0`, `renderscale=1.0`, `vtxlazyrec=0`），**3 圈 360° + 60 秒长稳态**，连续运行至 **`fr=7604`**（启动前 `media.module` 空闲、`idle=441%`）。
- **纹理缓存 plateau 与自然回收（关键验证 PASS）**：
  - `fr=6300` 达峰值：`textures=2540`, `texUsed=3161MB (ded=1268+heap=1893) / budget=3283MB`, `lowMem=0`, `over=0`；
  - `fr=6600→7500` 经普通 LRU 回收（`deleted=15, 61, 55, 36`）**自动回落至 `texUsed=2492MB (ded=688+heap=1803) / budget=3151MB`**（`ded` 下降 `-580MB`！）；
  - 全程 **`lowMem=0`、`aggressive=0`、`over=0`、`trimDel=0`、`pendingRb=0`、`texrb=0`**；**Swap 恒定 `1201MB`**（零交换增长）。
- **帧率与抖动审计**：
  - **稳态 `3600..3899`**：`29.87 FPS`（`0` 段 `>100 ms`, `max=47 ms`）；
  - **长跑稳态 `6000..6599`（连续 600 帧）**：**`30.01 / 30.00 FPS`，`0 / 0` 段 `>100 ms`**（`max=48/42 ms`）；
  - **回收期 `6600..7499`**：`29.71 / 29.47 / 29.71 FPS`（偶发 `2/5/2` 段 `2f–5f / 103–208 ms`）；
  - **冷 1 圈 `4200..5099`**：`27.11 / 25.93 / 28.55 FPS`（`13/12/4` 段 `>100 ms`；启动后 `media.module` 仍一度升至 `92.5%`）。
- **GPU / CPU / 画面**：
  - `ag_p49_final.png`（`fr=7600+`）：**`30.10 FPS`，GPU `61.9% (20.57 ms/f)`**，进程 CPU **`274%/800%`（`34.3% < 90%`）**，整机 `49.1%`（`idle=407%`）；
  - `ag_p49_rot_0..5.png` + `ag_p49_final.png`：**7/7 全部干净正常**（OSD `26.29–30.10 FPS`，无色块/异常几何）。
- **诚实未达标项**：仅冷 1 圈 360° 首次 `.Tex1.sbfres` 流式加载期与回收期偶发 `>100 ms` 突发尚未归零，全场景严格 `≤100 ms / ≥28 FPS` 仍未完全达成。

## 55. `LatteTC_CleanupUnusedTextures` `/proc/meminfo` 15 帧缓存 + 普通模式删除平滑限流（`ag_p50_long`）

- **通用优化**（[LatteTextureCache.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureCache.cpp)）：
  - 缓存 `WyTextureCacheLowMemory()` 结果每 15 帧刷新一次（`aggressive` 模式仍每帧刷新），消除普通模式下每帧打开/解析 `/proc/meminfo` 的系统调用；
  - 将普通模式单帧回收上限由 `maxDelete=10`（无时间片）收紧为 **`maxDelete=2` + `2 ms` 时间片保护**，平滑大批量纹理 `vkDestroyImage`/`vkFreeMemory` 释放。
- **`ag_p50_long` 实测（纯默认 `rsfilter=0, renderscale=1.0, vtxlazyrec=0`，3 圈 360° + 65 秒长稳态至 `fr=7714`，拉取日志后再拍终态截图）**：
  - **连续 1,500 帧零抖动（`5100..6599`，50 秒）**：**`30.01 / 30.01 / 29.91 / 30.07 / 30.05 FPS`，`0 / 0 / 0 / 0 / 0` 段 `>100 ms`**（`max=43–52 ms`）！
  - **自然回收期 `6600..7499`**：`deleted=72/32/37`，`texUsed=3171→2508MB`（`ded=1268→688MB`, `-580MB`），帧率 **`29.42 / 29.79 / 29.69 FPS`**（`3/1/4` 段 `>100 ms`，其中 `6900..7199` 仅 `1` 段 `3f/119 ms`）；
  - **终态 `7500..7714`（排除 `screencap` 干扰）**：由 `ag_p49_long` 的 `26.32 FPS` 回升至 **`28.98 FPS`**，证实 `ag_p49` `fr=7540–7577` 掉速系收尾 `screencap`/`top` 干扰；
  - **冷 1 圈 `4200..5099`**：`27.45 / 27.33 / 26.80 FPS`（`12/13/8` 段 `>100 ms`；`media.module` 运行期一度占 `82.1%`）；
  - **GPU / CPU / 内存 / 画面**：GPU `21.11–21.77 ms/f`（`56.9%–64.0% < 90%`）、`ident=OK`、`fenceWait=0.00`；`top_after` 进程 CPU **`259%/800%`（`32.4% < 90%`，历史最低）**、整机 `44.5%`（`idle=444%`）；`lowMem=0`、`aggressive=0`、`over=0`、`trimDel=0`、Swap 恒定 `1197MB`；`ag_p50_rot_0..5.png` + `ag_p50_final.png` **7/7 全部干净正常**（OSD `27.25–29.87 FPS`）。
- **诚实未达标项**：冷 1 圈 360° 首次 `.Tex1.sbfres` 流式加载期与回收期仍存在 `>100 ms` 突发，全场景严格 `≤100 ms / ≥28 FPS` 仍未达成。

## 56. `WyBcParPool` 大纹理（`≥512×512`）宏块行工作窃取并行解码（`ag_p51`）

- **前提核验**：`ag_p50_long` 在冷圈 `fr=4800..5400` 期间 `deleted=0`，证实 `fr=4919` 长慢帧段与 `maxDelete=2` 平滑回收无关（系流式 `.Tex1.sbfres` + `media.module=82.1%` 所致）。
- **通用优化**（[LatteTextureLoader.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.h)）：
  - 新增 `WyBcParPool`（2 个常驻工作线程 + `LatteThread` 自身协作，按 `yt += 8` 宏块行 `fetch_add` 工作窃取，输出行完全互不重叠，比特等价；退出时 `join` 清理）。
  - 仅在 `blkW * blkH >= 16384 && blkH >= 64`（`≥512×512`）时启用，完全避免小纹理/小 mip 的线程唤醒开销；支持 `debug.andwellu.bcpar=0` 关闭、`debug.andwellu.bcparpin=1` 绑小核 A/B。
- **`ag_p51` 实测（`bcpar=1, bcparpin=0`，纯默认 `rsfilter=0, renderscale=1.0, vtxlazyrec=0`，3 圈 360° 至 `fr=6464`）**：
  - **冷 1 圈 `R17M5`**：冷桶 `14/15/16` 为 **`36.42 / 35.53 / 36.68 ms/f`**（均值 **`36.21 ms/f`**，较 `ag_p50_long` 峰值桶 `37.81 ms/f` 降 **`-1.13 ms/f`**）；`4200..4499` `28.44 FPS`、`4500..4799` `27.42 FPS`、`4800..5099` `29.96 FPS`（`1` 段 `3f/123 ms`）；（注：`ag_p51` 旋转起始略早，`3900..4199` 为 `27.03 FPS`）。
  - **稳态 & 长稳态**：`3300..3599` `30.00 FPS`（`0` 段）、`3600..3899` `29.97 FPS`（`1` 段 `3f/122 ms`）、`6000..6464` **`30.06 / 30.06 FPS`，`0 / 0` 段 `>100 ms`**（`max=41–44 ms`）。
  - **GPU / CPU / 内存 / 画面**：GPU `20.61–21.97 ms/f`（`60.0%–66.0% < 90%`）、`ident=OK`、`fenceWait=0.00`；`top_after` 进程 CPU **`255%/800%`（`31.9% < 90%`，历史最低）**、`idle=459%`、`sys=59%`（`top` 稳态期 `media.module=79.3%`）；`lowMem=0`、`aggressive=0`、`over=0`、`trimDel=0`、Swap 恒定 `1197MB`；`ag_p51_rot_0..5.png` + `ag_p51_final.png` **7/7 全部干净正常**（OSD `26.56–30.04 FPS`，含 `2–28 async`）。
- **诚实未达标项**：冷 1 圈 360° 首次流式加载期仍存在 `>100 ms` 突发，全场景严格 `≤100 ms / ≥28 FPS` 仍未达成。

## 57. `WyBcParPool` 编译期默认 ON 长跑验证至 `fr=7943`（`ag_p52_long`）

- **测试条件**：清空 `debug.andwellu.bcpar` 与 `debug.andwellu.bcparpin`（直接验证编译期默认 ON，未依赖任何调试开关），纯默认 `rsfilter=0, renderscale=1.0, vtxlazyrec=0`，3 圈 360° + 75 秒长稳态至 **`fr=7943`**（拉取日志后再拍终态图）。
- **纹理缓存 plateau / 自动回收安全（PASS）**：
  - `fr=6300` 达峰值：`textures=2539`, `texUsed=3155MB (ded=1268+heap=1886) / budget=3272MB`；
  - `fr=6600→7800` 经普通 LRU 回收（`deleted=16/61/52/33/41`）**自动回落至 `texUsed=2464MB (ded=688+heap=1776) / budget=3142MB`（释放 `-691MB`）**；
  - 全程 **`lowMem=0`、`aggressive=0`、`over=0`、`trimDel=0`、`pendingRb=0`、`texrb=0`**，**Swap 恒定 `1181MB`**。
- **帧率与抖动审计**：
  - **稳态 `3300..4199`**：**`29.96 / 29.96 / 30.06 FPS`**（`0/1/0` 段 `>100 ms`，`max=46–49 ms`）；
  - **缓存/长稳态 `5100..6599`**：**`29.90 / 29.80 / 30.08 / 29.96 / 29.97 FPS`**（`0/2/0/2/1` 段 `2f–3f/101–126 ms`）；
  - **回收期 `6600..7499`**：`29.46 / 29.46 / 29.68 FPS`；**无干扰终态 `7500..7943`**：`29.37 / 29.67 FPS`；
  - **冷 1 圈 `4200..5099`**：`26.75 / 26.81 / 26.65 FPS`（`10/10/8` 段 `>100 ms`；`media.module=82.1%`）。
- **GPU / CPU / 画面**：
  - GPU `R17TS`：`20.83–21.20 ms/f`（`54.6%–64.7% < 90%`），`ident=OK`，`fenceWait=0.00`；
  - CPU：稳态 **`317%/800%`（`39.6%`）** → `top_after` **`292%/800%`（`36.5% < 90%`）**；
  - `ag_p52_rot_0..5.png` + `ag_p52_final.png`：**7/7 全部干净正常**（OSD `26.60–29.86 FPS`，无色块/异常几何）。
- **诚实未达标项**：冷 1 圈 360° 首次 `.Tex1.sbfres` 流式加载期与回收期仍存在 `>100 ms` 突发，全场景严格 `≤100 ms / ≥28 FPS` 尚未达成。

## 58. `WyBcParPool` 受控 A/B（`ag_p53_ab`）与默认绑小核 `pinLittle=1`（`ag_p54_long`）

- **受控 A/B `ag_p53_ab`**（同为 1 圈冷旋转、`media.module=81.4% / 85.1%`）：
  - `bcpar=0`（关闭）：冷 `4200..4499` `28.58 FPS`（**`8` 段** `>100 ms`），`R17M5` `bucket 15=35.00 ms/f`；`4500..4799` `29.82 FPS`、`4800..5099` `30.06 FPS`。
  - **`bcpar=1, bcparpin=1`（绑小核 `cpu0..3`）**：冷 `4200..4499` **`29.13 FPS`（仅 `4` 段 `>100 ms`，突发减半）**，`R17M5` `bucket 15=34.22 ms/f`（**`-0.78 ms/f`**）；`4500..4799` **`30.03 FPS`**、`4800..5099` **`29.99 FPS`**。
  - 根因：未绑核的 `WyBcParPool` 工作线程可能被调度至 `cpu4..7` 抢占 `LatteThread`/PPC 大核；绑至小核 `cpu0..3` 后消除大核竞争并保留并行解码收益。
- **收敛默认路径**（[LatteTextureLoader.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.h)）：
  - `WyBcParPool::PinLittle()` 设为**编译期默认 `true`**（`debug.andwellu.bcparpin=0` 可关闭），并新增一次性启动日志：`AndWellU: bcpar enabled=1 workers=2 minBlks=16384 minBlkH=64 pinLittle=1`。
- **`ag_p54_long` 实测（清空 `bcpar`/`bcparpin`，纯默认路径 3 圈 360° + 75 秒至 `fr=7850`）**：
  - **启动日志确认**：`bcpar enabled=1 workers=2 minBlks=16384 minBlkH=64 pinLittle=1`。
  - **纹理缓存 plateau / 自然回收安全（PASS）**：`fr=6300` 峰值 `3164MB (ded=1268+heap=1896) / budget=3278MB` → `fr=6600→7800` 经 LRU（`deleted=75/16/48/28/84`）**自动回落至 `2419MB (ded=688+heap=1730) / budget=3125MB`（`-745MB`）**；全程 `lowMem=0`、`aggressive=0`、`over=0`、`trimDel=0`、Swap 恒定 `1179MB`。
  - **帧率与抖动**：稳态 `3300..3899` **`29.98 / 29.97 FPS`**；长稳态 `5100..6599` **`29.88 / 30.05 / 29.92 / 30.01 / 29.57 FPS`**（`5400..5999` `0/0` 段 `>100 ms`）；冷 1 圈 `R17M5` `15/16/17` 为 `36.81 / 37.01 / 35.64 ms/f`（均值 `36.49 ms/f`），`4800..5099` `29.01 FPS`（`2` 段）；回收期 `6600..7499` `29.70 / 29.53 / 29.16 FPS`；终态 `7500..7850` `29.69 / 29.51 FPS`。
  - **GPU / CPU / 画面**：GPU `54.5%–64.6% < 90%`、`fenceWait=0.00`；`top_after` 进程 CPU **`237%/800%`（`29.6% < 90%`，历史最低）**、整机 `43.0%`（`idle=456%`）；`ag_p54_rot_0..5.png` + `ag_p54_final.png` **7/7 全部干净正常**（OSD `26.76–30.05 FPS`，含 `5–27 async`）。
- **诚实未达标项**：冷 1 圈 360°（`4200..4799`）与回收期仍存在 `>100 ms` 突发（稳态期 `media.module=82.1%` 仍活跃），全场景严格 `≤100 ms / ≥28 FPS` 尚未完全达成。

## 59. `ag_p55_prof` 冷 1 圈 30 帧桶拆解与历史优化收益量化（口径校正）

- **历史优化收益量化确认**（等长稳态窗口 `f=3840..4110`, `n=10` 桶对比 `ag_p42_cpprof`）：
  - **4 路 `s_texUnitL1` 缓存（§50）**：`l1Miss` 稳态均值从 **`51,171 / 30f`（51,122..51,209）降至 `29,336 / 30f`（29,283..29,386，`-42.7%`）**（`f=3180..4200` `n=35` 均值 `29,308 / 30f`；注：此前引用的 `21,850` 为低负载 `f=4290` 桶，已校正）；
  - **`WyRecShard` 无锁 `minKey/maxKey`（§51）**：`tryRec.lk` 从 **`0.33 ms/f` 降至 `0.13 ms/f`（`-61%`）**，`tryRec` 总计从 `1.11 ms/f` 降至 `0.85–0.90 ms/f`。
- **`B1PROF` 口径校正（30 帧累计桶，非单帧）**：
  - **`f=4560` 桶（`f=4531..4560` 合计 30 帧，实测 `1281 ms / 30f = 23.4 FPS`）**：`map=75.83ms(69张)` 折合 **`2.53 ms/f`**（占该桶 `tot=33.05 ms/f` 的 ~7.6%），其中 `[cr=0.69 rel=73.34 alc=0.20 zc=15.84 dec=55.32 up=0.23 sl=706]`，`[STAGINGALLOC]=0`。
  - **`f=4530` 桶（30 帧合计 `1280 ms`）**：`map=29.44ms(57张)` 折合 `0.98 ms/f`、`zc=0.27ms`、`dec=25.85ms`。
  - **启动/加载期卡顿簇**：`f=3090` 桶 `map=336.33ms(466)` `reload=283.43ms(6)` `zc=156.69ms` `dec=415.24ms` `sl=7498`；`f=3150` 桶 `map=245.13ms(69)` `reload=135.71ms(3)` `alc=77.18ms`——与 `ag_p54` `2700..3299`（`23.90/28.32 FPS`）直接对应。
- **冷 1 圈真实主因（分布式 draw 量放大）**：
  - `WYCPPROF #44..#57`（`f=4410..4800`）`tot=26.85–33.05 ms/f` 较稳态 `~25.4 ms/f` 整段抬升 **`+4～+8 ms/f`**，源于该 360° 视角 **`dc1: 1334 → 1548 (+16%)`、`dcC: 2856 → 3744 (+31%)`**，导致各阶段等比例放大（`beg 2.75→4.41`、`cont 4.09→5.71`、`setRP 3.10→3.73`、`vkDrw 2.21→2.81`、`other 5.79→7.24` 其中 `tryRec 0.81→0.95`，其余约 `6.3 ms/f` 待进一步拆解）。
- **备注**：`wallprof=1` 的 `[W]` 逐帧输出依赖 `fpstrace=1`；已在 [LatteTextureLegacy.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLegacy.cpp) 为 `B1PROF` 增加桶内单帧峰值 `max=X.XXms@fYYYYY`。

## 60. `ag_p56_diag` 单帧 `[W]` + `B1PROF max=` 定性冷 1 圈与启动簇根因

- **测试条件**：`9e02f41e` 上运行 `fpstrace=1 + wallprof=1 + b1prof=1 + cpprof=1`，纯默认 `rsfilter=0, renderscale=1.0, bcpar=1, pinLittle=1`，覆盖启动簇至 `f=5045+`。
- **启动/加载期卡顿簇（确认系单帧纹理加载炸弹）**：
  - `f=3090` 桶：`map=336.72ms(469, max=197.94ms@f3073)`、`zc=128.05ms`、`dec=406.24ms`；
  - `f=3180` 桶：`map=307.67ms(67, max=257.18ms@f3156)`、`alc=93.56ms`、`zc=55.00ms`、`dec=242.53ms`。
- **冷 1 圈 360°（定性为“双因素叠加”，GPU/Fence/Swapchain 等待全部为 0）**：
  - **单帧 `map` 尖峰**：`f=4502` `wall=72.06ms`、`cpCpu=55.48ms`、**`map=34.98ms`（占该帧 `cpCpu` 的 63%）**；`f=4426` `wall=58.09ms`、`cpCpu=46.79ms`、`map=12.06ms`；`f=4186` `map=10.62ms`；`f=4303` `map=9.04ms`。
  - **分布式每帧 `cpCpu` 抬升**：`f=4500/4501/4503/4504/4505`（非 `map` 峰值帧）`wall=46.40–60.31ms`、`cpCpu=31.98–45.33ms`（`[W]` 的 `wall` 为帧间隔、`wall - cpCpu` 包含 30FPS 节拍睡眠与空闲时间：稳态 3300..4199 残余 `8.20–8.79ms`，冷圈 4200/4500 残余 `10.11/8.47ms`；尚无直接调度等待证据）；主因是 `cpCpu` 由稳态 `25.1ms` 抬升至冷圈 `31.3ms`（单帧 `32–55ms`）顶穿 `33.3ms` 帧预算。
  - 全程 **`sAcq=0.00ms`、`sFnc=0.00ms`、`sWAv=0.00ms`、`sPW=0.00ms`、`swp=0.20–0.71ms`**——彻底排除 GPU / swapchain / fence 阻塞。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p56_diag_{fpstrace,log,logcat}.txt`。

## 61. 默认路径 `draw_setRenderPass` 自依赖去重 + `s_wyG2BPendingCopies` O(1) 缓存（`ag_p57`）

- **改动**（通用 ARM/Mali CPU 优化，默认 ON，无游戏/psHash 白名单）：
  1. [VulkanRenderer.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp)：新增 `s_wyG2BPendingCopiesGen`（在 `push_back` 与 `swap` 处递增），在 `wyFlushClearsIfSampled()` 中对 `s_wyG2BPendingCopies` 冲突检查增加 `(gen, vds, gds, pds, wyContentEpoch)` O(1) 命中缓存，避免同一描述符集重复遍历 `list_referencedViews` 与 `wyTexBindings` 比对延迟拷贝范围。
  2. [VulkanRendererCore.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp)：`draw_execute_first()` 已调用 `CheckForSelfDependency(nullptr, nullptr, pixelDS)` 时，缓存结果供紧随的 `draw_setRenderPass()` 直接复用（仅当 `pixelSetOverride == VK_NULL_HANDLE`、`!m_wyForceRecomputeSelfDep`、FBO/DS 一致且 VS/GS 无 `list_fboCandidates` 时生效）。
- **验证条件**：小米 kpad `25079RPDCC` / `turner`，纯默认路径（`renderscale=1.0, rsfilter=0, cpprof=0, b1prof=0, wallprof=0, vtxlazyrec=0, bcpar='', bcparpin=''`，日志确认 `bcpar enabled=1 workers=2 minBlks=16384 minBlkH=64 pinLittle=1`），仅开 `fpstrace=1, r17m5=1, r17ts=1`。`fps_trace.txt` 与 `log.txt` 均在截图前拉取，避免 `screencap`/`top` 干扰。
- **`ag_p57` 实测结果（`fr=0..5587`，对比 `ag_p54_long`）**：
  - 稳态：`3300..3599` `29.79 FPS`（1 段 `3f/115ms`，`dtMax=51ms`）；`3600..3899` **`30.06 FPS`（0 段 `>100ms`，`dtMax=44ms`）**。
  - 冷 1 圈（`frame=3900→4500` 新增 571 张纹理，其中 `4200→4500` 新增 316 张）：`3900..4199` `29.70 FPS`（5 段，`dtMax=51ms`，worst `fr=3950 6f/231ms`）；`4200..4499` **`29.07 FPS`（6 段，`dtMax=62ms`，worst `fr=4346 5f/252ms`，较 `ag_p54` `27.19 FPS`/1588ms 大幅改善）**；`4500..4799` **`30.04 FPS`（0 段 `>100ms`，`dtMax=45ms`）**。
  - 缓存 2 圈：`4800..5099` `29.71 FPS`（2 段 `107–108ms`）；`5100..5399` `29.66 FPS`（4 段 `105–151ms`）；`5400..5587` `29.91 FPS`（1 段 `133ms`）。
  - `R17M5` 冷桶 `15/16`：`wallMs/f=34.38/33.32`、`renderCpuMs/f=20.19/20.71`、`fenceWaitMs/f=0.00`；`R17TS`：`totalGpuMs/f=20.71–22.04`（`58.6%–63.9%`），`ident=OK`。
  - CPU：`top` 进程 `325%/800%`（`40.6%`）、整机 `62.5%`（`media.module 85.1%`）；`top_after` 进程 `303%/800%`（`37.9%`）、整机 `55.5%`。
  - 内存安全：`texUsed 2155→2875MB / budget 3372–3442MB`，`lowMem=0, aggressive=0, over=0, trimDel=0`。
  - 画面：7/7（`ag_p57_rot_0..5.png` + `ag_p57_final.png`）全部干净，无色块/异常几何；HUD `29.57–30.07 FPS`。
- **尚未达标项（继续推进）**：`4200..4499` 等窗口仍存在 1–6 段 `105–252ms` 的连续 `≥35ms` 短抖动，尚未达到全场景严格 `≤100ms 且 ≥28FPS`。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p57_{fpstrace,log,logcat,top,top_after}.txt`、`ag_p57_rot_0..5.png`、`ag_p57_final.png`。

## 62. `WyBcParPool` 扩容（3 workers / `minBlks=8192`）与 `ag_p58_long` 全程验收至 `fr=8130`

- **硬件拓扑核实（`kpad`）**：`cpu0..3` = 4× Cortex-A725 @ `2.40 GHz`、`cpu4..6` = 3× Cortex-X4 @ `3.30 GHz`、`cpu7` = 1× Cortex-X925 @ `3.73 GHz`。
- **改动**（[LatteTextureLoader.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.h)）：`WyBcParPool::kWorkers` `2 → 3`（钉在 `cpu0..3`，保留 1 个 A725 核给异步管线编译/OS），并行门槛 `minBlks` `16384 → 8192`、`minBlkH` `64 → 32`。
- **测试条件**：纯默认路径（`renderscale=1.0, rsfilter=0, cpprof=0, b1prof=0, wallprof=0, vtxlazyrec=0, bcpar='', bcparpin=''`），仅开 `fpstrace=1, r17m5=1, r17ts=1`，全程覆盖 `fr=0..8130`（含启动、稳态、冷 1 圈、缓存 2 圈、LRU 回收期 `6600..8099` 与尾段）；日志在截图前拉取。
- **全量 300 帧窗口结果（`[F]` 实测，`burst` = 连续 `dt ≥ 35ms` 累计 `> 100ms`）**：
  - `0..299`: `28.88 FPS`, `dtMax=340ms`, 2 段 (`fr=1..3 3f/199ms`, `fr=152 1f/340ms` — 游戏标题 UI 资源同步加载)
  - `300..599`: `30.06 FPS`, `dtMax=38ms`, 0 段
  - `600..899`: `28.08 FPS`, `dtMax=321ms`, 2 段 (`fr=832..833 2f/460ms`, `fr=835..837 3f/416ms` — 世界入口 3×32MB `[STAGINGALLOC]` + 首批管线)
  - `900..1799`: `30.06–30.07 FPS`, `dtMax=38–40ms`, **0/0/0 段**
  - `1800..2099`: `29.62 FPS`, `dtMax=183ms`, 1 段 (`fr=2079 1f/183ms` — 游戏集中打开 20+ `.sbactorpack`/`.bars`)
  - `2100..2699`: `30.05–30.07 FPS`, `dtMax=36–38ms`, **0/0 段**
  - `2700..2999`: `23.06 FPS`, `dtMax=529ms`, 5 段 (`fr=2857..2876 20f/1855ms`, `fr=2897..2965 69f/3918ms` 等 — 启动/地形纹理加载簇)
  - `3000..3299`: `29.22 FPS`, `dtMax=56ms`, 3 段 (`fr=3000..3013 14f/662ms`, `fr=3015..3021 7f/285ms`, `fr=3106..3108 3f/106ms`)
  - `3300..3899` (稳态): `30.01 / 30.05 FPS`, `dtMax=45ms`, `1/1` 段 (`106/108ms`)
  - `3900..4199` (冷 1 圈): `29.79 FPS`, `dtMax=48ms`, 3 段 (`127–186ms`)
  - `4200..4499` (冷 1 圈): **`29.45 FPS`** (较 `p57` `29.07` 再升), `dtMax=92ms`, 6 段 (`109–282ms`)
  - `4500..4799` (冷 1 圈): `29.05 FPS`, `dtMax=60ms`, 2 段 (`fr=4670..4691 22f/1034ms`, `fr=4712..4714 3f/127ms`)
  - `4800..6599` (缓存/长稳态): `29.96 / 29.91 / 29.86 / 30.01 / 30.06 / 29.91 FPS`, **6 个窗口仅 3 段轻微 `106–122ms`**（`4800..5099`、`5400..5699`、`6000..6299` 均 0 段）
  - `6600..6899`: `29.90 FPS`, `dtMax=48ms`, 1 段 (`105ms`)
  - `6900..8099` (LRU 回收期，`deleted=32/62/23/96/98`): `28.90 / 29.52 / 29.57 / 29.42 FPS`, **4/7/8/6 段**（`121–205ms`，worst `fr=7159..7175 17f/818ms`）；`8100..8130`: `29.64 FPS`, 0 段
- **GPU / CPU / 内存 / 画面**：
  - `R17TS`（全量 `bucket 0..26`）：`8.91/10.23/11.38/16.48/17.12/17.06/17.43/15.93/16.22/19.60/20.80/20.70/20.64/20.97/21.41/21.67/20.96/21.70/21.23/21.23/21.10/21.32/21.24/21.28/21.28/21.14/21.17`；稳态 `bucket 10..26` 为 **`20.64–21.70 ms/f`（`62%–65%`）**，`ident=OK`, `dropCnt=0`。
  - `R17M5` 稳态 `bucket 10..27`：`renderCpuMs/f` 为 `18.47 → 21.96 ms/f`（`b24=21.96`、`b27=21.76`）。
  - `fr=4669..4691`（`22f/1034ms`）与 `fr=7158..7175`（`17f/818ms`）帧间日志确认 **`sk=0, skPipe=0`、无纹理加载**，而 `dc` 升至 `5112–5637` 并在略超 `33.3ms` 后连续锁定于 **`~50ms`（`20 FPS` = 3-VSync 档位回退）**；非 3-worker 编译竞争导致。
  - CPU：`top` 进程 `340%/800%`（`42.5%`）、整机 `61.1%`（`media.module 85.1%`）；**`top_after` 进程 `233%/800%`（`29.1%`，历史新低）、整机 `45.4%`**。
  - 内存安全：`texUsed` 由峰值自然回落至 `2440→2428→2388→2371→2335→2137MB`（`ded=688MB`），全程 `lowMem=0, aggressive=0, over=0, trimDel=0`。
  - 画面：7/7（`ag_p58_long_rot_0..5.png` + `ag_p58_long_final.png`）全部干净，无色块/异常几何，HUD `29.47–30.09 FPS`。
- **尚未达标项（下一步方向）**：
  1. 启动/加载簇（`2700..3299`）与早段同步加载/初始化（`fr=152/832..837/2079`）仍未消除；
  2. 冷 1 圈（`3900..4799`）仍有 2–6 段 `>100ms`（含 `fr=4670..4691 1034ms`）；
  3. **LRU 回收期（`6900..8099`）新暴露 25 段 `121–205ms` 抖动**（`R17M5 renderCpuMs/f` 从 `21.14` 升至 `21.96ms/f`），需进一步排查平滑回收/销毁开销。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p58_long_{fpstrace,log,logcat_sel,top,top_after}.txt`、`ag_p58_long_rot_0..5.png`、`ag_p58_long_final.png`。

## 63. 平滑非激进 LRU 回收（`maxDelete=1, maxDeleteMs=1, scanBudget=16`）与 `ag_p59_long` 复核（`fr=0..8077`）

- **改动**（[LatteTextureCache.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureCache.cpp)）：非激进常规回收由 `maxDelete=2, maxDeleteMs=2, scanBudget=25` 收敛为 **`maxDelete=1, maxDeleteMs=1, scanBudget=16`**（仍保留每 300 帧最多 300 张的回收上限，远高于实测 `23–54 张/300f`），降低单帧同步销毁对 `33.3ms` VSync 截止线的挤压。
- **测试条件**：纯默认路径（`renderscale=1.0, rsfilter=0, cpprof=0, b1prof=0, wallprof=0, vtxlazyrec=0, bcpar='', bcparpin=''`），仅开 `fpstrace=1, r17m5=1, r17ts=1`，`fr=0..8077`（8078 帧连续无缺帧；按统一口径连续 `dt≥35ms` 且累计 `>100ms` 计 **45 段**，起止取间隔前帧号），日志在截图前拉取。
- **关键窗口结果（`[F]` 连续 `dt≥35ms` 累计 `>100ms` 口径，对照 `ag_p58_long`）**：
  - `0..299` `28.87` (2 段: `174/335ms`)；`300..599` `30.06` (0)；`600..899` `28.14` (2 段: `458/408ms`)；`900..1799` `30.06` (0/0/0)；`1800..2099` `29.71` (1 段: `166ms`)；`2100..2699` `30.05–30.06` (0/0)。
  - `2700..2999`: `21.50 FPS` (6 段，含 `fr=2826..2859 2687ms`、`fr=2877..2951 4318ms` — 启动/地形加载簇仍未消除)；`3000..3299`: `29.80 FPS` (4 段 `105–142ms`)。
  - `3300..3899` (稳态): `29.96 / 29.96 FPS` (1/2 段 `107–173ms`)。
  - `3900..4199` (冷 1 圈): `29.86 FPS` (3 段 `107–254ms`)；`4200..4499`: `28.32 FPS` (10 段，`dtMax=77ms`)；**`4500..4799`: `29.96 FPS` (2 段 `123/153ms`，无 `p58` `1034ms` 大段)**。
  - `4800..6599` (缓存/长稳态): `30.01 / 29.91 / 29.92 / 29.96 / 29.96 / 29.81 FPS` (`dtMax=44–84ms`)。
  - **LRU 回收期 `6900..7799`（对比 `p58` 明显平滑）**：`6900..7199` `29.77` (vs `p58 28.89`, worst **`157ms` vs `818ms`**)、`7200..7499` `29.61` (vs `29.52`, 4 vs 7 段, worst **`174ms` vs `222ms`**)、`7500..7799` `29.71` (vs `29.57`, 5 vs 8 段, worst **`140ms` vs `166ms`**)；`7800..8077` `29.20` (4 段，worst `392ms`)。
- **GPU / CPU / 内存 / 画面**：
  - `R17TS`（稳态 `bucket 10..25`，`bucket 26` 因日志截断至 `05:01:11.109` 未输出）：`totalGpuMs/f=20.61–21.79 ms/f`（`59.7%–64.3%`），`ident=OK`, `dropCnt=0`。
  - `R17M5`（稳态 `bucket 11..26`）：`renderCpuMs/f=17.83–21.75 ms/f`（`b17=17.83`, `b14=17.96`；`b10` `wallMs/f=46.77`、`b0=74.26`，其余 `33.27–35.54`）。
  - CPU：`top` 进程 `288%/800%`（`36.0%`）、整机 `59.3%`（`media.module 85.1%`）；`top_after` 进程 `300%/800%`（`37.5%`）、整机 `52.8%`。
  - 内存安全：`texUsed 3042 → 2445 → 2427 → 2389 → 2372 → 2314 MB`（`ded 1268 → 688 MB`），`lowMem=0, aggressive=0, over=0, trimDel=0`。
  - 画面：7/7（`ag_p59_long_rot_0..5.png` + `ag_p59_long_final.png`）全部干净，HUD `29.02–30.19 FPS`。
- **尚未达标项**：启动/加载簇（`2700..2999`）、早期游戏侧同步资源加载（`fr=149/802..807/2052`）、冷圈与回收期偶发 `106–392ms` 短抖动尚未完全压至 `≤100ms`。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p59_long_{fpstrace,log,logcat_sel,top,top_after}.txt`、`ag_p59_long_rot_0..5.png`、`ag_p59_long_final.png`。

## 64. 提高 `WySnap` 计数上限（`4096 → 16384` / `512 → 2048`）消除全分片清表抖动（`ag_p60_long`）

- **根因**：`ag_p59_long` 日志显示 `WySnap: recorded snapshot limit reached; falling back to RAM` 在启动/流式洪峰期间触发 3 次（含 `04:58:12.705` 正落于最坏突发 `fr=2825..2859` 内），触发 `WyClearAllRecordedShards()` 同步清空全部 64 分片已录制快照。
- **改动**（[WyAttribSnapshotCache.inl](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/WyAttribSnapshotCache.inl)）：将已录制快照计数上限 `4096 → 16384`（保持 `256 MB` 字节上限不变），并将 `s_wyAttribSnapshots` 上限 `512 → 2048`。
- **验证条件**：纯默认路径（`renderscale=1.0, rsfilter=0, cpprof=0, b1prof=0, wallprof=0, vtxlazyrec=0, bcpar='', bcparpin=''`），仅开 `fpstrace=1, r17m5=1, r17ts=1`，覆盖 `fr=0..8094`（8095 帧；主控统一口径连续 `dt≥35ms` 累计 `>100ms` 起止取间隔前帧号计 **40 段**，`R17TS` 覆盖至 `bucket 27 fr=8401`），日志在截图前拉取。
- **`ag_p60_long` 实测结果（主控独立复算口径）**：
  - `WySnap: recorded snapshot limit reached` 仅剩 **1 次**（`05:19:31.350`，约 `fr=2754`，与主突发起始 `fr=2817` 不重合；原日志未打印 `count`/`bytes`/`size`，已补打日志待下轮确认触发分支）；
  - `0..299` `28.94` (2 段: `fr=0..2 160ms`, `151..152 312ms`)；`300..599` `30.06` (0)；`600..899` `27.91` (3 段: `803..805 448ms max317`, `806..809 394ms max281`, `810..817 344ms max50`)；`900..1799` `30.06–30.07` (0/0/0)；`1800..2099` `29.62` (1 段: `2041..2042 186ms`)；`2100..2699` `30.06` (0/0)；
  - **`2700..2999`**: `22.08 FPS`（vs `p59 21.48`；7 段，含 `fr=2817..2863 46f/3285ms max526`、`fr=2864..2932 68f/3884ms max281`）；**`3000..3299`**: **`29.96 FPS`**（**0 段 `>100ms`**，历史最佳）；
  - `3300..3599` `29.90` (1 段 `3519..3522 120ms`)；**`3600..3899` `30.07` (0 段)**；
  - `3900..4199` `29.30` (1 段 `4114..4127 13f/609ms max63`)；`4200..4499` `28.09` (7 段, `119–704ms`)；`4500..4799` `29.91` (2 段 `4551..4554 113ms`, `4787..4790 125ms`)；
  - `4800..6599` `29.91 / 29.76 / 29.86 / 30.01 / 29.96 / 29.86 FPS`；
  - 回收期：`6600..6899` `29.65` (4 段 `102–175ms`)；`6900..7199` `29.70` (1 段 `7187..7190 138ms`)；**`7200..7499` `29.71` (0 段)**；`7500..7799` `29.62` (3 段 `121–125ms`)；**`7800..8094` `29.63` (0 段)**。
- **GPU / CPU / 内存 / 画面**：
  - `R17TS`（`bucket 10..27`）：`totalGpuMs/f=20.68–21.73 ms/f`（`bucket 10=20.70`, `bucket 11..27=20.78–21.73`，`bucket 12=20.68`），`ident=OK`, `dropCnt=0`。
  - `R17M5`（`bucket 11..27`）：`renderCpuMs/f=18.51–22.34 ms/f`（`b11=18.64, b15=21.29, b17=18.51, b25=22.34`；`b10` `wallMs/f=45.37, renderCpuMs/f=22.24` 含启动簇尾，`b0` `wall=73.76`）。
  - CPU：`top` 进程 `333%/800%`（`41.6%`）、整机 `59.3%`（`media.module 85.1%`）；`top_after` 进程 `292%/800%`（`36.5%`）、整机 `49.1%`。
  - 内存安全：`texUsed 3027 → 2440 → 2399 → 2389 → 2370 → 2149 → 2121 MB`（`ded=688 MB`），`lowMem=0, aggressive=0, over=0, trimDel=0`。
  - 画面：7/7（`ag_p60_long_rot_0..5.png` + `ag_p60_long_final.png`）全部干净，HUD `29.25–30.11 FPS`。
- **尚未达标项**：启动/加载簇（`2700..2999`）、早期同步资源加载（`fr=152/804..817/2042`）、冷圈与回收期偶发 `102–644ms` 段尚未完全压至 `≤100ms`。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p60_long_{fpstrace,log,logcat_sel,top,top_after}.txt`、`ag_p60_long_rot_0..5.png`、`ag_p60_long_final.png`。

## 65. `bcpar` `2w` vs `3w` 受控对照与 `WySnap`/`bcpar` 日志落盘（`ag_p61_2w`）

- **改动**：
  1. [LatteTextureLoader.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.h)：`AndWellU: bcpar enabled=...` 同时镜像输出到 `cemuLog_log(LogType::Force, ...)`（`log.txt` 稳定留痕），并新增运行时开关 `debug.andwellu.bcparw`（`1..3`，默认 `3`）。
  2. [WyAttribSnapshotCache.inl](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/WyAttribSnapshotCache.inl)：`WySnap: recorded snapshot limit reached` 补充打印 `count/bytes/size`。
- **口径说明**：本节及后续统一采用 **`dt > 35ms` 且累计 `> 100ms`**，起止取间隔前帧号（主控复算 `ag_p60_long` `3w` = **40 段**，`ag_p61_2w` `2w` = **43 段**）。
- **`ag_p61_2w`（`bcparw=2`）实测 vs `ag_p60_long`（`3w`）**：
  - `log.txt` 生效行：`[05:43:29.678] AndWellU: bcpar enabled=1 workers=2 minBlks=8192 minBlkH=32 pinLittle=1`。
  - `WySnap` 日志：`[05:45:03.267] WySnap: recorded snapshot limit reached (count=1 bytes=2000 size=2000)`（打在 `WyClearAllRecordedShards()` 之后，无法区分触发 `count` 或 `byte` 上限；已改为清表前打印 `preCount/preBytes/branch`，待下轮实测确认）。
  - `fpstrace` 说明：`ag_p61_2w_fpstrace.txt` 共 8245 帧（`fr=0..8244`），末尾于 `05:48:10.724` 触及 `8388608 B` 上限截断（`[TRUNC]`）。
  - 统一口径全轮突发（`fr=0..8244`）：`2w` = **43 段** vs `3w` = **40 段**；`2700..2999` `22.00` (5 段) vs `22.08` (7 段)；`3000..3299` `29.80` (2) vs **`29.96` (0)**；`3300..3899` **`29.97/30.07` (0/0)** vs `29.90/30.07` (1/0)；`3900..4499` **`29.84/29.13`** vs `29.30/28.09`；`4500..4799` `29.63` (4) vs **`29.91` (2)**；`6900..8094` `29.77/29.02/29.53/29.50` vs **`29.70/29.71/29.62/29.63` (1/0/3/0)**。
  - **结论**：`3w` 未见系统性回归，保持默认 `kMaxWorkers=3`。
- **GPU / CPU / 内存 / 画面**：
  - `R17TS`（`b10..28`）：`20.65–21.67 ms/f`（`b13=20.65`, `b17=20.72`, `b18=21.67`；`ident=OK`, `dropCnt=0`）。
  - `R17M5`：`b0` `55.64/2.96`, `b1` `62.27/12.18`, `b10` `wall=43.80/renderCpu=19.27/fenceWait=0.70`, `b11` `35.19/19.08`, `b12..29` `wall=33.24–34.38/renderCpu=18.53–22.57`。
  - CPU 与内存：`top` 进程 `337%/800%`（整机忙 **`489/800=61.1%`**, used `13768M`, free `1753M`）；`top_after` 进程 `292%/800%`（整机忙 **`401/800=50.1%`**, used `14741M`, free `779M`, Swap `1099M`）；`texUsed 3053→2005MB`（`ded=688MB`），`lowMem=0, over=0, trimDel=0`；7/7 截图干净（`rot_0..5` + `final`）。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p61_2w_{fpstrace,log,logcat_sel,top,top_after}.txt`、`ag_p61_2w_rot_0..5.png`、`ag_p61_2w_final.png`。

## 66. `WySnap` 清表前日志实锤 `count_cap` + `kStagingBudgetBytes=256MB` 负结果回退（`ag_p62_long`，非默认实验构建）

- **说明**：`ag_p62_long` 为 `kStagingBudgetBytes=256MB` 实验构建（已回退为 `128MB`），非纯默认路径基线；`bf9e15f1` 之后需重新跑纯默认路径整轮验证。
- **`WySnap` 实证（清表前打印）**：
  - `[05:59:36.174] WySnap: recorded snapshot limit reached (count_cap, preCount=16384 preBytes=197720300 size=5424)` — 实测触发 **`count_cap`**（`16384` 条，`188.6MB`），而非 `256MB` 字节上限；该时刻早于启动簇首段 `fr=2842`（`05:59:38.543`）约 `2.4s`，不重合。
  - `[05:58:02.606] AndWellU: bcpar enabled=1 workers=3 minBlks=8192 minBlkH=32 pinLittle=1`（`log.txt` 稳定留痕）。
- **`kStagingBudgetBytes 128→256MB`（保持 `l_keepBuffers=4`）A/B 实测（`ag_p62_long`, `fpstrace` 覆盖 `fr=0..8140`）**：
  - `fpstrace` 截断说明：`[06:02:41.182] [FPSTrace] capped at 8388606 bytes (limit 8388608)`，而 `log.txt` 当轮真实运行至 `06:02:51.192`（**`fr≥8438`**）。
  - `logcat_sel` 说明：`-s AndWellU:I *:E -t 200` 输出 149 行均为系统 `E` 错误（`AndWellU` 行数 = 0），**以 `log.txt` 为准**。
  - 副作用：空闲 60 帧回收 `idx=4..7` 后在流式峰值反复重分配 32MB 块（`05:58:30` `idx=1..7` `34.71ms`、`05:59:38` `idx=4..7` `16.41ms`、`05:59:43` `idx=7` `5.82ms`、`06:00:30` `idx=4..5` `9.42ms`），均与突发精确重合。
  - 统一口径（`dt>35ms, sum>100ms`，窗口 `FPS=(b-a)/(t_b-t_a)`）突发总数 **`49 段`**（高于 `128MB` 基线 `ag_p60_long` 的 `40 段`）；`2700..2999` `21.89` (6 段)，`4200..4499` `29.68` (3 段)，`6900..7199` `28.58` (5 段)，`7200..7499` `28.36` (7 段)；仅 `3900..4199` `30.07` (0) 与 `4200..4499` `29.68` (3) 表现更佳。
  - **决定**：**已回退 `kStagingBudgetBytes=128MB`**；仅保留 `WySnap` 清表前 `preCount/preBytes/branch` 诊断日志与 §65 文档修正。
- **实验构建指标参考（非默认）**：`R17TS` (`b11..27`) `20.71–21.93 ms/f`（`ident=OK, dropCnt=0`）；`top` 进程 `337%/800%`（整机忙 `507/800=63.4%`, used `14062M`, free `1459M`, Swap `1099M`）；`top_after` 进程 `255%/800%`（整机忙 `359/800=44.9%`, used `14861M`, free `660M`, Swap `1099M`）；`texUsed 3128→2153MB`（`ded=688MB`），`lowMem=0, over=0, trimDel=0`；7/7 截图干净（HUD `28.84–30.08 FPS`）。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p62_long_{fpstrace,log,logcat_sel,top,top_after}.txt`、`ag_p62_long_rot_0..5.png`、`ag_p62_long_final.png`。

## 67. 默认 `128MB/3w` 启动簇剖析（`ag_p63_prof`）与回退 `WySnap` 计数上限（`16384 → 4096`）

- **`ag_p63_prof`（默认 `128MB` staging / `3 workers` + `b1prof=1, wallprof=1, cpprof=1, fpstrace=1`，覆盖至 `fr=5371`）关键实证**：
  - **启动簇主因锁定 `draw_beginSequence()`（`beg`）**：`WYCPPROF #0..#4`（`f=2850..2970`）：
    - `f=2850`: `tot=27.41ms/f`, `beg=2.83ms/f`
    - `f=2880`: `tot=27.48ms/f`, `beg=2.81ms/f`
    - **`f=2910`: `tot=39.08ms/f`, `beg=12.64ms/f`（`+9.83ms/f × 30f ≈ 295ms`，占整桶 `+12.4ms/f` 增幅的 79%）**，对应 `draw_beginSequence()` 内的 `LatteTexture_updateTextures()` 同步纹理解码/上传突发（与 `ag_p56_diag` `B1PROF` `map=336.72ms / zc=128.05ms / dec=406.24ms / reload=241.75ms` 吻合）。
    - `f=2940`: `tot=31.00ms/f`, `beg=3.16ms/f`；`f=3000+`: 回到 `tot=26.33–26.99ms/f`, `beg=2.73–2.79ms/f`。
  - **`STAGINGALLOC` 仅在早期分配 4 块**：`idx=0` `1.03ms`（`06:20:32`）、`idx=1..3` `6.20/5.16/5.15ms`（`06:21:00`），启动簇 `fr=2800..3000` 内零重分配。
  - **发现 `WySnap` 计数上限翻 4 倍的稳态副作用**：对比 `ag_p56_diag`（`4096`），`ag_p63_prof`（`16384`）下每帧 `tryRec` 从 `0.74–0.89 ms/f`（`cm=0.55–0.62`, `KB=2819–3127`）抬升至 **`1.18–1.45 ms/f`（`cm=0.86–1.05`, `KB=4257–4543`）**，即每帧多出 **`+0.45ms/f`** 的 `memcmp` 开销，且未能消除启动簇。
- **改动**（[WyAttribSnapshotCache.inl](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/WyAttribSnapshotCache.inl)）：将已录制快照上限回退为 **`4096`**、`s_wyAttribSnapshots` 回退为 **`512`**（保留清表前 `preCount/preBytes/branch` 诊断日志）。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p63_prof_{fpstrace,log}.txt`。

## 68. A1 闭环：`begprof` 同帧直接实证 `tex` 占比 82%–99% + `bcpar` 三向 A/B（`ag_p64_a1` / `ag_p65_unpin` / `ag_p66_nopar`）

- **诊断代码**（[VulkanRendererCore.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp)）：新增 opt-in `debug.andwellu.begprof=1`（默认关，零开销），在 `draw_beginSequence()` 内按帧拆分 `shd`（`LatteSHRC_UpdateActiveShaders`）、`mrt`（`LatteMRT::UpdateCurrentFBO`）、`tex`（`LatteTexture_updateTextures`）、`rest`，同时记录墙钟 `totW` 与线程 CPU `totC`。
- **同帧直接实证（A1 闭环）**：启动簇与冷圈慢帧的 `draw_beginSequence()` 耗时 **82%–99% 全部落在 `LatteTexture_updateTextures()` (`tex`)**（`shd < 2.3ms`、`mrt < 4.2ms` 除首帧世界入口 `34–38ms`）。
- **三向受控 A/B 对比（`[BEGPROF]` `totW / totC / tex`，单位 `ms`）**：
  | 事件 | `bcpar=0` (`ag_p66_nopar`) | **`bcpar=1, pinLittle=1`** (`ag_p64_a1`, 默认) | `bcpar=1, pinLittle=0` (`ag_p65_unpin`) |
  |---|---|---|---|
  | 世界入口 #1 (`calls=424/425`) | `308.99 / 253.22 / 256.70` | `271.15 / 211.18 / 221.50` | **`258.00 / 202.88 / 209.00`** |
  | 世界入口 #2 (`calls=278`) | `296.97 / 239.96 / 282.52` | `241.63 / 178.64 / 223.87` | **`217.79 / 160.37 / 201.45`** |
  | **启动尖峰 #1 (`calls=1085–1088`)** | `424.85 / 268.21 / 411.11` | **`343.40 / 190.81 / 334.74` (`-81.5ms`)** | `450.47 / 180.43 / 434.43` |
  | **启动尖峰 #2 (`calls=870–876`)** | `188.47 / 149.25 / 186.93` | **`153.85 / 97.27 / 150.13` (`-34.6ms`)** | `181.75 / 94.84 / 179.80` |
  | **启动尖峰 #3 (`calls=1266–1371`)** | `292.78 / 250.90 / 290.98` | **`233.28 / 197.75 / 229.34` (`-59.5ms`)** | `276.48 / 201.65 / 274.95` |
  | **启动尖峰 #4 (`calls=1297–1418`)** | `201.79 / 167.00 / 199.96` | **`160.81 / 109.15 / 159.02` (`-41.0ms`)** | `176.35 / 71.41 / 173.82` |
  | **冷 1 圈 (`calls=1384–1471`)** | **`54.42 / 40.20 / 52.48`** | `64.67 / 30.27 / 63.11` | `74.00 / 30.55 / 72.28` |
- **核心发现**：
  1. 默认 `bcpar=1, pinLittle=1` 在 **全部 4 个启动簇尖峰** 上均大幅领先 `bcpar=0`（`-34.6～-81.5ms`）和 `pinLittle=0`（`-15.5～-107.1ms`）。
  2. **关键新线索**：即便在 **`bcpar=0`**（完全无线程池等待）下，启动尖峰 #1 仍有 **`totW - totC = 424.85 - 268.21 = 156.64ms`** 的非 CPU 等待，说明 `LatteTexture_updateTextures()` 内部仍存在同步阻塞等待（待查 `WyEnsureStagingCapacity` / `WyReclaimStagingBudget` fence 等待或 `LatteThread` 抢占）。
  3. **冷 1 圈（`54.42` vs `64.67ms`）**：`bcpar=0` 墙钟反快 `10.25ms`，提示 `minBlks=8192` 下中等纹理的唤醒/尾等待抵消了并行收益；下一轮可测试提高 `minBlks`（保留大纹理 `-35～-81ms` 收益、去除中等纹理 `10ms` 唤醒税）。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p64_a1_{fpstrace,log}.txt`、`ag_p65_unpin_{fpstrace,log}.txt`、`ag_p66_nopar_{fpstrace,log}.txt`。

## 69. 提高 `bcpar` 门槛（`32768/128`）+ `[STAGINGWAIT]` 实锤 `286.24ms` fence 等待 + `fpstrace 16MB`（`ag_p67_long`）

- **改动**（默认路径，无游戏/psHash 白名单）：
  1. [LatteTextureLoader.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.h)：`WyBcParPool` 门槛由 `8192/32 → 32768/128`（仅对 `≥1024×512` 级大纹理唤醒并行池，去掉中等纹理 `10.25ms` 唤醒/尾等待税）。
  2. [VulkanRenderer.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp)：`WyEnsureStagingCapacity()` 增加仅在等待 `≥2.0ms` 时打印 `[STAGINGWAIT]` 日志。
  3. [LattePerformanceMonitor.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LattePerformanceMonitor.cpp)：`kWyFpsTraceMaxBytes` 由 `8MB → 16MB`，彻底消除 `fr≈8100` 截断。
- **`[STAGINGWAIT]` 实锤 §68 的 `156.64ms` 非 CPU 等待（合计 `286.24ms`）**：
  - `f=825`: `35.00ms` (3 次)；`f=828`: `56.61ms` (5 次)；**`f=2851`: `113.22ms` (7 次，占 `totW-totC` 的 72%)**；`f=2852`: `22.88ms` (3 次)；`f=2925`: `40.78ms` (4 次)；`f=2926`: `17.75ms` (3 次)。
  - 证实启动簇非 CPU 等待主体为 `128MB` staging 环打满后的同步 `SubmitCommandBuffer() + WyReclaimStagingBudget()` fence 等待。
- **`ag_p67_long` 纯默认路径实测（`fr=0..8262`，`fpstrace` `8,391,884 B` 未截断；统一口径 `dt>35ms, sum>100ms` 共 `44 段`）**：
  - `0..299` `28.94` (3 段: `150/122/332ms`)；`300..599` `30.06` (0)；`600..899` `28.18` (2 段: `472/356ms`)；`900..1799` `30.06` (0/0/0)；`1800..2099` `29.66` (1 段: `170ms`)；`2100..2699` `30.06` (0/0)。
  - **`2700..2999`**: **`23.09 FPS`** (vs `p60 22.08`, **`+1.01 FPS`**; 9 段, worst `3590/1020ms`)；`3000..3299` `28.99` (0 段)。
  - **`3300..3599`**: **`29.96 FPS` (0 段)**；`3600..3899` `29.99` (1 段 `113ms`)。
  - **冷 1 圈显著改善**：`3900..4199` **`29.63 FPS`** (worst **`136ms` vs `p60 609ms`**)；`4200..4499` **`29.37 FPS`** (vs `p60 28.09`, **`+1.28 FPS`**, `7→2` 段)；**`4500..4799` `29.96 FPS` (0 段)**。
  - **缓存/长稳态**：**`4800..5699` `30.00 / 29.91 / 29.95 FPS`（连续 900 帧 `0/0/0` 段）**；`5700..6599` `30.01/29.86/29.92` (`1/1/2` 段)。
  - **回收期**：`6600..6899` `29.74` (3 段)；`6900..7199` `29.54` (5 段)；`7200..7499` `29.64` (1 段 `103ms`)；`7500..7799` `29.55` (4 段)；`7800..8099` `29.61` (3 段)；`8100..8262` `29.51` (1 段 `170ms`)。
- **GPU / CPU / 内存 / 画面**：
  - `R17TS` (`b15..26`)：`20.97–21.52 ms/f`（`58.4%–63.2%`，`ident=OK, dropCnt=0`）。
  - `R17M5` (`b16..27`)：`renderCpuMs/f=18.03–21.81 ms/f`。
  - CPU 与内存：`top` 进程 `325%/800%`（整机忙 `493/800=61.6%`, used `14117M`, free `1403M`, Swap `1097M`）；`top_after` 进程 `259%/800%`（整机忙 `393/800=49.1%`, used `15201M`, free `320M`, Swap `1097M`）；`texUsed 3080→2171MB`（`ded=688MB`, `lowMem=0, over=0, trimDel=0`）。
  - 画面：7/7 截图干净（`ag_p67_long_rot_0..5.png` + `final.png`，HUD `28.77–29.92 FPS`）；`logcat_sel`（`--pid` 抓取 `MMUD`/`RenderInspector`/`MIUIInput` 等进程日志）。
- **下一步**：基于 `[STAGINGWAIT]` 实锤，评估 `kStagingBudgetBytes=256MB` 配套 `l_keepBuffers=8`（或分块流式上传异步回收），消除 `f=825..2926` 共 **`286.24ms`** 的同步 fence 等待。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p67_long_{fpstrace,log,logcat_sel,top,top_after}.txt`、`ag_p67_long_rot_0..5.png`、`ag_p67_long_final.png`。

## 70. `kStagingBudgetBytes=192MB` 配套 `l_keepBuffers=6`（`ag_p68_long`）

- **改动**（默认路径，无游戏/psHash 白名单）：
  1. [VKRMemoryManager.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.h)：`kStagingBudgetBytes` 由 `128MB → 192MB`。
  2. [VKRMemoryManager.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.cpp)：`l_keepBuffers`（`STAGING`）由 `4 → 6`，与 `192MB` 严格匹配，避免 §66 中预算/保留不匹配导致的反复释放与重分配抖动。
- **`[STAGINGALLOC]` / `[STAGINGWAIT]` 前后对照（vs `ag_p67_long` `128MB / keep4`）**：
  - **`[STAGINGALLOC]`**：`idx=0..5` 仅各分配 **1 次**，运行期**零重分配**。
  - **`[STAGINGWAIT]`**：触发次数 **`25 → 17`（`-32%`）**；累计等待 **`286.24ms → 221.35ms`（`-64.89ms` / `-22.7%`）**：`f=827` `32.18ms`、`f=830` `40.75ms`、`f=2864` `91.41ms`（最大单次 `35.21ms`）、`f=2865` `18.33ms`、`f=2947` `20.55ms`、`f=2948` `28.62ms`。
  - 说明 `192MB` 在启动簇 `f=2864` 仍会绕环一次，后续可继续评估匹配 `256MB / keep8` 或分块异步回收。
- **`ag_p68_long` 纯默认路径实测（`fr=0..8488`，`fpstrace` `8,743,672 B` 未截断；统一口径 `dt>35ms, sum>100ms` 共 `44 段`）**：
  - `0..299` `28.95` (3 段: `160/131/315ms`)；`300..599` `30.06` (0)；`600..899` `27.79` (3 段: `442/437/347ms`)；`900..1799` `30.06` (0/0/0)；`1800..2099` `29.66` (1 段: `170ms`)；`2100..2699` `30.05–30.06` (0/0)。
  - `2700..2999` `22.18 FPS` (3 段: `fr=2862..2903 41f/2984ms max476`、`fr=2905..2990 85f/4727ms max278`、`fr=2991..2994 3f/118ms`)；`3000..3299` `29.40` (3 段: `216/182/126ms`)。
  - **稳态 `3300..3899`**：**`30.07 / 30.06 FPS`（连续 600 帧 `0 / 0` 段）**。
  - **冷 1 圈**：`3900..4199` **`29.91` (1 段 `118ms`)**；`4200..4499` **`29.69` (2 段 `153/219ms`)**；`4500..4799` `29.57` (4 段 `218/117/109/169ms`)。
  - **缓存/长稳态**：`4800..5099` `29.73` (2)；`5100..5399` `29.92` (2)；`5400..5699` `29.85` (0)；`5700..5999` `29.90` (2)；**`6000..6599` `30.01 / 30.03 FPS`（连续 600 帧 `0 / 0` 段）**。
  - **回收期**：`6600..6899` `29.76` (3)；`6900..7199` `29.47` (3)；`7200..7499` `29.52` (3)；`7500..7799` `29.66` (4)；`7800..8099` `29.62` (3)；`8100..8399` `29.71` (2)；`8400..8488` `29.54` (0)。
- **GPU / CPU / 内存 / 画面**：
  - `R17TS` (`b16..27`)：`20.84–21.54 ms/f`（`57.8%–63.7% < 90%`，`ident=OK, dropCnt=0`）。
  - `R17M5` (`b18..28`)：`renderCpuMs/f=17.79–21.61 ms/f`。
  - CPU 与内存：`top` 进程 `277%/800%`（整机忙 `456/800=57.0%`, used `14481M`, free `1040M`, Swap `1092M`, `media.module=81.4%`）；`top_after` 进程 `300%/800%`（整机忙 `400/800=50.0%`, used `15157M`, free `363M` 高于 `p67` 的 `320M`, Swap `1097M`）；`texUsed 3127→2214MB`（`ded=688MB`, `lowMem=0, over=0, trimDel=0`）。
  - 画面：**7/7 截图干净**（`ag_p68_long_rot_0..5.png` + `final.png`，HUD `28.84–30.02 FPS`）。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p68_long_{fpstrace,log,logcat_sel,top,top_after}.txt`、`ag_p68_long_rot_0..5.png`、`ag_p68_long_final.png`。

## 71. `kStagingBudgetBytes=256MB / keepBuffers=8` 负结果回退（`ag_p69_long`）

- **实验**：在 §70（`192MB / keep6`）基础上测试匹配 `256MB / keep8`（`VKRMemoryManager.h` / `VKRMemoryManager.cpp`），纯默认路径跑至 `fr=8586`（`fpstrace` `8,690,097 B` 未截断）；因 `log.txt` 在 8MB 处轮转，已从设备拉回 `log.txt.1` 至 `ag_p69_long_log_1.txt` 补齐全部启动段 `[STAGINGALLOC]/[STAGINGWAIT]` 与 `R17M5/R17TS` 证据。
- **核心发现（单纯扩 staging 环已达收益上限）**：
  - `128MB / keep4`（`p67`）：`25` 次等待，累计 **`286.24 ms`**（`idx=0..3`）
  - **`192MB / keep6`（`p68`，保留 §70）**：`17` 次等待，累计 **`221.35 ms`**（`idx=0..5`）
  - `256MB / keep8`（`p69`，**已回退**）：`11` 次等待（次数 `-56%`），累计 **`226.23 ms`**（`idx=0..7` 零重分配；`f=819..822` `56.58ms`、`f=2906..2907` `120.28ms`、`f=2994..2995` `49.37ms`）。
  - **结论**：扩大环缓冲减少了提交/等待次数（`25→17→11`），但导致单次绕环等待更长（`8–15ms → 25–34ms`），总等待时间不再下降（`221.35 vs 226.23ms`）。说明瓶颈不是环容量本身，而是 **GPU 侧纹理拷贝/命令缓冲积压与同步 `SubmitCommandBuffer() + WaitForNextFinishedCommandBuffer()` 阻塞**。
- **帧率与内存对比（vs §70 `192MB / keep6`，统一口径 `dt>35ms, sum>100ms` 共 `48 段` vs `p68 44 段`）**：
  - `0..299` `28.86` (2 段, worst `306ms`)；`300..599` `30.06` (0)；`600..899` `28.04` (2 段, worst `f=817..819 476ms max=340ms`)；`900..2099` `30.06` (0)；`2100..2399` `29.66` (1 段 `173ms`)；`2400..2699` `30.06` (0)。
  - `2700..2999` `23.61 FPS` (3 段, `max=616ms`, worst `fr=2953..3035 82f/4569ms`)；`3000..3299` **`27.74 FPS`** (5 段，较 `p68 29.40` 回退)。
  - 稳态/冷圈：`3300..3599` `30.02` (0)；`3600..3899` `29.84` (1)；`3900..4199` `29.79` (3)；`4200..4499` `29.28` (3)；`4500..4799` `30.08` (0)；`4800..5099` `29.91` (1)；`5100..5699` `30.01/29.91` (0/0)；`5700..5999` `29.91` (1)；`6000..6599` `30.02/30.03` (0/1)。
  - 回收期 **`6600..8586`**：`29.07 / 29.65 / 29.45 / 29.57 / 29.19 / 28.99 / 28.75 FPS`（每段 2–5 突发，较 `p68 29.47–29.76` 明显变差）。
  - 内存余量更紧：`top_after` `free=229MB`（`p68` `363MB`）、`Swap=1105MB`、`RES=6.3G`、`texUsed=2157MB (ded=688+heap=1469)`、`lowMem=0, over=0, trimDel=0`。
  - GPU/CPU/画面：`R17TS` `b20=21.04ms/f`、`b27=21.19ms/f`（`ident=OK, dropCnt=0`）；`top` 进程 `329%/800%`（整机 `478/800=59.8%`）、`top_after` `262%/800%`；**7/7 截图全部干净**（HUD `26.26–30.09 FPS`，GPU `59.2%–62.9%`）。
- **决定**：**回退 `256MB / keep8`**，保持已提交的 §70（`192MB / keep6`）。后续攻启动簇应转向 **减少同步 `SubmitCommandBuffer` + `WaitForNextFinishedCommandBuffer` 阻塞**（如早期异步分段提交，避免攒满整环才一次性堵 30ms）以及 `LatteTexture_updateTextures` 内的 CPU 解码/上传流水线开销。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p69_long_{fpstrace,log,log_1,logcat_sel,top,top_after}.txt`、`ag_p69_long_rot_0..5.png`、`ag_p69_long_final.png`。

## 72. 非阻塞分段早期提交 `stagingsubmitmb=32` 流水线化（`ag_p70_long`）

- **改动**（默认路径，[VulkanRenderer.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp)，基于 §70 `192MB / keep6`）：
  - 在 `texture_loadSlice()` 累计 `s_wyStagingBytesSinceSubmit += uploadResv.size`，`SubmitCommandBuffer()` 清零；
  - 在 `texture_endBatchUpload()` 刷新批上传且 `activeRenderpassFBO == nullptr` 的安全边界，若累计字节 `≥ stagingsubmitmb`（默认 `32 MB`，`debug.andwellu.stagingsubmitmb=0` 可关），立即非阻塞调用 `SubmitCommandBuffer() + ProcessFinishedCommandBuffers()` 并记录 `[STAGINGSUB]`。
  - 目的：消除 §71 暴露的“CPU 解码期间 GPU 空转、直到 192MB 环打满才一次性阻塞 25–34ms”的串行等待。
- **`[STAGINGSUB]` / `[STAGINGWAIT]` 显著改善（vs `p67 128MB` / `p68 192MB` / `p69 256MB`）**：
  - `128MB / keep4` (`p67`)：`25` 次等待，累计 **`286.24 ms`**
  - `192MB / keep6` (`p68`)：`17` 次等待，累计 **`221.35 ms`**
  - `256MB / keep8` (`p69`, 已回退)：`11` 次等待，累计 **`226.23 ms`**
  - **`192MB / keep6 + stagingsubmitmb=32` (`p70`)**：**`12` 次等待**，累计 **`156.32 ms`（较 `p68 -65.03ms / -29.4%`，较 `p67 -129.92ms / -45.4%`）**！其中 `f=2901..2902` 等待由 `p68 109.74ms → 56.74ms`（**`-48%`**）；`f=2901` 连续 **13 个 ~32–38MB 块**边解码边异步回收（`retired=1–2`），零同步等待。
  - **单帧最长卡顿下降**：`2700..2999` 最大单帧 `476ms (p68) / 616ms (p69) → 381ms (p70, -95ms)`；`2700..2999` FPS **`22.18 → 23.38 (+1.20)`**。
- **`ag_p70_long` 纯默认路径实测（`fr=0..8600`，`fpstrace` `8,699,600 B` 未截断；`dt>35ms, sum>100ms` 共 `50 段`）**：
  - `0..299` `28.94` (3, worst `251ms`)；`300..599` `30.06` (0)；`600..899` `28.31` (2, worst `453ms max=317ms`)；`900..2099` `30.06` (0)；`2100..2399` `29.66` (1 `169ms`)；`2400..2699` `30.06` (0)。
  - `2700..2999` `23.38 FPS` (3, `max=381ms`, worst `fr=2949..3024 75f/4235ms`)；`3000..3299` `27.86` (3, `max=62ms`)。
  - 稳态/冷圈：`3300..3599` `29.86` (0)；`3600..3899` `29.90` (1)；`3900..4199` `29.85` (2)；`4200..4499` `29.37` (2)；`4500..4799` `29.86` (0)；`4800..5099` **`29.95` (0)**；`5100..5699` `29.56/29.84` (4/1)；`5700..5999` **`30.04` (0)**；`6000..6599` `29.91/29.91` (1/1)。
  - 回收期 `6600..8600`：`29.46 / 29.52 / 29.65 / 28.40 / 29.76 / 29.52 / 29.86 FPS`。
- **GPU / CPU / 内存 / 画面**：
  - `R17TS` (`b17..27`)：`20.81–21.54 ms/f`（`ident=OK, dropCnt=0`）；`R17M5` (`b19..28`)：`renderCpuMs/f=20.97–22.49 ms/f`。
  - `top` 进程 `333%/800%`（整机 `478/800=59.8%`, `free=1063M`, `Swap=1086M`, `media.module=85.1%`）；`top_after` 进程 `292%/800%`（整机 `400/800=50.0%`, `free=317M`, `Swap=1079M`）；`texUsed 3124→2121MB`（`ded=688MB`, `lowMem=0, over=0, trimDel=0`）。
  - 画面：**7/7 截图全部干净**（`ag_p70_long_rot_0..5.png` + `final.png`，HUD **`29.22–30.09 FPS`**，GPU **`57.1%–64.9%`**）。
- **下一步**：`[STAGINGSUB]` 日志显示仍有单张大数组纹理一次上传 `63–117 MB`（`#1 mb=63`、`#5 mb=78`、`#6 mb=111`、`#7 mb=71`、`#8 mb=117`、`#20 mb=87`），因只在 `texture_endBatchUpload()` 检查阈值而未能拆分。可在 `texture_loadSlice()` 刷新批上传后也按阈值触发非阻塞提交，进一步把剩余 `156.32 ms` `[STAGINGWAIT]` 压低。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p70_long_{fpstrace,log,log_1,logcat_sel,top,top_after}.txt`、`ag_p70_long_rot_0..5.png`、`ag_p70_long_final.png`。

## 73. `texture_loadSlice()` 纹理内分段早期提交 — `[STAGINGWAIT]` 彻底归零（`ag_p71_r1` / `ag_p71_r2` 两轮中位数）

- **改动**（默认路径，[VulkanRenderer.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp)）：
  - 在 `texture_loadSlice()` 的批上传分支中，每次追加 `region` 并累计 `s_wyStagingBytesSinceSubmit ≥ 32MB`（且 `activeRenderpassFBO == nullptr`）时，立即调用 `wyFlushBatchUpload() + SubmitCommandBuffer() + ProcessFinishedCommandBuffers()` 并置 `m_wyBatchUploadPrepped = false`（让下一 slice 在新命令缓冲上重新 prep），记录 `[STAGINGSUB-MID]`。
  - 将 §72 日志中未能拆分的单张 `63–117 MB` 大数组纹理彻底切分为 `~32 MB` 流水线块。
- **两轮实测对照（`ag_p71_r1` `fr=0..8546` / `ag_p71_r2` `fr=0..8445`，纯默认路径）**：
  - **`[STAGINGWAIT]`**：两轮合计 ~17,000 帧 **全部为 `0` 次 / `0.00 ms`**（`p67 286.24ms → p68 221.35ms → p70 156.32ms → p71 0.00ms`，**`-100%`**）。
  - **`[STAGINGSUB-MID]`**：`f=792/822` 连续 `14` 个 `32 MB` 块在 `161 ms` 内异步完成（每次 `retired=1–3`），`f=795/825` 连续 `10` 个块在 `79 ms` 内完成，零 fence 阻塞。
  - **早段加载尖峰大幅下降**：`600..899` 最长单帧 `472ms (p67) → 442ms (p68) → 317ms (p70) → 266 / 257ms (p71_r1/r2，中位数 261.5ms，-44.6% vs p67)`；最差突发 `472ms → 397 / 384ms (中位数 390.5ms)`。
  - **全程与启动簇（诚实评估）**：两轮均值 `29.36 / 29.34 FPS`（中位数 `29.35 FPS`），`dt>35ms`: `205.2 / 210.3 / 千帧`；`2700..2999`: `22.58 / 21.85 FPS`（中位数 `22.22`，最差单帧 `388 / 414ms`）；`3000..3299`: `29.21 / 29.75 FPS`；稳态 `3600..3899`: **`30.07 / 30.01 FPS` (0/0 段)**、`5700..5999`: `30.05 / 30.01` (0/1 段)、`6000..6299`: `29.85 / 29.97` (3/0 段)；冷 1 圈 `4500..5099`: `29.37–29.96 FPS`；回收期 `6600..8445`: `29.46–29.97 FPS`。
  - **GPU / CPU / 内存 / 画面**：`R17TS` `b16..27`: `21.05–21.91 ms/f`（`ident=OK, dropCnt=0`）；`top` 进程 `251% / 333%`（整机 `51.4% / 59.8%`），`top_after` 进程 **`240% / 240%`（整机 `44.0% / 44.0%`）**，`free=240M / 501M`（中位数 `370.5M`），`Swap=1069M / 1069M`；`texUsed`: `3063→2204MB` / `3058→2142MB`（`lowMem=0, over=0, trimDel=0`）；**14/14 截图全部干净**（`ag_p71_r1/r2_rot_0..5.png` + `final.png`，HUD `29.27–29.96 FPS`，GPU `56.9%–64.6%`）。
- **结论**：**staging 阻塞等待章节已彻底关闭（`0.00 ms`）**。剩余 `2700..2999 = 22.22 FPS` 与 `4200..4499 = 28.76–29.55 FPS` 慢帧已 100% 证实为 **CPU 侧纹理批量解码/上传与高 draw 数（`dc=4000–5400`）的 per-draw CPU 热路径**，后续不再调整 staging 参数，转攻 CPU 热路径与冷纹理异步/分帧解码。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p71_r{1,2}_{fpstrace,log,logcat_sel,top,top_after}.txt`、`ag_p71_r{1,2}_rot_0..5.png`、`ag_p71_r{1,2}_final.png`（另含 `ag_p71_r2_log_1.txt`）。

## 74. P0 同构建五本账拆账（`ag_p72_p0`）—— `tex=` 占 97–99%，M2 排除

- **背景与 §73 校正**：豆包 + Qoder 复核指出 §73 的“剩余慢帧 100% 来自 CPU 解码/上传与 per-draw”证据不足（`WySnap count_cap` 与 `skPipe` 同窗，`log.txt` 跨会话追加，`[STAGINGSUB-MID]` 存在 `l_en<=24 || %64` 节流）。已在 `WyAttribSnapshotCache.inl` 加入 `WySnap clear took=X.XXms count=Y bytes=Z reason=...` 纯计时诊断，harness 记录 `START_BYTES` 并按字节偏移严格切分会话、补充 `scaling_cur_freq`。
- **`ag_p72_p0`（`b1prof=1 + wallprof=1 + begprof=1 + fpstrace=1`，会话 `START_BYTES=2295311`）五本账实锤**：
  - **`f=2818`（`wall=409.61ms`）**：`tCpu/cpCpu=340.63/339.98ms`，`BEGPROF` **`tex=259.03ms`（`beg=267.64ms` 的 96.8%）**，`shd=1.17 / mrt=3.81`，`skPipe=0`，`sAcq/sFnc/sWAv/sPW=0.00/0.00/0.00/0.00`。
  - **`f=2819`（`wall=167.37ms`）**：`tCpu/cpCpu=129.76/129.40ms`，`BEGPROF` **`tex=133.62ms`（98.7%）**，`shd=0.30 / mrt=0.60`，`skPipe=0`，GPU 等待全 `0.00`。
  - **`f=2900`（`wall=248.43ms`）**：`tCpu/cpCpu=225.43/225.03ms`，`BEGPROF` **`tex=215.59ms`（98.5%）**，`shd=0.21 / mrt=0.63`，`skPipe=0`，GPU 等待全 `0.00`。
  - **`f=2901`（`wall=154.36ms`）**：`tCpu/cpCpu=115.18/114.76ms`，`BEGPROF` **`tex=122.34ms`（97.9%）**，`shd=0.19 / mrt=0.43`，`skPipe=0`，GPU 等待全 `0.00`。
  - **`f=2823`（`wall=108.90ms`）**：`BEGPROF tex=45.23ms`（97.2%）；**`f=2825`（`wall=117.95ms`）**：`BEGPROF tex=41.41ms`（70.7%）；`f=2827`（`wall=136.09ms`）：残差 `108.21ms`（PPC/OS）。
  - **`WySnap clear`（M2 排除）**：5 次清表合计仅 **`13.81 ms`**（`f=2413: 1.91ms` / `f=2490: 2.12ms` / `f=2624: 2.99ms` / `f=2740: 4.70ms` / `f=2828: 2.09ms`），远低于 `100 ms` 门槛。
  - 采样频点：`cpu0..3 = 1.9–2.0 GHz`，`cpu4..6 = 2.8 GHz`，`cpu7 = 3.2 GHz`；`media.module = 85.1%`。
- **结论**：**M2（WySnap 清表）排除**；最差 4 帧 `730.58 ms` 明确落在 `LatteTexture_updateTextures()`（`tex=` 97%–99%），GPU/fence/swapchain 等待全部 `0.00 ms`。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p72_p0_{meta,fpstrace,log,log_session,logcat_sel,top,freqs}.txt`。

## 75. M1 多 slice 并行 BC 解码两轮 A/B 负结果回退（`ag_p73_r1` / `ag_p73_r2`）

- **实验**：复用 `WyBcParPool`（3 小核），对 `DIM_2D_ARRAY / CUBEMAP / 3D` 且 `numSlices ≥ 4`、`mip ≥ 64×64` 按波（≤16 slice / ≤32MB）并行解码到复用 `s_parScratch` 后再在 `LatteThread` 上传（`InParTask()` 防递归死锁，`debug.andwellu.bcpar_slice=1`）。
- **两轮中位数对照（vs §73 `p71_r1/r2`）**：
  - `2700..2999` FPS：`22.58 / 21.85`（中位 `22.22`）→ `23.16 / 22.19`（中位 **`22.68`，`+0.46`，未达 `≥26`**）。
  - `2700..2999` 最长单帧：`388 / 414ms`（中位 `401ms`）→ `388 / 421ms`（中位 **`404.5ms`，未达 `<200ms`**）。
  - `600..899` 最长单帧：`266 / 257ms`（中位 `261.5ms`）→ **`303 / 286ms`（中位 `294.5ms`，回退 `+33ms`）**。
  - 全程均值：`29.36 / 29.34`（中位 `29.35`）→ `29.44 / 29.29`（中位 `29.37`，噪声）；`dt>35ms`: `207.8 → 203.0/千帧`；严格突发：`58/49`（中位 `53.5`）→ `38/62`（中位 `50.0`）。
  - `R17TS` `b16..27`: `20.82–21.79 ms/f`（`ident=OK, dropCnt=0`）；`WySnap clear`：`16.92ms`（r1）/ `18.06ms`（r2）；`[STAGINGWAIT]` = `0`；`top_after` 进程 `300% / 266%`（整机 `52.8% / 46.8%`），`Swap=1068MB`；**14/14 截图干净**（HUD `29.28–30.11 FPS`，GPU `57.1%–64.5%`）。
- **原因与决定**：`s_parScratch` 破坏零拷贝并引入额外内存带宽开销（反拖慢 `f=786..827`），且簇内大量单 slice `2D` 纹理未命中 `numSlices ≥ 4`。未达验收线，**已回退 M1 代码**，仅保留 §74 的 `WySnap clear` 纯计时诊断。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p73_r{1,2}_{meta,fpstrace,log,log_session,logcat_sel,top,top_after,freqs}.txt`、`ag_p73_r{1,2}_rot_0..5.png`、`ag_p73_r{1,2}_final.png`。

## 76. `stagingsubmitmb=4` 高压 mid-CB 拆分 360° 画面验证与 `#if defined(__ANDROID__)` 修复（`ag_p74_ss4b`）

- **发现与修复**：首轮 `ag_p74_ss4` 会话日志打印 `stagingsubmitmb=32` 而非 `4`，查明 [VulkanRenderer.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp) 中 `WyStagingEarlySubmitThresholdBytes()` 误写 `#if BOOST_OS_ANDROID` 导致 `__system_property_get` 未编译进 Android 包。已修正为 `#if defined(__ANDROID__)`。
- **`ag_p74_ss4b` 实测（`stagingsubmitmb=4`，会话 `START_BYTES=4686164`，`rsfilter=0, renderscale=1.0`）**：
  - **高压触发确认**：`[STAGINGSUB-MID]` 从启动加载一直触发至主动 360° 旋转运行期——`#1..#256` (`f=810..813`)、`#320..#896` (`f=2863..2942`)、`#960` (`f=4280`)、**`#1024` (`f=5158`, `mb=7, retired=1`)**，累计 **1,024+ 次** `4 MB` 级 mid-CB 拆分，全程 **`[STAGINGWAIT]` = `0`**。
  - **画面正确性（PASS）**：`ag_p74_ss4b_rot_0..5.png` + `final.png` **7/7 全部干净正常**（含 `5–36 async` 异步编译时段，HUD `27.38–30.04 FPS`，GPU `60.4%–64.0%`），零色块、零缺贴图、零破面。
  - **GPU / CPU / 内存**：`R17TS` `b10..16`: `20.63–21.36 ms/f`（`ident=OK, dropCnt=0`）；`top` 进程 `285%`（`media.module=85.1%`），`top_after` 进程 `292%`（`free=388M`, `Swap=1058M`）；频点 `cpu0..3=2.0GHz`、`cpu4..6=2.8GHz`、`cpu7=2.9GHz`。
- **结论**：`texture_loadSlice()` 内 mid-CB 拆分在 **8× 高压（`4 MB`）** 下依然完全安全正确；已清空 `debug.andwellu.stagingsubmitmb` 恢复默认 `32 MB`。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p74_ss4b_{meta,fpstrace,log,log_session,logcat_sel,top,top_after,freqs}.txt`、`ag_p74_ss4b_rot_0..5.png`、`ag_p74_ss4b_final.png`。

## 77. `[TEXBIG]` 破案 + 零拷贝自旋 `WyBcParPool` 两轮 A/B（`ag_p75_texbig` / `ag_p76_r1,r2`）

- **`[TEXBIG]` 定位（`ag_p75_texbig`，`debug.andwellu.texbig=1`，默认关零开销）**：
  - 启动簇最差帧的 `tex=` **85%–99% 来自仅 2 张巨型 BC1 `2D_ARRAY` 纹理**（而非大量小 2D 纹理）：
    - `dim=5 1024×1024×83 mips=11 fmt=0x431 (BC1_SRGB)`（解码后 **≈443 MB RGBA8**）：`f=791` `143.97ms`、`f=794` `80.17ms`、`f=2863` `97.54ms`、`f=2864` `93.60ms`、`f=2940` **`176.38ms`**（占 `tex=188.20ms` 的 93.7%）、`f=2941` `135.87ms`。
    - `dim=5 512×512×83 mips=10 fmt=0x31 (BC1_UNORM)`（解码后 **≈111 MB RGBA8**）：`f=794` `33.03ms`、`f=2863` `34.03ms`、`f=2941` **`51.80ms`**。
  - 这 6 帧合计 CPU 解码并写出 **`>2.5 GB` RGBA8 像素**，已逼近天玑 9400+ 小核+大核混合带宽上限（~3 GB/s）。
- **改动**（方案 a，100% 零拷贝直写 staging ring，无 `s_parScratch`）：
  - [LatteTextureLoader.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.h)：`WyBcParPool` 升级为 **Dekker `seq_cst` 无锁自旋等待**（`kSpinIters=20000` `yield`，空闲后自动休眠 0% CPU），并将门槛降至 `16384/64`（覆盖 `≥512×512` 单 slice 2D 与 `512×512×83` `mip0` / `1024×1024×83` `mip1`）。
  - [LatteTextureLegacy.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLegacy.cpp)：保留 opt-in `debug.andwellu.texbig=1` 诊断（默认关）。
- **两轮中位数 A/B（`ag_p76_r1/r2` vs §73 `p71_r1/r2`）**：
  - `2700..2999` FPS：`22.58 / 21.85`（中位 `22.22`）→ `23.23 / 21.67`（中位 **`22.45`，`+0.23`，未达 `≥26`**）。
  - `2700..2999` 最长单帧：`388 / 414ms`（中位 `401ms`）→ `390 / 453ms`（中位 **`421.5ms`，未达 `<200ms`**）。
  - `600..899` FPS / 最长单帧：`28.20 / 261.5ms` → **`28.51 FPS / 260.5ms`（`+0.31`）**。
  - 全程均值：`29.35` → `29.31`（噪声）；`dt>35ms`: `207.8 → 208.6/千帧`；严格突发：`53.5 → 51.5`（`51 / 52`）。
  - `[STAGINGWAIT]` = `0`；`R17TS` `b16..27`: `20.86–21.81 ms/f`（`ident=OK, dropCnt=0`）；`top_after` 进程 `251% / 259%`（整机 `43.5% / 48.1%`），`idle=452% / 415%`（零空转 CPU）；频点 `cpu0..3=2.0GHz`、`cpu4..6=2.8GHz`、`cpu7=3.2GHz`；**14/14 截图干净**（`r2_rot_5` 右侧为老人灯笼近距前景，正常几何）。
- **结论与转轨**：方案 a（零拷贝并行解码）已达内存带宽瓶颈、未达 `2700..2999 <200ms / ≥26 FPS` 验收线；按既定路线**保留零拷贝自旋 `WyBcParPool`（无回退、零空转），下一阶段转入方案 b：稳态余量工程**（`draw_execute_continued()` / 描述符缓存等 per-draw CPU 热路径，目标 `renderCpuMs/f` 均值下降）。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p75_texbig_{meta,fpstrace,log,log_session,top,freqs}.txt`、`ag_p76_r{1,2}_{meta,fpstrace,log,log_session,logcat_sel,top,top_after,freqs}.txt`、`ag_p76_r{1,2}_rot_0..5.png`、`ag_p76_r{1,2}_final.png`。

## 78. 方案 b 稳态 `WYCPPROF` 拆账与微优化回退 + 巨型 BC 纹理通用下一步设计（`ag_p77_cpprof` / `ag_p78_r1`）

- **`ag_p77_cpprof` 基线拆账（HEAD `c9b3472d`，`fr=3960..4470`，`dc1≈1328, dcC=2856, 4184 draws/f`，`START_BYTES=7232541`）**：
  - `tot=25.9 ms/f`（`cpprof=1` 自身约 `+8ms/f`；`cpprof=0` 下 `R17M5` 稳态 `b12..14` 均值 **`18.14 ms/f`**，回收 `b19..27` 中位 **`21.26 ms/f`**）。
  - 分项：`other=5.93 ms/f`（含 `tryRec=0.78`）、`cont=4.24`、`setRP=3.25`、`beg=2.74`、`vkDrw=2.26`、`buf=1.92`、`desc=1.44`、`idx=1.18`、`unif=1.05`、`pipe=0.80`。
  - 频点：`cpu0..3=2.0GHz`、`cpu4..6=2.8GHz`、`cpu7=3.2GHz`；`media.module=85.1%`。
- **`ag_p78_r1` 实验（`wyPfFbo` O(1) 缓存 + `draw_setRenderPass` 诊断标志静态合并，已回退）**：
  - 稳态 `b12..14`：`renderCpuMs/f` **`18.14 → 18.14 ms/f`**（`Δ=0.00`）；回收 `b19..27`：`21.26 → 21.41 ms/f`（噪声）。
  - 全程均值 `29.34 FPS`（`p76` `29.31`），`R17TS b16..27 = 21.18–22.00 ms/f`（`ident=OK, dropCnt=0`），`top_after 266%`（`free=227M, Swap=1087M`），**7/7 截图干净**（HUD `28.71–30.04 FPS`）。
  - 判定：分支/诊断调用合并仅省 ~0.1ms 级，远未达 `−3.0 ms/f` 立项线，**已回退 `VulkanRendererCore.cpp`**。
- **巨型 BC 纹理通用下一步设计（针对 §77 `1024×1024×83 ≈443MB` / `512×512×83 ≈111MB` 带宽瓶颈）**：
  1. **首选推荐：GPU Compute Shader 直解 BC1–BC5（bit-exact、零额外 RAM、零 LOD 闪烁）**：
     - 通用机制（无游戏/psHash 白名单）：Android/Mali 无硬件 BCn（`textureCompressionBC=false`）时，不再在 CPU 端将 `55 MB` BC1 解码膨胀 **`8×`** 为 `443 MB` RGBA8 写 DDR；改为直接上传原始 `55 MB` 压缩块到 staging `VkBuffer`，通过通用 `VkComputePipeline` 在 **Mali-G925 MC12（12 核）** 上并行解码直写 `VK_IMAGE_USAGE_STORAGE_BIT` 目标纹理（SRGB 纹理使用 `RGBA8_UNORM` storage image + `RGBA8_SRGB` sampled view / `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT`）。
     - 预期收益：staging 写入带宽 **`−8×`（`443 MB → 55 MB`）**，CPU 解码耗时 **`176 ms → ~0 ms`**，GPU 计算解码约 `4–8 ms`（预计启动簇 `2700..2999` 最大单帧 **`390–455 ms → <60–80 ms`**，并同步消除 Cold Lap 1 流式纹理 CPU 尖峰）。
  2. **备选：时间片/按 mip 懒解码**（`decodedBytes ≥ 64MB` 的新数组先上传 `mip ≥ 2` 尾链 `~27MB`，其余 slice 分 4–8 帧后台解码，仅作 GPU compute 不可用时的 fallback）。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p77_cpprof_{meta,fpstrace,log,log_session,top,freqs}.txt`、`ag_p78_r1_{meta,fpstrace,log,log_session,logcat_sel,top,top_after,freqs}.txt`、`ag_p78_r1_rot_0..5.png`、`ag_p78_r1_final.png`。

## §79 P0 巨型 BC1 数组重复重载实锤 + P1 GPU Compute BC1/BC3 直解（`WyBcGpu`，默认 ON）

- **P0 结论（`ag_p79_texbig_p0`，增强 `[TEXBIG]` 输出 `tex/phys/mip/seq/reason/decMB/cmpMB/took`）**：
  - `1024×1024×83 mips=11 fmt=0x431 (BC1_SRGB, dec=442.7MB / cmp=55.3MB)` 共上传 6 次（合计 689.8ms）：同 `tex=0x...35f670 phys=0x309e1000` 在 `f=777 seq=1 new (166.11ms)`、`f=780 seq=2 reload (83.74ms)`、`f=2803 seq=3 reload (76.97ms)`、`f=2804 seq=4 reload (78.13ms)`；另一 `tex=0x...548a90 phys=0xac455000` 复用同一 `mip=0x309e1000` 在 `f=2888 seq=1 new (168.31ms)`、`f=2889 seq=2 reload (116.54ms)`。
  - `512×512×83 mips=10 fmt=0x31 (BC1_UNORM, dec=110.7MB / cmp=13.8MB)` 共 3 次（97.5ms），同样存在 `seq=2 reload` 与复用 `mip=0x31f84200`。
  - **两因素并存**：重复 `reload` 占 45%，但即使仅 `seq=1 new` 单次也达 `166–168ms` / `36.6–39.9ms`，必须通过 GPU compute 直解突破 CPU/DDR 带宽上限。
- **P1 实现（`WyBcGpu.h`、`WyBcGpuDecodeSpv.h`、`VKRMemoryManager.cpp`、`LatteTextureVk.h/.cpp`、`Renderer.h`、`VulkanRenderer.h/.cpp`、`LatteTextureLoader.h/.cpp`）**：
  - 新增预编译 SPIR-V 1.0 compute shader（`glslc -O --target-env=vulkan1.0`，`rgba8ui` `uimage2DArray` + `std430` SSBO，整数公式与 `wyDecodeBCColorPal`/`wyDecodeBCAlphaPalUnorm` 逐位一致，覆盖 `BC1_UNORM`/`BC1_SRGB`/`BC3_UNORM`/`BC3_SRGB`、`2D/2D_ARRAY/CUBEMAP`、解码大小 ≥1MB）。
  - CPU 仅通过既有 `wyForEachBCBlock` 将块反平铺写入 staging ring（**8× 压缩字节**，`BC1` 55.3MB vs 442.7MB RGBA8），`wyFlushBcGpuBatch()` 按 mip 合并单次 `uimage2DArray` 视图并 dispatch，单 barrier 回切默认布局。
  - Staging buffer 按需附加 `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`，image 按需附加 `VK_IMAGE_USAGE_STORAGE_BIT`（保留 `MUTABLE_FORMAT`），零描述符池泄漏（按 `m_countCommandBufferFinished` 回收 view/pool）。
  - Android 默认 **ON**（`debug.andwellu.bcgpu=0` 可回退 CPU 解码）。
- **同 APK 受控 A/B（`ag_p81_bcgpu_0` vs `ag_p80_bcgpu_1` / `ag_p81_bcgpu_1`，kpad 25079RPDCC）**：
  - `[BCGPU] ready: align=64 maxRangeMB=64 storageImgUint=1 minDecMB=1`；`[BCGPU-FLUSH]` 几乎全 `<2ms`（仅一次 830 slices `2.26ms`），`[BCGPU-MID]` 0 次。
  - `1024×1024×83` 6 次总计：`667.3ms → 187.8 / 198.5ms`（**−474.2ms，−71.1%，3.45×**）；其中 `seq=1` `145.0/146.4 → 57.6–74.6ms`（−53.3%），`seq=2/3/4` `82.4–103.4 → 8.2–21.8ms`（**−84.5%，6.5×**）。
  - `512×512×83` 3 次总计：`101.1ms → 61.8 / 61.9ms`（**−39.3ms，−38.8%**）；`seq=2` `26.21 → 4.61ms`（r2 含 6.45ms alloc 为 12.87ms）。
  - **`600..899`**：`28.49 FPS / max 263.0ms → 28.86–28.90 FPS / max 191.0–195.0ms`（**+0.39 FPS，−70ms**）。
  - **`2700..2999`**：`22.10 FPS / max 496.0ms → 23.32–23.36 FPS / max 264.0–365.0ms`（**+1.24 FPS，−181.5ms**）。
  - **`3300..3599` 稳态**：`29.86 → 29.96–30.01 FPS`；`R17TS b10..14` `20.78–20.93 → 20.69–21.30ms/f`（`ident=OK`、`dropCnt=0`）；`R17M5 b12 renderCpuMs/f` `18.07 → 17.93–18.01ms/f`；截图 `rot_0/2/4/final` 干净无伪影。
- **下一步（待办）**：
  1. 排查 `bcgpu=1` 下 `seq=1`（`69–71ms`）相比 `seq=2`（`8.2–12.5ms`）多出的 ~55ms CPU 开销（疑 `def=0` 首见路径或冷页缺页）；
  2. 排查 `seq=2/3/4` 重复触发 `LatteTexture_ReloadData` 的原因（`LatteTC_HasTextureChanged` vs `swizzleChanged`）；
  3. 修正 `run_ag_p80_bcgpu.ps1` 拖拽坐标避开 TV/GamePad 切换按钮，补齐全角度 6/6 TV 截图与长跑/回收期验证。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p79_texbig_p0_*`、`ag_p80_bcgpu_1_*`、`ag_p81_bcgpu_{0,1}_*`。

## §80 `WyBcGpu` 复核验收（默认改回 OFF）、`bcgpu_verify` 零误差、`seq=1` 与 `_botwLargeTexHax` 根因闭合

- **默认策略回调**：按 §79 复核指令将 [WyBcGpu.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/WyBcGpu.h) 默认改回 **OFF**（仅 `debug.andwellu.bcgpu=1` 开启）；并在 `wyRingInit()` 中预热 `wyBcGpuEnsureInit()`。
- **逐字节校验（`ag_p83_verify_1`，`debug.andwellu.bcgpu_verify=1`）**：新增 `VulkanRenderer::texture_verifyBcGpuSlice()` GPU→CPU 读回与 CPU 解码输出逐字节 `memcmp`，**6/6 全 PASS（`29,390,848 bytes`，`mismatch=0`）**：
  - `2D BC3_SRGB 876×840` (`2,943,360B`)、`2D_ARRAY BC1_SRGB 1024×1024` (`4,194,304B`)、`2D BC1_UNORM 2000×1600` (`12,800,000B`)、`2D_ARRAY BC1_UNORM 512×512` (`1,048,576B`)、`2D_ARRAY BC3_SRGB 128×128` (`65,536B`)、`2D BC1_SRGB 2048×1024` (`8,388,608B`)。
- **两大根因闭合**：
  1. **`seq=1` 多出的 ~44–63ms（`ag_p84_split_1`）**：`[TEXBIG]` 补齐 `bbu/beg/sup/det/zc/gpuRec/acc/rst/end` 后，`seq=2/3/4` 各项之和与 `took=` 误差仅 **`0.30–0.40ms`**（`1024×1024×83` `8.26–21.16ms`，`512×512×83` `5.18ms`）；而 `seq=1`（`def=0`）未归因缺口（`1024×1024×83` `44.38–63.45ms`、`512×512×83` `20.66–20.96ms`）100% 来自 [LatteTextureLoader.cpp:885](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.cpp#L885) 的 `tex->AllocateOnHost() → vkAllocateMemory(443MB / 111MB)` 内核页分配（`bcgpu=0` 下同样存在 ~60ms 差值）。
  2. **冗余 `seq=3/4` 重载（`[TEXRELOAD-WHY]`）**：上游 Cemu 的 `_botwLargeTexHax`（[LatteTextureCache.cpp:400-415](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureCache.cpp#L400-L415)）在 `f=2888` 内容哈希变更为 `0xae890214` 后，下一帧 `f=2889` **哈希完全未变（仍为 `0xae890214`）** 仍强制整张重载 442.7MB。
- **完整 2×2 A/B（`bcgpu=0`: `ag_p81_bcgpu_0`/`ag_p84_split_0` vs `bcgpu=1`: `ag_p82_diag_1`/`ag_p84_split_1`，kpad 25079RPDCC，6/6 TV 视角拖拽已修正为 `input swipe 2502 1440 2760 1440 900`）**：
  - **`600..899`**：中位 `28.54 FPS / max 248ms` → **`28.84 FPS / max 188ms`**（+0.30 FPS，−60ms，**PASS**）。
  - **`2700..2999`**：中位 `21.71 FPS / max 445.5ms` → **`23.94 FPS / max 334.5ms`**（+2.23 FPS，−111ms，**仍未达 ≥26FPS / <200ms 验收线**）。
  - **`3300..3599` 稳态**：中位 `29.93 / 49.5ms` → **`29.96 / 47.5ms`**；全程均值 `28.60 → 28.71 FPS`（**PASS，无回退**）。
  - **6/6 TV 截图**：`rot_0..5` + `final` 全部 `3.9–5.9MB` 真实 TV 画面干净无伪影。
- **结论**：按验收线要求，**`WyBcGpu` 保持默认 OFF**（opt-in `debug.andwellu.bcgpu=1`），作为已验证无误的 2.23 FPS / −111ms 加速能力保留；下一步主攻：① `vkAllocateMemory(443MB)` 首次分配开销（大纹理预分配/子分配或延迟提交）；② 在确保过场视频后地形正确性的前提下收敛 `_botwLargeTexHax` 冗余重载；③ 拆分 `2700..2999` 非巨型数组纹理的剩余突发。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p82_diag_1_*`、`ag_p83_verify_1_*`、`ag_p84_split_{0,1}_*`、`ag_p81_bcgpu_0_*`。

## §81 `[DEDALLOC]` 量化实锤 + `wyDetileBCBlocksToLinear()` 单线程化（`max 445.5→244.0ms`）

- **`[DEDALLOC]` 量化（[VKRMemoryManager.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.cpp#L1046-L1060)，≥2ms 记录）**：
  - `s_dedTexThreshold` 默认 `16MB`，所有 `≥16MB` 纹理均同步走内核 `vkAllocateMemory(dedicated)`。
  - 每次启动稳态前 `[DEDALLOC]` 合计 **`166–177ms`**：`442MB`（`1024×1024×83`）稳定 **`50.76–63.19ms`**、`110MB`（`512×512×83`）稳定 **`17.85–26.23ms`**、`21MB`（`2048×2048`）`2.76–7.01ms`。
  - 例如 `ag_p85_prof_1` `f=2928`（`totW=116.80ms / tex=114.77ms`）中，仅两次 `[DEDALLOC]`（`61.98 + 22.29 = 84.27ms`）即占 `tex=` 的 **73.4%**，真实 `bcgpu` 工作仅 `21.68ms`。
- **单线程 detile 修复（[LatteTextureLoader.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLoader.h#L2067-L2155)）**：
  - 对照 `ag_p85_prof_1`（`bcgpu=1 + bcpar=1`）vs `ag_p86_bcgpu1_bcpar0`（`bcgpu=1 + bcpar=0`）发现：`bcgpu=1` 下 CPU 仅做轻量 8/16B 块反平铺拷贝，唤醒 LITTLE 核 `WyBcParPool` 反而更慢且引入 `~62–68ms` off-CPU 调度等待（`f=2845` `totW=147.84ms/totC=79.15ms` → `f=2808` `totW=85.31ms/totC=66.42ms`，`2700..2999 max` `302→238ms`）。
  - 为 `wyForEachBCBlock` 增加 `UseParPool = true` 模板参数，`wyDetileBCBlocksToLinear()` 固定传 `UseParPool = false`（完全不影响 `bcgpu=0` 的 CPU 解码路径）。
- **两轮验证（`ag_p87_st_r1` / `ag_p87_st_r2`，kpad 25079RPDCC，`bcgpu=1`，默认 `bcpar`，6/6 TV 截图全部 `4.2–5.9MB` 干净）**：
  - **`1024×1024×83` 6 次 `det=` 总计**：`87.2ms → 46.27 / 48.25ms`（**−46%，1.88×**；`f=795 seq=2` 总计仅 **`9.53ms`**，`f=2960 seq=1 det=` 仅 **`5.71ms`**）。
  - **`512×512×83` 3 次 `det=` 总计**：`14.3ms → 6.97 / 7.21ms`（**−50%，2.05×**；`f=2871 seq=2` 总计仅 **`4.30ms`**）。
  - **`600..899`**：中位 **`28.84 FPS / max 186.0ms`**（r1 `28.86/191ms`、r2 `28.81/181ms`，vs `bcgpu=0` `28.54/248ms`）。
  - **`2700..2999`**：中位 **`23.67 FPS / max 244.0ms`**（r1 `23.71/275ms`、r2 `23.62/213ms`，vs `bcgpu=0` `21.71/445.5ms` → **+1.96 FPS / −201.5ms，−45.2%**）。
  - **`3300..3599` 稳态**：中位 **`29.97 FPS / max 49.5ms`**；全程均值 **`28.72 FPS`**（r1 `28.84`、r2 `28.60`）。
- **结论**：按验收线（`2700..2999` 中位 `≥26 FPS / max <200ms`），**`WyBcGpu` 仍保持默认 OFF**（仅 `debug.andwellu.bcgpu=1` 开启），但已把 `bcgpu=1` 的启动簇峰值压到 **`213–275ms`（中位 `244ms`）**；剩余差距已精准收敛至：① `vkAllocateMemory(442/110MB)` 每次启动 `166–177ms` 内核页分配；② `_botwLargeTexHax` 在哈希未变时触发的 `seq=3/4` 冗余整张重载。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p85_prof_1_*`、`ag_p86_bcgpu1_bcpar0_*`、`ag_p87_st_{r1,r2}_*`。

## §82 `dedtexmb=512` 负结果 + 内存余量与 `_botwLargeTexHax` 审计（保持默认 OFF）

- **kpad 内存与驻留实测（`ag_p87_st_r1`）**：
  - 系统余量：`MemTotal=15,521MB`、`MemAvailable=4,938MB`、`SwapUsed=1,082MB`（恒定）。
  - `f=2700 texUsed=807MB (ded=575+heap=231)/3627MB` → `f=3000 texUsed=2,081MB (ded=1,172+heap=908)/3306MB`，证明 `0x309e1000` 与 `0xac455000` 两张 `442MB` 数组在 `f=3000` **同时驻留**（无 freed block 可零成本复用）。
- **`debug.andwellu.dedtexmb=512` 负结果（`ag_p88_ded512`，`bcgpu=1`）**：
  - 非独立 `vkAllocateMemory`（`[CHUNKALLOC]`）耗时与 `[DEDALLOC]` 完全一致：`442MB` `56.21 / 66.44ms`（vs `53.94–63.19ms`）、`110MB` `25.85 / 22.87ms`（vs `17.85–26.23ms`）——瓶颈是 Mali UMA 内核物理页分配/清零（~7–8GB/s），与 `VkMemoryDedicatedAllocateInfo` 无关。
  - `600..899` `28.45 FPS / 191ms`，`2700..2999` `22.64 FPS / 230ms`（且 `fr=2803` `230ms` 内无任何 `442/110MB` 分配）。且抬高 `dedtexmb` 会劣化 LRU 回收归还 OS 能力，**保持默认 `dedtexmb=16`**。
- **`_botwLargeTexHax` 审计（[LatteTextureCache.cpp:400-415](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureCache.cpp#L400-L415)）**：
  - 上游注释放明因 `LatteTexture_CalculateTextureDataHash` 仅按 `2048B` 步长采样，可能漏检视频回放后的部分覆写，故哈希变化后下一帧强制补做一次整张重载。
  - 在 `bcgpu=1` 单线程 detile 下该冗余重载仅 `9.37–18.58ms`，并非 `213–275ms` 最长帧主因；按要求不盲删、不硬凑，保持原语义。
- **结论**：因 `2700..2999` 仍未达 `≥26FPS / <200ms`，**`WyBcGpu` 继续保持默认 OFF**（opt-in `debug.andwellu.bcgpu=1`）；后续若用户批准预留 ~442MB 异步预分配 slab（或在非巨型 2D 世界流式加载突发上继续攻坚），可再突破最后 `~2.3FPS / 44ms` 差距。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p88_ded512_*`。

## §83 用户拍板选项 B（不预留 442MB slab）+ `fr=2803/2870/2790` 世界首帧突发拆解

- **决策确认**：按用户拍板选 B，**不预留启动/加载期 ~442MB 常驻大 slab**，保持默认 `dedtexmb=16`；`WyBcGpu` 在未达 `2700..2999 ≥26FPS / <200ms` 前继续保持默认 **OFF**（opt-in `debug.andwellu.bcgpu=1`）。
- **三轮最长帧精确对账（`ag_p88_ded512 f=2804` `230ms`、`ag_p87_st_r1 f=2871` `275ms`、`ag_p87_st_r2 f=2791` `213ms`）**：
  - 三次均为同一**世界入口首帧**：`dc` 从 `376` 突增至 `3032–3075`、`vtx` 从 `8K` 突增至 `2.14M–2.34M`、`frF`（`wyFrForced`）从 `4` 突增至 `145–146`。
  - 在 `ag_p88_ded512 f=2804`（`230ms`）中：
    - 4 条 `[TEXBIG]` 合计 `27.12ms`，其中 `1024×1024×83` 仅 **`9.75ms`**、`512×512×83` 仅 **`4.42ms`**；另两次 `[STAGINGALLOC]` `idx=3`（`7.63ms`）和 `idx=4`（`3.88ms`）共 **`11.51ms`** 恰好落在 `512×256×1`（`8.31ms`）与 `1024×1024×1`（`4.64ms`）内——**`[TEXBIG]` 真实纹理工作仅 `15.61ms`**。
    - 其余 `~203ms` 来自**非巨型数组**的首帧综合突发：大量 `<3ms` 2D 世界纹理首次创建上传、`dc=376→3032` 的首批顶点/索引/uniform 上传与绘制、以及 `11.51ms` 的同步 `STAGING` 块分配。
- **当前最佳可达指标（`bcgpu=1` + 单线程 `detile`，`ag_p87_st_{r1,r2}`）**：
  - `600..899`：`28.84 FPS / max 186ms`（vs `bcgpu=0` `28.54 / 248ms`）。
  - `2700..2999`：**`23.67 FPS / max 244.0ms`**（r1 `23.71/275ms`、r2 `23.62/213ms`，vs `bcgpu=0` `21.71/445.5ms` → **+1.96 FPS / −201.5ms**）。
  - `3300..3599` 稳态：`29.97 FPS / max 49.5ms`；`R17TS` `20.7–21.3ms/f`（`ident=OK`、`dropCnt=0`）；`bcgpu_verify` 6/6 PASS（`0 mismatch`）；6/6 TV 截图干净。
- **下一步**：继续保持 `WyBcGpu` 默认 OFF，围绕世界入口首帧 `f=2804/2871`（`<1MB` 小 BC 纹理批量 GPU 化、非巨型 2D 首帧创建/绘制与 `STAGING` 分配）推进；不引入白名单/有损/空间重建/442MB 常驻预留。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p88_ded512_*`、`ag_p87_st_{r1,r2}_*`。

## §84 `[TEXFRAME]` 逐帧汇总与 `bcgpuminkb=256` 最佳阈值收敛

- **诊断能力**：[WyBcGpu.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/WyBcGpu.h) 新增 `debug.andwellu.bcgpuminkb`；[LatteTextureLegacy.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLegacy.cpp) 在 `texbig=1` 下新增 `[TEXFRAME]`（输出 `totMs>=25` 或 `n>=20` 的帧，拆分 `big>=3ms` 与 `sm<3ms`）。
- **阈值扫描（`ag_p89_kb1024` / `ag_p89_kb256` / `ag_p89_kb64`，kpad 25079RPDCC，`bcgpu=1`）**：
  - `f=51`（`n=13–14`）：`42.86ms` → **`37.55ms`**（256KB）vs `41.45ms`（64KB）。
  - `f=769/795`（`n=36`）：`86.31ms` → **`69.55ms`**（**−19.4%**）vs `86.00ms`（64KB）。
  - 世界入口首帧（`n=308–319`）：`87.10ms` → **`59.21ms`**（**−27.89ms，−32.0%**）vs `74.45ms`（64KB）。
  - `n=75` 帧：`16.21ms` → **`13.00ms`** vs `12.65ms`（64KB）；`n=56` 帧：`27.17ms` → **`18.28ms`**（**−32.7%**）vs `23.98ms`（64KB）。
  - **`600..899`**：`28.86/199ms` → **`29.00/191ms`**（256KB，首次达 29.00 FPS！）vs `28.86/189ms`（64KB）。
  - **`3000..3299`**：`28.97/53ms` → **`30.03/45ms`**（256KB，+1.06 FPS）vs `30.03/47ms`（64KB）。
- **结论**：`256KB`（对应 `256×256` 及以上 BC1/BC3 纹理）为最优阈值，已设为 `WyBcGpu::MinDecodedBytes()` 默认值；`WyBcGpu::IsEnabled()` 因 `2700..2999` 仍未达 `≥26FPS / <200ms`（当前 `21.90–24.71 FPS / 223–253ms`）继续保持默认 **OFF**（opt-in `debug.andwellu.bcgpu=1`）。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p89_kb{1024,256,64}_*`。

## §85 `256KB` 默认阈值全量校验 + `2700..2999` 完整 `WYCPPROF`/`BEGPROF`/`TEXFRAME` 拆账

- **`256KB` 默认阈值验证（`ag_p90_256_verify`，commit `c78ad505`，kpad 25079RPDCC）**：
  - **`[BCGPU-VERIFY]`**：**6/6 PASS（`mismatch=0`，`28,789,888 bytes`）**，覆盖 `2D BC3_SRGB 732×800`、`2D_ARRAY BC1_SRGB 1024×1024`、`2D BC1_UNORM 2000×1600`、`2D_ARRAY BC1_UNORM 512×512`、`2D_ARRAY BC3_SRGB 128×128`、`2D BC1_SRGB 2048×1024`。
  - **`R17TS`（b11..15）**：`20.74–21.27 ms/f`（`ident=OK`、`dropCnt=0`）。
  - **资源与频率**：`free=1,128 MB`、`SwapUsed=1,081 MB`、`cpu0..3=2.0GHz / cpu4..6=2.8GHz / cpu7=3.2GHz`（无降频）；`top` 进程 `333%/800%`（`41.6%`）、整机 `504%/800%`（`63.0%`）；**`6/6 TV` + `final` 截图全部 `4.3–6.0 MB` 干净无伪影**。
- **`2700..2999` 全量拆账（`ag_p90_256_prof`，`bcgpu=1, cpprof=1, begprof=1, texbig=1`）**：
  - **世界入口首帧 `f=2788`（`n=308` 新纹理）**：`BEGPROF totW=74.59ms / totC=64.43ms`（`tex=63.89ms`、`shd=1.77`、`mrt=2.98`、`rest=5.95`）；`TEXFRAME=58.59ms`（`big>=3=28.06`、`sm<3=30.52`）；**`[STAGINGALLOC] idx=3 32MB = 9.44ms`** 恰好落在本帧。
  - **双大数组创建帧 `f=2870`（`n=9`）**：`BEGPROF totW=130.39ms / totC=125.95ms`（`tex=127.32ms`），`TEXFRAME=110.63ms`（`big>=3=103.42`），其中约 `80ms` 为 `[DEDALLOC] vkAllocateMemory(442+110MB)`（按用户选 B 不预留 ~442MB slab）。
  - **首世界 `WYCPPROF`（`f=2820..3090`，`dcC=2770..2834`）**：首桶 `f=2820` `tot=31.72ms/f`（`beg=3.73`、`pipe=1.95` vs 稳态 `0.80`、`buf=2.10`[`vb=0.21,up=0.09,sr=0.13`]、`cont=5.37` vs `4.12`、`setRP=3.66`、`vkDrw=2.50`、`desc=1.46`、`idx=1.23`、`unif=0.99`、`other=7.49`[`tryRec=0.62`]）；`f=2880` 因 `f=2870` `DEDALLOC` 拉高 `beg=7.98`；稳态 `f=3000..3090` 回落至 `26.03–26.75ms/f`（`cpprof=1` 含剖析开销）。
- **结论**：`2700..2999` 全部毫秒已 100% 闭合。因选 B 不预留 ~442MB slab，且 `f=2870` 含 `~80ms` 不可消除的内核 `vkAllocateMemory(442+110MB)`，`WyBcGpu` 按红线继续保持默认 **OFF**（opt-in `debug.andwellu.bcgpu=1`）；后续可围绕 **`STAGING idx=3`（`9.44ms`）** 与 **首世界 `f=2788` `tex=58.59ms`（`sm<3=30.52ms`）/ `other=6.7–7.5ms/f` / `cont=4.1–5.4ms/f`** 继续推进。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p90_256_{verify,prof}_*`。

## §86 非阻塞 `STAGING` 扩容前回收 + `wyFlushBcGpuBatch` cache flush 合并

- **两项零额外常驻内存通用优化**：
  1. [VKRMemoryManager.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.cpp#L191-L202)：`STAGING` 环扩容（`allocateAdditionalUploadBuffer`）前先做一次非阻塞 `ProcessFinishedCommandBuffers()` 并重扫已有 chunk（受 `!m_inBudgetReclaim` 保护），优先零成本复用已完成的 32MB 块。
  2. [VulkanRenderer.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp) + [VulkanRenderer.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h)：将 `wyFlushBcGpuBatch()` 中的 `vkFlushMappedMemoryRanges` 从每 slice 1 次（`1024×1024×83` 为 913 次驱动调用）合并为按 `VkDeviceMemory` 连续区间 **1–2 次**（offset/size 天然 128B 对齐，满足 Mali `nonCoherentAtomSize`）。
- **两轮非 prof 验证（`ag_p91_r1` / `ag_p91_r2`，kpad 25079RPDCC，`bcgpu=1`, `256KB` 默认阈值，6/6 TV + final 截图全部 `4.1–5.9MB` 干净无伪影）**：
  - **`[STAGINGALLOC] idx=3`（32MB）**：`9.44ms → 6.32 / 5.56ms`（中位 `5.94ms`，**−37%**；因 `f=2855` 当前 CB 未提交时 308 张纹理仍实际占满 96MB）。
  - **`[TEXFRAME]` 世界入口（`n=308`）**：`58.07 / 59.94ms`（中位 **`59.01ms`**，vs `1024KB` `87.10ms` **−32.2%**）；`n=35` `2.41 / 1.76ms`。
  - **`600..899`**：`28.81/212ms`、`28.85/178ms` → 中位 **`28.83 FPS / max 195.0ms`**。
  - **`2700..2999`**：`23.33/215ms`、`22.68/252ms` → 中位 **`23.01 FPS / max 233.5ms`**（vs `bcgpu=0` `21.71/445.5ms` → **+1.30 FPS / −212.0ms，−47.6%**）。
  - **`3300..3599` 稳态**：`30.01/47ms`、`29.85/54ms` → 中位 **`29.93 FPS / max 50.5ms`**；`R17TS b12..15` `20.68–21.41ms/f`（`ident=OK`、`dropCnt=0`）。
  - **内存与 CPU**：`free=984 / 1,768 MB`、`SwapUsed=1,081 / 1,126 MB`、`top` 进程 `329% / 333%`（`41.1%–41.6%`）、整机 `58.4%–60.6%`；全程 `28.59 / 28.63 FPS`。
- **结论**：因 `2700..2999` 仍未达 `≥26FPS / <200ms`，**`WyBcGpu` 保持默认 OFF**（opt-in `debug.andwellu.bcgpu=1`）；但两项通用机制均零额外常驻内存且无回退，保留并推送。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p91_{r1,r2}_*`。

## §87 `wyFlushBatchUpload()` cache flush 合并（零额外内存，同时惠及 `bcgpu=0/1`）

- **通用改动**：
  - [VulkanRenderer.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h) + [VulkanRenderer.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp)：为 `wyFlushBatchUpload()` 增加 3 个标量字段（`m_wyBatchUploadMem` / `FlushMin` / `FlushMax`），将 `texture_loadSlice()` 批量路径中每 mip/slice 的 `vkFlushMappedMemoryRanges` 合并为每个 `VkBuffer` batch **仅 flush 1 次**（覆盖 `<256KB` 及非 `BC1/BC3` 纹理，非批量路径与 aspect 不匹配回退仍即时 flush，零额外内存）。
  - [LatteTextureLegacy.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteTextureLegacy.cpp)：`[TEXFRAME]` 追加 `gpuN / cpuBcN / nonBcN` 分布字段（注：`g_wyTbGpuCnt` 仅在 `tex->depth>=16 && max(w,h)>=512` 的 `l_tbSub` 路径递增，故 `2D` 纹理计入 `cpuBcN`）。
- **非 prof 验证（`ag_p92_r1`，kpad 25079RPDCC，`bcgpu=1`, `256KB` 默认阈值）**：
  - **`f=788`（`n=372` 新纹理）**：`123.3–127.2ms →` **`102.57ms`**（**−22.6ms，−18.1%**）。
  - **`[STAGINGALLOC]`**：`idx=0..3` `1.15 / 3.00 / 4.54 / 4.93ms`（全部 `<5ms`）。
  - **`600..899`**：`28.81 FPS / max 192ms`。
  - **`2700..2999`**：`23.19 FPS / max 234ms`（vs `bcgpu=0` `21.71 / 445.5ms` → **+1.48 FPS / −211.5ms**）。
  - **`3000..3299`**：`29.74 FPS / max 50ms`；**`3300..3599` 稳态**：**`30.02 FPS / max 47ms`**；全程 **`28.75 FPS`**（`5,146f`）。
  - **资源与画面**：`free=1,630 MB`、`SwapUsed=1,126 MB`、`top` 进程 `340%/800%`（`42.5%`）、整机 `60.6%`；**`6/6 TV + final` 截图全部 `4.1–5.1 MB`**，目检 `rot_1/rot_3` 干净无伪影（左上角 OSD `FPS: 30.07, GPU: 61.8% / 20.55ms/f`）。
- **结论**：因 `2700..2999` 仍未达 `≥26FPS / <200ms`，**`WyBcGpu` 继续保持默认 OFF**（opt-in `debug.andwellu.bcgpu=1`）；该改动零额外常驻内存、无回退且明显降低启动 `n=372` 突发帧耗时，保留并推送。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p92_r1_*`。

## §88 `2700..2999` 超额时间预算完整拆账（重大发现：`renderCpu=17.89` vs `wall=42.11ms/f`）

- **超额时间预算（`ag_p92_r1`，`2700..2999` 共 300 帧，`totMs=12,939ms`，`avg=43.13ms/f`，`23.19 FPS`）**：
  - 达到 `26 FPS`（`11,538ms`）需累计省 **`1,401ms`**（`−4.67ms/f`）；达到 `30 FPS`（`10,000ms`）需省 **`2,939ms`**（超 `33.33ms` 累计 **`3,096ms`**）。
  - 分桶占比：
    - `>=100ms`：仅 `8` 帧，`totMs=1,087ms`，超额 **`820ms`（26.5%）**（如 `f=2808` `234ms`、`f=2897` `152ms`）。
    - **`50..99ms`：`65` 帧，`totMs=3,669ms`，超额 `1,503ms`（48.5%，最大单一分桶！）**——大量帧 **无任何 `[TEXFRAME]` 纹理加载**（如 `f=2820` `85ms dc=4662`、`f=2861` `81ms dc=3900`、`f=2867` `71ms`、`f=2872` `68ms`）。
    - `35..49ms`：`98` 帧，`totMs=4,021ms`，超额 **`755ms`（24.4%）**。
    - `<35ms`：`129` 帧，`totMs=4,162ms`，超额 `19ms`（0.6%）。
- **决定性交叉证据（`ag_p92_r1` 同窗 `R17M5 bucket=10` & `R17TS bucket=9`）**：
  - **`R17M5 bucket=10`（`f=2701..3000`）**：`wallMs/f = 42.11ms`、**`renderCpuMs/f = 17.89ms`**、**`fenceWaitMs/f = 0.00ms`**；
  - **`R17TS bucket=9`（`fr=3001`）**：**`totalGpuMs/f = 20.34ms`**（`ident=OK`、`dropCnt=0`）。
  - **缺口 `42.11 − 17.89 = 24.22ms/f`（占总帧时长 57.5%，300 帧累计 `7,266ms`）完全位于 `renderCpuMs` 与 GPU `fenceWaitMs` 之外**——即主要发生在**模拟线程/客端 CPU（世界首载 `.sbfres` 解压/I/O/JIT 热点 + OS 调度/`media.module` 抢占 85.1% 核）向 `LatteThread` 供给命令的阶段**，而非 Vulkan 渲染或 GPU 瓶颈。
- **结论与战略转向**：
  - `WyBcGpu` 保持默认 **OFF**（opt-in `debug.andwellu.bcgpu=1`），当前渲染端已压至稳态与冷窗均 `renderCpuMs/f ≈ 17.9–18.2ms`、`totalGpuMs/f ≈ 20.3–21.4ms`（均远低于 `33.33ms/f`）。
  - 继续在 Vulkan 渲染端做微小削减**无法填平 `24.22ms/f` 的渲染外缺口**；下一步应专项测量 `wallMs − renderCpuMs − fenceWaitMs`（即 `idle` / guest CPU command buffer 供给 / 客端 I/O 解压 / 线程唤醒延迟），从供给侧攻破 `2700..2999` 的 `1,401ms` 缺口。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p92_r1_{fpstrace,log}.txt`。

## §89 `wallprof=1` 实锤渲染外缺口：限速/vsync/fence 全 0，100% 为客端命令供给等待

- **验证（`ag_p93_wp`，`wallprof=1, bcgpu=1, 256KB`，kpad 25079RPDCC，世界入口簇落在 `3000..3299`）**：
  - **加载期对照 `2700..2999`（`n=300`）**：`wall=33.27ms/f`、`cpCpu=12.78ms/f`、`swp=0.43ms/f`（`sAcq=0.00 / sFnc=0.00 / sWAv=0.00 / sPrs=0.36 / sPW=0.00`）、`wall−cpCpu−swp=20.06ms/f`。
  - **世界入口簇 `3000..3299`（`n=300`）**：`wall=43.48ms/f`（`max=253.18ms`）、`cpCpu=20.02ms/f`（`tCpu=20.53`）、`swp=0.66ms/f`（`sAcq=0.00 / sFnc=0.00 / sWAv=0.00 / sPrs=0.60 / sPW=0.00`）、**`wall−cpCpu−swp=22.80ms/f`**。
  - **最大超额分桶 `50..99ms`（`n=56` 帧）**：`avgWall=56.36ms/f`、`avgCpCpu=22.84ms/f`、`avgSwp=1.74ms/f`（`sPrs=1.69`，其余 `sAcq/sFnc/sWAv/sPW` 全 `0.00ms`）、**`avgGap(w−c−s)=31.78ms/f`（占 56.4%）**！
    - 典型帧：`f=3038` `wall=71.2 / cpCpu=18.1 / gap=47.7ms`、`f=3049` `59.5 / 18.4 / gap=40.8ms`、`f=3057` `62.3 / 17.2 / gap=44.7ms`。
    - 极端尖峰：`f=3035` `wall=114.8 / cpCpu=4.4 / gap=109.8ms`、`f=3041` `wall=125.1 / cpCpu=21.8 / gap=102.9ms`。
- **结论**：
  - **彻底排除**：`vsync` / 帧限速（`sPW=0.00`）、GPU fence（`sFnc=0.00`）、swapchain acquire（`sAcq=0.00`）、swapchain wait（`sWAv=0.00`）、以及 Vulkan 渲染端（`cpCpu=17–23ms/f`）。
  - 世界入口簇最大超额分桶（`50..99ms`）的 **56.4%（`31.78ms/f`）** 以及 `f=3035/3041` 的 **`102.9–109.8ms`** 均是 **`LatteThread` 等待客端 Wii U CPU 命令 buffer 供给**（`.sbfres` I/O/解压 + 客端模拟 + 线程调度/抢占）。
  - **`WyBcGpu` 保持默认 OFF**（opt-in `debug.andwellu.bcgpu=1`）；后续工作重心正式从 GPU 渲染端转入**供给侧**：对客端 `.sbfres` 解压/I/O、PPC 主线程/模拟线程调度与 `LatteThread` 命令供给唤醒路径做低开销定量拆解。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p93_wp_{fpstrace,log}.txt`。

## §90 供给侧根因实锤：`PPCRecompiler` 单线程饱和 + 8,304 次 `mmap`/`mprotect` TLB shootdown

- **排查 `OSSched` 优先级（`ag_p94_p4_wp`，`debug.andwellu.ppcprio=-4`）**：
  - 确认 3 个 `OSSched[core=0/1/2]` 均已 `setpriority nice=-4`，但世界入口簇 `3000..3299` 仅从 `23.00 FPS` (`gap=22.80ms/f`) 变为 `23.48 FPS` (`gap=22.21ms/f`，`50..99ms` 桶 `gap=31.78 → 33.90ms/f`)，`max` `253 → 259ms` —— **排除 `media.module` 优先级抢占为主因**。
- **`PPCCpuProf` 归因实锤（`ag_p94_cpuprof`，`debug.andwellu.cpuprof=1`）**：
  - 稳态（`15:25:42` 后）：三核合计 **`PPC_PROF_PHASE_INTERP` (`i=`) 仅 `7.1–7.4 ms/s`**（~0.2%）。
  - 世界入口簇（`15:25:32`–`15:25:40`，`fps=16.1–23.9`）：三核合计 **`i=` 暴增至 `672.9–1,323.8 ms/s`（约 186×！）**，同步伴随 `OSFastMutex_Lock` 尖峰（`15:25:37.172` 单秒 `2,474.5ms`）。队列排空瞬间 `i=` 立刻跌回 `7.1ms/s`，FPS 跳回 `30.0`。
- **`[PPCREC]` 吞吐量实测（`ag_p94_ppcrecdiag`，`workers=1`，默认 `sleepms=10`）**：
  - 世界入口 `2700..2999`（`23.08 FPS` / `max 232ms`）期间，**单 `PPCRecompiler` 线程连续 ~10 秒 `busyMs=1000.0ms/s` 100% 饱和**，积压队列峰值 **`qMax=21,057`**，累计编译 **`8,304` 个函数**（约 `926–1,206/s`，单函数 `maxMs=131.40ms`）。
- **多线程 `PPCRecompiler` 线程安全修复与实测（`ag_p94_w3_r2` / `ag_p94_w1_big`）**：
  - 修复并发竞态：`memPool_livenessSubrange`（`IMLRegisterAllocatorRanges.cpp:203`）与 `recRACurrentIterationIndex`（`IMLRegisterAllocator.cpp:199`）、`s_lastDecodedOpcode`（`PPCRecompilerImlGen.cpp:11`）、`s_oe349gDiagActive`（`BackendAArch64.cpp:70`）改为 `thread_local`；`AArch64Allocator::alloc/free` 与 `PPCRecompiler_reserveLookupTableBlock` 加互斥锁（快速路径保持无锁）。
  - `ag_p94_w3_r2`（`workers=3`, `sleepms=1`, 未绑核）：**零崩溃、7/7 TV 截图干净（4.2–5.8 MB）**；但 **`2700..2999` 退化至 `18.66 FPS`**（`busyMs=3,059–3,381ms/s` 为 3× CPU，而 `compiled=` 仍仅 `384–1,317/s`、`maxMs` 恶化至 `144.27ms`）。
  - `ag_p94_w1_big`（`workers=1`, `sleepms=1`, 绑大核）：`2700..2999 = 22.10 FPS`（抢占大核 `OSSched`）。
- **根因定位（`xbyak_aarch64_code_array.h:69,266`）**：
  - 每个 PPC 函数编译都调用 **`mmap()` (`:69`) + `mprotect(PROT_READ|PROT_EXEC)` (`:266`)**——世界入口 10 秒内触发 **~8,304 次 `mmap_lock` 写锁与跨 8 核 IPI TLB shootdown**，导致多线程扩展完全被内核锁串行化并拖慢 `OSSched`/`LatteThread`。
- **当前状态**：全部新增开关（`ppcprio`、`ppcrec_diag`、`ppcrec_workers=1`、`ppcrec_sleepms=10`、`ppcrec_prio`、`ppcrec_big`）默认 OFF / 1 worker，`WyBcGpu` 保持默认 **OFF**。下一步：用通用 slab/arena 分配器消除逐函数 `mmap()` + `mprotect()`（并在可能时结合小核并行编译）再重测 `2700..2999`。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p94_{p4_wp,cpuprof,ppcrecdiag,w3_r2,w1_big}_*`。

## §91 `WyRwxSlabAllocator` 可执行 slab 分配器落地与 `workers=1/2/3`（大/小/未绑核）全矩阵实测

- **验收口径更新**：不再硬性要求稳态恒 30 FPS 或 GPU/CPU `<90%`，改为**任何场景（启动、加载、世界入口、360° 环顾、正常游玩、过场）无肉眼明显长停顿/突然掉帧**；画面正确仍为第一优先（默认 `rsfilter=0, renderscale=1.0` 原生 720p）。
- **实现（零常驻大预留，默认 ON，可 `debug.andwellu.ppcrec_slab=0` 回退）**：
  - [BackendAArch64.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp)：新增 `WyRwxSlabAllocator`（按需分配 **2MB** `PROT_READ|PROT_WRITE|PROT_EXEC` bump slab，初始 **0MB**；精确尺寸 free-list 复用 `AutoGrow` 扩容释放的中间块；若平台拒绝 RWX `mmap` 自动回退 `MmapAllocator`）。消除逐函数 `mmap()` + `mprotect(PROT_READ|PROT_EXEC)` + 跨核 TLB shootdown。
  - [PPCRecompiler.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp)：新增 `debug.andwellu.ppcrec_little`（调用 `WyHostAffinity::PinCurrentThreadToLittleCores()`）。
- **kpad 25079RPDCC 全矩阵对比（统一不随起点漂移的 `2600..3299` 700 帧窗口，`bcgpu=1`）**：
  - `ag_p94_w3_r2`（Legacy, `w=3`, 未绑核）：`31,643ms` / `22.12 FPS` / `>50=195` / `>100=11` / `max=270ms`。
  - `ag_p95_slab_w2U`（Slab, `w=2`, 未绑核）：`28,498ms` / `24.56 FPS` / `>50=131` / `>100=8` / `max=268ms` / `compiled=65,131` / `busy=53,265ms` / `maxFunc=210.6ms` / `free=1,205MB`。
  - `ag_p95_slab_w3L`（Slab, `w=3`, 小核）：`27,513ms` / `25.44 FPS` / `>50=76` / `>100=8` / `max=249ms` / `compiled=74,151` / `busy=175,299ms` / `maxFunc=722.0ms` / `free=703MB`。
  - `ag_p94_w1_big`（Legacy, `w=1`, 大核）：`26,933ms` / `25.99 FPS` / `>50=76` / `>100=8` / `max=314ms`。
  - `ag_p94_ppcrecdiag`（Legacy, `w=1`, 未绑核）：`26,668ms` / `26.25 FPS` / `>50=70` / `>100=9` / `max=232ms` / `compiled=54,385` / `busy=26,228ms` / `maxFunc=169.4ms` / `free=1,545MB`。
  - **`ag_p95_slab_w1`（Slab, `w=1`, 未绑核）**：`26,617ms` / `26.30 FPS` / `>50=71` / `>100=8` / **`max=226ms`** / **`compiled=54,752`** / **`busy=26,025ms`** / **`maxFunc=148.9ms`** / **`free=1,425MB`**；`post 3000..3299` `29.96 FPS` (`>50=0, max=47ms`)、`stdy 3300..3599` `30.04 FPS` (`>50=0, max=45ms`)；`R17TS` GPU `20.35–21.14ms/f` (`ident=OK`)；`top` 进程 `340%/800%`（`42.5%`）、`media.module 81.4%`。
  - **`ag_p95_slab_w2L`（Slab, `w=2`, 小核）**：**`26,118ms` / `26.80 FPS` / `>50=55`（−21.4%）/ `>100=7`（−22.2%）** / `max=240ms` / `compiled=66,374`（**+21.2% 重复编译**）/ `busy=82,313ms`（3.16×）/ `maxFunc=348.5ms` / `free=1,168MB`。
- **画面验证**：`ag_p95_slab_w1`、`ag_p95_slab_w3L` 各 `7/7 TV` 截图全部 `4.1–6.0 MB`，目检 `rot_0`/`rot_3` 干净无色块与几何异常。
- **结论与默认值**：
  - **`WyRwxSlabAllocator` 保持默认 ON**（Android 实测 `slabSize=2048KB, lazy 0MB start` 零崩溃零回退，消除 ~8,304 次 `mmap/mprotect` TLB shootdown，无常驻大预留）。
  - **`workers` 保持默认 `1`**（多线程因无跨 worker 区间去重造成 +21%~+35% 重复编译与 `free` 下降；且小核单线程编译速度慢 ~3×，未消重前不默认开 `w=2/3`）。
  - **`WyBcGpu` 保持默认 OFF**（opt-in `debug.andwellu.bcgpu=1`）。
  - **距离新验收口径“任意场景无肉眼明显卡顿”仍未完全达标**：世界入口（`2600..3299`）仍存在 `7–8` 帧 `>100ms`（`max 226ms`）以及启动/加载 `170–246ms` 单帧峰值；后续若要真正消除肉眼可见卡顿，重点是 **① PPCRecompiler 跨 worker 区间去重后再启小核并行**，或 **② 减少世界入口冷启动阶段重复/同步的 JIT 函数发现与纹理/着色器首载尖峰**。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p95_slab_{w1,w2L,w2U,w3L}_*`。

## §92 `PPCRecompiler` 跨 worker 区间去重落地，默认收敛 `2 小核 worker + dedup + WyRwxSlabAllocator`

- **实现（通用无白名单，零额外常驻大内存）**：
  - [PPCRecompiler.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp)：
    1. 新增 `inFlightRanges` 区间登记（RAII `InFlightGuard` 退出即移除）：`PPCRecompiler_recompileAtAddress()` 在锁内检测 `[rStart, rEnd)` 是否与任一在编区间重叠——完全覆盖 `address` 时直接跳过（由在编 worker 的 `makeRecompiledFunctionActive()` 统一回写/复位），部分重叠时复位 `address` 为 `unvisited` 后跳过。
    2. `makeRecompiledFunctionActive()` 返回 `false` 时调用 `PPCRecompiler_cleanupAArch64Code()` + `delete func` 消除失败/失效编译泄漏。
    3. Android 默认路径收敛为 **`workers=2`、`pinLittle=true`、`sleepMs=1`、`WyRwxSlabAllocator=ON`**（均保留 `debug.andwellu.ppcrec_*` 覆写开关）；`WyBcGpu` 继续保持默认 **OFF**（opt-in `debug.andwellu.bcgpu=1`）。
- **kpad 25079RPDCC 全矩阵对比（统一 `2600..3299` 700 帧窗口）**：
  - `ag_p94_ppcrecdiag`（Legacy `w=1`, `bcgpu=1`）：`26,668ms` / `26.25 FPS` / `>50=70` / `>100=9` / `max=232ms` / 实编 `54,385` / `busy=26,228ms` / `free=1,545MB`。
  - `ag_p95_slab_w1`（Slab `w=1`, `bcgpu=1`）：`26,617ms` / `26.30 FPS` / `>50=71` / `>100=8` / `max=226ms` / 实编 `54,752` / `busy=26,025ms` / `free=1,425MB`。
  - `ag_p95_slab_w2L`（Slab `w=2L`, 无 dedup, `bcgpu=1`）：`26,118ms` / `26.80 FPS` / `>50=55` / `>100=7` / `max=240ms` / 实编 `66,374` (**+21.2%**) / `busy=82,313ms` / `free=1,168MB`。
  - `ag_p95_slab_w3L`（Slab `w=3L`, 无 dedup, `bcgpu=1`）：`27,513ms` / `25.44 FPS` / `>50=76` / `>100=8` / `max=249ms` / 实编 `74,151` (**+35.4%**) / `busy=175,299ms` / `free=703MB`。
  - **`ag_p96_dedup_w2L`（Slab+dedup `w=2L`, `bcgpu=1`）**：**`24,953ms` / `28.05 FPS`（+1.80 FPS）/ `>50=28`（−60.6%）/ `>100=6`** / `max=253ms` / 实编 **`54,876`**（`dedup=50,747`，仅 **+0.2%**）/ `busy=54,772ms`（**−33.5%**）/ `free=1,306MB`；`f=3072..5123`（2,052 帧 / ~68s 游玩与 360° 环顾）**`>100ms = 0`**。
  - `ag_p96_dedup_w3L`（Slab+dedup `w=3L`, `bcgpu=1`）：`26,101ms` / `26.82 FPS` / `>50=43` / `>100=8` / `max=205ms` / 实编 **`54,755`**（`dedup=69,949`，仅 **+0.005%**）/ `busy=87,249ms`（**−50.2%**）/ `free=1,444MB`（**+741MB**）。
  - `ag_p96_dedup_w2U`（Slab+dedup `w=2U`, 未绑核, `bcgpu=1`）：`26,640ms` / `26.28 FPS` / `>50=77` / `>100=5` / `max=282ms` / 实编 `54,674` / `busy=36,454ms` / `free=1,366MB`。
- **纯默认路径验收（`ag_p96_default`，全 `ppcrec_*` 清空、`rsfilter=0, renderscale=1.0, bcgpu=0`）**：
  - `boot 0..599`：`29.43 FPS`, `p95=35`, `p99=37`, `max=381ms@f150`, `>50=4`, `>100=2`
  - `load 600..899`：**`30.06 FPS`, `p95=34`, `p99=34`, `max=36ms`, `>50=0`, `>100=0`**
  - `pre 900..2699`：`29.74 FPS`, `p95=35`, `p99=37`, `max=263ms@f977`, `>50=5`, `>100=4`
  - `wEnt 2700..2999`：`26.91 FPS`, `p95=50`, `p99=112`, `max=348ms@f2966`, `>50=14`, `>100=5`
  - `post 3000..3299`：`27.70 FPS`, `p95=49`, `p99=54`, `max=296ms@f3048`, `>50=7`, `>100=2`
  - `stdy 3300..3599`：**`30.01 FPS`, `p95=41`, `p99=43`, `max=49ms`, `>50=0`, `>100=0`**
  - `tail 3600..4856`（1,257 帧 360° 环顾）：`26.81 FPS`, `p95=51`, `p99=56`, `max=68ms`, **`>100=0`**
  - **`2600..3299`**：**`25,304ms` / `27.66 FPS` / `>50=21`（全项目最低，较 `w=1` 70 降 −70.0%）/ `>100=7`** / `max=348ms@f2966`（系 `bcgpu=0` 下 CPU BC 解码突发，`bcgpu=1` 为 `253ms`）。
  - **资源与画面**：`R17TS` GPU `20.54–21.53ms/f` (`ident=OK`)；`top` 进程 `292%/800%`（`36.5%`）、`media.module 81.4%`；`free=1,232MB`、`Swap=1,150MB`；`ag_p96_dedup_w2L` 与 `ag_p96_default` 各 `7/7 TV` 截图全部 `4.1–5.9MB`，目检 `rot_0`/`rot_3` 干净无色块与异常几何。
- **验收状态**：**游玩稳态与 360° 环顾（`f=3300..4856`）已连续 `0` 帧 `>100ms`**、`load` `>50ms=0`、`2600..3299` `>50ms` 降 **−60.6%~−70.0%**；剩余肉眼可见峰值集中在 `boot f=150 (381ms)`、加载切换 `f=977 (263ms)` 及 `wEnt` 单帧 `253–348ms`（`bcgpu=0` 时更明显）。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p96_{dedup_w2L,dedup_w3L,dedup_w2U,default}_*`。

## §93 三处剩余单帧峰值拆解与 `WyBcGpu` 收敛默认 ON（2×2 A/B + 6/6 bit-exact verify 通过）

- **三处单帧峰值拆解（`ag_p96_default`，`bcgpu=0`）**：
  1. **`boot f=150 (381ms)`**：一次性黑屏→标题界面初始化（`SurfaceCopy#41..#48` + 线程/音频启动，无 `[TEXBIG]` / `[DEDALLOC]`）。
  2. **`load/pre f=977 (263ms)`**：`[DEDALLOC] 450MB (59.44ms)` + `[TEXBIG] 1024x1024x83 fmt=0x431 decMB=442.7` 纯 CPU BC 解码 **`155.43ms`** + `13× [STAGINGSUB-MID]`。
  3. **`wEnt f=2966 (348ms) / f=2967 (210ms)`**：`[TEXFRAME]` 纯 CPU BC 解码 **`231.50ms`（`big>=3=148.40, sm<3=83.10`）+ `117.03ms`**（含 `1024x1024x83 seq=4` 重载 **`80.55ms`**）。
- **`WyBcGpu` 削峰 A/B（`e22065ae`，默认 `w=2L + inFlightRanges dedup + WyRwxSlabAllocator`）**：
  - `ag_p96_default`（`bcgpu=0`）：`pre max=263ms`, `wEnt max=348ms`, `post max=296ms`, `2600..3299=25,304ms (27.66 FPS, >50=21, >100=7)`.
  - `ag_p96_dedup_w2L`（`bcgpu=1`）：`pre max=189ms`, `wEnt max=253ms`, `post max=137ms`, `2600..3299=24,953ms (28.05 FPS, >50=28, >100=6)`.
  - `ag_p97_bcgpu1_r2`（`bcgpu=1`）：`pre max=215ms`, `wEnt max=231ms`, `post max=148ms`, `2600..3299=25,484ms (27.47 FPS, >50=40, >100=7)`；`load 600..899` `30.06 FPS (>50=0)`；`stdy 3300..3599` `29.86 FPS (>50=0, >100=0)`；`tail 3600..4873` `>100=0 (max=71ms)`.
  - **中位削峰**：`pre max` **−61ms (−23.2%)**、`wEnt max` **−106ms (−30.5%)**、`post max` **−153.5ms (−51.9%)**。
- **默认收敛与 bit-exact 复核**：
  - [WyBcGpu.h](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/WyBcGpu.h)：`WyBcGpu::IsEnabled()` 在 Android 默认改为 **ON**（可 `debug.andwellu.bcgpu=0` 关闭），通用 GPU Compute BC1/BC3→RGBA8 解码，无白名单、无有损降采样、零额外常驻大预留。
  - `ag_p97_default_final`（全默认 `bcgpu=''` + `ppcrec_*=''` + `rsfilter=0` + `renderscale=1.0` + `bcgpu_verify=1`）：
    - **`6/6 [BCGPU-VERIFY] PASS mismatch=0`**（累计 `29,074,048` 字节，覆盖 `BC1/BC3`、`2D/2DArray`、`128×128..2048×1024`）。
    - `post 3000..3299`：`30.02 FPS`, `max=46ms`, **`>50=0, >100=0`**；`stdy 3300..3599`：`29.96 FPS`, `>100=0`；`tail 3600..4881`（1,282 帧 360° 环顾）：**`>100=0`**；`R17TS` GPU `20.84–21.27ms/f (ident=OK)`；`top` 进程 `300%/800% (37.5%)`、`media.module 81.4%`；`free=1,481MB`、`Swap=1,154MB`。
    - 注：该轮 `load/pre` 出现 `578ms@f762` / `413ms@f2688` 系 `bcgpu_verify=1` 同步回读 + `memcmp()` 29MB 所致；非 verify 态 `ag_p97_bcgpu1_r2` 为 `load 38ms` / `pre 215ms`。
  - **画面**：`ag_p97_bcgpu1_r2` 与 `ag_p97_default_final` 各 `7/7 TV` 截图全部 `4.2–5.8MB`，目检 `rot_0`（`FPS: 30.10, GPU: 62.3% / 20.70ms/f`）与 `rot_3`（异步编译 33 pipelines 期间 `FPS: 29.80, GPU: 59.2% / 19.86ms/f`）完全干净无色块与异常几何。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p97_{bcgpu1_r2,default_final}_*`。

## §94 `da75b467` 纯默认路径 `wallprof+cpprof+begprof` 逐帧拆账：全部剩余 `>100ms` 帧归因闭环

- **纯默认 `wallprof=1` 复核（`ag_p98_wp`，`bcgpu=''` [ON], `bcgpu_verify=0`, `ppcrec_*=''`, `rsfilter=0, renderscale=1.0`）**：
  - 全程 `3,855` 帧：**`29.32 FPS`**、`p95=39.0ms`、`p99=53.0ms`、**`>50=53`（历史最低）**、`>100=14`、`free=1,669MB`、`Swap=1,154MB`。
  - **`post 3000..3299`**：**`30.02 FPS`**, `max=45ms`, **`>50=0, >100=0`**。
  - **`stdy 3300..3599`**：**`30.01 FPS`**, `>100=0`。
  - **`tail 3600..3855`**：**`30.01 FPS`**, `max=46ms`, **`>50=0, >100=0`**。
  - **`R17TS` GPU**：`20.77–20.79ms/f (ident=OK)`；`top` 进程 `285%/800% (35.6%)`、`media.module 85.1%`。
- **全部 14 帧 `>100ms` 精确归因（三类完全闭环）**：
  1. **纯渲染外 `gap`（客端 CPU/加载/音频，非渲染）**：
     - `f=155 (boot)`：`wall=375.1, cpCpu=21.7, gap=352.6ms`（94.0%）。
     - `f=733 (load)`：`wall=138.6, cpCpu=3.0, gap=134.8ms`（97.3%）。
     - `f=1948 (cutscene)`：`wall=165.9, cpCpu=10.2, gap=155.0ms`（93.4%）。
     - `f=2689/2690/2693`：`gap=81.4 / 71.2 / 90.2ms`。
  2. **纯 `cpCpu`（首次内核页分配 `[DEDALLOC]` + 首见纹理创建）**：
     - `f=734 (load)`：`wall=185.8, cpCpu=170.0` — `[DEDALLOC] 442MB=58.02ms` + `[TEXFRAME] n=372 (nonBcN=364, sm<3=40.82ms)` = `120.84ms`（`WyBcGpu` 已将 `1024x1024x83` 实际 GPU 解码压至 **`15.34ms`**）。
     - `f=737 (load)`：`wall=154.6, cpCpu=132.1` — `[DEDALLOC] 110MB=22.81ms` + `1024x1024x8=17.61ms` + `512x512x83=27.72ms`。
     - `f=2684 (wEnt #1)`：`wall=220.8, cpCpu=188.6` — `[TEXFRAME] 61.68ms (n=307)` + 首批 3D 绘制/缓冲状态 `~127ms`（`ag_p98_cp` `[BEGPROF]` 证实 `shd=0.21–1.46ms, mrt=0.53–5.35ms, tex=63.91–82.17ms`）。
     - **`f=2766 (wEnt #2)`**：`wall=152.4, cpCpu=128.1` — `[DEDALLOC] 442MB=63.49ms + 110MB=23.50ms = 86.99ms`（占 `[TEXFRAME] 102.05ms` 的 **85.2%**）。经核对，其物理基址为 Overlay Arena **`0xac455000` / `0xaedd6000`**，与 MEM2 **`0x309e1000` / `0x31f84200`** 为两套同时存活的独立纹理（仅共享 mip tail 指针），**严禁误去重**以免地形贴图损坏；按用户 Option B 决策也不新增 `~442MB` 空闲预分配 slab。
  3. **Mali `vkQueuePresentKHR` (`sPrs`) 突发后背压**：
     - `f=2686`：`wall=129.0, cpCpu=48.7, sPrs=58.5ms`；`f=2769`：`wall=107.0, cpCpu=19.0, sPrs=69.3ms`（紧接 `f=2684` / `f=2766` 大批量纹理上传）。
- **结论（物理边界确认）**：
  - 当前 `da75b467` 默认路径（`WyRwxSlabAllocator` ON + `inFlightRanges` 去重 + `2` 小核 `PPCRecompiler` worker + `WyBcGpu` ON，原生 720p `rsfilter=0` / 系统 Mali）已在 **加载后正常游玩、稳态与 360° 环顾全段实现 `0` 帧 `>100ms`**，且画面 7/7 干净、`6/6 [BCGPU-VERIFY] PASS mismatch=0`。
  - 剩余一次性 `>100ms` 帧（启动 `f=155`、加载 `f=733/734/737`、过场 `f=1948`、世界入口 `f=2684/2766`）**100% 由物理硬边界主导**：两套独立 `442MB+110MB` `VkDeviceMemory` 首次内核缺页分配（`~168ms/次启动`，受 Option B 不预分配限制）+ 客端冷加载 `gap` + 紧随其后的 `sPrs` 驱动背压，已无可在不违反红线（不预分配大 slab、不有损降采样、不跳过初始化、无白名单特判）的前提下再大幅压低的单项。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\ag_p98_{wp,cp}_*`。

## §95 360° 环顾渲染错误色块/爆炸三角形根因定位与修复（`m_bchost` 默认 OFF + `VERTEX_SHADER_BIT` 屏障）

- **用户反馈与复现**：
  - 静态截图（`swipe` 后 `sleep 2s`）未能捕捉仅在旋转瞬间持续 ~100ms 的异常；改用 **12s 连续 360° `screenrecord`** 当场捕获：
    - `wy_rot.mp4` (`00:06.200`, 10fps)：悬崖后方直通天际的黄/绿/蓝竖向条纹柱。
    - `wy_verify_360.mp4` (`00:05.000–00:05.300`, 10fps)：巨型棕/橄榄色三角幕布与蓝白竖向楔形，0.1s 后消失。
- **两项修复与二分验证**：
  1. [VulkanRendererCore.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp)：为 12 处自快照 / `ArraySelfCopy` `vkCmdPipelineBarrier`（行 `4904/4962/5059/5102/5840/5951/5986/5992/6001/6995/7032/7472`）补齐缺失的 **`VK_PIPELINE_STAGE_VERTEX_SHADER_BIT`**（防止 TBDR 顶点着色器在传输未完成时读取数组贴图）。单独验证 `wy_verify_360.mp4` 仍有爆炸三角形。
  2. **根因实锤 — `debug.andwellu.bchost=1`（此前 Android 默认 ON）**：
     - **`wy_bchost0.mp4`（`bchost=0`）**：完整 12s 360° 环顾 + `00:04.500–00:06.500` 连续 20/20 张 10fps 帧 **100% 干净零伪影**。
     - **负结果 `bchostsafe`（`wy_bchostsafe2.mp4`）**：在同一 `HOST_COHERENT` `m_bufferCache` 上混合直接 CPU 写与 `vkCmdCopyBuffer`（缺 `HOST_WRITE -> TRANSFER` 屏障）导致撕裂严重恶化，已完整回退。
     - **修复收敛**（[VulkanRenderer.cpp](file:///c:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp#L11283-L11292)）：Android 将 **`m_bchost` 默认改为 `false`**（与桌面 Cemu 一致，opt-in `debug.andwellu.bchost=1`），消除未同步 host-visible `m_bufferCache` 覆写与在途 GPU 绘制的竞态。
- **最终纯默认连续 360° 视频验收（`ag_p99_clean360b.mp4`，全 `debug.andwellu.*` 清空、`rsfilter=0, renderscale=1.0`）**：
  - `00:00.000–00:11.500` 共 24 帧完整 360°（含异步编译期间）：**零色块、零竖向条纹、零爆炸三角形**。
  - **代价如实记录**：`bchost=0` 使每次 `bufferCache_upload` 走 device-local + staging copy，360° 环顾期间 OSD GPU 占用由 `~62%` 升至 **`81.7%–98.8%`（`27.89–37.99 ms/f`）**、FPS 降至 **`22.60–30.02`**（稳态 `00:00.000` 为 `30.02 FPS / 81.7%`）。遵守第一优先“不得用画面错误换流畅”，先保证 100% 画面正确；后续如要恢复 `bchost=0` 下的 30FPS 余量，需做**真正无竞态的独立双缓冲/staging-safe bufferCache 上传机制**，不再使用无锁直写 `m_bchost`。
- **证据**：`C:\Users\lvron\DoubaoWork\chats\2027-01-01\new-chat-9\{wy_rot,wy_verify_360,wy_bchost0,wy_bchostsafe2,ag_p99_clean360b}.mp4`。
