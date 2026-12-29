#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

class LatteQueryObjectVk : public LatteQueryObject
{
	friend class VulkanRenderer;

	LatteQueryObjectVk(VulkanRenderer* rendererVk) : m_rendererVk(rendererVk) 
	{

	};

	bool getResult(uint64& numSamplesPassed) override;
	void begin() override;
	void end() override;
	void beginFragment();
	void endFragment();
	void handleFinishedFragments();

	uint32 acquireQueryIndex();
	void releaseQueryIndex(uint32 queryIndex);

private:
	struct queryFragment 
	{
		uint32 queryIndex;
		uint64 m_finishCommandBuffer;
		bool isFinished;
	};

	VulkanRenderer* m_rendererVk;
	//sint32 m_queryIndex;
	std::vector<queryFragment> list_queryFragments;
	bool m_vkQueryEnded{};
	bool m_hasActiveQuery{};
	bool m_hasActiveFragment{};
	bool m_activeInRenderPass{};
	bool m_resumeAfterEndRenderPass{};
	uint64 m_finishCommandBuffer;
	uint64 m_acccumulatedSum;
};

bool VulkanRenderer::WyQueryInPassEnabled()
{
	static const bool s_on = []() {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.qryinpass", p) > 0 && p[0] == '0')
			return false;
#endif
		return true;
	}();
	return s_on;
}

bool LatteQueryObjectVk::getResult(uint64& numSamplesPassed)
{
	if (!m_vkQueryEnded)
		return false;
	if (!m_rendererVk->HasCommandBufferFinished(m_finishCommandBuffer))
		return false;
	handleFinishedFragments();
	cemu_assert_debug(list_queryFragments.empty());
	numSamplesPassed = m_acccumulatedSum;
	//numSamplesPassed = m_rendererVk->m_occlusionQueries.ptrQueryResults[m_queryIndex];
	return true;
}

void LatteQueryObjectVk::beginFragment()
{
	const bool l_inPassOpt = VulkanRenderer::WyQueryInPassEnabled();
	handleFinishedFragments();
	if (l_inPassOpt && m_rendererVk->m_state.activeRenderpassFBO != nullptr &&
		m_rendererVk->m_occlusionQueries.wyPoolInitiallyReset &&
		!m_rendererVk->m_occlusionQueries.list_availableQueryIndices.empty())
	{
		uint32 newQueryIndex = acquireQueryIndex();
		queryFragment qf{};
		qf.queryIndex = newQueryIndex;
		qf.isFinished = false;
		qf.m_finishCommandBuffer = 0;
		list_queryFragments.emplace_back(qf);

		vkCmdBeginQuery(m_rendererVk->m_state.currentCommandBuffer, m_rendererVk->m_occlusionQueries.queryPool, newQueryIndex, VK_QUERY_CONTROL_PRECISE_BIT);
		if (G2B::Enabled())
		{
			char l_d[128];
			std::snprintf(l_d, sizeof(l_d), "pool=%llu index=%u bits=PRECISE inPass=1", (unsigned long long)(uintptr_t)m_rendererVk->m_occlusionQueries.queryPool, newQueryIndex);
			G2B::DirectCmd(m_rendererVk->GetCurrentCommandBufferId(), m_rendererVk->GetCurrentCommandBufferIndex(), "query_begin", l_d);
		}
		m_hasActiveFragment = true;
		m_activeInRenderPass = true;
		return;
	}

	m_rendererVk->draw_endRenderPass(WyFboBrkQuery); // OE381v
	if (l_inPassOpt)
		m_rendererVk->occlusionQuery_notifyAfterEndRenderPass();

	handleFinishedFragments();
	uint32 newQueryIndex = acquireQueryIndex();

	queryFragment qf{};
	qf.queryIndex = newQueryIndex;
	qf.isFinished = false;
	qf.m_finishCommandBuffer = 0;
	list_queryFragments.emplace_back(qf);

	vkCmdResetQueryPool(m_rendererVk->m_state.currentCommandBuffer, m_rendererVk->m_occlusionQueries.queryPool, newQueryIndex, 1);
	vkCmdBeginQuery(m_rendererVk->m_state.currentCommandBuffer, m_rendererVk->m_occlusionQueries.queryPool, newQueryIndex, VK_QUERY_CONTROL_PRECISE_BIT);
	if (G2B::Enabled())
	{
		char l_d[128];
		std::snprintf(l_d, sizeof(l_d), "pool=%llu index=%u bits=PRECISE", (unsigned long long)(uintptr_t)m_rendererVk->m_occlusionQueries.queryPool, newQueryIndex);
		G2B::DirectCmd(m_rendererVk->GetCurrentCommandBufferId(), m_rendererVk->GetCurrentCommandBufferIndex(), "query_begin", l_d);
	}
	// todo - we already synchronize with command buffers, should we also set wait bits?

	m_hasActiveFragment = true;
	m_activeInRenderPass = false;
}

void LatteQueryObjectVk::begin()
{
	m_vkQueryEnded = false;
	m_hasActiveQuery = true;
	beginFragment();
}

void LatteQueryObjectVk::endFragment()
{
	cemu_assert_debug(m_hasActiveFragment);
	uint32 queryIndex = list_queryFragments.back().queryIndex;
	if (m_activeInRenderPass && m_rendererVk->m_state.activeRenderpassFBO != nullptr)
	{
		vkCmdEndQuery(m_rendererVk->m_state.currentCommandBuffer, m_rendererVk->m_occlusionQueries.queryPool, queryIndex);
		m_rendererVk->m_occlusionQueries.list_pendingResultCopies.emplace_back((uint16)queryIndex);
		if (G2B::Enabled())
		{
			char l_d[160];
			std::snprintf(l_d, sizeof(l_d), "pool=%llu index=%u copyResult=0 deferred=1", (unsigned long long)(uintptr_t)m_rendererVk->m_occlusionQueries.queryPool, queryIndex);
			G2B::DirectCmd(m_rendererVk->GetCurrentCommandBufferId(), m_rendererVk->GetCurrentCommandBufferIndex(), "query_end_inpass", l_d);
		}
		list_queryFragments.back().m_finishCommandBuffer = m_rendererVk->GetCurrentCommandBufferId();
		list_queryFragments.back().isFinished = true;
		m_hasActiveFragment = false;
		m_activeInRenderPass = false;
		return;
	}

	m_rendererVk->draw_endRenderPass(WyFboBrkQuery); // OE381v

	vkCmdEndQuery(m_rendererVk->m_state.currentCommandBuffer, m_rendererVk->m_occlusionQueries.queryPool, queryIndex);

	vkCmdCopyQueryPoolResults(m_rendererVk->m_state.currentCommandBuffer, m_rendererVk->m_occlusionQueries.queryPool, queryIndex, 1, m_rendererVk->m_occlusionQueries.bufferQueryResults, queryIndex * sizeof(uint64), 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
	if (G2B::Enabled())
	{
		char l_d[160];
		std::snprintf(l_d, sizeof(l_d), "pool=%llu index=%u copyResult=1 waitBit=1", (unsigned long long)(uintptr_t)m_rendererVk->m_occlusionQueries.queryPool, queryIndex);
		G2B::DirectCmd(m_rendererVk->GetCurrentCommandBufferId(), m_rendererVk->GetCurrentCommandBufferIndex(), "query_end_copy", l_d);
	}
	list_queryFragments.back().m_finishCommandBuffer = m_rendererVk->GetCurrentCommandBufferId();
	list_queryFragments.back().isFinished = true;
	m_hasActiveFragment = false;
	m_activeInRenderPass = false;
}

void LatteQueryObjectVk::handleFinishedFragments()
{
	// remove finished fragments and add to m_acccumulatedSum
	while (!list_queryFragments.empty())
	{
		auto& it = list_queryFragments.front();
		if (!it.isFinished)
			break;
		if (!m_rendererVk->HasCommandBufferFinished(it.m_finishCommandBuffer))
			break;
		m_acccumulatedSum += m_rendererVk->m_occlusionQueries.ptrQueryResults[it.queryIndex];
		releaseQueryIndex(it.queryIndex);
		list_queryFragments.erase(list_queryFragments.begin());
	}
}

uint32 LatteQueryObjectVk::acquireQueryIndex()
{
	if (m_rendererVk->m_occlusionQueries.list_availableQueryIndices.empty())
	{
		cemuLog_log(LogType::Force, "Vulkan-Error: Exhausted query pool");
		assert_dbg();
	}
	uint32 queryIndex = m_rendererVk->m_occlusionQueries.list_availableQueryIndices.back();
	m_rendererVk->m_occlusionQueries.list_availableQueryIndices.pop_back();
	return queryIndex;
}

void LatteQueryObjectVk::releaseQueryIndex(uint32 queryIndex)
{
	if (VulkanRenderer::WyQueryInPassEnabled())
		m_rendererVk->m_occlusionQueries.list_pendingResetIndices.emplace_back((uint16)queryIndex);
	else
		m_rendererVk->m_occlusionQueries.list_availableQueryIndices.emplace_back((uint16)queryIndex);
}

void LatteQueryObjectVk::end()
{
	cemu_assert_debug(!list_queryFragments.empty());
	if(m_hasActiveFragment)
		endFragment();
	m_vkQueryEnded = true;
	m_hasActiveQuery = false;
	m_resumeAfterEndRenderPass = false;
	m_finishCommandBuffer = m_rendererVk->GetCurrentCommandBufferId();
	m_rendererVk->m_occlusionQueries.m_lastCommandBuffer = m_finishCommandBuffer;
	if (!VulkanRenderer::WyQueryInPassEnabled())
		m_rendererVk->RequestSubmitSoon(); // make sure the current command buffer gets submitted soon
	m_rendererVk->RequestSubmitOnIdle();
}

LatteQueryObject* VulkanRenderer::occlusionQuery_create()
{
	// create query pool if it doesn't already exist
	if(m_occlusionQueries.queryPool == VK_NULL_HANDLE)
	{ 
		VkQueryPoolCreateInfo queryPoolCreateInfo{};
		queryPoolCreateInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		queryPoolCreateInfo.flags = 0;
		queryPoolCreateInfo.queryType = VK_QUERY_TYPE_OCCLUSION;
		queryPoolCreateInfo.queryCount = OCCLUSION_QUERY_POOL_SIZE;
		queryPoolCreateInfo.pipelineStatistics = 0;
		auto r = vkCreateQueryPool(m_logicalDevice, &queryPoolCreateInfo, nullptr, &m_occlusionQueries.queryPool);
		if (r != VK_SUCCESS)
		{
			cemuLog_log(LogType::Force, "Vulkan-Error: Failed to create query pool with error {}", (sint32)r);
			return nullptr;
		}
		if (WyQueryInPassEnabled() && m_state.activeRenderpassFBO == nullptr && m_state.currentCommandBuffer)
		{
			vkCmdResetQueryPool(m_state.currentCommandBuffer, m_occlusionQueries.queryPool, 0, OCCLUSION_QUERY_POOL_SIZE);
			m_occlusionQueries.wyPoolInitiallyReset = true;
		}
	}
	LatteQueryObjectVk* queryObjVk = nullptr;
	if (m_occlusionQueries.list_cachedQueries.empty())
	{
		queryObjVk = new LatteQueryObjectVk(this);
	}
	else
	{
		queryObjVk = m_occlusionQueries.list_cachedQueries.front();
		m_occlusionQueries.list_cachedQueries.erase(m_occlusionQueries.list_cachedQueries.begin()+0);
	}
	queryObjVk->queryEnded = false;
	queryObjVk->queryEventStart = 0;
	queryObjVk->queryEventEnd = 0;
	queryObjVk->m_vkQueryEnded = false;
	queryObjVk->m_activeInRenderPass = false;
	queryObjVk->m_resumeAfterEndRenderPass = false;
	queryObjVk->m_acccumulatedSum = 0;
	cemu_assert_debug(queryObjVk->list_queryFragments.empty()); // query fragment list should always be cleared in _destroy()
	m_occlusionQueries.list_currentlyActiveQueries.emplace_back(queryObjVk);
	return queryObjVk;
}

void VulkanRenderer::occlusionQuery_destroy(LatteQueryObject* queryObj)
{
	LatteQueryObjectVk* queryObjVk = static_cast<LatteQueryObjectVk*>(queryObj);
	m_occlusionQueries.list_currentlyActiveQueries.erase(std::remove(m_occlusionQueries.list_currentlyActiveQueries.begin(), m_occlusionQueries.list_currentlyActiveQueries.end(), queryObj), m_occlusionQueries.list_currentlyActiveQueries.end());
	m_occlusionQueries.list_cachedQueries.emplace_back(queryObjVk);
	for (auto& it : queryObjVk->list_queryFragments)
		queryObjVk->releaseQueryIndex(it.queryIndex);
	queryObjVk->m_activeInRenderPass = false;
	queryObjVk->m_resumeAfterEndRenderPass = false;
	queryObjVk->list_queryFragments.clear();
}

void VulkanRenderer::occlusionQuery_flush()
{
	WaitCommandBufferFinished(m_occlusionQueries.m_lastCommandBuffer);
}

void VulkanRenderer::occlusionQuery_updateState()
{
	// check for finished command buffers here since query states are tied to buffers
	ProcessFinishedCommandBuffers();
}

void VulkanRenderer::occlusionQuery_notifyBeforeEndRenderPass()
{
	if (!WyQueryInPassEnabled() || m_occlusionQueries.list_currentlyActiveQueries.empty())
		return;
	for (auto& it : m_occlusionQueries.list_currentlyActiveQueries)
	{
		if (it->m_hasActiveFragment && it->m_activeInRenderPass)
		{
			it->endFragment();
			if (it->m_hasActiveQuery)
				it->m_resumeAfterEndRenderPass = true;
		}
	}
}

void VulkanRenderer::occlusionQuery_notifyAfterEndRenderPass()
{
	if (!WyQueryInPassEnabled() || m_occlusionQueries.queryPool == VK_NULL_HANDLE || !m_state.currentCommandBuffer)
		return;
	if (!m_occlusionQueries.wyPoolInitiallyReset)
	{
		vkCmdResetQueryPool(m_state.currentCommandBuffer, m_occlusionQueries.queryPool, 0, OCCLUSION_QUERY_POOL_SIZE);
		m_occlusionQueries.wyPoolInitiallyReset = true;
	}
	if (!m_occlusionQueries.list_pendingResultCopies.empty())
	{
		for (uint16 idx : m_occlusionQueries.list_pendingResultCopies)
		{
			vkCmdCopyQueryPoolResults(m_state.currentCommandBuffer, m_occlusionQueries.queryPool, idx, 1,
				m_occlusionQueries.bufferQueryResults, (VkDeviceSize)idx * sizeof(uint64), 8,
				VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
		}
		m_occlusionQueries.list_pendingResultCopies.clear();
	}
	if (!m_occlusionQueries.list_pendingResetIndices.empty())
	{
		for (uint16 idx : m_occlusionQueries.list_pendingResetIndices)
		{
			vkCmdResetQueryPool(m_state.currentCommandBuffer, m_occlusionQueries.queryPool, idx, 1);
			m_occlusionQueries.list_availableQueryIndices.emplace_back(idx);
		}
		m_occlusionQueries.list_pendingResetIndices.clear();
	}
	for (auto& it : m_occlusionQueries.list_currentlyActiveQueries)
	{
		if (it->m_resumeAfterEndRenderPass)
		{
			it->m_resumeAfterEndRenderPass = false;
			if (it->m_hasActiveQuery && !it->m_hasActiveFragment)
				it->beginFragment();
		}
	}
}

void VulkanRenderer::occlusionQuery_notifyEndCommandBuffer()
{
	for (auto& it : m_occlusionQueries.list_currentlyActiveQueries)
		if(it->m_hasActiveQuery && it->m_hasActiveFragment)
			it->endFragment();
	occlusionQuery_notifyAfterEndRenderPass();
}

void VulkanRenderer::occlusionQuery_notifyBeginCommandBuffer()
{
	for (auto& it : m_occlusionQueries.list_currentlyActiveQueries)
		if (it->m_hasActiveQuery)
			it->beginFragment();
}
