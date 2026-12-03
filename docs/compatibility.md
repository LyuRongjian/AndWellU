# WellYou 兼容性台账（compatibility ledger）

记录每个 OE 版本对游戏兼容性的影响：现象、根因、修复、提交号、验收结果。
新修复按"一个 OE 版本一个提交"追加到本文末尾的时间线，并同步更新游戏总表。

- 测试设备：小米 10S（SM8250 / SD865，Adreno 650，纯 HLE，不用 Turnip）
- 构建分支：`wellyou/android-base`（WSL `/home/lrj/wellyou`，构建脚本 `oe-build2.sh`）
- 版本号规则：OE<NNN> 按修复轮次递增，每轮一个 git 提交（英文提交信息）

## 游戏兼容总表

| 游戏 | Title ID | 状态 | 最近验收版本 | 备注 |
|---|---|---|---|---|
| The Binding of Isaac: Rebirth | 00050000101C9B00 | ✅ 可玩 | OE329 | 渲染修复(OE327)+JIT崩溃修复(OE328)后全流程可玩；OE329 清理版回归通过 |
1. **Unepic background.idb 读 0 字节**：日志记录 FSRead 返回 0，游戏仍可正常进行；持续观察
| Cloudberry Kingdom | — | ❌ 崩溃 | — | 夜间测试崩溃未定位，需复现抓证据 |
| 其他 eShop 小游戏 | — | ⚪ 未复测 | — | OE160 时代批量测过，基线后未回归 |

## 引擎修复时间线

### OE160 — Android 移植基线
- 上游 cemu main（2f49c079）合入 Android port base；WellYou 重命名（包名/应用名/入口类/native 库）
- 提交：e6c72f78（rebrand）、d2c6d4e0（上游合并）
- 状态：Isaac 可进游戏，房间渲染黑/缺失（后续 OE318~OE327 主线）

### OE192 — Isaac NEW RUN 第一房间复测
- 现象：第一房间墙+地板渲染缺失
- 结论：进入 OE193~OE324 的渲染调查期（基线清理 → 状态日志 → compose 链断点定位）
- 提交：随 oe324-probe 快照（479753bc）

### OE325~OE326 — 探针期 + 顶点快照 serve 修复
- OE325：compose 时 GPU 侧深度 dump、窗口化深度清理日志（3c834024）
- OE326：compose-arena 顶点快照 serve（`LatteBufferCache_WyCaptureAttribSnapshot/WyTryGetSnapshot/WyUploadSnapshot`）——
  GX2SetAttribBuffer 时捕获 RAM 快照，draw 消费时优先用快照，绕过游戏 arena 复用导致的脏数据；
  同期加了洋红清屏探针 + GPU 侧 vertex/index/uniform 字节 dump（351d6d1d）
- 状态：探针为主，渲染仍未修

### OE327 / OE327b — mid-draw submit 孤立绑定重绑修复（Isaac 渲染正式修复）
- 根因：draw 记录与 submit 点交错时，vkCmdBindVertexBuffers/IndexBuffer 的绑定会被随后的
  SubmitCommandBuffer 重置（resetCommandBufferState），导致 bind 与 draw 之间绑定孤立；
  PC 桌面驱动宽容 + submit 点通常不落在 bind/draw 之间所以不炸；Adreno 严格
- 修复：generation-tracked shadow arrays（wyVertexBound*/wyIndexBound* + wyBindGeneration），
  draw 提交前调 `buffer_wyRebindIfOrphaned()` 重绑孤立绑定；OE327b 修 wyVertexBoundValid 字段名 typo
- 上游对比：上游 main 同样存在此缺陷（无重绑保护），本修复为本项目独创
- 提交：5b2247da（OE327）、53d7e961（OE327b）
- 验收：Isaac 出生房间墙/地板/敌人渲染正确

### OE328 — Xbyak AArch64 "label is too far" 崩溃修复（OE-JIT-1）
- 现象：Isaac 内 swipe 长按走路数轮后崩溃，`TOO_FAR at CondBrImmEnc val≈1.7MB size=427145`
- 根因：PPC JIT AArch64 后端 `fpr_store` 的 stfs 截断路径发 `blo(denormal)`（b.cond ±1MB 窗口），
  而 denormal label 定义在 m_coldCode（函数体 emit 完才生成）；巨型函数主代码超窗后距离 1.7MB 越界。
  x86 后端 jmp ±2GB 永不触发，纯 AArch64 移植坑
- 修复：反转分支 `bhs(normalPath); b(denormal)`（bhs 近距离安全，b ±128MB）
- 提交：acf1acc7
- 验收：20 轮 swipe 存活（诊断版 4 轮即崩）、死亡界面完整渲染、零 TOO_FAR

### OE329 — 探针清理 + overlay 勾选持久化（当前版本）
- 清理：删除 OE318~326 全部调试残留 964 行（洋红探针、debug_logDrawState 643 行、
  3 个 GPU readback dump 函数、FBOSwitch 刷屏日志、g_wySnap 暴露链路、WellYouSnap HIT/MISS 日志）；
  红线保留：OE327 重绑修复、快照 serve 机制、PendingDepthClear、DepthClearTrace
- 修复：Android 抽屉 "Show input overlay" 勾选只写内存态导致重启丢失；
  新增 `EmulationViewModel.setOverlayEnabled()` 同时更新内存态 + 写 DataStore
- 提交：cb5de94f（10 文件 +16/-967）
- 验收：重启后 overlay 自动显示；Isaac 渲染正常；20 轮 swipe 压测 pid 不变；logcat 零探针日志

### OE330 — Unepic（厕所穿越记）启动链修复：nn_save 并发 + FSDelClient/HLE 生命周期
- 现象：Unepic 启动后 erreula（swkbd 软件键盘模块）init 阶段概率 SIGABRT（-6）或卡死在 SAVEGetStat
- 根因（三层）：
  1. nn_save SAVEGetStat/SAVEGetStatOtherApplication 并发共享同一个 FSCmdBlock，
     erreula init 并发发起存档查询时命令块被复用导致挂死/数据竞争
  2. 游戏 PPC 侧（erreula）对同一 FSClient 反复 Add/Del 循环；Cemu 的 FSDelClient
     直接 IOS_Close 设备 handle（todo: wait till in-flight transactions are done 未实现），
     Del 后继续使用该 client 的命令派发到已销毁的 resource manager → abort
  3. 修复 2 后第二次 FSDelClient（client 已注销）踩中 entryFound==false 的 assert_dbg，
     Android debug 构建 DEBUG_BREAK=raise(SIGTRAP) 经 debuggerd 链最终 SIGABRT
- 修复：
  - nn_save：SAVEGetStat 系列改为成员 FSCmdBlock 池（syncBlocks[4] + 原子占用位），并发不再共享
  - coreinit_FS：FSDelClient 改为有界等待队列清空（≤2s、10ms 步进）+ 不再 IOS_Close（保留
    handle 供后续复用，96 槽充裕）+ 注销列表照常移除
  - coreinit_FS：FSDelClient 对未注册 client 幂等处理（记日志替代 assert_dbg），FSAddClient
    重复注册维持幂等 SUCCESS
  - ExceptionHandler：Android backtrace 改为 raw-syscall 读 /proc/self/maps 解析模块名+偏移
    （dladdr 非 async-signal-safe）；stderr 重定向到 files/stderr.txt 便于崩溃取证
- 提交：（本次）
- 验收： erreula init 全通，swkbd 命名界面正常弹出渲染，进程长期存活（此前 35~90s 必崩/必卡）；
  探针全量清理（FS/IPC/iosu_kernel PROBE、PCWatchdog、GX2 顶点属性 dump）后复测通过

## 已知未决问题

1. **Unepic 卡死**：游戏调 SAVEGetStat（存档统计 HLE）挂死，方向=coreinit 存档接口补齐
2. **Cloudberry Kingdom 崩溃**：夜间测试崩溃无现场，需复现 + logcat 抓取
3. **JIT 性能天花板**：现 JIT 为快速直译型，对 BOTW/异度之刃X 等 CPU 密集游戏不够；
   候选路线=热点函数 LLVM 重编译（保留现 JIT 兜底），未排期

## 测试操作备忘

- 装新 APK 后 controller 类型丢失（进程内存态），需重新 Settings→Input→Controller 1→Wii U GamePad
- OE329 起 overlay 勾选持久化（DataStore）；此前版本每次重启需手动勾选
- 游戏内 overlay 未显示时 tap 按键无效（先开抽屉勾 overlay 再操作）
