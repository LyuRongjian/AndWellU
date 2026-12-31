#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"

#define LOG_READBACK_TIME

struct LatteTextureReadbackQueueEntry
{
	HRTick initiateTime;
	uint32 lastUpdateDrawcallIndex;
	LatteTextureView* textureView;
};

std::vector<LatteTextureReadbackQueueEntry> sTextureScheduledReadbacks; // readbacks that have been queued but the actual transfer has not yet been started
std::queue<LatteTextureReadbackInfo*> sTextureActiveReadbackQueue; // readbacks in flight

// OE360: 回读来源归因，按 (physAddr, 宽, 高, 格式) 聚合，最多记录 12 个来源
static void wyRbTrackSource(MPTR phys, uint32 w, uint32 h, uint32 fmt, uint32 origin, uint32 bytes, bool isDone)
{
	performanceMonitor_t::WyRbSrc* top = performanceMonitor.wyRbTop;
	for (uint32 i = 0; i < performanceMonitor.wyRbTopN; ++i)
	{
		if (top[i].phys == phys && top[i].w == (uint16)w && top[i].h == (uint16)h && top[i].fmt == (uint8)fmt)
		{
			if (isDone)
				top[i].done++;
			else
			{
				top[i].cnt++;
				top[i].bytes += bytes;
				top[i].origin = (uint8)origin;
			}
			return;
		}
	}
	if (isDone || performanceMonitor.wyRbTopN >= 12)
		return;
	auto& e = top[performanceMonitor.wyRbTopN++];
	e.phys = phys; e.w = (uint16)w; e.h = (uint16)h; e.fmt = (uint8)fmt; e.origin = (uint8)origin;
	e.cnt = 1; e.done = 0; e.bytes = bytes;
}

LatteTextureReadbackCreateResult LatteTextureReadback_StartTransfer(LatteTextureView* textureView)
{
	cemuLog_log(LogType::TextureReadback, "[TextureReadback-Start] PhysAddr {:08x} Res {}x{} Fmt {} Slice {} Mip {}", textureView->baseTexture->physAddress, textureView->baseTexture->width, textureView->baseTexture->height, textureView->baseTexture->format, textureView->firstSlice, textureView->firstMip);
	HRTick currentTick = HighResolutionTimer().now().getTick();
	// create info entry and store in ordered linked list
	LatteTextureReadbackCreateResult createResult = LatteTextureReadbackCreateResult::Unsupported;
	LatteTextureReadbackInfo* readbackInfo = g_renderer->texture_createReadback(textureView, createResult);
	if (!readbackInfo)
	{
		performanceMonitor.wyRbFail++; // OE360
		return createResult == LatteTextureReadbackCreateResult::Success ? LatteTextureReadbackCreateResult::Unsupported : createResult;
	}
	performanceMonitor.wyRbStart++; // OE360
	readbackInfo->wyFrameCounter = LatteGPUState.frameCounter;
	sTextureActiveReadbackQueue.push(readbackInfo);
	readbackInfo->StartTransfer();
	readbackInfo->transferStartTime = currentTick;
	return LatteTextureReadbackCreateResult::Success;
}

/*
 * Checks for queued transfers and starts them if at least five drawcalls have passed since the last write
 * Called after a draw sequence is completed
 * Returns true if at least one transfer was started
 */
bool LatteTextureReadback_Update(bool forceStart)
{
	bool hasStartedTransfer = false;
	for (size_t i = 0; i < sTextureScheduledReadbacks.size(); i++)
	{
		LatteTextureReadbackQueueEntry& entry = sTextureScheduledReadbacks[i];
		uint32 numElapsedDrawcalls = LatteGPUState.drawCallCounter - entry.lastUpdateDrawcallIndex;
		if (forceStart || numElapsedDrawcalls >= 5)
		{
#ifdef LOG_READBACK_TIME
			double elapsedSecondsSinceInitiate = HighResolutionTimer::getTimeDiff(entry.initiateTime, HighResolutionTimer().now().getTick());
			cemuLog_log(LogType::TextureReadback, "[TextureReadback-Update] Starting transfer for {:08x} after {} elapsed drawcalls. Time since initiate: {:.4} Force-start: {}", entry.textureView->baseTexture->physAddress, numElapsedDrawcalls, elapsedSecondsSinceInitiate, forceStart?"yes":"no");
#endif
			const LatteTextureReadbackCreateResult createResult = LatteTextureReadback_StartTransfer(entry.textureView);
			if (createResult == LatteTextureReadbackCreateResult::Success)
			{
				// remove element
				vectorRemoveByIndex(sTextureScheduledReadbacks, i);
				i--;
				hasStartedTransfer = true;
			}
			else if (createResult == LatteTextureReadbackCreateResult::Busy)
			{
				// Ring temporarily full: keep the scheduled readback instead of silently dropping it.
				// Back off a few drawcalls before retrying so this does not spin on the failure path.
				entry.lastUpdateDrawcallIndex = LatteGPUState.drawCallCounter;
				performanceMonitor.wyRbBusyRetry++;
			}
			else
			{
				// Permanent failure (unsupported/oversized format): drop as before.
				LatteTexture* l_base = entry.textureView ? entry.textureView->baseTexture : nullptr;
				vectorRemoveByIndex(sTextureScheduledReadbacks, i);
				i--;
				if (l_base)
					l_base->wyReadbackPending = false;
			}
		}
	}
	return hasStartedTransfer;
}

/*
 * Called when a texture is deleted
 */
void LatteTextureReadback_NotifyTextureDeletion(LatteTexture* texture)
{
	// delete from queue
	for (size_t i = 0; i < sTextureScheduledReadbacks.size(); i++)
	{
		LatteTextureReadbackQueueEntry& entry = sTextureScheduledReadbacks[i];
		if (entry.textureView->baseTexture == texture)
		{
			vectorRemoveByIndex(sTextureScheduledReadbacks, i);
			break;
		}
	}
	texture->wyReadbackPending = false;
}

void LatteTextureReadback_Initate(LatteTextureView* textureView, uint32 origin)
{
	// OE360 实验：PIKMIN 3 每帧回读一张 768x768 RGBA8 线性 RT（位于 0x122CB000），
	// 随后 SYNC_ASYNC_OPERATIONS 又会 ForceFinish 整段等待（[F] async ~11-22ms/帧）。
	// 先临时跳过它，验证画面是否依赖这份 RAM 内容，同时看 fps 收益。
	{
		LatteTexture* bt = textureView->baseTexture;
		if (bt->physAddress == 0x122CB000 && bt->width == 768 && bt->height == 768 &&
			bt->format == Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM && bt->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED)
		{
			performanceMonitor.wyRbSkipTest++;
			return;
		}
	}
	// currently we don't support readback for resized textures
	if (textureView->baseTexture->overwriteInfo.hasResolutionOverwrite)
	{
		cemuLog_log(LogType::Force, "Texture readback is not supported for textures with modified resolution. Texture: {:08x} {}x{}", textureView->baseTexture->physAddress, textureView->baseTexture->width, textureView->baseTexture->height);
		performanceMonitor.wyRbSkipRes++; // OE360
		return;
	}
	// check if texture isn't already queued for transfer
	for (size_t i = 0; i < sTextureScheduledReadbacks.size(); i++)
	{
		LatteTextureReadbackQueueEntry& entry = sTextureScheduledReadbacks[i];
		if (entry.textureView == textureView)
		{
			entry.lastUpdateDrawcallIndex = LatteGPUState.drawCallCounter;
			performanceMonitor.wyRbRequeue++; // OE360
			return;
		}
	}
	// queue
	LatteTextureReadbackQueueEntry queueEntry;
	queueEntry.initiateTime = HighResolutionTimer().now().getTick();
	queueEntry.textureView = textureView;
	queueEntry.lastUpdateDrawcallIndex = LatteGPUState.drawCallCounter;
	sTextureScheduledReadbacks.emplace_back(queueEntry);
	textureView->baseTexture->wyReadbackPending = true;
	// OE360: attribution
	{
		LatteTexture* bt = textureView->baseTexture;
		const uint32 bpp = Latte::GetFormatBits(bt->format) / 8;
		const uint32 bytes = bt->GetMipWidth(textureView->firstMip) * bt->GetMipHeight(textureView->firstMip) * bpp;
		performanceMonitor.wyRbInit++;
		performanceMonitor.wyRbOrig[origin & 3]++;
		wyRbTrackSource(bt->physAddress, bt->width, bt->height, (uint32)bt->format, origin, bytes, false);
	}
}

uint32 LatteTextureReadback_GetPendingCount()
{
	return (uint32)(sTextureScheduledReadbacks.size() + sTextureActiveReadbackQueue.size());
}

void LatteTextureReadback_UpdateFinishedTransfers(bool forceFinish, uint64 maxForceFrame)
{
	performanceMonitor.gpuTime_waitForAsync.beginMeasuring();
	const bool pipelined = forceFinish && (maxForceFrame < UINT64_MAX);
	bool startedAny = false;
	for (;;)
	{
		if (forceFinish)
		{
			// start any delayed transfers
			if (LatteTextureReadback_Update(true))
				startedAny = true;
		}
		const bool hadActiveBeforeDrain = !sTextureActiveReadbackQueue.empty();
		// If scheduled readbacks could not start because the readback ring was full,
		// force-drain at least the oldest active entry so we never starve the ring.
		bool mustFreeRingSlot = forceFinish && !sTextureScheduledReadbacks.empty();
		while (!sTextureActiveReadbackQueue.empty())
		{
		LatteTextureReadbackInfo* readbackInfo = sTextureActiveReadbackQueue.front();
		const bool shouldForce = forceFinish && (mustFreeRingSlot || readbackInfo->wyFrameCounter <= maxForceFrame);
		if (shouldForce)
		{
			if (!readbackInfo->IsFinished())
			{
				readbackInfo->waitStartTime = HighResolutionTimer().now().getTick();
#ifdef LOG_READBACK_TIME
				if (cemuLog_isLoggingEnabled(LogType::TextureReadback))
				{
					double elapsedSecondsTransfer = HighResolutionTimer::getTimeDiff(readbackInfo->transferStartTime, HighResolutionTimer().now().getTick());
					cemuLog_log(LogType::TextureReadback, "[Texture-Readback] Force-finish: {:08x} Res {:}/{:} TM {:} FMT {:04x} Transfer time so far: {:.4}ms", readbackInfo->hostTextureCopy.physAddress, readbackInfo->hostTextureCopy.width, readbackInfo->hostTextureCopy.height, readbackInfo->hostTextureCopy.tileMode, (uint32)readbackInfo->hostTextureCopy.format, elapsedSecondsTransfer * 1000.0);
				}
#endif
				readbackInfo->forceFinish = true;
				readbackInfo->ForceFinish();
				// rerun logic since ->ForceFinish() can recurively call this function and thus modify the queue
				continue;
			}
			mustFreeRingSlot = false;
		}
		else
		{
			if (!readbackInfo->IsFinished())
				break;
			readbackInfo->waitStartTime = HighResolutionTimer().now().getTick();
		}
		// performance testing
#ifdef LOG_READBACK_TIME
		if (cemuLog_isLoggingEnabled(LogType::TextureReadback))
		{
			HRTick currentTick = HighResolutionTimer().now().getTick();
			double elapsedSecondsTransfer = HighResolutionTimer::getTimeDiff(readbackInfo->transferStartTime, currentTick);
			double elapsedSecondsWaiting = HighResolutionTimer::getTimeDiff(readbackInfo->waitStartTime, currentTick);
			cemuLog_log(LogType::TextureReadback, "[Texture-Readback] {:08x} Res {}/{} TM {} FMT {:04x} ReadbackLatency: {:6.3}ms WaitTime: {:6.3}ms ForcedWait {}", readbackInfo->hostTextureCopy.physAddress, readbackInfo->hostTextureCopy.width, readbackInfo->hostTextureCopy.height, readbackInfo->hostTextureCopy.tileMode, (uint32)readbackInfo->hostTextureCopy.format, elapsedSecondsTransfer * 1000.0, elapsedSecondsWaiting * 1000.0, readbackInfo->forceFinish ? "yes" : "no");
		}
#endif
		uint8* pixelData = readbackInfo->GetData();
		LatteTextureLoader_writeReadbackTextureToMemory(&readbackInfo->hostTextureCopy, readbackInfo->m_firstSlice, readbackInfo->m_firstMip, pixelData, readbackInfo->m_rowPitch);
		// OE360: attribution
		{
			const uint32 doneBytes = readbackInfo->m_rowPitch * readbackInfo->hostTextureCopy.height;
			performanceMonitor.wyRbDone++;
			if (readbackInfo->forceFinish)
				performanceMonitor.wyRbForce++;
			performanceMonitor.wyRbDoneBytes += doneBytes;
			wyRbTrackSource(readbackInfo->hostTextureCopy.physAddress, readbackInfo->hostTextureCopy.width, readbackInfo->hostTextureCopy.height, (uint32)readbackInfo->hostTextureCopy.format, 0, doneBytes, true);
		}
		readbackInfo->ReleaseData();
		// get the original texture if it still exists and invalidate the current data hash
		LatteTextureView* origTexView = LatteTextureViewLookupCache::lookupSlice(readbackInfo->hostTextureCopy.physAddress, readbackInfo->hostTextureCopy.width, readbackInfo->hostTextureCopy.height, readbackInfo->hostTextureCopy.pitch, 0, 0, readbackInfo->hostTextureCopy.format);
		if (origTexView)
		{
			origTexView->baseTexture->wyReadbackPending = false;
			LatteTC_ResetTextureChangeTracker(origTexView->baseTexture, true);
		}
		delete readbackInfo;
		// remove from queue
		cemu_assert_debug(!sTextureActiveReadbackQueue.empty());
		cemu_assert_debug(readbackInfo == sTextureActiveReadbackQueue.front());
		sTextureActiveReadbackQueue.pop();
		}
		// Draining the active queue frees ring slots. If scheduled readbacks were deferred because
		// the ring was full, retry them now instead of returning with them still pending.
		if (!forceFinish || sTextureScheduledReadbacks.empty() || !hadActiveBeforeDrain)
			break;
	}
	if (pipelined && startedAny && g_renderer)
		g_renderer->Flush(false);
	performanceMonitor.gpuTime_waitForAsync.endMeasuring();
}

bool LatteTextureReadback_ReadbackToLinearBlocking(LatteTextureView* sourceView, uint8* dstPtr, uint32 dstWidth, uint32 dstHeight, uint32 dstPitch)
{
	LatteTextureReadbackCreateResult createResult = LatteTextureReadbackCreateResult::Unsupported;
	LatteTextureReadbackInfo* info = g_renderer->texture_createReadback(sourceView, createResult);
	if (!info && createResult == LatteTextureReadbackCreateResult::Busy)
	{
		// Drain completed readbacks to free ring slots, then retry once.
		LatteTextureReadback_UpdateFinishedTransfers(true);
		info = g_renderer->texture_createReadback(sourceView, createResult);
	}
	if (!info)
		return false;

	info->StartTransfer();
	info->ForceFinish();
	cemu_assert(info->IsFinished());

	uint8* data = info->GetData(); // returned pixel format should match Latte format
	if (!data)
	{
		info->ReleaseData();
		delete info;
		return false;
	}
	uint32 bpp = Latte::GetFormatBits(sourceView->baseTexture->format) / 8;
	uint32 srcRowBytes = info->m_rowPitch;
	if (Latte::IsCompressedFormat(sourceView->baseTexture->format))
	{
		dstWidth = (dstWidth + 3) / 4;
		dstHeight = (dstHeight + 3) / 4;
	}
	const bool l_scaled = sourceView->baseTexture->overwriteInfo.hasResolutionOverwrite &&
		!Latte::IsCompressedFormat(sourceView->baseTexture->format);
	if (l_scaled)
	{
		// GPU image is rendered at the host resolution; resample back to the guest destination extent.
		if (info->m_readbackWidth == 0 || info->m_readbackHeight == 0 || info->m_readbackBytesPerTexel == 0 ||
			dstWidth == 0 || dstHeight == 0 || bpp == 0 || info->m_readbackBytesPerTexel != bpp)
		{
			info->ReleaseData();
			delete info;
			return false;
		}
		// The source image is the full guest texture rendered at host resolution. If the caller reads
		// only a sub-rectangle (dstWidth/dstHeight smaller than the guest mip), restrict sampling to
		// the corresponding proportional host sub-rectangle instead of stretching the full image.
		const uint32 guestWidth = std::max<uint32>(sourceView->baseTexture->GetMipWidth(info->m_firstMip), 1);
		const uint32 guestHeight = std::max<uint32>(sourceView->baseTexture->GetMipHeight(info->m_firstMip), 1);
		for (uint32 y = 0; y < dstHeight; y++)
		{
			const uint32 sy = std::min<uint32>(info->m_readbackHeight - 1, (uint32)((((uint64)y * 2ull + 1ull) * (uint64)info->m_readbackHeight) / ((uint64)guestHeight * 2ull)));
			const uint8* srcRow = data + (size_t)sy * srcRowBytes;
			uint8* dstRow = dstPtr + (size_t)y * dstPitch * bpp;
			for (uint32 x = 0; x < dstWidth; x++)
			{
				const uint32 sx = std::min<uint32>(info->m_readbackWidth - 1, (uint32)((((uint64)x * 2ull + 1ull) * (uint64)info->m_readbackWidth) / ((uint64)guestWidth * 2ull)));
				memcpy(dstRow + (size_t)x * bpp, srcRow + (size_t)sx * bpp, bpp);
			}
		}
	}
	else
	{
		uint32 dstRowBytes = dstWidth * bpp;
		for (uint32 y = 0; y < dstHeight; y++)
			memcpy(dstPtr + y * dstPitch * bpp, data + y * srcRowBytes, dstRowBytes);
	}

	info->ReleaseData();
	delete info;
	// OE360: attribution
	performanceMonitor.wyRbBlk++;
	performanceMonitor.wyRbBlkBytes += (uint64)dstPitch * dstHeight * bpp;
	return true;
}

uint32 LatteTextureReadbackInfo::GetReadbackRowPitch(LatteTextureView* textureView, uint32 rowAlignment)
{
	uint32 width = textureView->baseTexture->GetMipWidth(textureView->firstMip);
	if (Latte::IsCompressedFormat(textureView->format))
		width = (width + 3) / 4;
	uint32 rowPitch = width * (Latte::GetFormatBits(textureView->format) / 8);
	return (rowPitch + rowAlignment - 1) & ~(rowAlignment - 1);
}

uint32 LatteTextureReadbackInfo::GetReadbackImageSize(LatteTextureView* textureView, uint32 rowPitch)
{
	uint32 height = textureView->baseTexture->GetMipHeight(textureView->firstMip);
	if (Latte::IsCompressedFormat(textureView->format))
		height = (height + 3) / 4;
	return height * rowPitch;
}
