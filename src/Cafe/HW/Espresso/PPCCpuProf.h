#pragma once

#include <cstdint>
#include <cstdio>

// OE363: [C]/[I] guest CPU 归因（debug.andwellu.cpuprof=1 时启用）
//
// 目的：回答 [S]/[F] 里 Latte 命令处理线程 10-21ms idle 到底是谁造成的：
//   - OSSched[core=N] 宿主线程的时间如何分布在 JIT / 解释器 / HLE / 调度空等；
//   - 哪些 HLE 函数最耗时 / 调用最频繁（含 gx2.* 子集，供 HLE fast path 选名单）；
//   - LatteCP_readU32Deprc idle 循环内部各步骤的占比（[I] 行，见 LatteCommandProcessor.cpp）。
//
// 默认关闭。关闭时所有钩子只是一次 bool 判断，不产生 rdtsc / 原子操作开销。

enum PpcProfPhase : uint32_t
{
	PPC_PROF_PHASE_SCHED = 0,  // __OSThreadSwitchToNext / idle fiber / 阻塞等待 / 上下文切换
	PPC_PROF_PHASE_JIT = 1,    // 重编译器生成的 AArch64 代码
	PPC_PROF_PHASE_INTERP = 2, // 解释器执行 guest 指令（含 callback 内解释执行）
	PPC_PROF_PHASE_HLE = 3,    // HLE 函数实际占用宿主 CPU 的时间（让出/阻塞会切到 SCHED）
	PPC_PROF_PHASE_COUNT = 4
};

bool PPCCpuProf_IsEnabled();
void PPCCpuProf_Init(); // 幂等，读取 debug.andwellu.cpuprof（需在 guest 线程启动前调用一次）

// 每个 OSSched 宿主线程初始化时调用一次，绑定自己的 core 统计桶（0..2）
void PPCCpuProf_SetCoreBucket(uint32_t coreIndex);

uint32_t PPCCpuProf_GetPhase();
void PPCCpuProf_SetPhase(uint32_t phase);
// __OSThreadSwitchToNext 开头调用：切到 SCHED 相位并累计切换次数
void PPCCpuProf_OnSchedulerSwitch();

uint64_t PPCCpuProf_Now(); // PPCTimer_getRawTsc()
void PPCCpuProf_RecordHle(uint32_t funcId, uint64_t tscDelta);

// 由 FPSTrace_RecordSecond 在 [S]/[G] 之后调用：打印一行 [C] 并清零本周期累计
void PPCCpuProf_PrintSecond(FILE* f, const char* timebuf);