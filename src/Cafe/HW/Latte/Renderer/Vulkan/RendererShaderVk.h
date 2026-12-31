#pragma once

#include "Cafe/HW/Latte/Renderer/RendererShader.h"
#include "util/helpers/ConcurrentQueue.h"

#include <vulkan/vulkan_core.h>
#include "util/helpers/Semaphore.h"
#include <memory>
#include "util/helpers/fspinlock.h"

struct WySpirvPosProgram;

// OE405 scheme B (default off): isolated SPIR-V B1/B2 experiment flags and cache salt
bool WySpvB1Enabled();
bool WySpvB2Enabled();
uint64 WySpvCacheFlagSalt();
bool WyCompileGlslToSpirv(bool isFrag, const char* glsl, std::vector<uint32>& outSpv);

class RendererShaderVk : public RendererShader
{
	friend class VulkanRenderer;
	friend class _ShaderVkThreadPool;

	enum class COMPILATION_STATE : uint32
	{
		NONE,
		QUEUED,
		COMPILING,
		DONE
	};

public:
	static void ShaderCacheLoading_begin(uint64 cacheTitleId);
    static void ShaderCacheLoading_end();
    static void ShaderCacheLoading_Close();

	RendererShaderVk(ShaderType type, uint64 baseHash, uint64 auxHash, bool isGameShader, bool isGfxPackShader, const std::string& glslCode);
	virtual ~RendererShaderVk();

	static void Init();
	static void Shutdown();

	VkShaderModule& GetShaderModule() { return m_shader_module; }
	// OE340 R7 pipefail dump: SPIR-V words retained only while the pipefaildumpfile
	// marker is present (probed once in Init); empty otherwise, zero cost by default.
	const std::vector<uint32>& GetSpirvDump() const { return m_spirvDump; }
	static bool IsSpirvDumpEnabled() { return s_spirvDumpEnabled; }
	bool IsPureColorOutputOnly() const { return m_isPureColorOutputOnly; }
	bool HasNoMemorySideEffects() const { return m_hasNoMemSideEffects; }
	uint32 GetFragFullWriteMask() const { return m_fragFullWriteMask; }
	const WySpirvPosProgram* GetPosProgram() const { return m_posProgram.get(); }
	const std::vector<uint32>& GetWySubpassSpv() const { return m_wySubpassSpv; }
	const char* GetDepthOnlyRejectReason() const { return m_depthOnlyRejectReason; }
	uint32 GetDepthOnlyRejectDetail() const { return m_depthOnlyRejectDetail; }

	static inline FSpinlock s_dependencyLock;

	void TrackDependency(class PipelineInfo* p)
	{
		s_dependencyLock.lock();
		list_pipelineInfo.emplace_back(p);
		s_dependencyLock.unlock();
	}

	void RemoveDependency(class PipelineInfo* p)
	{
		s_dependencyLock.lock();
		vectorRemoveByValue(list_pipelineInfo, p);
		s_dependencyLock.unlock();
	}

	void PreponeCompilation(bool isRenderThread) override;
	bool IsCompiled() override;
	bool WaitForCompiled() override;

private:
	void CompileInternal(bool isRenderThread);

	void FinishCompilation();

	VkShaderModule m_shader_module = nullptr;
	bool m_isPureColorOutputOnly = false;
	bool m_hasNoMemSideEffects = false;
	uint32 m_fragFullWriteMask = 0;
	std::unique_ptr<WySpirvPosProgram> m_posProgram;
	std::vector<uint32> m_wySubpassSpv;
	std::vector<uint32> m_spirvDump;
	static inline bool s_spirvDumpEnabled = false;
	const char* m_depthOnlyRejectReason = "unchecked";
	uint32 m_depthOnlyRejectDetail = 0;

	StateSemaphore<COMPILATION_STATE> m_compilationState{ COMPILATION_STATE::NONE };

	std::string m_glslCode;

	void CreateVkShaderModule(std::span<uint32> spirvBuffer);

	// pipeline infos
	std::vector<class PipelineInfo*> list_pipelineInfo;
};
