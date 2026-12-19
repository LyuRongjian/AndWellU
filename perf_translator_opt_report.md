# AndWellU on Odin · PIKMIN 3 CPU 转译器优化报告（主 Agent × Copilot 评审合并版）

- 日期：2026-12-19
- 代码基线：`main @ 2f60ce58`（OE362b，bchost 回退为显式 opt-in，工作区干净）
- 测试机：Odin（`192.168.31.207:5555`，设备名 Odin_M0；SDM845 / Adreno 630 / Android 10 / 1920×1080 / user build 无 root）
- 测试场景：PIKMIN 3 雪地对话场景，内部 720p 渲染 → 1080p 输出，`debug.andwellu.bchost=1`
- 目标：稳定 30fps（帧预算 33.3ms）；用户当前关注：能否参考 dynarmic / FEX-Emu / box86，把系统接口（HLE）直接编译成本地函数、PPC 块先转 IR 再优化成本机码
- 参与方：
  - **主 Agent**：读码 + Odin 实测账本 + 提出 7 条候选优化
  - **GitHub Copilot（VS Code，GPT-6 Luna）**：对 `main @ 2f60ce58` 做只读代码核对后的评审（不改代码、不构建、不提交）；评审原文见附录 A

---

## 0. 结论摘要（TL;DR）

1. **GPU 仍是第一瓶颈，转译器优化是辅助杠杆。** 雪地对话场景 GPU 工作 57.4ms/帧（busy≈99%），要到 33.3ms 需 GPU 工作降约 42%；GPU 命令线程 cmd 约 45ms/帧，也需降约 26%（≈12ms）。CPU 转译器/HLE 优化**不能单独把 17.6fps 拉到 30fps**，它的价值在于：
   - 消除 Latte 命令处理线程等 guest 命令环的空等（当前 10–21ms/帧的 `gpuTime_idleTime`）；
   - 在 GPU 侧削减（bchost 扩大、减少 pass、降内部负载等）把 GPU 工作压到 30ms 左右后，避免 guest CPU 成为下一道墙；
   - 让输入/动画等对 guest CPU 敏感的场景更稳。
2. **AndWellU 转译器不是“落后”，而是“偏保守的基线 JIT”。** 它已经有 IML 中间层（PPC→IML→优化→寄存器分配→AArch64 后端），架构上与 dynarmic/FEX 的 IR 路线同型；缺的是若干**局部优化 pass**、**HLE 快速路径**和**归因测量**，而不是推倒重写。
3. **双方收敛后的优先级**：
   - **P0 先测**：给 guest PPC 线程加 `[C]` 归因（JIT 执行 / HLE 按 ID / 调度 yield / GX2 命令生产），并厘清 `[S]` 计时器嵌套关系；
   - **P1 低风险**：窄范围 HLE fast path（只针对 profile 证明的高频 leaf，保留通用 wrapper 回退）；IML 单段内常量/复制传播；
   - **P2 语义验证型**：整数 CR0 延迟物化 / `cmp→紧邻 bc` 融合（先把 XER.SO 做对）；
   - **P3 以后**：跨块直跳/块链接、`blr` 影子返回栈、`lwz` 对→`ldp`、地址 CSE、RA spill 优化。
4. **Copilot 对主 Agent 初稿的三处纠正（已采纳）**：
   - IMLOptimizer 里**没有**通用指令重排 pass；Standard pass 只有 DCE + x86-only eflags 优化（`IMLOptimizer.cpp:701–719`，`#ifdef ARCH_X86_64`）；
   - 寄存器分配**不是**简单的“每块线性扫描”：它做跨 segment liveness/flow、区间切分、固定 ABI 约束和 spill 策略，并按 loopDepth 优先处理（`IMLRegisterAllocator.cpp:1248–1295`）；
   - `gpuTime_idleTime` 测的是 Latte 命令处理线程**等 guest 命令环**的空等时间（`LatteCommandProcessor.cpp:225–243`），不是 GPU 硬件 idle，也不能单独归因给 JIT；另外 `dc*` 是 `draw_execute` 子阶段、`cmdFast` 也在 command parsing 路径内，计时可能有嵌套，不能直接相加后把差额当“40% 未归因”。

---

## 1. 目标与背景

用户问题链条：Odin 跑 PIKMIN 3 目前约 17.6fps（bchost opt-in），能否稳 30fps → 720p/8 Gen 2 能否稳 → “当前转译器是不是效率太低” → “能参考 dynarmic / FEX-Emu / box86 吗？系统接口直接编译成本地函数，PPC 块直接转译成 IR 中间层再优化成本机码，还有其他优化你可以补充” → 本报告：把主 Agent 的方案交给 Copilot 评审并合并成一份可执行的优化报告。

**口径说明**：此前回答“720p 能否稳 30fps”时给出的 10–20% 概率，是在“不做 GPU 侧工作削减、只做小优化”的前提下。本报告的所有 CPU 侧优化都不改变这一前提判断。

---

## 2. Odin 实测账本（bchost=1，雪地对话场景）

| 指标 | 实测值 | 折算每帧（≈17.6fps，帧长 56.8ms） | 备注 |
|---|---|---|---|
| fps | 17.6 | 56.8 ms/帧 | 30fps 预算 33.3ms |
| GPU 总时间 | 1011 ms/s | **57.4 ms/帧** | busy≈99%，第一瓶颈 |
| gpuPassSum（[G] 求和） | 864 ms/s | 49.1 ms/帧 | 2102 pass/s，≈119 pass/帧 |
| ├ 1280×720 主 RT | 650 ms/s，848 次 | **36.8 ms/帧**，≈48 次/帧，0.77ms/pass | 占 GPU 总时间 ~64% |
| ├ 640×368 | 100.6 ms/s，794 次 | 5.7 ms/帧，0.13ms/pass | 面积比 0.256，时间比 0.17（非纯线性） |
| ├ 1024×2048 | 49.4 ms/s，19 次 | 2.8 ms/帧 | |
| ├ 864×480 | 37.3 ms/s，36 次 | 2.1 ms/帧 | |
| └ pass 外 | ≈147 ms/s | 8.3 ms/帧 | |
| GPU 命令线程 cmd | 790–803 ms/s | **≈45 ms/帧**（≈49µs/draw，912 draw/帧） | 第二瓶颈；30fps 需省 ≈12ms/帧（-26%） |
| GPU 线程 idle（`gpuTime_idleTime`） | — | **10–21 ms/帧** | 实为 LatteCP 等 guest 命令环空等（见 §3.3） |
| 其他每秒计数 | dcFirst≈10500、dcCont≈6400、nb=570、fr=766、sw=875、pass=2211、cpN=627、clrC=810、attL=attS=6918 MB/s | 608K vtx/帧 | |

**[S] 命令线程子项（ms/s → ms/帧 @17.6fps）**

| 子项 | ms/s | ms/帧 | 含义（据命名/上下文） |
|---|---|---|---|
| dcB | 92.79 | 5.27 | vertex/uniform buffer access |
| dcD | 66.59 | 3.78 | descriptor + encode + draw |
| dcA | 62.18 | 3.53 | attribute bind |
| dcN | 25.85 | 1.47 | uniform |
| dcP | 13.69 | 0.78 | pipeline |
| dcUp | 12.65 | 0.72 | |
| dcU | 9.05 | 0.51 | |
| dcI | 9.39 | 0.53 | |
| dcQ | 9.14 | 0.52 | |
| dcH | 6.63 | 0.38 | |
| **dc 小计** | **308** | **17.5** | 占 cmd ≈39% |
| cmdFast | 163.33 | 9.3 | 占 cmd ≈21% |
| 其余未归因 | ≈320 | ≈18.2 | 占 cmd ≈40%（注意嵌套，见 §3.2 末） |

---

## 3. 瓶颈诊断（三层）

### 3.1 GPU 填充/逐 pass 工作（第一瓶颈）
- `[G]` 显示 720p 主 RT 的 48 个 pass/帧就占 36.8ms/帧（≈GPU 总时间的 64%），是唯一能单独解释“为什么 57ms”的项。
- 面积比与时间比不严格线性（0.256 vs 0.17），但方向单调；按第一轮 Copilot 评审建议，要用**同 workload 的主 RT 面积 A/B**（720p → 960×540 → 640×360）证伪/证实填充受限，同时给 720p pass 按来源打标。
- 本轮不展开 GPU 侧方案；它们才是把 fps 拉到 30 的主路径。

### 3.2 GPU 命令线程（第二瓶颈）
- cmd 45ms/帧 > 33.3ms 预算；且它与 GPU 执行存在流水重叠——CPU 提交越快，GPU 越不容易断粮。
- dcB + dcD + dcA 合计 221.6ms/s ≈ 12.6ms/帧，是命令线程里最大头；单 draw 约 49µs。
- **口径注意**：`dc*` 是 `draw_execute` 内部子阶段，`cmdFast` 也在 command parsing 路径内；它们与“其余”可能有嵌套/包含关系，直接相加会重复或错漏，因此“40% 未归因”需要先厘清嵌套再定论（见 §6 条目 6）。

### 3.3 Guest PPC 线程（CPU 转译器 / HLE，本轮主题）
- GPU 线程每帧有 10–21ms 的 `gpuTime_idleTime`；代码上它在 `LatteCP_readU32Deprc()` 的忙等循环里起止测量（`LatteCommandProcessor.cpp:222–243`），即 Latte 命令处理线程读不到 guest 命令环数据时的空等（中间穿插 `LatteThread_HandleOSScreen`、`LatteTiming_HandleTimedVsync`、`LatteAsyncCommands_checkAndExecute`、`std::this_thread::yield()`）。
- 它能说明“存在生产间隙”，但**不能单独归因于 JIT**：可能是 JIT 慢、HLE 调用慢、OS 调度、CPU 等 GX2/同步/回读、或命令批量生产节奏。需要 `[C]` 归因才能定论（P0）。

---

## 4. 转译器现状（代码核对）

### 4.1 管线
```
PPC 指令 → PPCRecompilerImlGen.cpp (+ FPU)
        → IML (IMLInstruction / IMLSegment)
        → IMLOptimizer.cpp
        → IMLRegisterAllocator.cpp
        → BackendAArch64.cpp → ARM64 机器码
```
调用入口：`PPCRecompiler_ApplyIMLPasses()`（`PPCRecompiler.cpp:401–419`）。

### 4.2 优化器 pass（逐条核对）
| 顺序 | pass | 作用 | 备注 |
|---|---|---|---|
| 0 | `PPCRecompilerIML_isolateEnterableSegments` | 隔离可被 guest IP 直接进入的 entry segment | RA 前提 |
| 1 | `IMLOptimizer_OptimizeDirectFloatCopies` | 合并特定 float load+store 模式 | 专项 |
| 2 | `IMLOptimizer_OptimizeDirectIntegerCopies` | 特定 load+store 延迟字节交换 | 专项 |
| 3 | `IMLOptimizer_StandardOptimizationPass` | `RemoveDeadCodeFromSegment`（DCE）；`#ifdef ARCH_X86_64` 下的 `IMLOptimizerX86_SubstituteCJumpForEflagsJump` | **AArch64 只跑 DCE；无通用指令重排 pass**（`IMLOptimizer.cpp:701–719`） |
| 4 | `IMLOptimizer_OptimizeSinglePrecisionStores` | `stfs` 的源已是单精度时用单精度转换 | 专项 |
| 5 | `PPCRecompiler_NativeRegisterAllocatorPass` → `IMLRA_AssignRegisters` | 固定寄存器先分配；按 `maxLoopDepth` 从深到浅循环分配；区间切分 + fixed ABI 约束 + spill 策略 | `IMLRegisterAllocator.cpp:1248–1295`，**不是简单每块线性扫描** |

**缺失的通用优化**：常量传播/折叠、copy propagation、地址 CSE、分支折叠、跨段不可达块删除等。

### 4.3 后端 load/store 与分支
- load/store 后端直接生成 `MEM_BASE_REG + idx` 的 `ldr/str`（+ `rev` 大端字节交换），属粗粒度 fastmem 直访（`BackendAArch64.cpp:1197+`）。
- 块间用 `directJumpTable[instructionPointer>>2]` 查表 `br`；零表项走 `PPCRecompiler_leaveRecompilerCode_unvisited`，保留 lazy compile 语义（`BackendAArch64.cpp:1169–1186`）。

### 4.4 HLE 路径（代码实测）
每个 `MACRO_HLE`（`BackendAArch64.cpp:1136–1188`）展开为：
1. `str ppcAddress → instructionPointer`
2. `str x30 → [sp-16]`
3. `x0=HCPU, w1=funcId, mov x9,#PPCRecompiler_virtualHLE; blr x9`
4. `x0 → HCPU`（取回可能切换过的当前解释器实例）
5. `ldr x30 ← [sp+16]`
6. 读 `remainingCycles`：若 `<0` 走退出/走表；否则继续
7. **无论是否改 IP**，都读 `instructionPointer` → `directJumpTable` 查表 `br`

`PPCRecompiler_virtualHLE`（`BackendAArch64.cpp:901–942`）：
- 保存/恢复 `rspTemp`（每次调用的 store/load）
- 特判 `funcId == 0xFFD0`（每调用减 500 cycles、gpr[3]=0、nextInstruction、返回当前实例）
- `PPCInterpreter_getHLECall(funcId)` 读函数指针表（`PPCInterpreterHLE.cpp:48–53`）
- 若 `g_ppcPcSampleEnabled`：每次调用两次 `steady_clock::now()`，`dtUs > 40000` 才打印 `[HLE] slow ...`（OE354 诊断）
- `hleCall(ppcInterpreter)`
- `return PPCInterpreter_getCurrentInstance()`（`PPCInterpreterMain.cpp:31`）

**额外开销点**：间接调用 wrapper → 查表 → 通用 wrapper（含采样分支 + rspTemp + TLS-like 取当前实例）→ 返回后再查表跳转。对高频小 HLE 是“每次调用多走 2 次查表 + 若干 store/load + 不可预测间接分支”。

### 4.5 CR0 更新（`PPCRecompilerImlGen.cpp:383–397`）
```cpp
void PPCImlGen_UpdateCR0(ppcImlGenContext_t* ppcImlGenContext, IMLReg regR)
{
    // ...
    // todo - SO bit
    ppcImlGenContext->emitInst().make_compare_s32(regR, 0, crBitRegLT, IMLCondition::SIGNED_LT);
    ppcImlGenContext->emitInst().make_compare_s32(regR, 0, crBitRegGT, IMLCondition::SIGNED_GT);
    ppcImlGenContext->emitInst().make_compare_s32(regR, 0, crBitRegEQ, IMLCondition::EQ);
}
```
- 每条 Rc=1 指令立即发 3 条比较；**XER.SO → CR0[SO] 仍是 TODO**。
- PPC 语义（Copilot 提醒）：Rc 更新要把**当时的** XER.SO 复制到 CR0[SO]；`cmp/cmpi` 同样把 XER.SO 复制到目标 CR field。

---

## 5. 参考 dynarmic / FEX-Emu / box86(64)：能借鉴什么、不能照搬什么

| 参考 | 它们的做法 | AndWellU 可借鉴 | 限制/不能照搬 |
|---|---|---|---|
| **dynarmic** | 多 pass IR 优化；deferred flags 显式延迟状态；块链接 + SMC 分层失效 | ① 热点驱动的 **block linking + 可撤销失效账本**；② flag 的 **producer-consumer 融合 / 显式延迟状态**（先做整数 CR0） | 不拷贝 guest 架构/整套 JIT；**不要**把隐式 host NZCV 跨任意 IML 指令保留 |
| **FEX-Emu** | JIT thunk / native thunk、deferred flags、mprotect SMC、lookup cache、性能归因 | ① HLE/native **thunk** 思路：编译期绑定函数指针；② 先做 CPU 侧归因的工程方法 | 需要 AndWellU 自己的 ABI / `MayYield` / 改 IP / 周期影响描述 + 通用回退路径；不是“把地址写进 blr 就结束” |
| **box86 / box64** | native wrapper / import PLT 替换、返回地址预测、常量目标直跳 | 只对 **leaf HLE** 编译期绑定函数指针（窄 fast path） | 任意 `blr` 不一定是普通返回（LR/CTR 可被改写），影子返回栈高风险 |

Copilot 的总评：三家最值得搬的是**热点驱动的 block linking + 可撤销失效账本**，而不是其 guest 架构或整套 JIT；HLE 走 FEX/Box86 的 native thunk 思路但要限缩到“profile 证明的 leaf”。

---

## 6. 候选优化逐条评审（主 Agent 7 条 vs Copilot）

| # | 优化 | 主 Agent 原始设想 | Copilot 评审要点 | 合并结论 |
|---|---|---|---|---|
| 1 | **HLE 直连** | 编译期 funcId 已知 → 后端直接 `blr hleCall` 函数指针，跳过 virtualHLE/查表/采样/rspTemp；普通返回型不再回查 jump table；OSGetTick/OSGetTime/OSFastMutex 内联 ARM64 stub | 可做**窄范围试验**，不适合一概“去 wrapper”；只有确认**不 yield/不切上下文、不改 IP/周期、不依赖 rspTemp** 的高频 leaf 才适合；`x30` 遵守 ABI；HLE 表在 codegen 后不得变更；**`OSFastMutex` 不该当 leaf 内联**；`OSGetTime/Tick` 保持时基、同步、周期语义；先测调用频率与总耗时；若总体 guest CPU 无可重复 ≥5% 改善，不扩成全 HLE 方案 | **P1（先于其他代码优化做，先有 profile）**。先做可开关的窄 fast path + 通用 wrapper fallback；保留 0xFFD0 特殊路径；周期语义不变（如仍需扣 cycles，则在直连路径里照样扣） |
| 2 | **CR0/XER 延迟物化** | 只在 bcc/mfcr/mcrf 真读时再生成比较 | 有空间，**先别把 XER 一起泛化**；SO 正确性是前置条件；先只做“整数结果→CR0”或“cmp→紧邻分支”窄路径；物化点：`bc`、`mfcr/mcrf`、CR 逻辑操作、读写 XER；XER.SO 是 **sticky**，不能读时再取“新值”；浮点 compare 的 unordered/NaN 不能漏 | **P2**。单独测 Rc-heavy 函数；覆盖 SO、signed/unsigned compare、mfcr/mcrf、CR 逻辑、浮点 unordered、yield 边界 |
| 3 | **IML 补 pass** | 常量传播折叠、copy propagation、地址 CSE、死块/分支折叠 | 部分说法需修正：现有 pass 只有 direct-copy、single-precision-store 专项 + DCE，另加 x86-only eflags；**没有通用指令重排**。基本块内常量折叠/复制传播可行；CSE 先限地址计算，load CSE 需 alias/写分析；跨 segment 删不可达块要顾及可被 guest IP 直接进入的 entry segment | **P1–P2**。先做单 segment、无副作用整数 IML 的局部常量/复制传播；验收看生成 host 指令数、热函数 cycles、JIT/解释器状态一致性 |
| 4 | **常量跨块直跳 / blr 影子返回栈** | 编译期已知目标块绕过 jump table；blr 走影子栈 | **高风险**。同一编译函数内直接跳转已能直接生成；跨函数仍要保留 lazy compile、jump-table entry、失效/重编译与退出约定；link 需**可撤销 back-link + 失效同步**；任意 `blr` 不一定是普通返回 | **P3**。若做，从热点 + 模式证明出发，先有失效账本 |
| 5 | **相邻 lwz 对 → ldp/64 位合并** | 减少 load 指令数 | **低优先级**。除大端字节交换/对齐外，还有跨页/越界异常、guest 多核共享内存两次 load 之间可见写入、reservation/MMIO 等特殊操作；先证明 load 热度和可合并比例 | **P3** |
| 6 | **CPU 线程加计时 `[C]`** | 加 `[C]` 行：JIT 执行 / HLE / GX2 调用 / 调度 yield | **共识第一优先**。按 `OSSched` 线程测 JIT 执行、HLE（按 ID）、调度/yield、GX2 命令生产的 CPU cycles；区分 inclusive/exclusive，避免插桩计时器本身制造热点；验收看 guest CPU cycles/帧、command-ring 供给间隙与 `gpuTime_idleTime` 是否同步改善；`dc*`/`cmdFast` 嵌套需先确认，再谈“40% 未归因”，不要直接把计时器相加 | **P0** |
| 7 | **寄存器分配增强** | 先量 spill，再考虑循环级分配 | 主 Agent 描述有误：现实现做跨 segment liveness/flow、区间切分、固定 ABI 约束、spill 策略，并按 loopDepth 优先；**“循环级分配”未必是现有缺口**。先统计动态 spill/load/store 与寄存器移动 | **仅测量**，不在本轮改动 RA |

---

## 7. 优先级路线图（双方合并后）

### P0 · 立即（只加诊断，不改行为）
1. **`[C]` guest CPU 归因**（debug 属性门控，如 `debug.andwellu.cpuprof=1`，默认关）：
   - 在 guest PPC 调度线程按阶段累计 CPU cycles：JIT block 执行、HLE（按 funcId top-N 计数+耗时）、调度/yield、GX2 命令生产/等待；
   - 按帧输出：guest CPU cycles/帧、各阶段占比、HLE hot list；
   - 设计上区分 inclusive/exclusive，避免计时器本身成热点（TSC 读取代价低，纳秒级；聚合放本地）。
2. **厘清 `[S]` 计时器嵌套**：确认 `dc*`、`cmdFast` 与 cmd 总时间的包含关系，再修正“其余未归因 40%”的口径。
3. 验收：日志能回答“GPU 线程 10–21ms 等命令的空等是谁造成的、每个 HLE 占多少 ms/帧”。

### P1 · 短期（低风险，可与 GPU 侧工作并行）
4. **窄 HLE fast path**（开关 `debug.andwellu.hlefast=1`）：
   - 数据来源：P0 的 HLE hot list；
   - 只对静态可判定为 leaf（不改 IP、不 yield/不切上下文、不依赖 rspTemp、周期语义可本地保持）的高频 HLE，编译期把 `hleCall` 指针编入调用点，跳过 `PPCRecompiler_virtualHLE` 的查表/采样分支/rspTemp 存取；
   - 保留：0xFFD0 路径、`remainingCycles` 检查、通用 wrapper fallback（未列入 leaf 的一律走原路）；
   - 验收：每次调用 host 指令/cycles、guest CPU ms/帧、切线程/调度/返回地址测试；**总体 guest CPU 需有可重复 ≥5% 改善才扩大名单**。
5. **IML 局部常量/复制传播**（单 segment、无副作用整数 IML）：基本块内常量折叠、copy propagation；先不做 load CSE/跨段删块。
   - 验收：生成 host 指令数减少、热函数 cycles、JIT/解释器状态一致性（用解释器对照跑）。

### P2 · 中期（需语义验证）
6. **整数 CR0 延迟物化 / `cmp→紧邻 bc` 融合**：先把 XER.SO → CR0[SO] 补齐（当前 TODO），再延迟物化整数结果到 CR0；测试覆盖见 §6 条目 2。
   - 可在 P1 之后视 `[C]` 中 JIT 占比决定是否提前。
7. **极热 tiny HLE 的 inline ARM64 stub**：仅在 P1 证明 HLE 调用次数巨大且单次开销仍显著时做（OSGetTick/OSGetTime 这类需保持时基/同步/周期语义）。

### P3 · 以后（高风险/低优先级）
8. 跨块直跳 / block linking + 可撤销失效账本（先有 SMC/重编译失效同步）。
9. `blr` 影子返回栈（需热度与模式证明，任意 blr 不安全）。
10. `lwz` 对 → `ldp`（先统计可合并比例与收益）。
11. 地址 CSE、RA spill 统计与增强（先有动态 spill 数据）。

---

## 8. CPU 侧优化的定位与预期（如何对外表述）

- **数字口径**：GPU 57.4ms/帧（busy≈99%）、cmd 45ms/帧、`gpuTime_idleTime` 10–21ms/帧；30fps 预算 33.3ms。
- **不能单独达成 30fps**：GPU 工作 57.4ms 本身就大于 33.3ms。要 30fps，GPU 工作需降约 42%、cmd 线程需降约 26%；这是 GPU/命令线程侧的任务。
- **CPU 侧的三重价值**：
  1. 把 Latte 命令处理线程等命令的空等（最多约 10–21ms/帧的供给间隙）压下去；
  2. 当 GPU 侧把 GPU 工作削到 ≈30ms 后，避免 guest CPU/HLE 成为下一道墙；
  3. 让对 guest CPU 敏感的场景（输入处理、音频/同步、动画过渡）更稳。
- **收益量级预期（待 `[C]` 证实/证伪）**：
  - HLE fast path：取决于 HLE 调用占比；若 HLE 调用总耗时占 guest CPU 线程 10–20%，直连+去 wrapper 可能省其中 30–60%（即 guest CPU 2–12%，折算到帧时间需看 idle）；
  - IML 常量/复制传播：通常 1–5%（偏整数逻辑密集的块）；
  - CR0 延迟物化：Rc 密集代码可能 2–10%；
  - 整体目标先定在 **guest CPU 线程时间 -15–25%**，不承诺 fps 直接翻倍；CPU 侧承诺的是“消除供给间隙 + 为 GPU 侧削减兑现收益铺路”。
- **一句话表述**：GPU 工作削减是“把 GPU 57ms 打到 30ms 以下”的主刀；CPU 转译器/HLE 优化是“把 GPU 线程 10–21ms 的等命令间隙砍掉，并在 GPU 打下来后不拖后腿”的副刀——两把都要动，但顺序上是先测后改、GPU 为主。

---

## 9. 验证与验收方法

### 9.1 性能 A/B 协议
- 同一台 Odin、同一场景（雪地对话）、`debug.andwellu.bchost=1`、同温度/后台清理后；
- 每次连续抓 60s `[S]` 日志，比较：fps、gpu ms/s、cmd ms/s、`gpuTime_idleTime` ms/帧、guest CPU cycles/帧、HLE 调用次数/耗时；
- 每个改动独立开关（`debug.andwellu.*`），可一键回退；不设默认开，先 opt-in 实测。

### 9.2 正确性验收（按优化项）
- **HLE fast path**：切线程/调度（`OSSched` 相关）、改 IP、返回地址、yield、周期扣减、0xFFD0、HLE 表不可变性；
- **CR0 延迟物化**：SO、signed/unsigned compare、`mfcr/mcrf`、CR 逻辑、浮点 unordered/NaN、Rc-heavy 函数、yield 边界；
- **IML pass**：解释器对照/状态一致性、生成 host 指令数、entry segment 安全；
- **块链接/影子返回栈**：失效/重编译同步、guest LR/CTR 任意改写、lazy compile。

### 9.3 代码锚点（供实现时定位）
- `src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp:401–419`（IML pass 顺序）
- `src/Cafe/HW/Espresso/Recompiler/IML/IMLOptimizer.cpp:701–719`（Standard pass），`:826+`（SinglePrecisionStores）
- `src/Cafe/HW/Espresso/Recompiler/IML/IMLRegisterAllocator.cpp:1248–1295`（RA 分配主循环）
- `src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp:901–942`（virtualHLE），`:1136–1188`（MACRO_HLE）
- `src/Cafe/HW/Espresso/Interpreter/PPCInterpreterHLE.cpp:48–53`（getHLECall），`:71–114`（解释器 virtualHLE）
- `src/Cafe/HW/Espresso/Interpreter/PPCInterpreterMain.cpp:31`（getCurrentInstance）
- `src/Cafe/HW/Espresso/Recompiler/PPCRecompilerImlGen.cpp:383–397`（UpdateCR0）
- `src/Cafe/HW/Latte/Core/LatteCommandProcessor.cpp:205–243`（idle 计时点）
- `src/Cafe/HW/Latte/Core/LattePerformanceMonitor.h:100`（`gpuTime_idleTime` 注释）

---

## 附录 A：Copilot 评审原文（2026-12-19 09:00，GPT-6 Luna，2m10s）

> 基于当前 `main` HEAD `2f60ce58` 的只读核对。**总体意见：先测 guest PPC 线程是否真是生产瓶颈；CPU 转译优化是辅助杠杆，不能替代 GPU 工作削减。** 57.4 ms/帧 GPU 工作要降约 42%；cmd 约 45 ms/帧也要降到 33.3 ms，约省 26%。此外，`gpuTime_idleTime` 实际计的是 Latte 命令处理线程等待 guest 命令环的时间，不是 GPU 硬件 idle；它能证明有生产间隙，但不能单独归因给 JIT。[LatteCommandProcessor.cpp:225](C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Latte/Core/LatteCommandProcessor.cpp#L225)

### a) 候选项可行性与坑

- **HLE 直连：可做窄范围试验，不适合一概“去 wrapper”。** `MACRO_HLE` 除调用 wrapper 外，还写 guest IP、保存 host `x30`；返回后要换回当前 `PPCInterpreter`、检查 `remainingCycles`，并根据 IP 查表继续执行或退出。[BackendAArch64.cpp:1136](C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp#L1136) wrapper 还保存/恢复 `rspTemp`、从 HLE 表取函数，并返回 `PPCInterpreter_getCurrentInstance()`。[BackendAArch64.cpp:901](C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Recompiler/BackendAArch64/BackendAArch64.cpp#L901) [PPCInterpreterMain.cpp:31](C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Interpreter/PPCInterpreterMain.cpp#L31) 只有确认函数不会 yield/切换上下文、不改 IP/周期、不依赖 `rspTemp` 的高频 leaf，才适合编译期绑定函数指针、绕过通用 dispatch。`x30` 仍须遵守 ABI；HLE 表必须在代码生成后不再变更。`OSFastMutex` 不该当 leaf 内联；`OSGetTime/Tick` 也要保持原时基、同步和周期语义。先测 HLE 调用频率及总耗时，否则省掉一次表查找未必有可见收益。
- **延迟 CR0：有优化空间，但先别把 XER 一起泛化。** `PPCImlGen_UpdateCR0()` 确实立即生成 LT/GT/EQ 三个比较，而且 SO 仍是 TODO。[PPCRecompilerImlGen.cpp:383](C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Recompiler/PPCRecompilerImlGen.cpp#L383) PPC 的 Rc 更新需将当时的 XER.SO 复制到 CR0[SO]；`cmp/cmpi` 也要把 XER.SO 复制到目标 CR field。延迟状态必须在 `bc`、`mfcr/mcrf`、CR 逻辑操作以及读写 XER 等点正确物化；XER.SO 是 sticky 状态，不能等到读取时再取“新值”。浮点 compare 的 unordered/NaN 语义也不能遗漏。建议先只做“整数结果→CR0”或“cmp→紧邻分支”窄路径，并把 SO 正确性列为前置条件。
- **IML pass：部分说法需修正。** 当前 pass 有 direct-copy、single-precision-store 专项优化和 DCE；Standard pass 中另有 **x86-only** eflags 优化。我没有看到通用指令重排 pass。[PPCRecompiler.cpp:407](C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Recompiler/PPCRecompiler.cpp#L407) [IMLOptimizer.cpp:701](C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Recompiler/IML/IMLOptimizer.cpp#L701) 基本块内常量折叠/复制传播可行；CSE 先限于地址计算，load CSE 需要 alias/内存写入分析。跨 segment 删除不可达块要顾及可被 guest IP 直接进入的 entry segment。
- **常量跨块直跳 / `blr` 影子返回栈：高风险。** 同一编译函数内部的直接跳转已能直接生成；跨函数仍要保留 lazy compile、jump-table entry、函数失效/重编译和退出约定。若做 link，需要可撤销的 back-link 和失效同步。任意 `blr` 也不一定是普通返回，guest LR/CTR 可被改写；不能只凭“看起来像 call/return”用 host `ret`。
- **`lwz` 合并为 `ldp`：低优先级。** 除大端字节交换和对齐外，还要考虑跨页/越界异常、guest 多核共享内存中两次 load 之间的可见写入，以及 reservation/MMIO 等特殊操作；先证明 load 热度和可合并比例。
- **寄存器分配：不是简单的“每块线性扫描”。** 当前实现做跨 segment liveness/flow、区间切分、固定 ABI 约束和 spill 策略，并按 loop depth 优先处理 segment。[IMLRegisterAllocator.cpp:1248](C:/Users/lvron/Desktop/AndWellU/src/Cafe/HW/Espresso/Recompiler/IML/IMLRegisterAllocator.cpp#L1248) 先统计动态 spill/load/store 与寄存器移动；“循环级分配”未必是现有缺口。

### b) 值得参考但需限缩迁移

Dynarmic/FEX/Box64 可借鉴的是**热点驱动的 block linking + 可撤销失效账本**，不是直接拷贝其 guest 架构或整套 JIT。flag 优化更适合学习“producer-consumer 融合、显式延迟状态”，不要把隐式 host NZCV 跨任意 IML 指令保留。HLE 可参考 FEX/Box86 的 native thunk 思路，但 AndWellU 需要自己的 ABI/`MayYield`/改 IP/周期影响描述和通用回退路径；这不是简单把函数地址写进 `blr` 就结束。

### c) 建议排序与验收

1. **先做 guest CPU 归因。** `[C]` 按 `OSSched` 线程测 JIT 执行、HLE（按 ID）、调度/yield 和 GX2 命令生产的 CPU cycles；区分 inclusive/exclusive，避免插桩计时器本身制造热点。验收看 guest CPU cycles/帧、command-ring 供给间隙与 `gpuTime_idleTime` 是否同步改善。`dc*` 是 `draw_execute` 子阶段，`cmdFast` 也在 command parsing 路径内；确认嵌套关系后再计算“40% 未归因”，不要把计时器直接相加。
2. **按 profile 做窄 HLE fast path。** 只选高频且证明不 yield、不改 IP/周期的 leaf；保留通用 wrapper fallback。验收比较每次调用 host 指令/cycles、guest CPU ms/帧，以及切线程/调度/返回地址测试结果；若总体 guest CPU 没有可重复的 ≥5% 改善，不扩成全 HLE 方案。
3. **再做低风险 IML 局部常量/复制传播；CR0 延迟物化随后。** 先限制在单 segment、无 side effect 的整数 IML；验收看生成 host 指令数、热函数 cycles 和 JIT/解释器状态一致性。CR0 优化单独测 Rc-heavy 函数，并覆盖 SO、signed/unsigned compare、mfcr/mcrf、CR 逻辑、浮点 unordered 与 yield 边界。跨块链接、blr return stack、LDP 合并放后面。

---

## 附录 B：本次评审的元信息

- VS Code Chat 会话（“可行性报告撰写任务”），模型显示 `GPT-6 Luna`，Effort Standard；本次输入 1,270,070 tokens（缓存 1,207,896），输出 16,854 tokens，耗时 2m10s。
- 评审过程中 Copilot 只执行了只读搜索/读文件/`git status --short`/`git log -1`，未改代码、未构建、未提交；评审后 `git status --short` 为空，确认工作区干净。
- 本报告为新增文档，提交为本地 commit（不 push）。