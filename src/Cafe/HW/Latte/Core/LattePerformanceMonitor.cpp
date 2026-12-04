#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/LatteOverlay.h"
#include "WindowSystem.h"
#include "config/ActiveSettings.h"
#include "Cemu/Logging/CemuLogging.h"
#include <cstdio>
#include <chrono>
#include <ctime>

performanceMonitor_t performanceMonitor{};

// OE344: per-frame FPS trace - persist per-frame timing breakdown to
// fps_trace.txt (same dir as log.txt) to diagnose startup stutter.
// [F] lines: one per frame; [S] lines: one-per-second aggregate.
static void FPSTrace_GetWallclock(char* buf, size_t bufSize)
{
	auto now = std::chrono::system_clock::now();
	std::time_t tt = std::chrono::system_clock::to_time_t(now);
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
	std::tm tmv{};
	localtime_r(&tt, &tmv);
	snprintf(buf, bufSize, "%02d:%02d:%02d.%03d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)ms);
}

static FILE* FPSTrace_Open()
{
	static FILE* s_file = nullptr;
	static bool s_failed = false;
	if (s_file)
		return s_file;
	if (s_failed)
		return nullptr;
	auto path = ActiveSettings::GetUserDataPath("fps_trace.txt");
	s_file = fopen(path.string().c_str(), "w"); // per-run file, overwrite
	if (!s_file)
	{
		s_failed = true;
		cemuLog_log(LogType::Force, "[FPSTrace] open FAILED path={}", path.string());
	}
	return s_file;
}

static void FPSTrace_RecordFrame()
{
	FILE* f = FPSTrace_Open();
	if (!f)
		return;
	static uint64 s_frameId = 0;
	char tbuf[32];
	FPSTrace_GetWallclock(tbuf, sizeof(tbuf));
	double ftMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_frameTime.getPreviousFrameValue()) / 1000.0;
	double idleMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_idleTime.getPreviousFrameValue()) / 1000.0;
	double fenceMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_fenceTime.getPreviousFrameValue()) / 1000.0;
	double shdMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_shaderCreate.getPreviousFrameValue()) / 1000.0;
	double asyncMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_waitForAsync.getPreviousFrameValue()) / 1000.0;
	double dcCpuMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_dcSubmitCpu.getPreviousFrameValue()) / 1000.0;
	fprintf(f, "[F] %s frame=%llu ft=%.2f idle=%.2f fence=%.2f shd=%.2f async=%.2f dcCpu=%.2f\n",
		tbuf, (unsigned long long)s_frameId++, ftMs, idleMs, fenceMs, shdMs, asyncMs, dcCpuMs);
	fflush(f);
}

static void FPSTrace_RecordSecond(double fps, uint32 dcFrame, uint32 rlps, uint32 tlps, uint32 shdBindsPerFrame)
{
	FILE* f = FPSTrace_Open();
	if (!f)
		return;
	char tbuf[32];
	FPSTrace_GetWallclock(tbuf, sizeof(tbuf));
	double su = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[0]) / 1000.0;
	double si = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[1]) / 1000.0;
	double sb = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[2]) / 1000.0;
	double sp = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[3]) / 1000.0;
	double sd = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[4]) / 1000.0;
	double sq = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[5]) / 1000.0;
	double gpuMs = performanceMonitor.gpuExecuteNsAccum / 1e6; // OE345b
	double sh_ = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[6]) / 1000.0;
	double su_ = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[7]) / 1000.0;
	double sa = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[8]) / 1000.0; // OE346
	double sn = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[9]) / 1000.0; // OE346
	double fSet = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[21]) / 1000.0; // OE349a fast-pass SET-type commands6
	double fIdx = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[22]) / 1000.0; // OE349a fast-pass INDEX_TYPE/NUM_INSTANCES6
	double fInd = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[23]) / 1000.0; // OE349a fast-pass INDIRECT/exit6
	double fFast = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[24]) / 1000.0; // OE349a fast-pass total6
	double cmdMs = PPCTimer_tscToMicroseconds(performanceMonitor.cmdParseNsAccum) / 1000.0; // OE346
	double upMB = performanceMonitor.wySnapUploadBytes / (1024.0 * 1024.0); // OE346
	double upEnd = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[10]) / 1000.0; // OE347
	double upAlc = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[11]) / 1000.0; // OE347
	double upMcp = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[12]) / 1000.0; // OE347
	double upFls = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[13]) / 1000.0; // OE347
	double upBr1 = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[14]) / 1000.0; // OE347
	double upCpy = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[15]) / 1000.0; // OE347
	double upBr2 = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[16]) / 1000.0; // OE347
	double wB = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[17]) / 1000.0; // OE347
	double wR = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[18]) / 1000.0; // OE347
	double wV = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[20]) / 1000.0; // OE347
	fprintf(f, "[S] %s fps=%.1f dcFrame=%u rlps=%u tlps=%u shdBinds=%u dcFirst=%u dcCont=%u dcU=%.2f dcI=%.2f dcB=%.2f dcP=%.2f dcD=%.2f dcQ=%.2f dcH=%.2f dcUp=%.2f dcA=%.2f dcN=%.2f cmd=%.2f cmdN=%u cmdSet=%.2f cmdIdx=%.2f cmdInd=%.2f cmdFast=%.2f upMB=%.2f upCnt=%u upFull=%u upReuse=%u upRam=%u upEnd=%.2f upAlc=%.2f upMcp=%.2f upFls=%.2f upBr1=%.2f upCpy=%.2f upBr2=%.2f wB=%.2f wR=%.2f wV=%.2f wBM=%u wBC=%u wRC=%u gpu=%.2f\n",
		tbuf, fps, dcFrame, rlps, tlps, shdBindsPerFrame, performanceMonitor.dcFirstCount, performanceMonitor.dcContinuedCount, su, si, sb, sp, sd, sq, sh_, su_, sa, sn, cmdMs, performanceMonitor.cmdParseCount, fSet, fIdx, fInd, fFast, upMB, performanceMonitor.wySnapUploadCnt, performanceMonitor.wySnapUploadFullCnt, performanceMonitor.wySnapReuseCnt, performanceMonitor.wySnapRamCnt, upEnd, upAlc, upMcp, upFls, upBr1, upCpy, upBr2, wB, wR, wV, performanceMonitor.wySnapMissCnt, performanceMonitor.wyBindCnt, performanceMonitor.wyRetCnt, gpuMs);
	fflush(f);
	performanceMonitor.dcFirstCount = 0;
	performanceMonitor.dcContinuedCount = 0;
	for (int i = 0; i < 25; i++)
		performanceMonitor.dcSubStageNs[i] = 0;
	performanceMonitor.gpuExecuteNsAccum = 0;
	performanceMonitor.cmdParseNsAccum = 0;
	performanceMonitor.cmdParseCount = 0;
	performanceMonitor.wySnapUploadBytes = 0;
	performanceMonitor.wySnapUploadCnt = 0;
	performanceMonitor.wySnapUploadFullCnt = 0;
	performanceMonitor.wySnapReuseCnt = 0;
	performanceMonitor.wySnapRamCnt = 0;
	performanceMonitor.wySnapMissCnt = 0;
	performanceMonitor.wyBindCnt = 0;
	performanceMonitor.wyRetCnt = 0;
}

void LattePerformanceMonitor_frameEnd()
{
	// per-frame stats
	performanceMonitor.gpuTime_shaderCreate.frameFinished();
	performanceMonitor.gpuTime_frameTime.frameFinished();
	performanceMonitor.gpuTime_idleTime.frameFinished();
	performanceMonitor.gpuTime_fenceTime.frameFinished();

	performanceMonitor.gpuTime_dcStageTextures.frameFinished();
	performanceMonitor.gpuTime_dcStageVertexMgr.frameFinished();
	performanceMonitor.gpuTime_dcStageShaderAndUniformMgr.frameFinished();
	performanceMonitor.gpuTime_dcStageIndexMgr.frameFinished();
	performanceMonitor.gpuTime_dcStageMRT.frameFinished();
	performanceMonitor.gpuTime_dcStageDrawcallAPI.frameFinished();
	performanceMonitor.gpuTime_waitForAsync.frameFinished();
	performanceMonitor.gpuTime_dcSubmitCpu.frameFinished();

	FPSTrace_RecordFrame();

	uint32 elapsedTime = GetTickCount() - performanceMonitor.cycle[performanceMonitor.cycleIndex].lastUpdate;
	if (elapsedTime >= 1000)
	{
		bool isFirstUpdate = performanceMonitor.cycle[performanceMonitor.cycleIndex].lastUpdate == 0;
		// sum up raw stats
		uint32 totalElapsedTime = GetTickCount() - performanceMonitor.cycle[(performanceMonitor.cycleIndex + 1) % PERFORMANCE_MONITOR_TRACK_CYCLES].lastUpdate;
		uint32 totalElapsedTimeFPS = GetTickCount() - performanceMonitor.cycle[(performanceMonitor.cycleIndex + PERFORMANCE_MONITOR_TRACK_CYCLES - 1) % PERFORMANCE_MONITOR_TRACK_CYCLES].lastUpdate;
		uint32 elapsedFrames = 0;
		uint32 elapsedFrames2S = 0; // elapsed frames for last two entries (seconds)
		uint64 skippedCycles = 0;
		uint64 vertexDataUploaded = 0;
		uint64 vertexDataCached = 0;
		uint64 uniformBankUploadedData = 0;
		uint64 uniformBankUploadedCount = 0;
		uint64 indexDataUploaded = 0;
		uint64 indexDataCached = 0;
		uint32 frameCounter = 0;
		uint32 drawCallCounter = 0;
		uint32 fastDrawCallCounter = 0;
		uint32 shaderBindCounter = 0;
		uint32 recompilerLeaveCount = 0;
		uint32 threadLeaveCount = 0;
		for (sint32 i = 0; i < PERFORMANCE_MONITOR_TRACK_CYCLES; i++)
		{
			elapsedFrames += performanceMonitor.cycle[i].frameCounter;
			skippedCycles += performanceMonitor.cycle[i].skippedCycles;
			vertexDataUploaded += performanceMonitor.cycle[i].vertexDataUploaded;
			vertexDataCached += performanceMonitor.cycle[i].vertexDataCached;
			uniformBankUploadedData += performanceMonitor.cycle[i].uniformBankUploadedData;
			uniformBankUploadedCount += performanceMonitor.cycle[i].uniformBankUploadedCount;
			indexDataUploaded += performanceMonitor.cycle[i].indexDataUploaded;
			indexDataCached += performanceMonitor.cycle[i].indexDataCached;
			frameCounter += performanceMonitor.cycle[i].frameCounter;
			drawCallCounter += performanceMonitor.cycle[i].drawCallCounter;
			fastDrawCallCounter += performanceMonitor.cycle[i].fastDrawCallCounter;
			shaderBindCounter += performanceMonitor.cycle[i].shaderBindCount;
			recompilerLeaveCount += performanceMonitor.cycle[i].recompilerLeaveCount;
			threadLeaveCount += performanceMonitor.cycle[i].threadLeaveCount;
		}
		elapsedFrames = std::max<uint32>(elapsedFrames, 1);
		elapsedFrames2S = performanceMonitor.cycle[(performanceMonitor.cycleIndex + PERFORMANCE_MONITOR_TRACK_CYCLES - 0) % PERFORMANCE_MONITOR_TRACK_CYCLES].frameCounter;
		elapsedFrames2S += performanceMonitor.cycle[(performanceMonitor.cycleIndex + PERFORMANCE_MONITOR_TRACK_CYCLES - 1) % PERFORMANCE_MONITOR_TRACK_CYCLES].frameCounter;
		elapsedFrames2S = std::max<uint32>(elapsedFrames2S, 1);
		// calculate stats
		uint64 passedCycles = PPCInterpreter_getMainCoreCycleCounter() - performanceMonitor.cycle[(performanceMonitor.cycleIndex + 1) % PERFORMANCE_MONITOR_TRACK_CYCLES].lastCycleCount;
		passedCycles -= skippedCycles;
		uint64 vertexDataUploadPerFrame = (vertexDataUploaded / (uint64)elapsedFrames);
		vertexDataUploadPerFrame /= 1024ULL;
		uint64 vertexDataCachedPerFrame = (vertexDataCached / (uint64)elapsedFrames);
		vertexDataCachedPerFrame /= 1024ULL;
		uint64 uniformBankDataUploadedPerFrame = (uniformBankUploadedData / (uint64)elapsedFrames);
		uniformBankDataUploadedPerFrame /= 1024ULL;
		uint32 uniformBankCountUploadedPerFrame = (uint32)(uniformBankUploadedCount / (uint64)elapsedFrames);
		uint64 indexDataUploadPerFrame = (indexDataUploaded / (uint64)elapsedFrames);

		double fps = (double)elapsedFrames2S * 1000.0 / (double)totalElapsedTimeFPS;
		uint32 shaderBindsPerFrame = shaderBindCounter / elapsedFrames;
		passedCycles = passedCycles * 1000ULL / totalElapsedTime;
		uint32 rlps = (uint32)((uint64)recompilerLeaveCount * 1000ULL / (uint64)totalElapsedTime);
		uint32 tlps = (uint32)((uint64)threadLeaveCount * 1000ULL / (uint64)totalElapsedTime);
		// set stats
		performanceMonitor.stats.indexDataUploadPerFrame = indexDataUploadPerFrame;
		FPSTrace_RecordSecond(fps, drawCallCounter / elapsedFrames, rlps, tlps, shaderBindsPerFrame);
		// next counter cycle
		sint32 nextCycleIndex = (performanceMonitor.cycleIndex + 1) % PERFORMANCE_MONITOR_TRACK_CYCLES;
		performanceMonitor.cycle[nextCycleIndex].drawCallCounter = 0;
		performanceMonitor.cycle[nextCycleIndex].fastDrawCallCounter = 0;
		performanceMonitor.cycle[nextCycleIndex].frameCounter = 0;
		performanceMonitor.cycle[nextCycleIndex].shaderBindCount = 0;
		performanceMonitor.cycle[nextCycleIndex].lastCycleCount = PPCInterpreter_getMainCoreCycleCounter();
		performanceMonitor.cycle[nextCycleIndex].skippedCycles = 0;
		performanceMonitor.cycle[nextCycleIndex].vertexDataUploaded = 0;
		performanceMonitor.cycle[nextCycleIndex].vertexDataCached = 0;
		performanceMonitor.cycle[nextCycleIndex].uniformBankUploadedData = 0;
		performanceMonitor.cycle[nextCycleIndex].uniformBankUploadedCount = 0;
		performanceMonitor.cycle[nextCycleIndex].indexDataUploaded = 0;
		performanceMonitor.cycle[nextCycleIndex].indexDataCached = 0;
		performanceMonitor.cycle[nextCycleIndex].recompilerLeaveCount = 0;
		performanceMonitor.cycle[nextCycleIndex].threadLeaveCount = 0;
		performanceMonitor.cycleIndex = nextCycleIndex;

		// next update in 1 second
		performanceMonitor.cycle[performanceMonitor.cycleIndex].lastUpdate = GetTickCount();

		if (isFirstUpdate)
		{
			LatteOverlay_updateStats(0.0, 0, 0);
			WindowSystem::UpdateWindowTitles(false, false, 0.0);
		}
		else
		{
			LatteOverlay_updateStats(fps, drawCallCounter / elapsedFrames, fastDrawCallCounter / elapsedFrames);
			WindowSystem::UpdateWindowTitles(false, false, fps);
		}
	}
}

void LattePerformanceMonitor_frameBegin()
{
	performanceMonitor.vk.numDrawBarriersPerFrame.reset();
	performanceMonitor.vk.numBeginRenderpassPerFrame.reset();
}
