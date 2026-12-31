#pragma once

#define PERFORMANCE_MONITOR_TRACK_CYCLES	(5) // one cycle lasts one second

// todo - replace PPCTimer with HighResolutionTimer.h
uint64 PPCTimer_getRawTsc();
uint64 PPCTimer_tscToMicroseconds(uint64 us);

// OE381z: opt-in unconditional stage timestamp collection (debug.andwellu.stageprof=1, default off)
bool WyPerf_StageTimingEnabled();

class LattePerfStatTimer
{
public:
	void beginMeasuring()
	{
		if (WyPerf_StageTimingEnabled())
			timerStart = PPCTimer_getRawTsc();
	}

	void endMeasuring()
	{
		if (!WyPerf_StageTimingEnabled())
			return;
		uint64 dif = PPCTimer_getRawTsc() - timerStart;
		currentSum += dif;
	}

	void frameFinished()
	{
		previousFrame = currentSum;
		currentSum = 0;
	}

	uint64 getPreviousFrameValue()
	{
		return previousFrame;
	}

private:
	uint64 currentSum{};
	uint64 previousFrame{};
	uint64 timerStart{};
};

class LattePerfStatCounter
{
public:
	void increment()
	{
		m_value++;
	}

	void decrement()
	{
		cemu_assert_debug(m_value > 0);
		m_value--;
	}

	void decrement(uint32 count)
	{
		cemu_assert_debug(count <= m_value);
		m_value -= count;
	}

	uint32 get()
	{
		return m_value;
	}

	void reset()
	{
		m_value = 0;
	}

private:
	std::atomic_uint32_t m_value{};
};

// OE381v: per-FBO render-pass break attribution categories (opt-in, debug.andwellu.fbobreakprof=1)
enum WyFboBreakReason : uint8
{
	WyFboBrkOther = 0,
	WyFboBrkSetSame = 1,     // draw_setRenderPass closed the same FBO to reopen it (self-dependency split)
	WyFboBrkSetSwitch = 2,   // draw_setRenderPass closed a different FBO
	WyFboBrkClear = 3,
	WyFboBrkCopy = 4,
	WyFboBrkReadback = 5,
	WyFboBrkQuery = 6,
	WyFboBrkVtxSnapVertex = 7, // vertex attribute snapshot forced the open pass to end
	WyFboBrkVtxSnapUniform = 8, // uniform snapshot forced the open pass to end
	WyFboBrkSelfSnap = 9,       // attachment self-snapshot GPU copy forced the open pass to end
	WyFboBrkSubmit = 10,
	WyFboBrkReasonCount = 11
};
static constexpr uint32 kWyFboBrkMax = 64; // OE381v: max distinct FBOs tracked per second by fbobreakprof
// OE383g: opt-in copy-break entry/resource attribution (debug.andwellu.cpyattr=1, default off)
enum WyCopyBreakEntry : uint8
{
	WyCopyEntryImgCopy = 0,   // texture_copyImageSubData
	WyCopyEntrySurfDraw = 1,  // surfaceCopy_viaDrawcall
	WyCopyEntryDcTransfer = 2,// surfaceCopy_viaDcTransfer
	WyCopyEntryBufferCopy = 3,// bufferCache_copy
	WyCopyEntryStreamout = 4, // bufferCache_copyStreamoutToMainBuffer
	WyCopyEntryUnknown = 5,
	WyCopyEntryCount = 6
};
enum WyCopyBreakRel : uint8
{
	WYCOPY_REL_SAME_IMAGE = 1u << 0,  // same base texture / VkImage as an active attachment
	WYCOPY_REL_SAME_SUBRES = 1u << 1, // attachment view covers the copied mip/slice
	WYCOPY_REL_PHYS_OVERLAP = 1u << 2,// guest physical range overlaps an active attachment subresource
	WYCOPY_REL_UNKNOWN = 1u << 3      // range/identity unavailable, cannot classify
};
struct WyCopyBreakAttr
{
	uint8 entry;      // WyCopyBreakEntry
	uint8 isImage;    // 1 = image src/dst fields valid, 0 = buffer fields valid
	uint8 srcRel;     // WyCopyBreakRel bits, OR over all copied slices (unknown if any slice unknown)
	uint8 dstRel;     // WyCopyBreakRel bits, OR over all copied slices (unknown if any slice unknown)
	uint8 srcIs3D, dstIs3D; // LatteTexture dimension kind (3D vs 2D/array)
	uint32 srcFmt, dstFmt;
	uint32 srcW, srcH, dstW, dstH;
	uint32 srcTexLayers, dstTexLayers; // base texture depth/array layer count
	uint32 srcCopyDepth, dstCopyDepth; // slice count covered by this copy (srcDepth parameter)
	uint32 srcUnkSlices, dstUnkSlices; // copied slices whose relation could not be fully evaluated
	uint64 srcTexId, dstTexId; // LatteTextureVk::wyD720TextureId lifecycle identity (stable per texture object, no pointer reuse)
	sint32 srcMip, srcSlice, dstMip, dstSlice;
	sint32 srcX, srcY, srcCopyW, srcCopyH;
	sint32 dstX, dstY, dstCopyW, dstCopyH;
	uint64 buffer0, buffer1; // BufferCopy: buffer0; Streamout: src/dst VkBuffer
	uint64 srcOffset, dstOffset, size;
	const void* srcTexPtr; // OE383i: diagnostic-only texture object pointers for cpyshadow overlap checks
	const void* dstTexPtr;
};
static constexpr uint32 kWyCopyAttrMaxFbo = 64; // per-FBO copy-entry accounting cap (same as fbobreakprof)
static constexpr uint32 kWyCopyAttrMaxCmp = 192; // distinct resource-combination cap per second
static constexpr uint32 kWyCopyAttrTopFbo = 10;
static constexpr uint32 kWyCopyAttrTopCmp = 32; // all observed resource combinations per second (ties never truncated)
static constexpr uint32 kWyVtxMixMax = 8; // OE381x: max distinct mixed-gap vertex keys tracked per second by vtxmixdiag
static constexpr uint32 kWyVtxWinCfgN = 2; // OE381y2: 1KB/2KB and 2KB/4KB shadow window configs (actual mixed-copy only)
static constexpr uint32 kWyVtxWinFboTopN = 8;

// OE386: opt-in breakdown of the 1280x720/f7a7e GPU pass bucket (debug.andwellu.passdetail=1,
// requires debug.andwellu.gpuprobe=1). Reuses the existing pass timestamp pairs; no extra GPU query.
static constexpr uint32 kWyPassDetailDurBuckets = 12;
static constexpr uint32 kWyPassDetailDrawBuckets = 8;
static constexpr uint32 kWyPassDetailPipeGroups = 8;
static constexpr uint32 kWyPassDetailAttGroups = 8;
static constexpr uint32 kWyPassDetailFboMax = 32;
// OE387: breakdown of f7a7e passes with >=64 draws by dominant (VS baseHash, PS baseHash) pair.
// OE387b: first Odin run showed >12 distinct pairs in most 64+ passes, so size the per-pass table
// generously (128) to avoid classifying nearly every heavy pass as overflow.
static constexpr uint32 kWyPassDetailComboMax = 128;
static constexpr uint32 kWyP64PairMax = 32;
// OE394: opt-in joint grouping for f7a7e passes with 8-15 draws (debug.andwellu.pass815prof=1,
// requires gpuprobe=1 and passdetail=1). One joint key per pass; unknown and capacity overflow are retained.
static constexpr uint32 kWyPass815MaxGroups = 64;
static constexpr uint8 kWyPass815PipeSingle = 0;
static constexpr uint8 kWyPass815PipeMulti = 1;
static constexpr uint8 kWyPass815PipeUnknown = 2;
static constexpr uint8 kWyPass815ReasonUnknown = 0xFF;
struct WyGpuPassMeta
{
	uint64 fboFull{};
	uint64 vsHash{};
	uint64 psHash{};
	uint64 pipeHash{};
	uint64 verts{};
	uint64 loadBytes{};
	uint64 storeBytes{};
	uint64 area{};
	uint64 scissorArea{};
	uint32 draws{};
	uint32 colorCount{};
	uint32 loadMask{};   // bit0..7=color, bit8=depth, bit9=stencil (only actual LOAD ops)
	uint32 storeMask{};  // bit0..7=color, bit8=depth, bit9=stencil (only actual STORE ops)
	uint32 ext{};
	uint32 cf{};
	uint32 df{};
	uint64 domVS{};      // OE387: dominant (VS baseHash, PS baseHash) within this pass
	uint64 domPS{};
	uint32 domDraws{};   // draws belonging to the dominant pair in this pass
	uint8 depthPresent{};
	uint8 stencilPresent{}; // OE394: attachment presence; mask alone cannot distinguish absent vs non-LOAD/STORE
	uint8 attKnown{};       // OE394: 1 when RenderingInfo is present and its attachment presence/LOAD/STORE ops match the actual render pass path
	uint8 multiVS{};
	uint8 multiPS{};
	uint8 multiPipe{};
	uint8 comboOvf{};    // OE387: > kWyPassDetailComboMax distinct shader pairs in this pass
	uint8 reason{};      // OE394: WyFboBreakReason passed to draw_endRenderPass (0=Other/default)
	uint8 valid{};
};
struct WyPass815Group
{
	uint64 pipeHash{};
	uint64 vsHash{};
	uint64 psHash{};
	uint64 ns{};
	uint64 draws{};
	uint32 area{};
	uint32 loadMask{};
	uint32 storeMask{};
	uint32 domDraws{};
	uint32 cnt{};
	uint8 colorCount{};
	uint8 depthPresent{};
	uint8 stencilPresent{};
	uint8 attKnown{};
	uint8 pipeMode{};
	uint8 reason{};
};
struct WyPassDetailPipeGroup
{
	uint64 pipeHash{};
	uint64 vsHash{};
	uint64 psHash{};
	uint64 ns{};
	uint32 cnt{};
	uint32 draws{};
};
struct WyPassDetailAttGroup
{
	uint64 ns{};
	uint64 loadBytes{};
	uint64 storeBytes{};
	uint32 cnt{};
	uint32 draws{};
	uint32 area{};
	uint32 colorCount{};
	uint32 loadMask{};
	uint32 storeMask{};
	uint32 depthPresent{};
};
struct WyPass64PairGroup // OE387: 64+ draw f7a7e passes grouped by dominant (VS, PS) hash pair
{
	uint64 vsHash{};
	uint64 psHash{};
	uint64 ns{};
	uint64 draws{};
	uint64 domDraws{};
	uint32 cnt{};
};
static inline bool WyPassDetailIsTarget(uint32 ext, uint32 cf, uint32 df)
{
	return ext == ((1280u << 16) | 720u) && (cf & 0xFFu) == 0x7Au && (df & 0xFFu) == 0x7Eu;
}

// OE395: S2 B1 read-only shadow statistics (debug.andwellu.b1shadow=1, requires gpuprobe=1 and passdetail=1).
// Models attachment LOAD/STORE and adjacent same-FBO pass-merge opportunities without changing any real command.
static constexpr uint32 kWyB1MaxCmdBuffers = 128; // must cover VulkanRenderer::kCommandBufferPoolSize
static constexpr uint32 kWyB1MaxPassSlots = 512; // keep equal to VulkanRenderer::kWyGpuPassTsMax
static constexpr uint32 kWyB1MaxBuckets = 64; // V3: >=64 buckets; overflow still counted as unknown
static constexpr uint32 kWyB1MaxPendingStores = 96;
static constexpr uint32 kWyB1MaxSampleRanges = 32; // per-pass sampled physical ranges (V3: all shader bindings; 16 overflowed in PIKMIN3)
struct LatteTextureView;
struct WyB1PassRec
{
	uint64 fboFull{};
	uint64 texId[9]{};       // 0..7 color, 8 depth/stencil; baseTexture pointer identity
	uint64 attBytes[9]{};    // per-attachment bytes (stencil bytes are never counted)
	uint32 texPhys[9]{};     // physical address used only for conservative alias detection
	uint32 texShape[9]{};    // firstMip | numMip<<8 | firstSlice<<16 | numSlice<<24
	uint32 texRangeLo[9]{};  // physical byte range [lo,hi) of the attachment view; V3 alias check
	uint32 texRangeHi[9]{};
	uint32 frameId{};        // LatteGPUState.frameCounter at pass record time; V3 cross-submit continuation
	uint64 loadBytes{};
	uint64 storeBytes{};
	uint64 area{};
	uint64 scissorArea{};
	uint64 gapClearTex{};
	uint32 ext{};
	uint32 cf{};
	uint32 df{};
	uint32 loadMask{};       // bit0..7 color, bit8 depth (stencil bit9 excluded by policy)
	uint32 storeMask{};
	uint32 draws{};
	uint32 gapClearSlice{};
	uint32 gapClearMip{};
	uint32 gapClearRangeLo{};
	uint32 gapClearRangeHi{};
	uint32 texRangeKnownMask{};   // bit a set: texRangeLo/Hi valid
	uint32 texRangeUnknownMask{}; // bit a set: physical range could not be proven
	uint8 colorCount{};
	uint8 depthPresent{};
	uint8 stencilPresent{};
	uint8 attKnown{};
	uint8 aliasRisk{};
	uint8 reason{};          // WyFboBreakReason that ended this pass
	uint8 gapReason{};       // reason that ended the previous pass / opened the gap before this pass
	uint8 gapClearValid{};   // single full-slice/mip clear observed in gap before this pass
	uint8 gapClearKind{};    // 1=color, 2=depth
	uint8 gapClearRangeKnown{};
	uint8 valid{};
};
struct WyB1Bucket
{
	uint64 fboFull{};
	uint64 totalNs{};
	uint64 candNs{};
	uint64 loadBytes{};
	uint64 storeBytes{};
	uint64 loadSaveBytes{};
	uint64 storeSaveBytes{};
	uint64 loadClearFoldBytes{};
	uint64 loadMergeBytes{};
	uint64 storeDontCareBytes{};
	uint64 storeMergeBytes{};
	uint64 maxNs{};
	uint64 maxCandNs{};
	uint32 ext{};
	uint32 cf{};
	uint32 df{};
	uint32 passes{};
	uint32 candPasses{};
	uint32 mergePairs{};
	uint32 unk{};
	uint32 durCnt[12]{};     // upper-bound bins: 50/100/200/500us, 1/2/4/8/16/32/64ms, >=64ms
	uint32 candDurCnt[12]{};
};

static constexpr uint32 kWySnapScanBktN = 9; // OE389: 0,1,2-4,5-8,9-16,17-32,33-64,65-128,129+

typedef struct
{
	struct
	{
		// CPU
		uint64 lastCycleCount;
		uint64 skippedCycles;
		uint32 recompilerLeaveCount; // increased everytime the recompiler switches back to interpreter
		uint32 threadLeaveCount; // increased everytime a thread gives up it's timeslice
		// GPU
		uint32 lastUpdate;
		uint32 frameCounter;
		uint32 drawCallCounter;
		uint32 fastDrawCallCounter;
		uint32 shaderBindCount;
		uint64 vertexDataUploaded; // amount of vertex data uploaded to GPU (bytes)
		uint64 vertexDataCached; // amount of vertex data reused from GPU cache (bytes)
		uint64 uniformBankUploadedData; // amount of uniform buffer data (excluding remapped uniforms) uploaded to GPU
		uint64 uniformBankUploadedCount; // number of separate uploads for uniformBankDataUploaded
		uint64 indexDataUploaded;
		uint64 indexDataCached;
	}cycle[PERFORMANCE_MONITOR_TRACK_CYCLES];
	sint32 cycleIndex;
	// new stats
	LattePerfStatTimer gpuTime_frameTime;
	LattePerfStatTimer gpuTime_shaderCreate;
	LattePerfStatTimer gpuTime_idleTime; // time spent waiting for new commands from CPU
	LattePerfStatTimer gpuTime_fenceTime; // time spent waiting for fence condition

	LattePerfStatTimer gpuTime_dcStageTextures; // drawcall texture/mrt setup
	LattePerfStatTimer gpuTime_dcStageVertexMgr; // drawcall vertex setup and upload
	LattePerfStatTimer gpuTime_dcStageShaderAndUniformMgr; // drawcall shader setup and uniform management/upload
	LattePerfStatTimer gpuTime_dcStageIndexMgr; // drawcall index data setup and upload
	LattePerfStatTimer gpuTime_dcStageMRT; // drawcall render target API

	LattePerfStatTimer gpuTime_dcStageDrawcallAPI; // drawcall api call
	LattePerfStatTimer gpuTime_waitForAsync; // waiting for operations to complete (e.g. GX2DrawDone or force texture readback) Also includes texture readback and occlusion query polling logic
	LattePerfStatTimer gpuTime_dcSubmitCpu; // OE345: CPU time spent inside draw_execute (Vulkan drawcall processing)

	// generic
	uint32 numCompiledVS; // number of compiled vertex shader programs
	uint32 numCompiledGS; // number of compiled geometry shader programs
	uint32 numCompiledPS; // number of compiled pixel shader programs

	// Vulkan
	struct  
	{
		LattePerfStatCounter numDescriptorSets;
		LattePerfStatCounter numDescriptorDynUniformBuffers;
		LattePerfStatCounter numDescriptorStorageBuffers;
		LattePerfStatCounter numDescriptorSamplerTextures;
		LattePerfStatCounter numGraphicPipelines;
		LattePerfStatCounter numImages;
		LattePerfStatCounter numImageViews;
		LattePerfStatCounter numSamplers;
		LattePerfStatCounter numRenderPass;
		LattePerfStatCounter numFramebuffer;

		// per frame
		LattePerfStatCounter numDrawBarriersPerFrame;
		LattePerfStatCounter numBeginRenderpassPerFrame;
	}vk;

	// calculated stats (per frame)
	struct
	{
		uint32 indexDataUploadPerFrame;
	}stats;

	// OE345: drawcall path counters (accumulated, reset by the 1s fps stat cycle)
	uint32 dcFirstCount{};
	uint32 dcContinuedCount{};
	// OE345 substage tsc accumulators (reset by the 1s fps stat cycle)
	// [0]=uniform [1]=index [2]=bufferaccess [3]=pipeline+track [4]=descriptor+encode+draw
	// [5]=buffercache ProcessQueues [6]=buffercache hash scan [7]=buffercache uploadPages
	// [8]=Sync attrib bind stage [9]=Sync uniform stage (OE346)
	// [10..16]=bufferCache_upload segments (OE347): endRenderPass/alloc/memcpy/flush/barrier1/copy/barrier2
	// [17]=WyBindFromSnapshot total [18]=retrieveDataInCache [20]=buffer_bindVertexBuffers (OE347)
	uint64 dcSubStageNs[25]{};
	uint64 gpuExecuteNsAccum{}; // OE345b: GPU time from timestamp queries (accumulated per stat cycle)
	// GPU busy approximation for the overlay: the per-cycle snapshot is taken in
	// LattePerformanceMonitor_frameEnd() right before gpuExecuteNsAccum is reset, so the
	// render thread can read a complete cycle instead of a half-accumulated or zeroed value.
	uint64 gpuExecuteNsLastCycle{}; // GPU execution ns of the last completed ~1s cycle
	uint32 gpuExecuteCycleMs{};     // wall-clock length of that cycle
	uint32 gpuExecuteSamplesLastCycle{}; // timestamp results actually read in that cycle
	uint32 gpuExecuteSamples{};         // results accumulated in the running cycle
	bool gpuTimestampsAvailable{};  // set by the Vulkan renderer when the timestamp pool exists
	// OE346: command parse + snapshot upload counters (accumulated per stat cycle)
	uint64 cmdParseNsAccum{};
	uint32 cmdParseCount{};
	// OE350: per-opcode parse+execute time (index 0..254 = PM4 itCode, 255 = other header types)
	uint64 cmdParseOpNs[256]{};
	uint32 cmdParseOpN[256]{};
	// OE350b: HLE op-level timing inside (nested) command buffers
	// [0]=ClearColor [1]=CopySurfaceNew [2]=CopyToScanBuffer [3]=SwapScanBuffer(present)
	// [4]=WaitForFlip(spin) [5]=RequestSwapBuffers [6]=SurfaceSync [7]=textureUpdateData(scanCpy)
	// [8]=scanCpy DrawBackbufferQuad(acquire+submit+quad) [9]=scanCpy ImGui/overlay
	uint64 wyHleNs[16]{};
	uint32 wyHleN[16]{};
	uint64 wySnapUploadBytes{};
	uint32 wySnapUploadCnt{};
	uint32 wySnapUploadFullCnt{};
	uint32 wySnapReuseCnt{};
	uint32 wySnapRamCnt{};
	uint32 wySnapMissCnt{}; // OE347: snapshot map miss -> retrieve fallback
	// OE381s: opt-in WyTryRecordedSnapshot memcmp diagnostics (debug.andwellu.snapcmpdiag=1)
	uint32 wySnapCmpCall{}, wySnapCmpNoSnap{}, wySnapCmpMeta{}, wySnapCmpInacc{};
	uint32 wySnapCmpMatch{}, wySnapCmpMismatch{};
	uint32 wySnapCmpPages{};
	uint64 wySnapCmpBytes{};
	uint32 wySnapCmpMatchPages{}, wySnapCmpMatchRuns{}; // OE381s2: matched pages / contiguous runs (same allocation + consecutive)
	uint32 wySnapCmpRecheckUnknown{}; // OE381t: merged compare mismatch but per-page recheck did not reproduce
	uint32 wySnapCmpSzBkt[5][2]{}; // [size bucket][0=match,1=mismatch]
	uint32 wySnapCmpFirstBkt[5]{}; // mismatch first page: 0,1,2,3,>=4
	uint64 wySnapCmpFirstPageSum{};
	uint32 wyBindCnt{}; // OE347: snapshot bind success count
	uint32 wyRetCnt{}; // OE347: retrieve fallback count
	// OE389: opt-in read-only WyInvalidateGpuSnapshotWrites scan diagnostics (debug.andwellu.snapscanprof=1)
	uint32 wySnapScanCall{}; // all calls including size==0
	uint32 wySnapScanSize0{}; // size==0 early returns, excluded from scan buckets
	uint64 wySnapScanScans{}; // total interval entries visited by while loop
	uint32 wySnapScanExcept{}; // short-circuit class 1: it->second == exceptAddress
	uint32 wySnapScanEndedBefore{}; // short-circuit class 2: non-except and interval end <= offset
	uint32 wySnapScanInv{}; // short-circuit class 3: actual invalidate condition
	uint32 wySnapScanBktCalls[kWySnapScanBktN]{}; // buckets: 0,1,2-4,5-8,9-16,17-32,33-64,65-128,129+
	uint64 wySnapScanBktScans[kWySnapScanBktN]{};
	// OE390: opt-in shadow upper-bound diagnostic (same snapscanprof prop; read-only, no behavior change)
	uint64 wySnapShadowSkipped{}; // original scans that shadow first would skip
	uint64 wySnapShadowKept{}; // original scans that shadow first would still scan
	uint64 wySnapShadowErr{}; // skipped entries that original condition would invalidate
	uint32 wySnapShadowBoundMax{}; // max shadow snapshot-size upper bound observed in cycle
	// OE349o56: attachment bandwidth accounting (cumulative, diffed per stat cycle)
	// OE349o64 bufferCache upload volume (cumulative)
	// OE349o66 ring stats
	uint32 wyRingUp{};
	// OE349o79: dropped drawcall accounting (MH3G projected-shadow flicker attribution)
	uint32 wySkTot{};		// draws actually dropped this frame (any reason)
	uint32 wySkPipe{};		// dropped: Vulkan pipeline handle not ready (async compile pending)
	uint32 wySkRast{};		// dropped: DX_RASTERIZATION_KILL no-op
	uint32 wySkNoRT{};		// dropped: shader error / invalid FBO / no color+depth buffer
	uint32 wySkSecTot{}, wySkSecPipe{}, wySkSecRast{}, wySkSecNoRT{};
	// OE349o80: precise per-frame attribution
	uint32 wyK0N{};			// frame: draws dropped because DX_RASTERIZATION_KILL
	uint64 wyK0V{};			// frame: summed vertex count of the KILL-dropped draws
	uint32 wyK1N{};			// frame: draws dropped because pipeline handle not ready
	uint32 wyK2N{};			// frame: draws dropped because no RT / shader error / no attachment
	uint32 wySp5{}, wySp8{};	// frame: draws routed to special-state 5 / 8 (depth<->color tricks)
	uint32 wyFrSame{}, wyFrForced{};	// frame: render pass breaks (same FBO re-begin / forced resume)
	// OE349o81: positive per-frame accounting -- what ACTUALLY got drawn, bucketed by FBO.
	// (the o80 counters only record drops; if the game itself stops issuing a pass we need a
	//  signal that does not rely on a drop being detected at all)
	uint32 wyPfDc{};			// frame: draws that really reached vkCmdDraw
	uint64 wyPfVtx{};			// frame: summed vertex count of those draws
	uint32 wyPfFN{};			// frame: number of distinct FBOs used (capped at 24)
	uint32 wyPfFOvf{};			// frame: draws that did not fit into the 24 FBO slots
	void* wyPfFbo[24]{};
	uint32 wyPfFboN[24]{};
	uint64 wyPfFboV[24]{};
	uint32 wySkMaxN{}, wySkMaxPrim{}, wySkMaxReason{};
	uint64 wySkMaxVs{}, wySkMaxPs{};
	void* wySkMaxFbo{};
	uint32 wyRingSpill{};
	uint32 wyRingFall{};
	uint32 wyRingFlush{};
	uint32 wyRingFlushItems{};
	uint32 wyRingPendHi{};
	uint32 wyRingFill{}; // OE349o67
	uint32 wyRingWrap{}; // OE349o67d: gen++ wrap events (slot reuse)
	uint32 wyRingHop{}; // OE349fix: ring lap restarted while staying inside the free prefix
	uint32 wyRingDecline{}; // OE349fix: no in-flight-safe ring slot -> legacy staging upload
	uint32 wyUniMirror{};
	uint32 wyRingScratchEx{};
	uint32 wyBchInflight{}; // OE349fix2-diag: cache pages written again while an older frame may read them
	uint32 wyBchSame{}; // OE349fix2-diag: cache pages written twice inside the same frame
	uint32 wyClrDRe{}; // OE349fix3-diag: in-pass pending depth clear actually re-issued
	uint32 wyClrDSkip{}; // OE349fix3-diag: pending entry declined as stale (mode 2)
	// OE349o65 bufferCache upload site histogram (7 real sites, 8 slots)
	uint32 wyUpSite[8]{};
	uint32 wyUpBreak[8]{};
	// OE375b: ring spill caller attribution (call, overlap-hit, actual open-pass break)
	uint32 wySpillCall[8]{};
	uint32 wySpillHit[8]{};
	uint32 wySpillBreak[8]{};
	// OE375c: CPU-assembled vertex binding snapshots
	uint32 wyVtxSnapTry{};
	uint32 wyVtxSnapCover{};
	uint32 wyVtxSnapOk{};
	uint32 wyVtxSnapHit{};
	uint32 wyVtxSnapFail{};
	uint64 wyVtxSnapBytes{};
	uint32 wyVtxSnapPromoted{};	// OE381c: GPU-copy snapshots promoted to CPU-readable bases
	uint32 wyVtxSnapBaseFast{};	// OE381c: base taken from newest indexed snapshot
	uint32 wyVtxSnapBaseCpuMap{};	// OE381c: base taken from CPU-readable index
	uint32 wyVtxSnapBaseScan{};	// OE381c: base selection linear fallback scans
	uint32 wyVtxSnapMapMiss{};	// OE381c: fast lookup found no structurally valid indexed slot
	uint32 wyVtxSnapMapAbsent{};	// OE381g: map miss because key had no index entry
	uint32 wyVtxSnapMapStale{};	// OE381g: map miss because indexed slot failed structural validation
	uint32 wyVtxSnapMirrorOnly{};	// OE381g: builds with only mirror gaps (no record/base bytes), GPU-copied
	uint32 wyVtxSnapMixedGap{};	// OE381g: builds with record pieces plus mirror gaps (no base), GPU-copied
	uint32 wyVtxSnapGapCopy{};	// OE381g: builds that issued vkCmdCopyBuffer for mirror gaps
	uint32 wyVtxSnapPassBreak{};	// OE381g: builds that ended an active render pass for a GPU copy
	uint64 wyVtxSnapCopyBytes{};	// OE381g: bytes copied from mirror by vkCmdCopyBuffer during snapshot builds
	uint32 wyVtxSnapMirrorSkip{};	// OE381h: pure-mirror vertex ranges returned to cache bind before build/copy (opt-in)
	uint32 wyVtxSnapSingleDirect{};	// OE382: vertex range covered by one newest record bound directly without copy
	uint32 wyCpuShadowGapHit{};		// OE401: mirror gap pieces copied from CPU shadow instead of GPU copy
	uint32 wyCpuShadowGapMiss{};	// OE401: mirror gap pieces not covered by CPU shadow (GPU copy fallback)
	uint32 wyCpuShadowBreakSaved{};	// OE401: snapshot builds with active pass and no GPU mirror copy needed
	uint64 wyCpuShadowBytes{};		// OE401: bytes served from the CPU shadow
	uint32 wyVtxShadowSrcHit{};	// B-1: record pieces copied from CPU shadow instead of ring mapping
	uint32 wyVtxShadowSrcFallback{};	// B-1: record pieces falling back to ring-mapping memcpy
	uint64 wyVtxShadowSrcBytes{};	// B-1: bytes copied CPU-side from shadow for record pieces
	uint32 wyVtxShadowSrcCoalesce{};	// B-1: full-range rebuilds coalesced into one shadow memcpy
	uint32 wyVtxShadowDiagCmp{};	// B-1 diag: sampled shadow vs ring byte comparisons
	uint32 wyVtxShadowDiagUnsafe{};	// B-1 diag: sampled mismatches (must stay 0)
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
	// Inject-build only: read-only cost counters around the periodic 1/64 shadow/ring memcmp.
	uint64 wyRingShadowSampleMemcmpCalls{};
	uint64 wyRingShadowSampleMemcmpBytes{};
	uint64 wyRingShadowSampleMemcmpNs{};
#endif
	// B-1R ring-addressed shadow counters
	uint32 wyRingShadowGpuWrites{};	// GPU ring writes that invalidated shadow bitmap units
	uint64 wyRingShadowGpuUnits{};	// 256B units cleared by GPU-write invalidation
	uint32 wyRingShadowGpuBad{};	// GPU-write invalidation left a valid overlapping unit (must stay 0)
	uint32 wyRingShadowWrapClears{};	// ring region recycles that cleared the region bitmap
	uint32 wyRingShadowWrapBad{};	// ring region recycle left a valid bit in the recycled region (must stay 0)
	uint32 wyRingShadowRebuilds{};	// production diag mismatches that rebuilt prior shadow-served pieces
	uint64 wyRingShadowRebuildPieces{}; // already-written CPU pieces rebuilt from ring/mirror source
	uint32 wyRingShadowRebuildBad{};	// rebuilt piece differed from its canonical source (must stay 0)
	uint32 wyRingShadowRecordInvalid{};	// record pieces skipped because rec.shadowValid==0
	uint32 wyRingShadowBitmapFallback{};	// record pieces skipped because a bitmap unit was invalid
	uint64 wyRingShadowCpuBytes{};	// bytes mirrored into ring shadow by CPU writes
	uint32 wyCpuShadowFillHit{};	// OE402-A: uniform fills served CPU-side into ring slot
	uint32 wyCpuShadowFillScratch{}; // OE402-A: uniform scratch fallbacks served CPU-side
	uint64 wyCpuShadowFillBytes{};	// OE402-A: bytes copied CPU-side by ring/scratch fills
	// OE403 V3: standard-Vulkan mutable-format experiment counters (legacy layout counters kept at 0 for log compatibility)
	uint32 wyOptLayoutTex{};		// legacy: optlayout removed, always 0
	uint64 wyOptAttachTrans{};		// legacy: optlayout removed, always 0
	uint64 wyOptSampleTrans{};		// legacy: optlayout removed, always 0
	uint32 wyOptMutableDropped{};	// textures created without MUTABLE_FORMAT
	uint32 wyOptMutableCrossFmt{};	// views whose VkFormat differed from a non-mutable base (must stay 0)
	uint32 wyOptSelfDepUnsafe{};	// shadow mirror guard fail-fast count (must stay 0)
	// OE383: opt-in shadow diagnostic for vertex-base reuse (debug.andwellu.vtxbasediag=1, default off)
	uint32 wyVtxBaseDiagTry{};		// eligible base rebuilds after existing capacity checks
	uint32 wyVtxBaseDiagSampled{};		// eligible rebuilds sampled for byte comparison (1/8)
	uint32 wyVtxBaseDiagEq{};		// sampled rebuilds whose newly covered record bytes all equal base bytes
	uint32 wyVtxBaseDiagMis{};		// sampled rebuilds with at least one differing record byte
	uint32 wyVtxBaseDiagPieces{};		// sampled record pieces inspected
	uint32 wyVtxBaseDiagEqPieces{};	// sampled record pieces equal to base bytes
	uint64 wyVtxBaseDiagCmpBytes{};		// sampled bytes actually compared (stop at first mismatch)
	uint64 wyVtxBaseDiagCmpNeedBytes{};	// sampled bytes a full equality proof would compare
	uint64 wyVtxBaseDiagSavedBytes{};	// sampled equal rebuilds: assembler memcpy bytes avoidable (= size)
	uint64 wyVtxBaseDiagAllCopyBytes{};	// all assembler CPU memcpy bytes performed this interval
	// OE383f: opt-in multi-piece contiguous ring direct-bind shadow diagnostic (debug.andwellu.vtxmultidiag=1, default off)
	uint32 wyVtxMultiDiagAsmCalls{};	// actual assembler CPU memcpy calls about to execute this interval
	uint64 wyVtxMultiDiagAsmBytes{};	// actual assembler CPU memcpy bytes about to execute this interval
	uint32 wyVtxMultiDiagSingleReq{};	// single-record direct-bind eligible requests (already supported, reported separately)
	uint64 wyVtxMultiDiagSingleBytes{};
	uint32 wyVtxMultiDiagCandReq{};		// multi-piece same-delta full-cover candidates (no base/mirror), no double count
	uint32 wyVtxMultiDiagCandCalls{};	// memcpy calls avoidable by those candidates (= sum of piece counts)
	uint64 wyVtxMultiDiagCandBytes{};	// memcpy bytes avoidable by those candidates (= sum of sizes)
	uint32 wyVtxMultiDiagCand2{};		// candidates with 2 pieces
	uint32 wyVtxMultiDiagCand3{};		// candidates with 3 pieces
	uint32 wyVtxMultiDiagCand4{};		// candidates with 4+ pieces
	uint32 wyVtxMultiDiagCandBaseReq{};	// extra info only: same geometric candidate but a base exists (gaps case excluded by failRec)
	uint64 wyVtxMultiDiagCandBaseBytes{};
	uint32 wyVtxMultiDiagFailRec{};		// multi-piece requests with mirror/base pieces or non-empty gaps
	uint32 wyVtxMultiDiagFailCov{};		// record pieces do not fully/disjointly cover the request
	uint32 wyVtxMultiDiagFailDelta{};	// record pieces do not share one non-negative srcOff-dstOff delta
	uint32 wyVtxMultiDiagFailAlign{};	// common ring source offset not 4-byte aligned
	uint32 wyVtxMultiDiagFailLife{};	// source range outside current rotation region / allocated cursor
	// OE384: opt-in read-only vertex assembler outcome buckets (debug.andwellu.vtxasmprof=1, default off)
	// source: 0=vertex bind, 1=orphan rebind, 2=uniform dynamic offset
	// outcome: 0=exact snapshot hit, 1=single-record direct bind, 2=actual rebuild,
	//          3=mirror-only skip fallback, 4=other failure
	uint32 wyAsmProfTry{};			// calls passing the initial active/bounds guard (same point as wyVtxSnapTry)
	uint32 wyAsmProfSrcTry[3]{};
	uint32 wyAsmProfInvalid{};		// calls rejected by the initial active/bounds guard
	uint32 wyAsmProfSrcCalls[3]{};
	uint32 wyAsmProfOut[3][5]{};
	uint32 wyAsmProfCpuCopyCalls[3][5]{};
	uint64 wyAsmProfCpuCopyBytes[3][5]{};
	uint64 wyAsmProfGpuCopyBytes[3][5]{};
	uint64 wyAsmProfRecScans[3][5]{};
	// actual rebuilds further split by actual sources copied (bit0=record, bit1=base, bit2=mirror)
	uint32 wyAsmProfMixCalls[3][8]{};
	uint64 wyAsmProfMixBytes[3][8]{};
	uint32 wyAsmProfMixCpuCopyCalls[3][8]{};
	uint64 wyAsmProfMixCpuCopyBytes[3][8]{};
	uint64 wyAsmProfMixGpuCopyBytes[3][8]{};
	// OE384b: publication old-slot buckets under vtxasmprof (default off).
	// [src][oldKeyEq(0/1)][needsGpuCopy(0=immediately readable,1=GPU copy)][ptrMask]
	// ptrMask bit0=old latest-map entry points at the reused slot; bit1=old CPU-map entry points at it.
	uint32 wyAsmProfPubSrc[3]{};
	uint32 wyAsmProfPubOldEmpty[3][2]{};	// reused slot had no previous key (no old-key map lookups)
	uint32 wyAsmProfPubNoFast[3]{};		// old slot populated but l_fast=false (no old-key map lookups)
	uint32 wyAsmProfPubBucket[3][2][2][4]{};
	// OE384c: old-slot validity buckets (same two old-key find results, no extra lookups):
	// invState 0=snap.gen!=current, 1=gen same but invSeq differs, 2=both same; ptrMask same as above.
	uint32 wyAsmProfPubInvSrc[3][3]{};
	uint32 wyAsmProfPubInvPtr[3][3][4]{};
	// OE385: guard validation under vtxasmprof (diagnostic on always runs original lookups)
	uint32 wyAsmGuardSkip[3]{};
	uint32 wyAsmGuardErr[3]{};
	// OE383: opt-in clear-break attribution for 1280x720 color-only FBO is kept as file-static state in LattePerformanceMonitor.cpp
	// OE381j: snapshot pass-break attribution by active FBO (top8) and reopen outcome
	uint32 wyVtxSnapBrkFbo[8]{};
	uint32 wyVtxSnapBrkExt[8]{};
	uint32 wyVtxSnapBrkFmt[8]{};
	uint32 wyVtxSnapBrkCnt[8]{};
	uint32 wyVtxSnapBrkMixed[8]{};
	uint32 wyVtxSnapBrkPure[8]{};
	uint32 wyVtxSnapBrkVert[8]{};
	uint32 wyVtxSnapBrkUni[8]{};
	uint32 wyVtxSnapBrkMV[8]{};
	uint32 wyVtxSnapBrkPU[8]{};
	uint32 wyVtxSnapBrkOverflow{};
	uint32 wyVtxSnapLastMirrorOnly{};
	uint32 wyVtxSnapUniPureEvents{};
	uint32 wyVtxSnapUniStageAligned{};
	uint32 wyVtxSnapUniStageRange{};
	uint32 wyVtxSnapUniStageNoRec{};
	uint32 wyVtxSnapUniStageCand{};
	uint32 wyUniMirrorDirect{};		// OE381k: pure-uniform stage bound mirror descriptor without snapshot/fill
	uint32 wyUniMirrorDirectOpen{};	// ... of which an active render pass was open (a break avoided)
	uint32 wyUniMirrorFailAlign{};
	uint32 wyUniMirrorFailRange{};
	uint32 wyUniMirrorFailRec{};
	uint32 wyUniMirrorFailDs{};
	// OE381m: D16 640x368 depth -> R16 640x360 color alias sync source-update attribution
	uint32 wyAliasSyncN{};
	uint32 wyAliasEvReadOnly{}, wyAliasEvWrite{}, wyAliasEvOther{}, wyAliasEvUnknown{};
	uint32 wyAliasBktAllReadOnly{}, wyAliasBktWrite{}, wyAliasBktOther{}, wyAliasBktNone{};
	uint32 wyAliasLastReadOnly{}, wyAliasLastWrite{}, wyAliasLastOther{}, wyAliasLastUnknown{}, wyAliasLastNone{};
	uint32 wyAliasSkipN{}; // OE381n: read-only depth draws whose alias invalidation mark was skipped
	uint32 wyVtxSnapBrkReopenSame{};
	uint32 wyVtxSnapBrkReopenDiff{};
	uint32 wyVtxSnapBrkOther{};
	uint32 wyVtxSnapBrkPendingFbo{};
	uint32 wyVtxSnapBrkPendingValid{};
	uint32 wyCurSite{};
	uint64 wyBcBytes{};
	uint32 wyBcCnt{};
	uint64 wyAttLoadBytes{};	// attachment bytes the game render passes LOAD (colour+depth)
	uint64 wyAttStoreBytes{};	// attachment bytes the game render passes STORE
	uint32 wyPassCnt{};		// game render pass begins
	uint64 wyCopyAttLoadBytes{};	// dst attachment bytes the surfaceCopy passes LOAD
	uint32 wyCopyCnt{};		// surfaceCopy_viaDrawcall calls
	uint32 wyDcCopyCnt{};		// OE377: depth->color transfer-path copies
	uint32 wyDcFallCnt{};		// OE377: transfer-path fallbacks (format/size/slot)
	uint32 wyClearColorCnt{};	// out-of-pass vkCmdClearColorImage
	uint32 wyClrCRe{};		// G-2C: in-pass vkCmdClearAttachments color clear issued
	uint32 wyClrCSkip{};		// G-2C: active color clear declined by fast-path guards
	uint32 wyClrDef{};		// G-2C.2: non-current-FBO clears deferred to pass-preserving FIFO
	uint32 wyClrDefFl{};		// G-2C.2: deferred clears materialized in FIFO order
	uint32 wyClrDefGd{};		// G-2C.2: deferred queue guard hits (forced pass end + FIFO flush)
	uint32 wyClrDefHit{};		// G-2C.3: deferred clears consumed as loadOp=CLEAR
	uint64 wyClrDefHitBytes{};	// G-2C.3: op-model bytes saved/consumed by loadOp=CLEAR (host-side estimate)
	uint64 wyAttLoadEstBytes{};	// G-2C.3: op-model estimated attachment load bytes (actual loadOp x bpp x area)
	uint64 wyAttStoreEstBytes{};	// G-2C.3: op-model estimated attachment store bytes (actual storeOp x bpp x area)
	uint32 wyClearDepthCnt{};	// in-pass pending depth clear re-issue
	uint32 wyClrLoadColor{};	// OE400: color clears consumed as dynamic-rendering loadOp=CLEAR
	uint32 wyClrLoadDepth{};	// OE400: depth/stencil clears consumed as loadOp=CLEAR
	uint32 wyClrLoadFlushed{};	// OE400: pending attach clears materialized as raw clears
	// OE367b: texture_copyImageSubData 明细（src/dst 尺寸与格式）
	uint32 wyImgCopyN{};
	uint64 wyImgCopyKey[24]{};
	uint32 wyImgCopyCnt[24]{};
	uint64 wyImgCopyPix[24]{};
	// OE349o57: render pass extent histogram, keyed by (width<<16)|height, reset each stat cycle
	uint32 wyExtKey[32]{};
	uint64 wyExtBytes[32]{};
	uint32 wyExtCnt[32]{};
	uint32 wyExtFr[32]{};		// OE366b: 其中 same-FBO 重开/外部打断后恢复的次数（会触发整面 LOAD）
	uint32 wyExtN{};
	// OE349o58: upscale detection + fullscreen pass fragmentation
	uint32 wyResizedPassCnt{};	// passes whose frag-coord scale != 1
	float wyScaleMax{};			// largest scale seen this cycle
	uint32 wyFsPassCnt{};		// fullscreen-ish passes (w>=1280 && h>=720)
	uint64 wyFsCmdSum{};		// parsed-command delta summed over those passes
	// OE349o59: render pass break taxonomy
	uint32 wyNbSameFbo{};		// same FBO re-begun -> self-dependency split
	uint32 wyNbForced{};		// resumed the FBO that an external op had ended
	uint32 wyNbSwitch{};		// genuine RT switch
	void* wyFboSeen[48]{};
	uint32 wyFboN{};
	// OE349o60: who ends the render pass (return address as vaddr delta vs &performanceMonitor)
	int64_t wyEndRa[24]{};
	uint32 wyEndCnt[24]{};
	uint32 wyEndN{};
	// OE381v: opt-in per-FBO render-pass break attribution by caller category (debug.andwellu.fbobreakprof=1)
	uint32 wyFboBrkTot{};
	uint32 wyFboBrkOverflow{};
	uint32 wyFboBrkCat[WyFboBrkReasonCount]{}; // indexed by WyFboBreakReason
	uint32 wyFboBrkN{};
	uint32 wyFboBrkFbo[kWyFboBrkMax]{};
	uint32 wyFboBrkExt[kWyFboBrkMax]{};
	uint32 wyFboBrkFmt[kWyFboBrkMax]{}; // low byte = color format, high byte = depth format
	uint32 wyFboBrkTotE[kWyFboBrkMax]{};
	uint32 wyFboBrkCatE[kWyFboBrkMax][WyFboBrkReasonCount]{};
	// OE383g: opt-in copy-break entry/resource attribution (debug.andwellu.cpyattr=1)
	uint32 wyCopyAttrTot{};
	uint32 wyCopyAttrEnt[WyCopyEntryCount]{};
	uint32 wyCopyAttrRelUnkSrc{};
	uint32 wyCopyAttrRelUnkDst{};
	uint32 wyCopyAttrRelUnkAny{};
	uint32 wyCopyAttrUnkSlicesSrc{};
	uint32 wyCopyAttrUnkSlicesDst{};
	uint32 wyCopyAttrCmpOvf{};
	uint32 wyCopyAttrFboOvf{};
	uint32 wyCopyAttrFboN{};
	uint64 wyCopyAttrFboFull[kWyCopyAttrMaxFbo]{};
	uint32 wyCopyAttrFboTot[kWyCopyAttrMaxFbo]{};
	uint32 wyCopyAttrFboEnt[kWyCopyAttrMaxFbo][WyCopyEntryCount]{};
	uint32 wyCopyAttrCmpN{};
	uint64 wyCopyAttrCmpFbo[kWyCopyAttrMaxCmp]{};
	WyCopyBreakAttr wyCopyAttrCmp[kWyCopyAttrMaxCmp]{};
	uint32 wyCopyAttrCmpCnt[kWyCopyAttrMaxCmp]{};
	// OE381w: same-FBO draw_setRenderPass split events, all conditions measured on the same event (debug diagnostics, low cost)
	uint32 wySameSplitTot{};
	uint32 wySameSplitDepthOnly{};      // wyOnlyDepthDep
	uint32 wySameSplitReadOnly{};       // wyDepthNotWritten (Z_WRITE/STENCIL_ENABLE/BACK_STENCIL_ENABLE all off)
	uint32 wySameSplitPassTouched{};    // s_wyPassDepthTouched
	uint32 wySameSplitNoNonPixelDep{};  // !HasVertexOrGeometrySelfDependency
	uint32 wySameSplitRelaxWouldHit{};  // wyOnlyDepthDep && readOnly && !touched (ignores deprelax switch)
	uint32 wySameSplitActualRelax{};    // wyRelaxDepthDep actually used
	uint32 wySameSplitSelfDep{};        // selfDependencyNeedsPassSplit
	uint32 wySameSplitForceWrite{};     // wyForceSplitForWrite
	uint32 wySameSplitBarrierAvoid{};   // relax rejected only to avoid an ordinary barrier inside the open pass
	uint32 wySameSplitNonPixelDep{};
	uint32 wySameSplitVertexDep{};      // HasVertexOrGeometrySelfDependency with only depth aspect (rare, diagnostic)
	uint32 wySameSplitColorOrMixed{};
	// OE382: opt-in 1280x720 depth same-FBO split / content-change feasibility diagnostics (debug.andwellu.depth720diag=1)
	uint32 wyD720SameDepth{};
	uint32 wyD720WouldRelax{};
	uint32 wyD720BarrierBlock{};
	uint32 wyD720Split{};
	uint32 wyD720RelaxHit{};
	uint32 wyD720WriteOnset{};
	uint32 wyD720Clear{};
	uint32 wyD720InPassClear{};
	uint32 wyD720Copy{};
	uint32 wyD720SampleOnset{};
	uint32 wyD720Refresh{};
	uint32 wyD720CandDepth{};
	uint32 wyD720CandOtherFbo{};
	uint32 wyD720CandNonFbo{};
	uint32 wyD720BarrierOther{};
	uint32 wyD720WrAttach{};      // depth-attachment writes observed at draw_setRenderPass
	uint32 wyD720WrClear{};       // texture_clearDepthSlice calls on tracked 720p depth
	uint32 wyD720WrLoad{};        // texture_loadSlice writes on tracked 720p depth
	uint32 wyD720WrCopy{};        // texture_copyImageSubData writes into tracked 720p depth
	uint32 wyD720RefreshUnknown{}; // refresh before any observed write (initial contents / unknown source)
	uint32 wyD720UnknownChange{}; // engine write/update counter advanced without a tracked generation change
	uint32 wyD720SampleUnmatched{}; // depth aspect sampled but no tracked 720p depth binding found
	uint32 wyD720WrSurfDraw{};    // surfaceCopy_viaDrawcall writes into tracked 720p depth
	uint32 wyD720SampleLive{};    // sampled tracked 720p depth bindings equal to the live depth attachment
	uint32 wyD720UnknownLive{};   // unknown-event changes whose sampled texture is the live depth attachment
	uint32 wyD720ShadowTry{};     // depth720copy eligible read-only depth self-dep draws
	uint32 wyD720ShadowCopy{};    // shadow copies actually issued after a dirty generation
	uint32 wyD720ShadowReuse{};   // shadow reuse without copy (generation clean)
	uint32 wyD720ShadowFail{};    // shadow path fell back to normal split
	// OE381x: opt-in mixed-gap vertex snapshot build diagnostics (debug.andwellu.vtxmixdiag=1)
	uint32 wyVtxMixTot{};
	uint32 wyVtxMixOpen{};
	uint32 wyVtxMixNoBase{};
	uint32 wyVtxMixN{};
	uint32 wyVtxMixOff[kWyVtxMixMax]{};
	uint32 wyVtxMixSize[kWyVtxMixMax]{};
	uint32 wyVtxMixCnt[kWyVtxMixMax]{};
	uint32 wyVtxMixPieces[kWyVtxMixMax]{};
	uint32 wyVtxMixGaps[kWyVtxMixMax]{};
	uint64 wyVtxMixGapBytes[kWyVtxMixMax]{};
	uint32 wyVtxMixBaseCnt[kWyVtxMixMax]{};
	uint32 wyVtxMixOpenCnt[kWyVtxMixMax]{};
	uint32 wyVtxMixRecSum[kWyVtxMixMax]{};
	uint32 wyVtxMixFbo[kWyVtxMixMax]{};
	uint32 wyVtxMixFboExt[kWyVtxMixMax]{};
	uint32 wyVtxMixFboFmt[kWyVtxMixMax]{};
	uint32 wyVtxMixUni{}; // uniform-path mixed builds, excluded from [T] top (vertex-only table)
	// OE381y: vertex-only window cache shadow diagnostics (debug.andwellu.vtxwindiag=1)
	uint32 wyVtxWinReq[kWyVtxWinCfgN]{};
	uint32 wyVtxWinBf[kWyVtxWinCfgN]{};
	uint32 wyVtxWinBfAlloc[kWyVtxWinCfgN]{};
	uint32 wyVtxWinBfMax[kWyVtxWinCfgN]{};
	uint32 wyVtxWinBfCap[kWyVtxWinCfgN]{};
	uint32 wyVtxWinBfExpand[kWyVtxWinCfgN]{};
	uint32 wyVtxWinAllocChg[kWyVtxWinCfgN]{};
	uint32 wyVtxWinBuild[kWyVtxWinCfgN]{};
	uint32 wyVtxWinBuildOpen[kWyVtxWinCfgN]{};
	uint32 wyVtxWinConf[kWyVtxWinCfgN]{};
	uint32 wyVtxWinConfOpen[kWyVtxWinCfgN]{};
	uint32 wyVtxWinHit[kWyVtxWinCfgN]{};
	uint32 wyVtxWinHitOpen[kWyVtxWinCfgN]{};
	uint64 wyVtxWinBuildWinBytes[kWyVtxWinCfgN]{};
	uint64 wyVtxWinHitGapBytes[kWyVtxWinCfgN]{};
	uint64 wyVtxWinHitReqBytes[kWyVtxWinCfgN]{};
	uint32 wyVtxWinFboKey[kWyVtxWinCfgN][kWyVtxWinFboTopN]{};
	uint32 wyVtxWinFboExt[kWyVtxWinCfgN][kWyVtxWinFboTopN]{};
	uint32 wyVtxWinFboFmt[kWyVtxWinCfgN][kWyVtxWinFboTopN]{};
	uint32 wyVtxWinFboOpenHit[kWyVtxWinCfgN][kWyVtxWinFboTopN]{};
	uint32 wyVtxWinFboOpenBuild[kWyVtxWinCfgN][kWyVtxWinFboTopN]{};
	// OE360: texture readback attribution (reset every stat cycle, printed on the [R] line)
	uint32 wyRbInit{};		// Initiate: new queue entries
	uint32 wyRbRequeue{};	// Initiate: already queued (dedup hit)
	uint32 wyRbSkipRes{};	// Initiate: skipped because of resolution overwrite
	uint32 wyRbOrig[4]{};	// Initiate by origin: 0=trackUpdates 1=surfaceCopy 2=other
	uint32 wyRbStart{};		// StartTransfer: transfers started
	uint32 wyRbFail{};		// StartTransfer: texture_createReadback returned null (permanent or busy)
	uint32 wyRbBusyRetry{};	// Update: scheduled transfer kept for retry because readback ring was busy
	uint32 wyRbDone{};		// UpdateFinishedTransfers: finished and written back to RAM
	uint32 wyRbForce{};		// subset of wyRbDone that had to ForceFinish (blocking wait)
	uint64 wyRbDoneBytes{};	// bytes written back to RAM
	uint32 wyRbBlk{};		// LatteTextureReadback_ReadbackToLinearBlocking calls (synchronous)
	uint64 wyRbBlkBytes{};
	uint32 wyRbSkipTest{};	// OE360 实验：被临时跳过的 768x768 线性 RT 回读次数
	struct WyRbSrc { uint32 phys; uint32 cnt; uint32 done; uint64 bytes; uint16 w, h; uint8 fmt; uint8 origin; };
	WyRbSrc wyRbTop[12]{};
	uint32 wyRbTopN{};
	// OE361: 每个 render pass 的 GPU 时间归因（按 RT 尺寸分桶，每统计周期清零，[G] 行打印）
	uint32 wyGpuPassKey[16]{};
	uint64 wyGpuPassNs[16]{};
	uint32 wyGpuPassCnt[16]{};
	uint32 wyGpuPassN{};
	uint32 wyGpuPassTotal{};	// 本周期计入统计的 pass 个数（含时间戳无效的）
	// OE366b: 按 FBO 指针归因 GPU pass 时间（区分是哪个 render target 贵）
	uint64 wyGpuFboKey[24]{};	// low32=FBO指针 low, bits32..39=colorFmt bits40..47=depthFmt
	uint32 wyGpuFboExt[24]{};	// 该 FBO 的 extKey
	uint64 wyGpuFboNs[24]{};
	uint32 wyGpuFboCnt[24]{};
	uint32 wyGpuFboN{};
	uint32 wyGpuFboTotal{};
	// OE386: target bucket 1280x720/f7a7e pass detail (debug.andwellu.passdetail=1, requires gpuprobe=1)
	uint32 wyPdTargetPass{};
	uint32 wyPdTargetOk{};
	uint32 wyPdTargetInv{};
	uint32 wyPdTargetNoMeta{};
	uint32 wyPdTargetQFail{};
	uint32 wyPdTargetOvf{};
	uint32 wyPdAllOvf{};
	uint64 wyPdNs{};
	uint64 wyPdMinNs{};
	uint64 wyPdMaxNs{};
	uint64 wyPdDraws{};
	uint64 wyPdVerts{};
	uint64 wyPdArea{};
	uint64 wyPdScissorArea{};
	uint64 wyPdLoadBytes{};
	uint64 wyPdStoreBytes{};
	uint32 wyPdDurCnt[kWyPassDetailDurBuckets]{};
	uint64 wyPdDurNs[kWyPassDetailDurBuckets]{};
	uint32 wyPdDrawCnt[kWyPassDetailDrawBuckets]{};
	uint64 wyPdDrawNs[kWyPassDetailDrawBuckets]{};
	uint32 wyPdSinglePipeCnt{};
	uint64 wyPdSinglePipeNs{};
	uint64 wyPdSinglePipeDraws{};
	uint32 wyPdMultiPipeCnt{};
	uint64 wyPdMultiPipeNs{};
	uint64 wyPdMultiPipeDraws{};
	WyPassDetailPipeGroup wyPdPipe[kWyPassDetailPipeGroups]{};
	uint32 wyPdPipeN{};
	uint32 wyPdPipeOthCnt{};
	uint64 wyPdPipeOthNs{};
	uint64 wyPdPipeOthDraws{};
	WyPassDetailAttGroup wyPdAtt[kWyPassDetailAttGroups]{};
	uint32 wyPdAttN{};
	uint32 wyPdAttOthCnt{};
	uint64 wyPdAttOthNs{};
	uint64 wyPdAttOthLoad{};
	uint64 wyPdAttOthStore{};
	uint64 wyPdAttOthDraws{};
	uint32 wyPdFboPasses{};
	uint64 wyPdFboFull[kWyPassDetailFboMax]{};
	uint32 wyPdFboFullN{};
	uint32 wyPdFboFullOvf{};
	uint32 wyPdFboLow[kWyPassDetailFboMax]{};
	uint32 wyPdFboLowN{};
	uint32 wyPdFboLowOvf{};
	// OE387: f7a7e 64+ draw passes, grouped by dominant (VS,PS) shader pair
	uint32 wyP64Passes{};
	uint64 wyP64Ns{};
	uint64 wyP64Draws{};
	uint32 wyP64UnkCnt{};
	uint64 wyP64UnkNs{};
	uint64 wyP64UnkDraws{};
	uint64 wyP64UnkDom{};
	uint32 wyP64ComboOvfCnt{};
	uint64 wyP64ComboOvfNs{};
	uint64 wyP64ComboOvfDraws{};
	uint32 wyP64GrpOvfCnt{};
	uint64 wyP64GrpOvfNs{};
	uint64 wyP64GrpOvfDraws{};
	uint64 wyP64GrpOvfDom{};
	WyPass64PairGroup wyP64Pair[kWyP64PairMax]{};
	uint32 wyP64PairN{};
	// OE394: f7a7e 8-15 draw joint grouping (debug.andwellu.pass815prof=1, requires gpuprobe+passdetail)
	uint32 wyP815OkCnt{};
	uint64 wyP815OkDraws{};
	uint64 wyP815OkNs{};
	uint32 wyP815InvCnt{};
	uint64 wyP815InvDraws{};
	uint32 wyP815QFailCnt{};
	uint64 wyP815QFailDraws{};
	uint32 wyP815UnkCnt{};
	uint64 wyP815UnkDraws{};
	uint64 wyP815UnkNs{};
	uint32 wyP815GrpOvfCnt{};
	uint64 wyP815GrpOvfDraws{};
	uint64 wyP815GrpOvfNs{};
	WyPass815Group wyP815Grp[kWyPass815MaxGroups]{};
	uint32 wyP815GrpN{};
	// OE395: S2 B1 read-only shadow statistics (per-second counters, printed as [B1*] lines and reset)
	uint32 wyB1Frames{};
	uint32 wyB1Passes{};
	uint32 wyB1MetaOk{};
	uint32 wyB1NoMeta{};
	uint32 wyB1AttUnknown{};
	uint32 wyB1Overflow{};
	uint32 wyB1QueryFail{};
	uint32 wyB1CandPasses{};
	uint64 wyB1CandNs{};
	uint32 wyB1CandNoNs{};
	uint32 wyB1MergePairs{};
	uint32 wyB1MergeElimPasses{};
	uint64 wyB1LoadSaveBytes{};
	uint64 wyB1StoreSaveBytes{};
	uint64 wyB1LoadClearFoldBytes{};   // G1: LOAD folded from full clear
	uint64 wyB1LoadMergeBytes{};       // G2: current LOAD saved by merging pass pair
	uint64 wyB1StoreDontCareBytes{};   // true DONT_CARE: pending STORE killed by later full clear
	uint64 wyB1StoreMergeBytes{};      // G2: previous STORE saved by merging pass pair
	uint64 wyB1TotalLoadBytes{};
	uint64 wyB1TotalStoreBytes{};
	uint64 wyB1TotalNs{};
	uint32 wyB1Unknown{};
	uint32 wyB1UnkPasses{};
	uint32 wyB1UnkAlias{};
	uint32 wyB1UnkStencil{};
	uint32 wyB1UnkSelfDep{};
	uint32 wyB1UnkNonClearGap{};
	uint32 wyB1UnkSubregion{};
	uint32 wyB1UnkCrossFrame{};
	uint32 wyB1UnkOverwrite{};
	uint32 wyB1UnkNoDraws{};
	uint32 wyB1UnkReadbackCopy{};
	uint32 wyB1UnkRangeUnknown{};      // V3: physical range / clear range / sample range unproven
	uint32 wyB1UnkSampleOvf{};         // V3: sampled-range list overflow -> conservative unknown
	uint32 wyB1UnkSampleStore{};       // V3: same pass samples and stores overlapping range
	uint32 wyB1UnkClearSample{};       // V3: G2 candidate excluded because adjacent pass samples clear target
	uint32 wyB1CrossSubmitConsumed{};  // V3: same-frame pending STORE consumed across cmdBufs
	uint32 wyB1CrossCopyConsumed{};    // V3: same-frame pending STORE consumed by copy/readback across cmdBufs
	uint32 wyB1CrossSubmitStoreResolved{}; // V3: same-frame gap clear killed pending STORE from earlier cmdBuf (not credited here)
	uint32 wyB1CrossUnknownCleared{};  // V3: pending cleared due to unknown sampling/overflow; NOT confirmed consumed
	uint32 wyB1UnkPassStoreSkipped{};  // V3: STORE seed skipped because current pass already unknown
	uint32 wyB1PendOvf{};              // V3: pending-store queue full
	uint64 wyB1F7Passes{};
	uint64 wyB1F7Ns{};
	uint64 wyB1F7CandPasses{};
	uint64 wyB1F7CandNs{};
	uint64 wyB1F7MergePairs{};
	uint64 wyB1F7LoadSaveBytes{};
	uint64 wyB1F7StoreSaveBytes{};
	uint64 wyB1F7LoadClearFoldBytes{};
	uint64 wyB1F7LoadMergeBytes{};
	uint64 wyB1F7StoreDontCareBytes{};
	uint64 wyB1F7StoreMergeBytes{};
	uint64 wyB1F7NoNs{};
	WyB1Bucket wyB1Buckets[kWyB1MaxBuckets]{};
	uint32 wyB1BucketN{};
	uint32 wyB1BucketOvf{};
	// OE363: [C]/[I] guest CPU 与 Latte CP idle 归因（debug.andwellu.cpuprof=1 时统计）
	uint64 wyIdleNs[6]{};		// LatteCP_readU32Deprc idle 循环分项 tsc：[0]=首次读空+Notify+忙等 [1]=HandleOSScreen [2]=HandleTimedVsync [3]=LatteAsyncCommands [4]=yield [5]=第二次读命中返回
	uint32 wyIdleLoops{};		// idle 循环完整迭代次数
	uint64 wyIdleFrameNs{};		// 本统计周期内各帧 gpuTime_idleTime 之和（与 [F] idle 对照）
	// OE365: GPU pass 打断来源归因（表面拷贝种类 / self-feedback 快照 / same-FBO 切分原因）
	uint32 wyCpKindN[4]{};		// 0=同类型 copyImage 1=depth->color drawcall 2=color->depth drawcall 3=RAM
	uint64 wyCpKindPix[4]{};
	uint32 wyCpTopKey[4]{};		// (width<<16)|height
	uint32 wyCpTopCnt[4]{};
	uint64 wyCpTopPix[4]{};
	uint32 wySelfSnapN{};		// wy_getSelfFeedbackSnapshotDS 实际执行 snapshot copy 次数
	uint64 wySelfSnapPix{};
	uint32 wySplitCol{};		// same-FBO 重开原因：仅 color self-dep
	uint32 wySplitDep{};		// 仅 depth/stencil self-dep
	uint32 wySplitVtx{};		// VS/GS self-dep
	uint32 wySplitOth{};		// 非 self-dep 的 same-FBO 重开
	uint32 wyDepRelaxN{};		// OE365b: depth self-dep 但本 draw 不写 depth/stencil 且本 pass 尚未写深度 -> 跳过切分
	uint32 wySplitDepFlags[4]{}; // OE365c-depth split 细分: 0=不写深度 1=Z_ENABLE only 2=Z_WRITE 3=stencil/其它
	uint32 wySplitDepTouched{}; // 切分时当前 pass 已写过 depth/stencil 的次数
	// OE378: full wall-clock frame + swap stage breakdown (raw TSC; printed per frame in [W])
	uint64 wyFramePeriodTsc{};
	uint64 wyFrameLogTsc{};
	uint64 wyFramePostTsc{};
	uint64 wyFrameCpuNs{};		// CP thread CPU time over the interval between two swap entries
	uint64 wyFrameCpCpuNs{};		// CP thread CPU time during CP phase (post-swap to next swap entry)
	uint64 wySwapTotalTsc{};
	uint64 wySwapAcquireTsc{};
	uint64 wySwapSubmitTsc{};
	uint64 wySwapFenceTsc{};
	uint64 wySwapWaitAvailTsc{};
	uint64 wySwapPresentTsc{};
	uint64 wySwapPresentWaitTsc{};
	uint32 wySwapCnt{};
	// OE379: per-draw/stage CPU profile (debug.andwellu.drawprof=1)
	uint64 wyDpBeginNs{};		// draw_beginSequence inclusive wall time
	uint64 wyDpBeginCpuNs{};	// draw_beginSequence inclusive thread CPU time
	uint32 wyDpBeginCnt{};
	uint32 wyDpBeginCpuFail{};	// invalid/unordered thread clock samples in this bucket
	uint64 wyDpEndNs{};		// draw_endSequence inclusive wall time
	uint64 wyDpEndCpuNs{};
	uint32 wyDpEndCnt{};
	uint32 wyDpEndCpuFail{};
	uint64 wyDpFirstNs{};		// draw_execute_first inclusive wall time
	uint64 wyDpFirstCpuNs{};
	uint32 wyDpFirstCnt{};
	uint32 wyDpFirstSkip{};
	uint32 wyDpFirstCpuFail{};
	uint64 wyDpContNs{};		// draw_execute_continued inclusive wall time
	uint64 wyDpContCpuNs{};
	uint32 wyDpContCnt{};
	uint32 wyDpContSkip{};
	uint32 wyDpContCpuFail{};
	uint64 wyDpBeginStageNs[4]{};	// 0=shader update 1=FBO+texture update 2=MRT apply 3=viewport+scissor
	uint64 wyDpFirstStageNs[10]{};	// 0=uniform 1=index 2=bufsync 3=pipeline+debug 4=descriptor prep 5=dynoffset+orphan 6=setRenderPass 7=pipeline bind 8=descriptor bind 9=draw+record
	uint64 wyDpContStageNs[10]{};	// same buckets as first (4 is pipeline/DS fallback)
	uint64 wyDpDescPrepNs{};	// time inside draw_prepareDescriptorSets
	uint32 wyDpDescPrepN{};
	uint32 wyDpDescHit{};
	uint32 wyDpDescMiss{};
	uint32 wyDpDescAlloc{};
	// OE380: vertex binding sub-breakdown (gated by debug.andwellu.drawprof=1)
	uint64 wyVbCallNs{};		// buffer_bindVertexBuffers inclusive wall time
	uint32 wyVbCallN{};
	uint32 wyVbBindN{};		// total BindBufferParam entries processed
	uint32 wyVbHist[5]{};		// calls by binding count: 0,1,2,3,4+
	uint32 wyVbChangedN{};		// actual vkCmdBindVertexBuffers calls issued
	uint32 wyVbDedupN{};		// unchanged bindings skipped
	uint32 wyVbRunsN{};		// contiguous changed binding runs (candidate batch count)
	uint32 wyVbNoRingN{};		// bindings processed with ring inactive
	uint32 wyVbResolveOkN{};	// wyRingResolve success
	uint32 wyVbResolveMissN{};	// wyRingResolve miss -> assemble
	uint32 wyVbAssembleOkN{};	// wyRingAssembleVertexRange success
	uint32 wyVbAssembleMissN{};	// assemble miss -> spill
	uint32 wyVbSpillN{};		// wyRingSpillIfNeeded calls
	uint64 wyVbResolveNs{};
	uint64 wyVbAssembleNs{};
	uint64 wyVbSpillNs{};
	uint64 wyVbShadowNs{};
	uint64 wyVbVkBindNs{};		// time inside vkCmdBindVertexBuffers
	uint32 wyVbResOwnerHit{};	// wyRingFindRecordForRange owner fast-path hits
	uint32 wyVbResExactHit{};	// wyRingFindRecordForRange exact-map hits
	uint64 wyVbResOwnerUnits{};	// owner table units checked in vertex resolves
	uint64 wyVbResRecScan{};	// record entries scanned by exact fallback in vertex resolves
	uint64 wyVbAsmSnapScan{};	// snapshot slots examined in assemble
	uint64 wyVbAsmRecScan{};	// upload record entries scanned in assemble
	// OE395: opt-in wait/class attribution (debug.andwellu.waitprof=1, default off)
	// cats: 0=Flip 1=Vsync 2=DrawDone 3=WaitTimeStamp 4=GX2CmdSpace 5=TCL_RBSpace 6=OSIdleMain 7=OSIdleWorker 8=CPIdle
	std::atomic<uint64> wyWaitTsc[9]{};
	std::atomic<uint32> wyWaitCnt[9]{};
	std::atomic<uint64> wyWaitCoreTsc[3][9]{};
	std::atomic<uint32> wyWaitCoreCnt[3][9]{};
	std::atomic<uint64> wyWaitCoreIdleTsc[3]{};
	std::atomic<uint32> wyWaitCoreIdleCnt[3]{};
	std::atomic<uint64> wyWaitDropped{};
	// OE397: S1(b) opt-in GX2DrawDone attribution (debug.andwellu.ddprof=1, default off).
	// All new counters are appended at the very end of performanceMonitor_t to keep prior offsets stable.
	std::atomic<uint32> wyDdCalls{};
	std::atomic<uint32> wyDdFullActive{};
	std::atomic<uint32> wyDdFullEmpty{};
	std::atomic<uint32> wyDdUnknown{};
	std::atomic<uint32> wyDdClassCp{};
	std::atomic<uint32> wyDdClassGpu{};
	std::atomic<uint32> wyDdClassOther{};
	std::atomic<uint64> wyDdPreTsc{};
	std::atomic<uint64> wyDdFlushTsc{};
	std::atomic<uint64> wyDdWaitTsc{};
	std::atomic<uint64> wyDdCatchTsc{};
	std::atomic<uint64> wyDdGpuFenceTsc{};
	std::atomic<uint64> wyDdRdTsc{};
	std::atomic<uint64> wyDdQTsc{};
	std::atomic<uint64> wyDdTailTsc{};
	// C1: per-slot command pool + diagnostic submit/reset/vertex counters (debug.andwellu.cmdpool / cmdstats, default off)
	std::atomic<uint32> c1SubTotal{};
	std::atomic<uint32> c1SubThr{};
	std::atomic<uint32> c1SubRb{};
	std::atomic<uint32> c1SubPresent{};
	std::atomic<uint32> c1SubPrePresent{};
	std::atomic<uint32> c1SubFlush{};
	std::atomic<uint32> c1SubIdle{};
	std::atomic<uint32> c1SubAcq{};
	std::atomic<uint64> c1SubCpuNs{};
	std::atomic<uint32> c1ResetCnt{};
	std::atomic<uint64> c1ResetCpuNs{};
	std::atomic<uint64> c1QueueCpuNs{};
	std::atomic<uint64> c1FenceWaitNs{};
	std::atomic<uint64> c1CpThrCpuTotalNs{};
	std::atomic<uint32> c1VbBindCalls{};
	std::atomic<uint32> c1VbBindings{};
	std::atomic<uint64> c1VbBindBytes{};
	std::atomic<uint32> c1AsmCalls{};
	std::atomic<uint32> c1DropCalls{};
	std::atomic<uint64> c1DropSnapScan{};
	std::atomic<uint64> c1DropRecScan{};
	std::atomic<uint32> c1TryRecCalls{};
	std::atomic<uint32> c1InvGpuCalls{};
	// C2: read-only hash-compare sample stats (debug.andwellu.cmdstats=1) + drop scan counters
	std::atomic<uint64> c2HashPages{};
	std::atomic<uint64> c2HashSame{};
	std::atomic<uint64> c2HashChanged{};
	std::atomic<uint64> c2HashBytes{};
	std::atomic<uint64> c2HashStreamPages{};
	std::atomic<uint64> c2HashStreamSame{};
	std::atomic<uint64> c2DropOverlapRecs{};
	std::atomic<uint64> c2DropIndirectChecks{};
	// VtxDirty: clean vertex command/binding fast path diagnostics (debug.andwellu.cmdstats=1)
	std::atomic<uint32> vtxFastCmdCand{};
	std::atomic<uint32> vtxFastCmdHits{};
	std::atomic<uint32> vtxFastCand{};
	std::atomic<uint32> vtxFastHits{};
	std::atomic<uint32> vtxFastTailMiss{};
	std::atomic<uint32> vtxFastRingReject{};
	std::atomic<uint32> vtxFastOwnerSpanReject{};
	std::atomic<uint64> vtxFastOwnerSpanRejectBytes{};
	std::atomic<uint32> vtxFastDrawFail{};
	std::atomic<uint32> vtxFastUnsafe{};
	std::atomic<uint64> vtxFastOwnerUnits{};
}performanceMonitor_t;

extern performanceMonitor_t performanceMonitor;
bool WyCmdPoolEnabled();  // C1: debug.andwellu.cmdpool=1 per-slot command pools (default off)
bool WyCmdStatsEnabled(); // C1: debug.andwellu.cmdstats=1 diagnostic counters (default off)
bool WyC2Enabled(); // C2: debug.andwellu.c2=1 zero-semantic ring drop/vertex scratch optimization (default off until accepted)
bool WyC3AEnabled(); // C3a: default ON (opt-out via debug.andwellu.c3a=0) remove redundant pre-present submit
bool WyVtxDirtyEnabled(); // VtxDirty: debug.andwellu.vtxdirty=1 clean vertex command/binding fast path (default off, Android only, needs vtxlazyrec=1)
bool WyVtxDirtyDiagEnabled(); // VtxDirty diagnostics: debug.andwellu.vtxdirtydiag=1 extra memcmp proof on fast hits (default off)
void WyPerf_CpThreadCpuTick(); // C1: accumulate current CP thread CPU time into c1CpThrCpuTotalNs (cmdstats only)
bool WyPerf_WaitProfEnabled();
bool WyPerf_AttribSnapOffEnabled(); // OE396: S1(c) opt-in disable WyAttribSnapshot path (debug.andwellu.wysnapoff=1, default off)
// OE397: S1(b) opt-in read-only GX2DrawDone attribution (debug.andwellu.ddprof=1, default off)
bool WyPerf_DrawDoneProfEnabled();
uint32 WyPerf_DrawDoneProfOnEmit(uint64 entryTsc, uint64 emitTsc, uint32 caller, uint32 core);
void WyPerf_DrawDoneProfMarkFlushStart(uint32 seq, uint64 tsc);
void WyPerf_DrawDoneProfMarkFlushEnd(uint32 seq, uint64 tsc);
void WyPerf_DrawDoneProfMarkWaitStart(uint32 seq, uint64 tsc);
void WyPerf_DrawDoneProfFinish(uint32 seq, uint64 waitEndTsc, uint64 tsWait, uint64 eopTsc);
uint32 WyPerf_DrawDoneProfCpSyncBegin(uint32 rdPending, uint32 qPending);
void WyPerf_DrawDoneProfCpSyncEnd(uint32 cpSeq, uint64 rdTsc, uint64 qTsc);
// OE398: S1(a) opt-in same-frame correlation probe (debug.andwellu.framecorr=1, default off)
bool WyPerf_FrameCorrEnabled();
uint32 WyPerf_FrameCorrCurrentFrameId();
void WyPerf_FrameCorrOnSwapEntry(uint64 entryTsc);
void WyPerf_FrameCorrOnSwapExit(uint64 exitTsc);
void WyPerf_FrameCorrNoteWait(uint32 cat, uint64 startTsc, uint64 endTsc, uint32 core);
void WyPerf_FrameCorrOnVulkanSubmit(uint32 cmdBufIndex, uint64 tsc);
void WyPerf_FrameCorrOnGpuFinished(uint32 cmdBufIndex, uint64 startTick, uint64 endTick, double periodNs, uint64 observedTsc);
void WyPerf_FrameCorrNotePresentWait(uint32 targetPresentId, uint64 startTsc, uint64 endTsc, sint32 result);
void WyPerf_FrameCorrNotePresent(uint64 tsc, uint32 presentId);
void WyPerf_WaitProfRecordInterval(uint32 cat, uint64 startTsc, uint64 endTsc, uint32 core);
static constexpr uint64 kWyCpuNsInvalid = ~0ULL;
uint64 WyPerf_GetThreadCpuNs();
bool WyPerf_WallProfEnabled();
bool WyPerf_DrawProfEnabled();
bool WyPerf_VtxSnapFastEnabled();
bool WyPerf_VtxSnapDirectBindEnabled(); // OE382: opt-in, default off
bool WyPerf_VtxSnapGuardEnabled(); // OE385: opt-in publication old-key guard prototype (default off)
bool WyPerf_VtxSnapMirrorSkipEnabled();
bool WyPerf_VtxShadowSrcEnabled(); // B-1R: shadow-sourced rebuild copy (opt-in default off; debug.andwellu.vtxshadowsrc=1 enables; combo-only gain with bcring+full stack)
bool WyPerf_VtxShadowDiagEnabled(); // B-1 diag: sampled shadow/ring byte compare (debug.andwellu.vtxshadowdiag=1, default off)
bool WyPerf_VtxSnapMirrorUniEnabled(); // OE381k: opt-in pure-uniform stage direct mirror descriptor
bool WyPerf_CopySampleEnabled(); // OE381L: bounded per-frame copy sampling log
bool WyPerf_DepthWrSkipEnabled(); // OE381n: opt-in skip depth/stencil update mark for read-only draws
bool WyPerf_FastPassTimerEnabled(); // OE381q: opt-in fast-pass per-command timing (default off)
bool WyPerf_DrawFirstTimerEnabled(); // OE381r: opt-in draw_execute_first dcSubStage[0..4] timing (default off)
bool WySnapCmpDiagEnabled(); // OE381s: opt-in WyTryRecordedSnapshot memcmp diagnostics (default off)
bool WySnapRunCompareEnabled(); // OE381t: opt-in merged contiguous-page exact snapshot compare (default off)
bool WyPerf_VtxLazyRecEnabled(); // OE399 C1: recorded-snapshot replay page-write-watch fast validation (debug.andwellu.vtxlazyrec=1, default off)
bool WySnapScanDiagEnabled(); // OE389: opt-in read-only WyInvalidateGpuSnapshotWrites scan diagnostics (default off)
bool WyPerf_GpuPassDetailEnabled(); // OE386: opt-in f7a7e pass-detail breakdown (default off, needs gpuprobe=1)
void WyPerf_RecordGpuPassDetail(uint64 ns, const WyGpuPassMeta& meta);
bool WyPerf_Pass815ProfEnabled(); // OE394: opt-in f7a7e 8-15 draw joint grouping (needs gpuprobe=1 and passdetail=1)
// OE395: S2 B1 read-only shadow stats (debug.andwellu.b1shadow=1, requires gpuprobe=1 and passdetail=1)
bool WyPerf_B1ShadowEnabled();
void WyPerf_B1ShadowInit(uint32 cmdBufCount);
void WyPerf_B1ShadowResetCmdBuf(uint32 buf);
void WyPerf_B1ShadowClearRecord(uint32 buf, uint32 slot);
void WyPerf_B1ShadowMarkInPassDepthClear(uint32 buf, uint32 slot);
void WyPerf_B1ShadowNoteClear(uint64 baseTex, uint32 sliceIndex, uint32 mipIndex, uint8 kind, uint8 full);
void WyPerf_B1ShadowNoteGapDirty(uint8 reason);
void WyPerf_B1ShadowOnOverflow();
void WyPerf_B1ShadowNoteQueryFail(uint32 n);
void WyPerf_B1ShadowRecordPass(uint32 buf, uint32 slot, const WyB1PassRec& rec);
uint8 WyPerf_B1TextureViewRange(const LatteTextureView* view, uint32& lo, uint32& hi);
void WyPerf_B1ShadowNoteSampleView(uint32 buf, uint32 slot, const LatteTextureView* view);
void WyPerf_B1ShadowAnalyzeCmdBuf(uint32 buf, uint32 n, const uint64* nsArr);
void WyPerf_B1ShadowNoteFrame();
void WyPerf_B1ShadowPrintSecond(FILE* f, const char* tbuf);

// OE381v: per-FBO render-pass break attribution (opt-in, debug.andwellu.fbobreakprof=1)
bool WyPerf_FboBreakProfEnabled();
bool WyPerf_FboSwDiagEnabled(); // OE383e: opt-in FBO switch source->target diagnostic (default off)
// OE383e: compact FBO attachment descriptor used by the switch diagnostic (no Vulkan types).
struct WyFboSwAttach
{
	uint64_t baseTex;
	uint64_t imageObj; // underlying renderer image object, for color0 image/subresource identity
	uint32_t firstMip, numMip, firstSlice, numSlice;
	uint32_t format;
	uint32_t slot; // 0..7 color, 8 depth
};
struct WyFboSwDesc
{
	uint64_t fboFull;
	uint32_t fbo;
	uint32_t ext; // width<<16 | height
	uint32_t colorMask;
	uint32_t cf, df; // VkFormat values (low byte matches [N] fXXYY)
	uint32_t attachCount;
	WyFboSwAttach att[9];
};
void WyPerf_FboSwRecordSwitch(const WyFboSwDesc& src, const WyFboSwDesc& dst);
// OE383e phase-1 pass association for the narrow f7a7e->f7a00 path (diagnostic only).
struct WyFboSwDrawObs
{
	bool depthTest, depthWrite, stencil;
	bool sampledColor0, sampledTargetDepth;
	bool sampledSrcDepthVS, sampledSrcDepthGS, sampledSrcDepthPS;
	bool sampledSrcDepthAlias; // same source depth image/subresource ambiguity via alias/disjoint view
	bool shadowSrcDepth;       // effective pixel shadow snapshot is the source depth attachment
	bool shadowOther;          // effective pixel shadow is used for some other texture
	bool mirrorPS;             // mirror descriptor variant selected for pixel stage
	bool sampleUnknown;
};
void WyPerf_FboSwTopoPassBegin(uint64_t fboFull, bool isSrcLike);
void WyPerf_FboSwTopoPassEnd(uint64_t fboFull);
bool WyPerf_FboSwTopoNeedsDraw();
void WyPerf_FboSwTopoNoteDraw(uint64_t fboFull, const WyFboSwDrawObs& obs);
bool WyPerf_FboSwTopoGetSrcDepth(uint64_t& baseTex, uint64_t& imageObj, uint32_t& firstMip, uint32_t& numMip,
	uint32_t& firstSlice, uint32_t& numSlice, uint32_t& format);
void WyPerf_FboSwTopoInputBarrierTrigger(uint64_t baseTex, uint64_t imageObj, uint32_t stage /*0=VS,1=GS,2=PS*/);
bool WyPerf_FboSwTopoRunSourceDepthSelfTest();
void WyPerf_FboSwTopoPassDepthClear();
void WyPerf_FboSwTopoSyncBegin();
void WyPerf_FboSwTopoSyncEnd();
void WyPerf_FboSwTopoBarrierHit(bool loadSync);
bool WyPerf_Depth720DiagEnabled();
bool WyPerf_Depth720CopyEnabled(); // OE382 prototype: opt-in via debug.andwellu.depth720copy=1, default off
bool WyPerf_Depth720TrackEnabled(); // true when either diag or copy needs 720p depth write tracking
bool WyPerf_VtxWinDiagEnabled(); // OE381y: opt-in vertex window shadow diagnostics (default off)
bool WyPerf_VtxBaseDiagEnabled(); // OE383: opt-in vertex base-reuse shadow diagnostics (default off)
bool WyPerf_VtxMultiDiagEnabled(); // OE383f: opt-in multi-piece contiguous ring direct-bind shadow diagnostics (default off)
bool WyPerf_VtxAsmProfEnabled(); // OE384: opt-in read-only vertex assembler outcome buckets (default off)
bool WyPerf_ClrBreakProfEnabled(); // OE383: opt-in targeted color-only FBO clear-break counters (default off)
class LatteTexture;
class LatteTextureView;
// OE383b: diagnostic event categories for post-clear texture use ordering
enum WyClrProfEvent : uint8
{
	WYCLR_EV_SAMPLE = 0,
	WYCLR_EV_ATTACH = 1,
	WYCLR_EV_COPY_SRC = 2,
	WYCLR_EV_COPY_DST = 3,
	WYCLR_EV_UPLOAD = 4,
	WYCLR_EV_READBACK = 5,
	WYCLR_EV_DESTROY = 6,
	WYCLR_EV_SUBMIT = 7,
	WYCLR_EV_OTHER = 8,
	WYCLR_EV_COUNT = 9
};
uint32 WyPerf_ClrProfBeginCall(uint32 fbo, bool isDepth, bool isSelf, uint32 texPhys, uint32 texW, uint32 texH, uint32 texFmt, sint32 sliceIndex, sint32 mipIndex, uint8 aliasClass, uint32 rangeStart, uint32 rangeEnd);
void WyPerf_ClrProfEndCall(uint32 callId);
void WyPerf_ClrProfRecordBreak(uint32 fbo, bool isTarget, bool isClrReason, uint64 cmdBufId);
void WyPerf_ClrProfNoopDrawEnd(uint64 cmdBufId, uint8 wyReason);
uint32 WyPerf_ClrProfShadowFbo();
uint64 WyPerf_ClrProfShadowFboFull();
bool WyPerf_ClrProfShadowCapacityOk();
uint32 WyPerf_ClrProfShadowClearEnter(uint8 mode, uint32 fbo, uint32 texPhys, uint32 texW, uint32 texH, uint32 texFmt, sint32 slice, sint32 mip, uint8 aliasClass, uint32 rangeStart, uint32 rangeEnd);
void WyPerf_ClrProfShadowClearLeave(uint32 token);
void WyPerf_ClrProfOnFboDestroyed(uint64 fboFull);
void WyPerf_ClrProfSetPassRequestFbo(uint32 fbo);
void WyPerf_ClrProfPassBegin(uint32 fbo, uint64 fboFull, bool isTarget, uint64 cmdBufId);
void WyPerf_ClrProfOnDrawBegin(uint64 cmdBufId);
void WyPerf_ClrProfOnSubmit(uint64 cmdBufId);
void WyPerf_ClrProfTouchView(LatteTextureView* view, uint8 event, uint64 cmdBufId);
void WyPerf_ClrProfTouchTexture(LatteTexture* tex, sint32 sliceIndex, sint32 mipIndex, uint8 event, uint64 cmdBufId);
void WyPerf_ClrProfTouchTextureAll(LatteTexture* tex, uint8 event, uint64 cmdBufId);
void WyPerf_ClrProfNoteCmdId(uint64 cmdBufId);
// OE383i: opt-in A-copy shadow-pass feasibility diagnostic (debug.andwellu.cpyshadow=1, default off)
enum WyCopyShadowExtReason : uint8
{
	WyCopyShadowExtResource = 0,
	WyCopyShadowExtBarrier = 1,
	WyCopyShadowExtDestroy = 2
};
bool WyPerf_CopyShadowEnabled();
bool WyPerf_CopyShadowIsTargetA(const WyCopyBreakAttr* attr, bool targetPass);
bool WyPerf_CopyShadowIsTargetB(const WyCopyBreakAttr* attr, bool targetPass);
void WyPerf_CopyShadowBDeferredIssued();
void WyPerf_CopyShadowBDeferredSkipped();
bool WyPerf_CopyShadowBShadowOpenFor(uint64 fboFull);
void WyPerf_CopyShadowBGetShadowDepth(bool& touched, bool& sampled);
void WyPerf_CopyShadowBOnDrawDecision(uint64 fboFull, bool forcedSplit, bool unknown, bool relaxed,
	bool writesDepth, bool depthSampled, bool shadowBarrier);
void WyPerf_CopyShadowBOnPassRequest(uint64 fboFull);
void WyPerf_CopyShadowBSetActualNewPassDepth(bool touched, bool sampled);
void WyPerf_CopyShadowBSetupBarriersBegin();
void WyPerf_CopyShadowBSetupBarriersEnd();
void WyPerf_CopyShadowBOwnCopyBegin();
void WyPerf_CopyShadowBOwnCopyEnd();
void WyPerf_CopyShadowOnActualPassBegin(uint64 fboFull, uint64 cmdBufId);
void WyPerf_CopyShadowOnPassEnd(uint64 fboFull, uint8 wyReason, const WyCopyBreakAttr* attr, bool targetPass, uint64 cmdBufId,
	bool shadowDepthTouched = false, bool shadowDepthSampled = false);
void WyPerf_CopyShadowOnNoopPassEnd(uint8 wyReason, uint64 cmdBufId);
void WyPerf_CopyShadowSetPassRequestFbo(uint64 fboFull);
void WyPerf_CopyShadowTouchDrawView(LatteTextureView* view, uint64 cmdBufId, bool attachment = false);
void WyPerf_CopyShadowTouchExternalView(LatteTextureView* view, bool willContinue, uint8 wyReason, uint64 cmdBufId);
void WyPerf_CopyShadowTouchExternalTexture(LatteTexture* tex, sint32 slice, sint32 mip, bool willContinue, uint8 wyReason, uint64 cmdBufId);
void WyPerf_CopyShadowOnTextureDestroyed(LatteTexture* tex, uint64 cmdBufId);
void WyPerf_CopyShadowOnFboDestroyed(uint64 cmdBufId);
void WyPerf_CopyShadowOnBarrier(uint64 cmdBufId);
void WyPerf_CopyShadowOnSubmit(uint64 cmdBufId);
void WyPerf_CopyShadowOwnCopyBegin();
void WyPerf_CopyShadowOwnCopyEnd();
void WyPerf_CopyShadowDeferredIssued();
void WyPerf_CopyShadowDeferredSkipped();
void WyPerf_CopyShadowPrintAndResetInterval(FILE* f, const char* tbuf);
void WyPerf_RecordFboBreak(uint8 reason, const void* fbo, uint32 ext, uint32 fmt);
bool WyPerf_CopyAttrEnabled(); // OE383g: opt-in copy-break entry/resource attribution (default off)
// Filled in VulkanRendererCore.cpp (has CachedFBOVk/LatteTextureVk definitions); diagnostic only.
void WyFillCopyBreakImageAttr(uint8 entry, WyCopyBreakAttr& attr, const void* fbo, const void* srcTex,
	sint32 srcMip, sint32 srcSlice, sint32 srcX, sint32 srcY, const void* dstTex,
	sint32 dstMip, sint32 dstSlice, sint32 dstX, sint32 dstY, sint32 copyW, sint32 copyH, sint32 copyDepth);
void WyPerf_RecordFboCopyBreak(const void* fbo, const WyCopyBreakAttr* attr);
void WyPerf_AccountSurfaceCopy(uint32 kind, uint32 width, uint32 height);
void WyPerf_AccountSelfSnap(uint32 width, uint32 height);

// OE350b: RAII timer for HLE ops inside (nested) command buffers
struct WyHleTimer
{
	uint64 t0;
	uint32 idx;
	bool on;
	WyHleTimer(uint32 i) : t0(0), idx(i), on(WyPerf_StageTimingEnabled())
	{
		if (on)
			t0 = PPCTimer_getRawTsc();
	}
	~WyHleTimer()
	{
		if (on)
			performanceMonitor.wyHleNs[idx & 15] += PPCTimer_getRawTsc() - t0;
		performanceMonitor.wyHleN[idx & 15]++;
	}
};

void LattePerformanceMonitor_frameEnd();
void LattePerformanceMonitor_frameBegin();

// OE349o86: video decode delivery probe - writes [V] lines to fps_trace.txt.
// tag 1 = decoded output frame pulled from codec, tag 2 = frame delivered to guest,
// tag 3 = guest Execute with empty backlog (starved). Gaps between tag-2 lines
// reveal periods where the CG movie texture is not updating.
void FPSTrace_VideoEvent(uint32 tag, uint32 a, uint32 b, uint32 c);
// F16 P0: opt-in fps_trace.txt gate (debug.andwellu.fpstrace=1 / ANDWELLU_FPSTRACE=1, default off).
bool WyPerf_FPSTraceEnabled();
// F16 P0: tag-9 guest-sleep trace requires both master and debug.andwellu.fpstrace_sleep=1.
bool WyPerf_FPSTraceSleepEnabled();
void FPSTrace_SleepEvent(uint32 ticks, uint32 lr, uint32 threadPtr);
// F16 P0: bounded trace output for external trace producers (e.g. PPCCpuProf [C] lines).
void WyPerf_FPSTracePrintf(const char* fmt, ...);

#define beginPerfMonProfiling(__obj) if( THasProfiling ) __obj.beginMeasuring()
#define endPerfMonProfiling(__obj) if( THasProfiling ) __obj.endMeasuring()