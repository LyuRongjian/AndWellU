#pragma once
// M0 JIT diagnostic profiling (temporary instrumentation, revert after measurement).
// Sampled cross-block branch-target statistics + interpreter round-trip counter +
// compiled block size histogram. Appends to jit_profile.txt every 10s and on shutdown.
//
// Compile-time gate: the whole diagnostic chain (branch probes emitted into JIT code,
// OnAttemptEnter/OnBlockCompiled counters, the jit_profile.txt dump thread) is only built
// when ANDWELLU_ENABLE_JIT_PROFILE is 1. Generated hot-path code must check the macro, never
// a runtime flag. Set via CMake: -DANDWELLU_ENABLE_JIT_PROFILE=ON
#ifndef ANDWELLU_ENABLE_JIT_PROFILE
#define ANDWELLU_ENABLE_JIT_PROFILE 0
#endif
#include <cstdint>
#include <atomic>

// OE354: when set, the branch sampler also reports how long the guest sat in a single
// compiled block. A block that takes tens of ms is the stall we keep seeing as an empty
// stretch in the guest's GPU command stream, and its address names the culprit.
// Only meaningful when ANDWELLU_ENABLE_JIT_PROFILE is 1 (the sampler is not emitted otherwise).
extern std::atomic<bool> g_ppcPcSampleEnabled;

void PPCRecompilerProfile_InitInstanceData(void* inst);
extern "C" void PPCRecompilerProfile_SampleBranchTarget(uint32 targetAddr);
void PPCRecompilerProfile_OnAttemptEnter(uint32 enterAddress, uint32 callerIP, uint32 callerPath);
void PPCRecompilerProfile_OnBlockCompiled(uint32 addr, uint32 ppcSizeBytes);
void PPCRecompilerProfile_ShutdownDump();
extern "C" void PPCRecompilerProfile_SampleThunk();
