#pragma once
// M0 JIT diagnostic profiling (temporary instrumentation, revert after measurement).
// Sampled cross-block branch-target statistics + interpreter round-trip counter +
// compiled block size histogram. Appends to jit_profile.txt every 30s and on shutdown.
#include <cstdint>

void PPCRecompilerProfile_InitInstanceData(void* inst);
extern "C" void PPCRecompilerProfile_SampleBranchTarget(uint32 targetAddr);
void PPCRecompilerProfile_OnAttemptEnter(uint32 enterAddress, uint32 callerIP, uint32 callerPath);
void PPCRecompilerProfile_OnBlockCompiled(uint32 addr, uint32 ppcSizeBytes);
void PPCRecompilerProfile_ShutdownDump();
extern "C" void PPCRecompilerProfile_SampleThunk();
