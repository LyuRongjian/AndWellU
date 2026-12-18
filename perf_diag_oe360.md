# OE360 诊断记录：纹理回读归因（Odin / PIKMIN 3 雪地对话场景，1920x1080 输出）

## 新增探针
- `LattePerformanceMonitor` `[R]` 行：每秒统计 回读入队/去重/跳过次数、来源(origin)、启动/失败/完成/强制等待次数、写回字节数、按 `(physAddr,w,h,fmt)` 聚合的 Top4 来源。
- 调用点：`LatteTextureReadback_Initate(texView, origin)`  origin 0=`LatteRenderTarget_trackUpdates`，1=`LatteSurfaceCopy`。

## 基线实测（15fps 场景，07:35:46）
```
[R] rbInit=16 rbRe=0 rbSkipRes=0 rbO=16/0/0/0 rbStart=16 rbFail=0 rbDone=16 rbForce=15 rbMB=36.00 rbBlk=0 top=122cb000:768x768/f1a/o0:16/36.00MB
[S] fps=15.1 ... cmd=712-843 cmdN=3888 gpu=1009-1053 pass=3633-3702 attL=12723 attS=12723
    rt=1280x720:8965MB/1375,1024x2048:1852MB/463,640x368:1727MB/1331,864x480:82MB/52 nb=464 fr=2308 sw=881 un=39
[F] ft=66.20 idle=30.80 async=10.98 dcCpu=15.12 frS=29 frF=166 dc=927 vtx=607910
```
结论：整台机器的回读只有一个来源——**每帧 1 次** `0x122CB000` 的 **768x768 RGBA8 (fmt 0x1a) 线性对齐渲染目标**，
经 trackUpdates 入队，`IT_HLE_SYNC_ASYNC_OPERATIONS` 触发 ForceFinish（rbForce=15/15），
即每帧在 GPU 99% 占用时同步等它完成：[F] async 11–22ms/帧（simpleperf 里 UpdateFinishedTransfers 22.6% 吻合）。
其他纹理（含 surfaceCopy 路径）回读为 0。

## 实验：在 Initate 里跳过该 768x768 RT 的回读（rbSkipTest）
```
[R] rbInit=0 ... rbSkipTest=16
[S] fps=15.0-15.3 cmd=448-508 gpu=1001-1054 pass=3480-3856 attL=12162-13534
[F] ft=17.39-25.56 idle=0.91-5.66 async=0.00 dcCpu=6.67-8.97 frS=29 frF=129-159 dc=927
```
- 画面（TV 对话界面 + 抽屉里的 GamePad 广播画面）未见异常。
- CPU 侧立刻有了余额：cmd 712→~480ms/s，async 11–22→0，ft 66→17–25ms/帧。
- **但 fps 仍是 15**：`gpu≈1000-1050ms/s`（100% 忙），GPU 成为唯一瓶颈，每帧 GPU 时间 ≈66ms。

## 下一步（GPU 侧）
- 每帧 242 个 render pass，attachment LOAD+STORE ≈ 840MB+840MB/帧；30fps 需要把 GPU 工作量砍一半以上。
- 优先：G1 附件 LOAD/STORE 按需（DONT_CARE）、G2 同 FBO 连续 pass 合并（fr=130-160/帧、nb=29/帧 可合并空间）、
  G3 无效 pass/clear 合并；再配合 C1 回读正式降本（跳过或异步化）。