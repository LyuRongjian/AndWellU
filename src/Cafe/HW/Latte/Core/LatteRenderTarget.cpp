#include "Cafe/HW/Latte/ISA/RegDefines.h"
#include <cstdio>

#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteDraw.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LatteOverlay.h"
#include "Cafe/HW/Latte/Core/LatteBufferCache.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Latte/Core/WyRenderScaleDiag.h"
#include "Cafe/HW/Latte/Core/LatteCachedFBO.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/G2BEventLog.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyDrcSkip.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "util/highresolutiontimer/HighResolutionTimer.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "HW/Latte/Renderer/RendererCore.h"
#include "config/ActiveSettings.h"
#include "WindowSystem.h"
#include "Cafe/OS/libs/erreula/erreula.h"
#include "input/InputManager.h"
#include "Cafe/OS/libs/swkbd/swkbd.h"

uint32 prevScissorX = 0;
uint32 prevScissorY = 0;
uint32 prevScissorWidth = 0;
uint32 prevScissorHeight = 0;

bool hasValidFramebufferAttached = false;

static std::atomic<uint32> s_lastTVColorPhys{0};

void LatteRenderTarget_setLastTVColorPhys(uint32 phys)
{
	static std::atomic<uint32> s_log{0};
	uint32 n = s_log.fetch_add(1);
	if (n < 20 || (n % 1000) == 0)
		cemuLog_log(LogType::Force, "SetLastTVColor#{} phys={:08x}", n, phys);
	s_lastTVColorPhys.store(phys);
}

uint32 LatteRenderTarget_getLastTVColorPhys()
{
	return s_lastTVColorPhys.load();
}

struct LatteMRTQuad
{
	sint32 width;
	sint32 height;
};

struct
{
	LatteMRTQuad currentRenderSize;
	LatteMRTQuad currentEffectiveSize;
	struct
	{
		sint32 width;
		sint32 height;
	}currentGuestViewport;
	bool renderTargetIsResized;
	// tracking
	sint32 rtUpdateListCount;
	LatteTextureView* rtUpdateList[64];
}sLatteRenderTargetState;

struct
{
	struct
	{
		LatteTextureView* view{};
	}colorBuffer[8];
	struct
	{
		LatteTextureView* view{};
		bool hasStencil{false};
	}depthBuffer;
}sLatteCurrentRendertargets{};

LatteCachedFBO::LatteCachedFBO(uint64 key) : key(key)
{
	for (sint32 i = 0; i < 8; i++)
	{
		LatteTextureView* colorTexView = sLatteCurrentRendertargets.colorBuffer[i].view;
		colorBuffer[i].texture = colorTexView;
		if (colorTexView)
		{
			vectorAppendUnique(colorTexView->list_associatedFbo, this);
			m_referencedTextures.emplace_back(colorTexView->baseTexture);
		}
	}

	if (sLatteCurrentRendertargets.depthBuffer.view)
	{
		LatteTextureView* depthTexView = sLatteCurrentRendertargets.depthBuffer.view;
		depthBuffer.texture = depthTexView;
		depthBuffer.hasStencil = sLatteCurrentRendertargets.depthBuffer.hasStencil;
		if (depthTexView)
		{
			vectorAppendUnique(depthTexView->list_associatedFbo, this);
			m_referencedTextures.emplace_back(depthTexView->baseTexture);
		}
	}

	calculateEffectiveRenderAreaSize();
}

static LatteCachedFBO* s_lastAppliedFbo = nullptr;
static uint64 s_lastAppliedFboKey = 0;
static LatteTextureView* s_lastAppliedFboLookupView = nullptr;

void LatteMRT::NotifyTextureDeletion(LatteTexture* texture)
{
	for (sint32 i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; i++)
	{
		if (sLatteCurrentRendertargets.colorBuffer[i].view && sLatteCurrentRendertargets.colorBuffer[i].view->baseTexture == texture)
		{
			sLatteCurrentRendertargets.colorBuffer[i].view = nullptr;
		}
	}
	if (sLatteCurrentRendertargets.depthBuffer.view && sLatteCurrentRendertargets.depthBuffer.view->baseTexture == texture)
	{
		sLatteCurrentRendertargets.depthBuffer.view = nullptr;
		sLatteCurrentRendertargets.depthBuffer.hasStencil = false;
	}
	// Drop the fast-path FBO cache if it references the texture being destroyed;
	// otherwise a later BindColorBufferOnly fast path could reuse a freed FBO/view.
	if (s_lastAppliedFbo)
	{
		bool l_usesTexture = false;
		for (sint32 i = 0; i < 8 && !l_usesTexture; i++)
		{
			LatteTextureView* v = s_lastAppliedFbo->colorBuffer[i].texture;
			if (v && v->baseTexture == texture)
				l_usesTexture = true;
		}
		LatteTextureView* dv = s_lastAppliedFbo->depthBuffer.texture;
		if (dv && dv->baseTexture == texture)
			l_usesTexture = true;
		if (l_usesTexture)
		{
			s_lastAppliedFbo = nullptr;
			s_lastAppliedFboKey = 0;
			s_lastAppliedFboLookupView = nullptr;
		}
	}
}

LatteCachedFBO* LatteMRT::CreateCachedFBO(uint64 key)
{
	return g_renderer->rendertarget_createCachedFBO(key);
}

void LatteMRT::DeleteCachedFBO(LatteCachedFBO* cfbo)
{
	if (s_lastAppliedFbo == cfbo)
	{
		s_lastAppliedFbo = nullptr;
		s_lastAppliedFboKey = 0;
		s_lastAppliedFboLookupView = nullptr;
	}
	// color textures
	for (sint32 i = 0; i < 8; i++)
	{
		if (cfbo->colorBuffer[i].texture == NULL)
			continue;
		cfbo->colorBuffer[i].texture->list_fboLookup.erase(std::remove(cfbo->colorBuffer[i].texture->list_fboLookup.begin(), cfbo->colorBuffer[i].texture->list_fboLookup.end(), cfbo), cfbo->colorBuffer[i].texture->list_fboLookup.end());
		cfbo->colorBuffer[i].texture->list_associatedFbo.erase(std::remove(cfbo->colorBuffer[i].texture->list_associatedFbo.begin(), cfbo->colorBuffer[i].texture->list_associatedFbo.end(), cfbo), cfbo->colorBuffer[i].texture->list_associatedFbo.end());
	}
	// depth texture
	if (cfbo->depthBuffer.texture)
	{
		cfbo->depthBuffer.texture->list_fboLookup.erase(std::remove(cfbo->depthBuffer.texture->list_fboLookup.begin(), cfbo->depthBuffer.texture->list_fboLookup.end(), cfbo), cfbo->depthBuffer.texture->list_fboLookup.end());
		cfbo->depthBuffer.texture->list_associatedFbo.erase(std::remove(cfbo->depthBuffer.texture->list_associatedFbo.begin(), cfbo->depthBuffer.texture->list_associatedFbo.end(), cfbo), cfbo->depthBuffer.texture->list_associatedFbo.end());
	}
	WyPerf_ClrProfOnFboDestroyed((uint64)(uintptr_t)cfbo);
		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnFboDestroyed(0);
	g_renderer->rendertarget_deleteCachedFBO(cfbo);
	delete cfbo;
}

LatteCachedFBO* g_emptyFBO = nullptr;

void LatteMRT::SetColorAttachment(uint32 index, LatteTextureView* view)
{
	sLatteCurrentRendertargets.colorBuffer[index].view = view;
}

void LatteMRT::SetDepthAndStencilAttachment(LatteTextureView* view, bool hasStencil)
{
	sLatteCurrentRendertargets.depthBuffer.view = view;
	sLatteCurrentRendertargets.depthBuffer.hasStencil = hasStencil;
}

LatteTextureView* LatteMRT::GetColorAttachment(uint32 index)
{
	cemu_assert_debug(index < 8);
	return sLatteCurrentRendertargets.colorBuffer[index].view;
}

LatteTextureView* LatteMRT::GetDepthAttachment()
{
	return sLatteCurrentRendertargets.depthBuffer.view;
}

void LatteMRT::ApplyCurrentState()
{
	uint64 key = 0;
	LatteTextureView* fboLookupView = NULL;
	for (sint32 i = 0; i < 8; i++)
	{
		LatteTextureView* colorView = sLatteCurrentRendertargets.colorBuffer[i].view;
		if (colorView)
		{
			key += ((uint64)colorView);
			key = std::rotl<uint64>(key, 5);
			fboLookupView = colorView;
		}
		key = std::rotl<uint64>(key, 7);
	}
	if (sLatteCurrentRendertargets.depthBuffer.view)
	{
		key += ((uint64)sLatteCurrentRendertargets.depthBuffer.view);
		key = std::rotl<uint64>(key, 5);
		key += (sLatteCurrentRendertargets.depthBuffer.hasStencil);
		if (fboLookupView == NULL)
		{
			fboLookupView = sLatteCurrentRendertargets.depthBuffer.view;
		}
	}
	// use fboLookupTexture to find cached FBO
	if (fboLookupView == nullptr)
	{
		if (!g_emptyFBO)
			g_emptyFBO = CreateCachedFBO(key);
		g_renderer->rendertarget_bindFramebufferObject(g_emptyFBO);
		return;
	}
	// G-2B Round 6: fast-hit last applied FBO before scanning list_fboLookup
	if (s_lastAppliedFbo && s_lastAppliedFboKey == key && s_lastAppliedFboLookupView == fboLookupView)
	{
		g_renderer->rendertarget_bindFramebufferObject(s_lastAppliedFbo);
		return;
	}
	// look for FBO
	for (auto& fbo : fboLookupView->list_fboLookup)
	{
		if (fbo->key == key)
		{
			// found matching FBO
			s_lastAppliedFbo = fbo;
			s_lastAppliedFboKey = key;
			s_lastAppliedFboLookupView = fboLookupView;
			g_renderer->rendertarget_bindFramebufferObject(fbo);
			return;
		}
	}
	// create new cached FBO
	LatteCachedFBO* cfbo = CreateCachedFBO(key);
	s_lastAppliedFbo = cfbo;
	s_lastAppliedFboKey = key;
	s_lastAppliedFboLookupView = fboLookupView;
	g_renderer->rendertarget_bindFramebufferObject(cfbo);
	fboLookupView->list_fboLookup.push_back(cfbo);
	// some extra checks to verify that looked up fbo matches active buffers
	cemu_assert_debug(cfbo->colorBuffer[0].texture == sLatteCurrentRendertargets.colorBuffer[0].view);
	cemu_assert_debug(cfbo->colorBuffer[1].texture == sLatteCurrentRendertargets.colorBuffer[1].view);
	cemu_assert_debug(cfbo->colorBuffer[2].texture == sLatteCurrentRendertargets.colorBuffer[2].view);
	cemu_assert_debug(cfbo->depthBuffer.texture == sLatteCurrentRendertargets.depthBuffer.view);
}

void LatteMRT::BindColorBufferOnly(LatteTextureView* view)
{
	cemu_assert_debug(!view->baseTexture->isDepth);
	SetColorAttachment(0, view);
	for (sint32 i = 1; i < 8; i++)
		SetColorAttachment(i, nullptr);
	SetDepthAndStencilAttachment(nullptr, false);
	ApplyCurrentState();
}

void LatteMRT::BindDepthBufferOnly(LatteTextureView* view)
{
	cemu_assert_debug(view->baseTexture->isDepth);
	for (sint32 i = 0; i < 8; i++)
		SetColorAttachment(i, nullptr);
	SetDepthAndStencilAttachment(view, view->baseTexture->hasStencil);
	ApplyCurrentState();
}

LatteTextureView* LatteMRT_CreateDepthBuffer(MPTR depthBufferPhysMem, uint32 width, uint32 height, uint32 pitch, Latte::E_HWTILEMODE tileMode, Latte::E_GX2SURFFMT format, uint32 swizzle, sint32 viewSlice)
{
	LatteTextureView* textureView = LatteTexture_CreateMapping(depthBufferPhysMem, MPTR_NULL, width, height, viewSlice+1, pitch, tileMode, swizzle, 0, 1, viewSlice, 1, format, viewSlice > 0 ? Latte::E_DIM::DIM_2D_ARRAY : Latte::E_DIM::DIM_2D, Latte::E_DIM::DIM_2D, true);
	LatteMRT::SetDepthAndStencilAttachment(textureView, textureView->baseTexture->hasStencil);
	return textureView;
}

sint32 _depthBufferSizeWarningCount = 0;

LatteTextureView* LatteMRT::GetColorAttachmentTexture(uint32 index, bool createNew, bool checkForTextureChanges)
{
	uint32* colorBufferRegBase = LatteGPUState.contextRegister+(mmCB_COLOR0_BASE + index);
	uint32 regColorBufferBase = colorBufferRegBase[mmCB_COLOR0_BASE - mmCB_COLOR0_BASE] & 0xFFFFFF00; // the low 8 bits are ignored? How to Survive seems to rely on this
	uint32 regColorSize = colorBufferRegBase[mmCB_COLOR0_SIZE - mmCB_COLOR0_BASE];
	uint32 regColorInfo = colorBufferRegBase[mmCB_COLOR0_INFO - mmCB_COLOR0_BASE];
	uint32 regColorView = colorBufferRegBase[mmCB_COLOR0_VIEW - mmCB_COLOR0_BASE];
	// decode color buffer reg info
	Latte::E_HWTILEMODE colorBufferTileMode = (Latte::E_HWTILEMODE)((regColorInfo >> 8) & 0xF);
	uint32 numberType = (regColorInfo >> 12) & 7;
	Latte::E_GX2SURFFMT colorBufferFormat = GetColorBufferFormat(index, LatteGPUState.contextNew);

	MPTR colorBufferPhysMem = regColorBufferBase;

	uint32 colorBufferSwizzle = 0;
	if ( Latte::TM_IsMacroTiled(colorBufferTileMode) )
	{
		colorBufferSwizzle = colorBufferPhysMem & 0x700;
		colorBufferPhysMem = colorBufferPhysMem & ~(7 << 8);
	}

	// get view slice and view slice num
	uint32 viewFirstSlice = (regColorView & 0x7FF);
	uint32 viewNumSlices = ((regColorView >> 13) & 0x7FF) - viewFirstSlice + 1;
	if (viewNumSlices != 1)
	{
		debug_printf("viewNumSlices is not 1! (%d)\n", viewNumSlices);
	}
	uint32 colorBufferPitch = (((regColorSize >> 0) & 0x3FF) + 1);
	colorBufferPitch <<= 3;
	uint32 pitchHeight = (((regColorSize >> 10) & 0xFFFFF) + 1);
	pitchHeight <<= 6;
	uint32 colorBufferHeight = pitchHeight / colorBufferPitch;
	uint32 colorBufferWidth = colorBufferPitch;

	// colorbuffer width/height has to be padded to 8/32 alignment but the actual resolution might be smaller
	// use the scissor box as a clue to figure out the original resolution if possible
	if(LatteGPUState.allowFramebufferSizeOptimization)
	{
		uint32 scissorBoxWidth = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_BR.get_BR_X();
		uint32 scissorBoxHeight = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_BR.get_BR_Y();
		if (((scissorBoxWidth + 7) & ~7) == colorBufferWidth)
			colorBufferWidth = scissorBoxWidth;
		if (((scissorBoxHeight + 31) & ~31) == colorBufferHeight)
			colorBufferHeight = scissorBoxHeight;
#ifdef __ANDROID__
		static const int s_wyRtPadFix = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.rtpadfix", p) > 0)
				return atoi(p);
			return 2;
		}();
		if (s_wyRtPadFix >= 1 && scissorBoxHeight > 0 && scissorBoxHeight < colorBufferHeight &&
			((scissorBoxHeight + 15) & ~15) == colorBufferHeight)
		{
			static std::atomic<uint32> s_padLog{ 0 };
			const uint32 n = s_padLog.fetch_add(1, std::memory_order_relaxed);
			if (n < 12)
				cemuLog_log(LogType::Force, "WYRTPADFIX color #{}: phys={:08x} {}x{} -> {}x{}",
					n, colorBufferPhysMem, colorBufferWidth, colorBufferHeight, colorBufferWidth, scissorBoxHeight);
			colorBufferHeight = scissorBoxHeight;
		}
#endif
	}

	// log resolution changes if the above heuristic takes effect
	// this is useful to find resolutions which need to be updated in gfx pack texture rules
#if 0
	uint32 colorBufferHeight2 = pitchHeight / colorBufferPitch;
	static std::unordered_set<uint64> s_foundColorBufferResMappings;
	if (colorBufferPitch != colorBufferWidth || colorBufferHeight != colorBufferHeight2)
	{
		// only log unique, source and dest resolution. Encode into a key with 16 bits per component
		uint64 resHash = (uint64)colorBufferWidth | ((uint64)colorBufferHeight << 16) | ((uint64)colorBufferPitch << 32) | ((uint64)colorBufferHeight2 << 48);
		if( !s_foundColorBufferResMappings.contains(resHash) )
		{
			s_foundColorBufferResMappings.insert(resHash);
			cemuLog_log(LogType::Force, "[COLORBUFFER-DBG] Using res {}x{} instead of {}x{}", colorBufferWidth, colorBufferHeight, colorBufferPitch, colorBufferHeight2);
		}
	}
#endif

	bool colorBufferWasFound = false;
	sint32 viewFirstMip = 0; // todo

	cemu_assert_debug(viewNumSlices == 1);

	LatteTextureView* colorBufferView = LatteTextureViewLookupCache::lookupSliceEx(colorBufferPhysMem, colorBufferWidth, colorBufferHeight, colorBufferPitch, viewFirstMip, viewFirstSlice, colorBufferFormat, false);

	if (colorBufferView == nullptr)
	{
		// create color buffer view
		colorBufferView = LatteTexture_CreateMapping(colorBufferPhysMem, 0, colorBufferWidth, colorBufferHeight, (viewFirstSlice + viewNumSlices), colorBufferPitch, colorBufferTileMode, colorBufferSwizzle>>8, viewFirstMip, 1, viewFirstSlice, viewNumSlices, (Latte::E_GX2SURFFMT)colorBufferFormat, (viewFirstSlice + viewNumSlices)>1? Latte::E_DIM::DIM_2D_ARRAY: Latte::E_DIM::DIM_2D, Latte::E_DIM::DIM_2D, false, true);
		LatteGPUState.repeatTextureInitialization = true;
		checkForTextureChanges = false;
	}

	if (colorBufferView->baseTexture->swizzle != colorBufferSwizzle)
	{
		colorBufferView->baseTexture->lastRenderTargetSwizzle = colorBufferSwizzle;
	}

	// check for texture changes
	if (checkForTextureChanges)
	{
		// AndWellU: one-shot trace of the RT-attachment reload entry (is the compose RT ever seen here?)
		static std::atomic<uint32> s_wyRtEntryLog{0};
		if (s_wyRtEntryLog.fetch_add(1) < 6)
			cemuLog_log(LogType::Force, "AndWellURTEntry#{}: GetColorAttachmentTexture addr {:08x} {}x{} tile {} rb {} dyn {}", s_wyRtEntryLog.load(), colorBufferView->baseTexture->physAddress, colorBufferView->baseTexture->width, colorBufferView->baseTexture->height, (uint32)colorBufferView->baseTexture->tileMode, colorBufferView->baseTexture->enableReadback, colorBufferView->baseTexture->wyDynSynced);
		if (index == 0)
			LatteTexture_UpdateDataToLatestDeferRt(colorBufferView->baseTexture);
		else
			LatteTexture_UpdateDataToLatest(colorBufferView->baseTexture);
	}
	// mark as used
	LatteTC_MarkTextureStillInUse(colorBufferView->baseTexture);
	return colorBufferView;
}

// get mask of all used color buffers
uint8 LatteMRT::GetActiveColorBufferMask(const LatteDecompilerShader* pixelShader, const LatteContextRegister& lcr)
{
	if (!pixelShader) [[unlikely]]
		return 0;
	const uint32* regView = lcr.GetRawView();
	// check if color buffer output is active
	const Latte::LATTE_CB_COLOR_CONTROL& colorControlReg = lcr.CB_COLOR_CONTROL;
	uint32 colorBufferDisable = colorControlReg.get_SPECIAL_OP() == Latte::LATTE_CB_COLOR_CONTROL::E_SPECIALOP::DISABLE;
	if (colorBufferDisable)
		return 0;
	cemu_assert_debug(colorControlReg.get_DEGAMMA_ENABLE() == false); // not supported
	// start with color buffer mask from pixel shader output
	uint8 colorBufferMask = pixelShader->pixelColorOutputMask;
	// combine color buffer mask with color channel mask from mmCB_TARGET_MASK (disable render buffer if all colors are blocked)
	uint32 channelTargetMask = lcr.CB_TARGET_MASK.get_MASK();
	for (uint32 i = 0; i < 8; i++)
	{
		if (((channelTargetMask >> (i * 4)) & 0xF) == 0)
			colorBufferMask &= ~(1 << i);
	}

	// on hardware pixels writes are not bounded by the color/depth buffer dimensions. Instead they are bounded by only the scissor box
	// thus unlike on host APIs, you can have a smaller buffer bound (by accident) and still write to a larger render rectangle
	// on host APIs generally the smallest shared rectangle is used, reduced further by scissor box
	// For now we don't emulate this accurately, but we will try to filter out smaller-than-vp/scissor attachments which are set by accident as to not affect the render rectangle for the intentional targets (but only if its not the only attachment)
	uint32 blockMask = 0;
	struct
	{
		uint32 width;
		uint32 height;
	} minAssumedArea;
	{
		float vpWidth = lcr.PA_CL_VPORT_XSCALE.get_SCALE() / 0.5f;
		float vpX = lcr.PA_CL_VPORT_XOFFSET.get_OFFSET() - lcr.PA_CL_VPORT_XSCALE.get_SCALE();
		float vpHeight = lcr.PA_CL_VPORT_YSCALE.get_SCALE() / -0.5f;
		float vpY = lcr.PA_CL_VPORT_YOFFSET.get_OFFSET() + lcr.PA_CL_VPORT_YSCALE.get_SCALE();

		cemu_assert_debug(lcr.PA_SC_GENERIC_SCISSOR_TL.get_WINDOW_OFFSET_DISABLE() == true); // todo (not exposed by GX2 API)
		// precalculate the minimum viewport&scissor pixel extend
		minAssumedArea.width = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_X();
		minAssumedArea.height = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_Y();
		if (lcr.PA_CL_VTE_CNTL.get_VPORT_X_SCALE_ENA() && lcr.PA_CL_VTE_CNTL.get_VPORT_X_OFFSET_ENA())
			minAssumedArea.width = static_cast<uint32>(std::clamp(vpX + std::max(vpWidth, 0.0f), 0.0f, (float)minAssumedArea.width));
		if (lcr.PA_CL_VTE_CNTL.get_VPORT_Y_SCALE_ENA() && lcr.PA_CL_VTE_CNTL.get_VPORT_Y_OFFSET_ENA())
			minAssumedArea.height = static_cast<uint32>(std::clamp(vpY + std::max(vpHeight, 0.0f), 0.0f, (float)minAssumedArea.height));
	}

	for (uint32 i = 0; i < 8; i++)
	{
		if( (colorBufferMask&(1<<i)) == 0 )
			continue;
		if (regView[mmCB_COLOR0_BASE + i] == MPTR_NULL) [[unlikely]]
		{
			colorBufferMask &= ~(1 << i);
			continue;
		}
		// get width/height
		uint32 regColorSize = regView[mmCB_COLOR0_SIZE + i];
		uint32 regColorInfo = regView[mmCB_COLOR0_INFO + i];
		// decode color buffer reg info
		uint32 colorBufferPitch = (((regColorSize >> 0) & 0x3FF) + 1);
		colorBufferPitch <<= 3;
		uint32 pitchHeight = (((regColorSize >> 10) & 0xFFFFF) + 1);
		pitchHeight <<= 6;
		uint32 colorBufferHeight = pitchHeight / colorBufferPitch;
		uint32 colorBufferWidth = colorBufferPitch;

		if (colorBufferWidth < minAssumedArea.width || colorBufferHeight < minAssumedArea.height)
		{
			blockMask |= (1<<i);
			cemuLog_logDebugOnce(LogType::Force, "Color texture smaller than scissor/viewport");
		}
	}
	// as an dditional heuristic, only apply filter if there is more than one attachment (todo - consider depthbuffer in the count buffer?)
	if (!std::has_single_bit(colorBufferMask) && colorBufferMask != blockMask)
		colorBufferMask &= ~blockMask;

	return colorBufferMask;
}

// returns true if depth/stencil buffer is used
bool LatteMRT::GetActiveDepthBufferMask(const LatteContextRegister& lcr)
{
	bool depthBufferMask = true;
	// if depth test is not used then detach the depth buffer
	bool depthEnable = lcr.DB_DEPTH_CONTROL.get_Z_ENABLE();
	bool stencilTestEnable = lcr.DB_DEPTH_CONTROL.get_STENCIL_ENABLE();
	bool backStencilEnable = lcr.DB_DEPTH_CONTROL.get_BACK_STENCIL_ENABLE();

	if (!depthEnable && !stencilTestEnable && !backStencilEnable)
		depthBufferMask = false;

	return depthBufferMask;
}

const uint32 _colorBufferFormatBits[] =
{
	0, // 0
	0x200, // 1
	0, // 2
	0, // 3
	0x100, // 4
	0x300, // 5
	0x400, // 6
	0x800, // 7
};

Latte::E_GX2SURFFMT LatteMRT::GetColorBufferFormat(const uint32 index, const LatteContextRegister& lcr)
{
	cemu_assert_debug(index < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS);
	uint32 regColorInfo = lcr.GetRawView()[mmCB_COLOR0_INFO + index];
	uint32 colorBufferFormat = (regColorInfo >> 2) & 0x3F; // base HW format
	uint32 numberType = (regColorInfo >> 12) & 7;
	colorBufferFormat |= _colorBufferFormatBits[numberType];
	return (Latte::E_GX2SURFFMT)colorBufferFormat;
}

// return GX2 format of current depth buffer
Latte::E_GX2SURFFMT LatteMRT::GetDepthBufferFormat(const LatteContextRegister& lcr)
{
	uint32 regDepthBufferInfo = lcr.GetRawView()[mmDB_DEPTH_INFO];
	switch (regDepthBufferInfo & 7)
	{
	case 1:
		return Latte::E_GX2SURFFMT::D16_UNORM;
	case 3:
		return Latte::E_GX2SURFFMT::D24_S8_UNORM;
	case 5:
		return Latte::E_GX2SURFFMT::D24_S8_FLOAT;
	case 6:
		return Latte::E_GX2SURFFMT::D32_FLOAT;
	case 7:
		return Latte::E_GX2SURFFMT::D32_S8_FLOAT;
	default:
		debug_printf("Invalid DB_DEPTH_INFO depthbuffer format (%d)\n", (regDepthBufferInfo & 7));
		break;
	}
	return Latte::E_GX2SURFFMT::D16_UNORM;
}

static bool WyFastFboUpdateEnabled()
{
	static const bool s_enabled = []() {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.fastfbo", p) > 0 && p[0] == '0')
			return false;
		return true;
#else
		return true;
#endif
	}();
	return s_enabled;
}

bool LatteMRT::UpdateCurrentFBO()
{
	catchOpenGLError();
	sLatteRenderTargetState.rtUpdateListCount = 0;
	// combine color buffer mask with pixel output mask from pixel shader
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	uint8 colorBufferMask = GetActiveColorBufferMask(pixelShader, LatteGPUState.contextNew);
	bool depthBufferMask = GetActiveDepthBufferMask(LatteGPUState.contextNew);

	// L1 register-equality cache for UpdateCurrentFBO (debug.andwellu.fastfbo, default on, =0 rollback):
	// invalidated whenever texture view lookup cache changes, frameCounter advances (preserving once-per-frame
	// UpdateDataToLatest + MarkTextureStillInUse), or any active color/depth/scissor register changes.
	struct WyFboUpdateL1
	{
		bool valid{ false };
		uint64 lookupGen{ 0 };
		uint64 frameCounter{ 0 };
		uint8 colorMask{ 0 };
		bool depthMask{ false };
		bool allowSizeOpt{ false };
		uint32 scissorTL{ 0 };
		uint32 scissorBR{ 0 };
		uint32 colorRegs[8][4]{};
		uint32 depthRegs[4]{};
		LatteTextureView* colorViews[8]{};
		LatteTextureView* depthView{ nullptr };
		bool depthHasStencil{ false };
		LatteTextureView* rtUpdateList[9]{};
		sint32 rtUpdateListCount{ 0 };
		LatteMRTQuad realSize{};
		LatteMRTQuad effSize{};
		bool renderTargetIsResized{ false };
		bool hasValidFb{ false };
	};
	static WyFboUpdateL1 s_fboL1{};
	const bool l_fastFbo = WyFastFboUpdateEnabled();
	const uint64 l_lookupGen = l_fastFbo ? LatteTextureViewLookupCache::GetLookupCacheGeneration() : 0;
	const uint32 l_scissorTL = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_TL.getRawValue();
	const uint32 l_scissorBR = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_BR.getRawValue();
	if (l_fastFbo && s_fboL1.valid &&
		s_fboL1.lookupGen == l_lookupGen &&
		s_fboL1.frameCounter == LatteGPUState.frameCounter &&
		s_fboL1.colorMask == colorBufferMask &&
		s_fboL1.depthMask == depthBufferMask &&
		s_fboL1.allowSizeOpt == LatteGPUState.allowFramebufferSizeOptimization &&
		s_fboL1.scissorTL == l_scissorTL &&
		s_fboL1.scissorBR == l_scissorBR)
	{
		bool match = true;
		for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
		{
			if ((colorBufferMask & (1u << i)) == 0)
				continue;
			const uint32* cbReg = LatteGPUState.contextRegister + (mmCB_COLOR0_BASE + i);
			if (s_fboL1.colorRegs[i][0] != cbReg[0] ||
				s_fboL1.colorRegs[i][1] != cbReg[mmCB_COLOR0_SIZE - mmCB_COLOR0_BASE] ||
				s_fboL1.colorRegs[i][2] != cbReg[mmCB_COLOR0_INFO - mmCB_COLOR0_BASE] ||
				s_fboL1.colorRegs[i][3] != cbReg[mmCB_COLOR0_VIEW - mmCB_COLOR0_BASE])
			{
				match = false;
				break;
			}
			LatteTextureView* v = s_fboL1.colorViews[i];
			if (!v || !v->baseTexture || v->baseTexture->reloadFromDynamicTextures || v->baseTexture->forceInvalidate)
			{
				match = false;
				break;
			}
		}
		if (match && depthBufferMask)
		{
			if (s_fboL1.depthRegs[0] != LatteGPUState.contextRegister[mmDB_HTILE_DATA_BASE] ||
				s_fboL1.depthRegs[1] != LatteGPUState.contextRegister[mmDB_DEPTH_SIZE] ||
				s_fboL1.depthRegs[2] != LatteGPUState.contextRegister[mmDB_DEPTH_INFO] ||
				s_fboL1.depthRegs[3] != LatteGPUState.contextRegister[mmDB_DEPTH_VIEW])
			{
				match = false;
			}
			else if (s_fboL1.depthView && (!s_fboL1.depthView->baseTexture || s_fboL1.depthView->baseTexture->reloadFromDynamicTextures || s_fboL1.depthView->baseTexture->forceInvalidate))
			{
				match = false;
			}
		}
		if (match)
		{
			for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
				SetColorAttachment(i, (colorBufferMask & (1u << i)) ? s_fboL1.colorViews[i] : nullptr);
			SetDepthAndStencilAttachment(depthBufferMask ? s_fboL1.depthView : nullptr, depthBufferMask && s_fboL1.depthHasStencil);
			sLatteRenderTargetState.rtUpdateListCount = s_fboL1.rtUpdateListCount;
			for (sint32 i = 0; i < s_fboL1.rtUpdateListCount; ++i)
			{
				LatteTextureView* v = s_fboL1.rtUpdateList[i];
				sLatteRenderTargetState.rtUpdateList[i] = v;
				v->baseTexture->lastAccessTick = LatteGPUState.currentDrawCallTick;
			}
			sLatteRenderTargetState.currentRenderSize = s_fboL1.realSize;
			sLatteRenderTargetState.currentEffectiveSize = s_fboL1.effSize;
			sLatteRenderTargetState.renderTargetIsResized = s_fboL1.renderTargetIsResized;
			hasValidFramebufferAttached = s_fboL1.hasValidFb;
			return true;
		}
	}

	bool hasResizedTexture = false; // set to true if any of the color buffers or the depth buffer reference a resized texture (via graphic pack texture rules)
	sLatteRenderTargetState.renderTargetIsResized = false;
	// real size
	LatteMRTQuad* rtRealSize = &sLatteRenderTargetState.currentRenderSize;
	rtRealSize->width = 0;
	rtRealSize->height = 0;
	// effective size (differs from real size only if graphic pack rules overwrite texture sizes)
	LatteMRTQuad* rtEffectiveSize = &sLatteRenderTargetState.currentEffectiveSize;
	rtEffectiveSize->width = 0;
	rtEffectiveSize->height = 0;
	// get scissor box
	cemu_assert_debug(LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_TL.get_WINDOW_OFFSET_DISABLE() == true); // todo (not exposed by GX2 API?)
	uint32 scissorX = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_TL.get_TL_X();
	uint32 scissorY = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_TL.get_TL_Y();
	uint32 scissorWidth = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_BR.get_BR_X() - scissorX;
	uint32 scissorHeight = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_BR.get_BR_Y() - scissorY;
	uint32 scissorAccessWidth = scissorX + scissorWidth;
	uint32 scissorAccessHeight = scissorY + scissorHeight;
	// color buffers
	for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; i++)
	{
		if (((colorBufferMask)&(1 << i)) == 0)
		{
			// unbind
			SetColorAttachment(i, nullptr);
			continue;
		}
		LatteTextureView* colorAttachmentView = nullptr;
		{
			WyRsDiag::ScopedFboColorCreate l_fboColorScope(true);
			colorAttachmentView = GetColorAttachmentTexture(i, true, true);
		}
		SetColorAttachment(i, colorAttachmentView);
		if (colorAttachmentView)
			WyRsDiag::NoteUse(colorAttachmentView->baseTexture, WyRsDiag::ROLE_COLOR);
		// after the drawcall mark the texture as updated
		sLatteRenderTargetState.rtUpdateList[sLatteRenderTargetState.rtUpdateListCount] = colorAttachmentView;
		sLatteRenderTargetState.rtUpdateListCount++;

		sint32 colorAttachmentWidth, colorAttachmentHeight;
		colorAttachmentView->baseTexture->GetSize(colorAttachmentWidth, colorAttachmentHeight, colorAttachmentView->firstMip);

		// set effective size
		sint32 effectiveWidth, effectiveHeight;
		colorAttachmentView->baseTexture->GetEffectiveSize(effectiveWidth, effectiveHeight, colorAttachmentView->firstMip);
		if (rtEffectiveSize->width == 0 && rtEffectiveSize->height == 0)
		{
			rtEffectiveSize->width = effectiveWidth;
			rtEffectiveSize->height = effectiveHeight;
		}
		else if (rtEffectiveSize->width != effectiveWidth && rtEffectiveSize->height != effectiveHeight)
		{
			cemuLog_logDebug(LogType::Force, "Color buffer size mismatch ({}x{}). Effective size: {}x{} Real size: {}x{} Mismatching texture: {:08x} {}x{} fmt {:04x}", rtEffectiveSize->width, rtEffectiveSize->height, effectiveWidth, effectiveHeight, colorAttachmentView->baseTexture->width, colorAttachmentView->baseTexture->height, colorAttachmentView->baseTexture->physAddress, colorAttachmentView->baseTexture->width, colorAttachmentView->baseTexture->height, (uint32)colorAttachmentView->baseTexture->format);
		}
		// currently the first color attachment defines the size of the current render target
		if (rtRealSize->width == 0 && rtRealSize->height == 0)
		{
			rtRealSize->width = colorAttachmentWidth;
			rtRealSize->height = colorAttachmentHeight;
		}

		if (colorAttachmentView)
			continue;
	}
	// depth buffer
	if (depthBufferMask)
	{
		uint32 regDepthBuffer = LatteGPUState.contextRegister[mmDB_HTILE_DATA_BASE];
		uint32 regDepthSize = LatteGPUState.contextRegister[mmDB_DEPTH_SIZE];
		uint32 regDepthBufferInfo = LatteGPUState.contextRegister[mmDB_DEPTH_INFO];

		// get format and tileMode from info reg
		Latte::E_GX2SURFFMT depthBufferFormat = GetDepthBufferFormat(LatteGPUState.contextNew);
		Latte::E_HWTILEMODE depthBufferTileMode = (Latte::E_HWTILEMODE)((regDepthBufferInfo >> 15) & 0xF);
		MPTR depthBufferPhysMem = regDepthBuffer << 8;

		uint32 depthBufferPitch = (((regDepthSize >> 0) & 0x3FF) + 1);
		uint32 depthBufferHeight = ((((regDepthSize >> 10) & 0xFFFFF) + 1) / depthBufferPitch);
		depthBufferPitch <<= 3;
		depthBufferHeight <<= 3;
		uint32 depthBufferWidth = depthBufferPitch;

		if (depthBufferWidth < 2)
		{
			debug_printf("depthBufferWidth has invalid value %d\n", depthBufferWidth);
			depthBufferWidth = 2;
		}
		if (depthBufferHeight < 2)
		{
			debug_printf("depthBufferHeight has invalid value %d\n", depthBufferHeight);
			depthBufferHeight = 2;
		}

		bool blockDepthBuffer = false;
		if (scissorAccessWidth > depthBufferPitch || scissorAccessHeight > depthBufferHeight)
		{
			SetDepthAndStencilAttachment(nullptr, false);
			blockDepthBuffer = true;
			// set effective size
			if( rtEffectiveSize->width == 0 && rtEffectiveSize->height == 0 )
			{
				rtEffectiveSize->width = rtRealSize->width;
				rtEffectiveSize->height = rtRealSize->height;
			}
		}

		if (blockDepthBuffer == false)
		{
#ifdef __ANDROID__
			static const int s_wyRtPadFixD = []() {
				char p[PROP_VALUE_MAX] = { 0 };
				if (__system_property_get("debug.andwellu.rtpadfix", p) > 0)
					return atoi(p);
				return 2;
			}();
			if (s_wyRtPadFixD >= 2 && LatteGPUState.allowFramebufferSizeOptimization &&
				scissorAccessHeight > 0 && scissorAccessHeight < depthBufferHeight &&
				((scissorAccessHeight + 15) & ~15) == depthBufferHeight)
			{
				static std::atomic<uint32> s_dpadLog{ 0 };
				const uint32 n = s_dpadLog.fetch_add(1, std::memory_order_relaxed);
				if (n < 12)
					cemuLog_log(LogType::Force, "WYRTPADFIX depth #{}: phys={:08x} {}x{} -> {}x{}",
						n, depthBufferPhysMem, depthBufferWidth, depthBufferHeight, depthBufferWidth, scissorAccessHeight);
				depthBufferHeight = scissorAccessHeight;
			}
#endif
			if (rtRealSize->width == 0)
			{
				rtRealSize->width = depthBufferWidth;
				rtRealSize->height = depthBufferHeight;
			}
			uint32 regDepthView = LatteGPUState.contextRegister[mmDB_DEPTH_VIEW];
			uint32 depthBufferViewFirstSlice = (regDepthView & 0x7FF);
			uint32 depthBufferViewNumSlices = ((regDepthView >> 13) & 0x7FF) - depthBufferViewFirstSlice + 1;
			cemu_assert_debug(depthBufferViewNumSlices == 1); // binding multiple layers makes no sense?

			uint32 depthBufferSwizzle = 0;
			if (Latte::TM_IsMacroTiled(depthBufferTileMode))
			{
				depthBufferSwizzle = (depthBufferPhysMem >> 8) & 7;
				depthBufferPhysMem = depthBufferPhysMem & ~(7 << 8);
			}

			if (depthBufferPhysMem != MPTR_NULL)
			{
				bool hasUnscaledColorSameSize = false;
				if (colorBufferMask != 0)
				{
					for (uint32 ci = 0; ci < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++ci)
					{
						if ((colorBufferMask & (1u << ci)) == 0)
							continue;
						LatteTextureView* cv = sLatteCurrentRendertargets.colorBuffer[ci].view;
						if (!cv || !cv->baseTexture)
							continue;
						if (!cv->baseTexture->overwriteInfo.hasResolutionOverwrite &&
							cv->baseTexture->width == (sint32)depthBufferWidth &&
							cv->baseTexture->height == (sint32)depthBufferHeight)
						{
							hasUnscaledColorSameSize = true;
							break;
						}
					}
				}
				const bool allowDepthScale = !hasUnscaledColorSameSize;
				LatteTextureView* depthBufferView = LatteTextureViewLookupCache::lookupSliceEx(depthBufferPhysMem, depthBufferWidth, depthBufferHeight, depthBufferPitch, 0, depthBufferViewFirstSlice, depthBufferFormat, true);
				if (depthBufferView && hasUnscaledColorSameSize && depthBufferView->baseTexture &&
					depthBufferView->baseTexture->overwriteInfo.hasResolutionOverwrite)
				{
					// Depth was previously created as scaled (e.g. by a depth-only pre-pass) but is now
					// paired with an unscaled color attachment of the same guest size. Pin this (phys,w,h)
					// depth key to guest resolution and recreate once so both attachments match cleanly.
					cemuLog_log(LogType::Force, "[RSMIXFIX] unscale depth phys={:08x} {}x{} fmt={:04x}",
						depthBufferPhysMem, depthBufferWidth, depthBufferHeight, (uint32)depthBufferFormat);
					WyRsDiag::DenyDepthScale(depthBufferPhysMem, depthBufferWidth, depthBufferHeight);
					LatteTexture_Delete(depthBufferView->baseTexture, "rsmix_unscale");
					depthBufferView = nullptr;
				}
				if (!depthBufferView)
				{
					// FBO-level scale policy: depth auto-scaling is disallowed when this FBO has
					// at least one unscaled colour attachment of the same guest size.
					// Depth-only passes keep the original policy so a main-scene Z-prepass is not
					// pinned to guest size; any later mixed bind triggers the lazy recreate above.
					{ WyRsDiag::ScopedDepthScalePolicy l_depthScalePolicy(allowDepthScale);
						depthBufferView = LatteTexture_CreateMapping(depthBufferPhysMem, 0, depthBufferWidth, depthBufferHeight, depthBufferViewFirstSlice+1, depthBufferPitch, depthBufferTileMode, depthBufferSwizzle, 0, 1, depthBufferViewFirstSlice, 1, depthBufferFormat, depthBufferViewFirstSlice > 0 ? Latte::E_DIM::DIM_2D_ARRAY : Latte::E_DIM::DIM_2D, Latte::E_DIM::DIM_2D, true, true);
					}
					LatteGPUState.repeatTextureInitialization = true;
				}
				else
				{
					// check for texture changes
					LatteTexture_UpdateDataToLatest(depthBufferView->baseTexture);
				}
				// set effective size
				sint32 effectiveWidth, effectiveHeight;
				depthBufferView->baseTexture->GetEffectiveSize(effectiveWidth, effectiveHeight, depthBufferView->firstMip);
				if (rtEffectiveSize->width == 0 && rtEffectiveSize->height == 0)
				{
					rtEffectiveSize->width = effectiveWidth;
					rtEffectiveSize->height = effectiveHeight;
				}
				else if (rtEffectiveSize->width > effectiveWidth && rtEffectiveSize->height > effectiveHeight)
				{
					if (_depthBufferSizeWarningCount < 100)
					{
						cemuLog_logDebug(LogType::Force, "Depth buffer size too small. Effective size: {}x{} Real size: {}x{} Mismatching texture: {:08x} {}x{} fmt {:04x}", effectiveWidth, effectiveHeight, depthBufferView->baseTexture->width, depthBufferView->baseTexture->height, depthBufferView->baseTexture->physAddress, depthBufferView->baseTexture->width, depthBufferView->baseTexture->height, (uint32)depthBufferView->baseTexture->format);
						_depthBufferSizeWarningCount++;
					}
				}
				LatteTC_MarkTextureStillInUse(depthBufferView->baseTexture);
				// after the drawcall mark the texture as updated
				sLatteRenderTargetState.rtUpdateList[sLatteRenderTargetState.rtUpdateListCount] = depthBufferView;
				sLatteRenderTargetState.rtUpdateListCount++;
				SetDepthAndStencilAttachment(depthBufferView, depthBufferView->baseTexture->hasStencil);
				WyRsDiag::NoteUse(depthBufferView->baseTexture, WyRsDiag::ROLE_DEPTH);
			}
		}
		else
		{
			SetDepthAndStencilAttachment(nullptr, false);
		}
	}
	else
	{
		SetDepthAndStencilAttachment(nullptr, false);
	}
	if (WyRsDiag::StatEnabled())
	{
		// RSFBO diagnostic: dump each unique FBO attachment combination with guest/effective sizes and scaled flags
		static std::mutex s_rsFboMutex;
		static std::unordered_set<uint64_t> s_rsFboSeen;
		uint64_t key = 1469598103934665603ull;
		auto mixKey = [&](uint64_t v) { key ^= v; key *= 1099511628211ull; };
		mixKey(colorBufferMask); mixKey(depthBufferMask);
		mixKey((uint64_t)rtRealSize->width); mixKey((uint64_t)rtRealSize->height);
		mixKey((uint64_t)rtEffectiveSize->width); mixKey((uint64_t)rtEffectiveSize->height);
		for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; i++)
			mixKey((uintptr_t)sLatteCurrentRendertargets.colorBuffer[i].view);
		mixKey((uintptr_t)sLatteCurrentRendertargets.depthBuffer.view);
		std::lock_guard<std::mutex> lock(s_rsFboMutex);
		if (s_rsFboSeen.size() < 400 && s_rsFboSeen.insert(key).second)
		{
			std::string desc;
			desc.reserve(512);
			char tmp[192];
			auto app = [&](const char* fmt, auto... args) {
				int n = snprintf(tmp, sizeof(tmp), fmt, args...);
				if (n > 0) desc.append(tmp, (size_t)(n < (int)sizeof(tmp) ? n : (int)sizeof(tmp) - 1));
			};
			app("real=%dx%d eff=%dx%d", rtRealSize->width, rtRealSize->height, rtEffectiveSize->width, rtEffectiveSize->height);
			for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; i++)
			{
				LatteTextureView* v = sLatteCurrentRendertargets.colorBuffer[i].view;
				if (!v) continue;
				LatteTexture* b = v->baseTexture;
				sint32 ew = 0, eh = 0;
				b->GetEffectiveSize(ew, eh, 0);
				app(" c%d=%08x:%dx%d>%dx%d:f%04x:%s", (int)i, b->physAddress, b->width, b->height, ew, eh, (uint32)b->format,
					b->overwriteInfo.hasResolutionOverwrite ? "S" : "U");
			}
			LatteTextureView* dv = sLatteCurrentRendertargets.depthBuffer.view;
			if (dv)
			{
				LatteTexture* b = dv->baseTexture;
				sint32 ew = 0, eh = 0;
				b->GetEffectiveSize(ew, eh, 0);
				app(" d=%08x:%dx%d>%dx%d:f%04x:%s", b->physAddress, b->width, b->height, ew, eh, (uint32)b->format,
					b->overwriteInfo.hasResolutionOverwrite ? "S" : "U");
			}
			cemuLog_log(LogType::Force, "[RSFBO] {}", desc);
			// Invariant check (Qoder): every FBO attachment's effective size must equal the
			// framebuffer extent (min effective size across colour+depth, same formula as
			// LatteCachedFBO::calculateEffectiveRenderAreaSize). Mismatch means mixed scaling.
			sint32 minEffW = 0x7fffffff, minEffH = 0x7fffffff;
			bool anyAtt = false;
			auto noteExt = [&](LatteTexture* b) {
				sint32 ew = 0, eh = 0;
				b->GetEffectiveSize(ew, eh, 0);
				if (!anyAtt) { minEffW = ew; minEffH = eh; anyAtt = true; }
				else { minEffW = std::min(minEffW, ew); minEffH = std::min(minEffH, eh); }
			};
			for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; i++)
				if (auto* v = sLatteCurrentRendertargets.colorBuffer[i].view; v && v->baseTexture)
					noteExt(v->baseTexture);
			if (auto* dv = sLatteCurrentRendertargets.depthBuffer.view; dv && dv->baseTexture)
				noteExt(dv->baseTexture);
			if (anyAtt)
			{
				std::string mixDesc;
				char mtmp[160];
				auto appMix = [&](const char* fmt, auto... args) {
					int n = snprintf(mtmp, sizeof(mtmp), fmt, args...);
					if (n > 0) mixDesc.append(mtmp, (size_t)(n < (int)sizeof(mtmp) ? n : (int)sizeof(mtmp) - 1));
				};
				bool mixed = false;
				for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; i++)
				{
					LatteTextureView* v = sLatteCurrentRendertargets.colorBuffer[i].view;
					if (!v || !v->baseTexture) continue;
					LatteTexture* b = v->baseTexture;
					sint32 ew = 0, eh = 0;
					b->GetEffectiveSize(ew, eh, 0);
					if (ew != minEffW || eh != minEffH)
					{
						mixed = true;
						appMix(" c%d=%08x:%dx%d>%dx%d:%s", (int)i, b->physAddress, b->width, b->height, ew, eh,
							b->overwriteInfo.hasResolutionOverwrite ? "S" : "U");
					}
				}
				if (auto* dv = sLatteCurrentRendertargets.depthBuffer.view; dv && dv->baseTexture)
				{
					LatteTexture* b = dv->baseTexture;
					sint32 ew = 0, eh = 0;
					b->GetEffectiveSize(ew, eh, 0);
					if (ew != minEffW || eh != minEffH)
					{
						mixed = true;
						appMix(" d=%08x:%dx%d>%dx%d:%s", b->physAddress, b->width, b->height, ew, eh,
							b->overwriteInfo.hasResolutionOverwrite ? "S" : "U");
					}
				}
				if (mixed)
					cemuLog_log(LogType::Force, "[RSMIX] m_extend={}x{} mismatched attachments:{}", minEffW, minEffH, mixDesc);
			}
		}
	}
	catchOpenGLError();
	if (colorBufferMask || depthBufferMask)
	{
		hasValidFramebufferAttached = true;
	}
	else
	{
		hasValidFramebufferAttached = false;
		return true;
	}
	if( rtEffectiveSize->width != rtRealSize->width || rtEffectiveSize->height != rtRealSize->height )
	{
		//debug_printf("RenderTarget rescaled. Real: %dx%d Resized: %dx%d\n", rtRealSize->width, rtRealSize->height, rtEffectiveSize->width, rtEffectiveSize->height);
		sLatteRenderTargetState.renderTargetIsResized = true;
	}
	if (sLatteRenderTargetState.currentEffectiveSize.width == 0)
	{
		debug_printf("Render target effective size is 0. May indicate a bug in Cemu or invalid color/depth buffers\n");
		s_fboL1.valid = false;
		return false;
	}
	if (l_fastFbo && !LatteGPUState.repeatTextureInitialization)
	{
		s_fboL1.valid = true;
		s_fboL1.lookupGen = LatteTextureViewLookupCache::GetLookupCacheGeneration();
		s_fboL1.frameCounter = LatteGPUState.frameCounter;
		s_fboL1.colorMask = colorBufferMask;
		s_fboL1.depthMask = depthBufferMask;
		s_fboL1.allowSizeOpt = LatteGPUState.allowFramebufferSizeOptimization;
		s_fboL1.scissorTL = l_scissorTL;
		s_fboL1.scissorBR = l_scissorBR;
		for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
		{
			if ((colorBufferMask & (1u << i)) != 0)
			{
				const uint32* cbReg = LatteGPUState.contextRegister + (mmCB_COLOR0_BASE + i);
				s_fboL1.colorRegs[i][0] = cbReg[0];
				s_fboL1.colorRegs[i][1] = cbReg[mmCB_COLOR0_SIZE - mmCB_COLOR0_BASE];
				s_fboL1.colorRegs[i][2] = cbReg[mmCB_COLOR0_INFO - mmCB_COLOR0_BASE];
				s_fboL1.colorRegs[i][3] = cbReg[mmCB_COLOR0_VIEW - mmCB_COLOR0_BASE];
				s_fboL1.colorViews[i] = sLatteCurrentRendertargets.colorBuffer[i].view;
			}
			else
			{
				s_fboL1.colorViews[i] = nullptr;
			}
		}
		if (depthBufferMask)
		{
			s_fboL1.depthRegs[0] = LatteGPUState.contextRegister[mmDB_HTILE_DATA_BASE];
			s_fboL1.depthRegs[1] = LatteGPUState.contextRegister[mmDB_DEPTH_SIZE];
			s_fboL1.depthRegs[2] = LatteGPUState.contextRegister[mmDB_DEPTH_INFO];
			s_fboL1.depthRegs[3] = LatteGPUState.contextRegister[mmDB_DEPTH_VIEW];
			s_fboL1.depthView = sLatteCurrentRendertargets.depthBuffer.view;
			s_fboL1.depthHasStencil = sLatteCurrentRendertargets.depthBuffer.hasStencil;
		}
		else
		{
			s_fboL1.depthView = nullptr;
			s_fboL1.depthHasStencil = false;
		}
		s_fboL1.rtUpdateListCount = sLatteRenderTargetState.rtUpdateListCount;
		for (sint32 i = 0; i < s_fboL1.rtUpdateListCount; ++i)
			s_fboL1.rtUpdateList[i] = sLatteRenderTargetState.rtUpdateList[i];
		s_fboL1.realSize = sLatteRenderTargetState.currentRenderSize;
		s_fboL1.effSize = sLatteRenderTargetState.currentEffectiveSize;
		s_fboL1.renderTargetIsResized = sLatteRenderTargetState.renderTargetIsResized;
		s_fboL1.hasValidFb = hasValidFramebufferAttached;
	}
	else
	{
		s_fboL1.valid = false;
	}
	return true;
}

// return a vec4 with xy being the scale ratio for render target extend and zw being the virtual viewport dimensions
void LatteMRT::GetCurrentFragCoordScale(float* coordScale)
{
	if (sLatteRenderTargetState.renderTargetIsResized)
	{
		coordScale[0] = (float)sLatteRenderTargetState.currentRenderSize.width / (float)sLatteRenderTargetState.currentEffectiveSize.width;
		coordScale[1] = (float)sLatteRenderTargetState.currentRenderSize.height / (float)sLatteRenderTargetState.currentEffectiveSize.height;
		coordScale[2] = sLatteRenderTargetState.currentGuestViewport.width;
		coordScale[3] = sLatteRenderTargetState.currentGuestViewport.height;
	}
	else
	{
		coordScale[0] = 1.0f;
		coordScale[1] = 1.0f;
		coordScale[2] = sLatteRenderTargetState.currentGuestViewport.width;
		coordScale[3] = sLatteRenderTargetState.currentGuestViewport.height;
	}
}

void LatteMRT::GetVirtualViewportDimensions(sint32& width, sint32& height)
{
	width = sLatteRenderTargetState.currentGuestViewport.width;
	height = sLatteRenderTargetState.currentGuestViewport.height;
}

// flag all FBO textures as updated via GPU
// also handle texture readback
void LatteRenderTarget_trackUpdates()
{
	// after the drawcall, mark the render target textures as dynamically updated
	uint64 eventCounter = LatteTexture_getNextUpdateEventCounter();
	auto& l_wyDc = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
	const uint8 l_wyDynKind = (l_wyDc.get_Z_WRITE_ENABLE() || l_wyDc.get_STENCIL_ENABLE() || l_wyDc.get_BACK_STENCIL_ENABLE()) ? 1 : 0;
	const bool l_wyDepthWrSkip = WyPerf_DepthWrSkipEnabled();
	const bool l_wyIsVulkan = g_renderer->GetType() == RendererAPI::Vulkan;
	for (sint32 i = 0; i < sLatteRenderTargetState.rtUpdateListCount; i++)
	{
		LatteTextureView* texView = sLatteRenderTargetState.rtUpdateList[i];
		LatteTexture* baseTexture = texView->baseTexture;
		bool l_wySkipDepthUpdate = false;
		if (l_wyDepthWrSkip && l_wyIsVulkan && baseTexture->isDepth && l_wyDynKind == 0 &&
			!baseTexture->enableReadback &&
			LatteGPUState.contextNew.GetSpecialStateValues()[8] == 0 &&
			LatteGPUState.contextNew.GetSpecialStateValues()[5] == 0)
		{
			// Generic: a draw with Z_WRITE=0 and STENCIL=0 does not modify depth/stencil;
			// skip bumping lastDynamicUpdate so aliased textures are not spuriously re-copied.
			l_wySkipDepthUpdate = true;
			performanceMonitor.wyAliasSkipN++;
		}
		if (l_wySkipDepthUpdate)
		{
			// keep the original GPU-updated/cache/barrier bookkeeping, only suppress alias-invalidation timestamp
			LatteTC_FlagSliceAsGPUUpdated(baseTexture, texView->firstSlice, texView->firstMip);
			baseTexture->lastUnflushedRTDrawcallIndex = LatteGPUState.drawCallCounter;
		}
		else
		{
			LatteTexture_TrackTextureGPUWrite(baseTexture, texView->firstSlice, texView->firstMip, eventCounter, baseTexture->isDepth ? l_wyDynKind : (uint8)2);
		}
		// texture readback
		if (baseTexture->enableReadback)
		{
			LatteTextureReadback_Initate(texView);
		}
	}
}

void LatteRenderTarget_itHLESwapScanBuffer()
{
	WyHleTimer wyHleT(3); // OE350b (includes frame end + present)
	// OE398: S1(a) same-frame correlation probe (debug.andwellu.framecorr=1, default off)
	if (WyPerf_FrameCorrEnabled())
		WyPerf_FrameCorrOnSwapEntry(PPCTimer_getRawTsc());
	// OE378: full wall-clock frame and CP thread CPU accounting (gated by debug.andwellu.wallprof=1)
	const bool l_wyWallProf = WyPerf_WallProfEnabled();
	static uint64 s_wyPrevEntryTsc = 0;
	static uint64 s_wyPrevEntryCpuNs = 0;
	static uint64 s_wyFrameBeginCpuNs = 0;
	const uint64 l_wyEntryTsc = l_wyWallProf ? PPCTimer_getRawTsc() : 0;
	const uint64 l_wyEntryCpuNs = l_wyWallProf ? WyPerf_GetThreadCpuNs() : 0;
	if (l_wyWallProf)
	{
		// Publish the period ending at this swap entry before [F]/[W] logs it (the stage fields still hold the previous frame's log/swap/post values)
		if (s_wyPrevEntryTsc != 0)
		{
			performanceMonitor.wyFramePeriodTsc = l_wyEntryTsc - s_wyPrevEntryTsc;
			performanceMonitor.wyFrameCpuNs = (l_wyEntryCpuNs != kWyCpuNsInvalid && s_wyPrevEntryCpuNs != kWyCpuNsInvalid && l_wyEntryCpuNs >= s_wyPrevEntryCpuNs)
				? (l_wyEntryCpuNs - s_wyPrevEntryCpuNs) : kWyCpuNsInvalid;
			performanceMonitor.wyFrameCpCpuNs = (l_wyEntryCpuNs != kWyCpuNsInvalid && s_wyFrameBeginCpuNs != kWyCpuNsInvalid && l_wyEntryCpuNs >= s_wyFrameBeginCpuNs)
				? (l_wyEntryCpuNs - s_wyFrameBeginCpuNs) : kWyCpuNsInvalid;
		}
	}
	performanceMonitor.cycle[performanceMonitor.cycleIndex].frameCounter++;
	if(LatteGPUState.frameCounter > 5)
		performanceMonitor.gpuTime_frameTime.endMeasuring();
	const uint64 l_wyBeforeLogTsc = l_wyWallProf ? PPCTimer_getRawTsc() : 0;
	LattePerformanceMonitor_frameEnd();
	const uint64 l_wyAfterLogTsc = l_wyWallProf ? PPCTimer_getRawTsc() : 0;
	FrameBenchmarkHelper::FrameEnd();
	LatteGPUState.frameCounter++;
	G2B::SetFrame(LatteGPUState.frameCounter);
	if (l_wyWallProf)
	{
		performanceMonitor.wySwapTotalTsc = 0;
		performanceMonitor.wySwapAcquireTsc = 0;
		performanceMonitor.wySwapSubmitTsc = 0;
		performanceMonitor.wySwapFenceTsc = 0;
		performanceMonitor.wySwapWaitAvailTsc = 0;
		performanceMonitor.wySwapPresentTsc = 0;
		performanceMonitor.wySwapPresentWaitTsc = 0;
		performanceMonitor.wySwapCnt = 0;
	}
	const uint64 l_wyBeforeSwapTsc = l_wyWallProf ? PPCTimer_getRawTsc() : 0;
	g_renderer->SwapBuffers(true, true);
	const uint64 l_wyAfterSwapTsc = l_wyWallProf ? PPCTimer_getRawTsc() : 0;

	catchOpenGLError();
	performanceMonitor.gpuTime_frameTime.beginMeasuring();

	LatteTC_CleanupUnusedTextures();
	LatteSHRC_CleanupShaderStateCache();
#ifdef ENABLE_OPENGL
	LatteDraw_cleanupAfterFrame();
#endif
	LatteQuery_CancelActiveGPU7Queries();
	LatteBufferCache_notifySwapTVScanBuffer();
	LattePerformanceMonitor_frameBegin();
	if (l_wyWallProf)
	{
		const uint64 l_wyEndTsc = PPCTimer_getRawTsc();
		const uint64 l_wyEndCpuNs = WyPerf_GetThreadCpuNs();
		performanceMonitor.wyFrameLogTsc = l_wyAfterLogTsc - l_wyBeforeLogTsc;
		performanceMonitor.wySwapTotalTsc = l_wyAfterSwapTsc - l_wyBeforeSwapTsc;
		performanceMonitor.wyFramePostTsc = l_wyEndTsc - l_wyAfterSwapTsc;
		s_wyPrevEntryTsc = l_wyEntryTsc;
		s_wyPrevEntryCpuNs = l_wyEntryCpuNs;
		s_wyFrameBeginCpuNs = l_wyEndCpuNs;
	}
	if (WyPerf_FrameCorrEnabled())
		WyPerf_FrameCorrOnSwapExit(PPCTimer_getRawTsc());
}

void LatteRenderTarget_applyTextureColorClear(LatteTexture* texture, uint32 sliceIndex, uint32 mipIndex, float r, float g, float b, float a, uint64 eventCounter)
{
	if (texture->isDepth)
	{
		cemuLog_logDebug(LogType::Force, "Unsupported clear depth as color");
	}
	else
	{
		g_renderer->texture_clearColorSlice(texture, sliceIndex, mipIndex, r, g, b, a);
		LatteTexture_MarkDynamicTextureAsChanged(texture->baseView, sliceIndex, mipIndex, eventCounter);
	}
}

void LatteRenderTarget_applyTextureDepthClear(LatteTexture* texture, uint32 sliceIndex, uint32 mipIndex, bool hasDepthClear, bool hasStencilClear, float depthValue, uint8 stencilValue, uint64 eventCounter)
{
	if(texture->isDepth)
	{
		g_renderer->texture_clearDepthSlice(texture, sliceIndex, mipIndex, hasDepthClear, hasStencilClear, depthValue, stencilValue);
	}
	else
	{
		// clearing a color texture using depth clear
		if (hasStencilClear)
			return; // operation likely not intended as a color clear
		//cemu_assert_debug(!hasStencilClear);
		if (hasDepthClear)
		{
			g_renderer->texture_clearColorSlice(texture, sliceIndex, mipIndex, depthValue, depthValue, depthValue, depthValue);
		}

	}
	LatteTexture_MarkDynamicTextureAsChanged(texture->baseView, sliceIndex, mipIndex, eventCounter);
}

void LatteRenderTarget_itHLEClearColorDepthStencil(uint32 clearMask,

												   MPTR colorBufferMPTR, Latte::E_GX2SURFFMT colorBufferFormat, Latte::E_HWTILEMODE colorBufferTilemode, uint32 colorBufferWidth, uint32 colorBufferHeight, uint32 colorBufferPitch, uint32 colorBufferViewFirstSlice, uint32 colorBufferViewNumSlice,
												   MPTR depthBufferMPTR, Latte::E_GX2SURFFMT depthBufferFormat, Latte::E_HWTILEMODE depthBufferTileMode, sint32 depthBufferWidth, sint32 depthBufferHeight, sint32 depthBufferPitch, sint32 depthBufferViewFirstSlice, sint32 depthBufferViewNumSlice,
												   float r, float g, float b, float a, float clearDepth, uint32 clearStencil)
{
	WyHleTimer wyHleT(0); // OE350b
	uint32 depthBufferMipIndex = 0; // todo
	uint32 colorBufferMipIndex = 0; // todo

	bool hasColorClear = (clearMask & 1);
	bool hasDepthClear = (clearMask & 2);
	bool hasStencilClear = (clearMask & 4);

	// extract swizzle offset from pointer
	uint32 colorBufferSwizzle = 0;
	uint32 depthBufferSwizzle = 0;
	if (Latte::TM_IsMacroTiled(colorBufferTilemode))
	{
		colorBufferSwizzle = (colorBufferMPTR >> 8) & 7;
		colorBufferMPTR = colorBufferMPTR & ~(7 << 8);
	}
	if (Latte::TM_IsMacroTiled(depthBufferTileMode))
	{
		depthBufferSwizzle = (depthBufferMPTR >> 8) & 7;
		depthBufferMPTR = depthBufferMPTR & ~(7 << 8);
	}

	cemu_assert_debug(colorBufferViewNumSlice <= 1);
	cemu_assert_debug(depthBufferViewNumSlice <= 1);

	// clear color buffer (if flag set)
	uint64 eventCounter = LatteTexture_getNextUpdateEventCounter();
	if ((clearMask & 1) != 0 && colorBufferMPTR != MPTR_NULL && colorBufferWidth > 0 && colorBufferHeight > 0)
	{
		// clear color
		sint32 searchIndex = 0;
		bool targetFound = false;
		while (true)
		{
			LatteTextureView* colorView = LatteTC_LookupTextureByData(colorBufferMPTR, colorBufferWidth, colorBufferHeight, colorBufferPitch, 0, 1, colorBufferViewFirstSlice, 1, &searchIndex);
			if (!colorView)
				break;
			if (Latte::GetFormatBits(colorBufferFormat) != Latte::GetFormatBits(colorView->baseTexture->format))
				continue;

			if (colorView->baseTexture->pitch == colorBufferPitch && colorView->baseTexture->height == colorBufferHeight)
				targetFound = true;

			LatteRenderTarget_applyTextureColorClear(colorView->baseTexture, colorBufferViewFirstSlice, colorBufferMipIndex, r, g, b, a, eventCounter);

		}
		if (targetFound == false)
		{
			// create new texture with matching format
			cemu_assert_debug(colorBufferViewNumSlice <= 1);
			LatteTextureView* newColorView = LatteTexture_CreateMapping(colorBufferMPTR, MPTR_NULL, colorBufferWidth, colorBufferHeight, colorBufferViewFirstSlice+1, colorBufferPitch, colorBufferTilemode, colorBufferSwizzle, 0, 1, colorBufferViewFirstSlice, 1, colorBufferFormat, colorBufferViewFirstSlice > 0 ? Latte::E_DIM::DIM_2D_ARRAY : Latte::E_DIM::DIM_2D, Latte::E_DIM::DIM_2D, false);
			LatteRenderTarget_applyTextureColorClear(newColorView->baseTexture, colorBufferViewFirstSlice, colorBufferMipIndex, r, g, b, a, eventCounter);
		}
	}
	// clear depth or stencil buffer (if flag set)
	if ((hasDepthClear || hasStencilClear) && depthBufferMPTR != MPTR_NULL)
	{
		std::vector<LatteTexture*> list_depthClearTextures;
		LatteTC_LookupTexturesByPhysAddr(depthBufferMPTR, list_depthClearTextures);
		bool foundMatchingDepthBuffer = false;
		// todo - support for clearing depth mips?
		cemu_assert_debug(depthBufferViewNumSlice == 1);

		for (auto& texItr : list_depthClearTextures)
		{
			// only clear depth buffers if they are smaller
			if (texItr->pitch > depthBufferPitch)
				continue;
			if (depthBufferViewFirstSlice >= texItr->depth)
				continue; // slice out of range

			if (texItr->pitch == depthBufferPitch && texItr->height == depthBufferHeight)
				foundMatchingDepthBuffer = true;

			// G-2B Round 54 (G34): skip clearing non-depth alias textures (e.g. stale UI/temp color textures
			// overlapping a depth pool) if they were already cleared with the exact same depth value and have
			// not been written/updated since.
			if (!texItr->isDepth && hasDepthClear && !hasStencilClear &&
				texItr->wyDepthAliasClearEv != 0 &&
				texItr->lastUpdateEventCounter <= texItr->wyDepthAliasClearEv &&
				texItr->wyDepthAliasClearVal == clearDepth &&
				texItr->wyDepthAliasClearSlice == (uint32)depthBufferViewFirstSlice)
			{
				continue;
			}

			// todo - calculate actual sliceIndex and mipIndex since the textures in list_depthClearTextures dont necessarily share the same base
			LatteRenderTarget_applyTextureDepthClear(texItr, depthBufferViewFirstSlice, depthBufferMipIndex, hasDepthClear, hasStencilClear, clearDepth, clearStencil, eventCounter);
			if (!texItr->isDepth && hasDepthClear && !hasStencilClear)
			{
				texItr->wyDepthAliasClearEv = eventCounter;
				texItr->wyDepthAliasClearVal = clearDepth;
				texItr->wyDepthAliasClearSlice = (uint32)depthBufferViewFirstSlice;
			}
		}

		if (foundMatchingDepthBuffer == false)
		{
			LatteTextureView* newDepthBufferView = LatteMRT_CreateDepthBuffer(depthBufferMPTR, depthBufferWidth, depthBufferHeight, depthBufferPitch, depthBufferTileMode, (Latte::E_GX2SURFFMT)depthBufferFormat, depthBufferSwizzle, depthBufferViewFirstSlice);
			LatteRenderTarget_applyTextureDepthClear(newDepthBufferView->baseTexture, depthBufferViewFirstSlice, depthBufferMipIndex, hasDepthClear, hasStencilClear, clearDepth, clearStencil, eventCounter);
		}
	}
}

sint32 _currentOutputImageWidth = 0;
sint32 _currentOutputImageHeight = 0;
// Last visible (requested) scanout dimensions per physical scan buffer. Used when a
// surface is presented directly (e.g. the Pad present path in VulkanRenderer::SwapBuffers)
// without going through the scan-copy call that carries the unpadded size.
static uint32 s_lastTVVisibleWidth = 0;
static uint32 s_lastTVVisibleHeight = 0;
static uint32 s_lastPadVisibleWidth = 0;
static uint32 s_lastPadVisibleHeight = 0;
static uint32 s_lastTVScanPhys = 0;
static uint32 s_lastPadScanPhys = 0;

// The present heuristics (lastTV / activeC0 substitution) can lock onto a stale
// or UI-only render target. Keep them available for diagnosis but present the
// exact source requested by the game by default.
static constexpr bool kUsePresentHeuristics = false;

void LatteRenderTarget_getScreenImageArea(sint32* x, sint32* y, sint32* width, sint32* height, sint32* fullWidth, sint32* fullHeight, bool padView)
{
	int w, h;
	if(padView && WindowSystem::IsPadWindowOpen())
		WindowSystem::GetPadWindowPhysSize(w, h);
	else
		WindowSystem::GetWindowPhysSize(w, h);

	sint32 scaledOutputX;
	sint32 scaledOutputY;
	if (GetConfig().fullscreen_scaling == kKeepAspectRatio)
	{
		const sint32 srcW = std::max(_currentOutputImageWidth, 1);
		const sint32 srcH = std::max(_currentOutputImageHeight, 1);
		// calculate maximum possible resolution with intact aspect ratio (round to nearest pixel)
		scaledOutputX = w;
		scaledOutputY = (sint32)(((sint64)srcH * w + srcW / 2) / srcW);
		if (scaledOutputY > h)
		{
			scaledOutputX = (sint32)(((sint64)srcW * h + srcH / 2) / srcH);
			scaledOutputY = h;
		}
		// If the aspect ratio only misses the window by integer rounding (<1px), fill the
		// surface instead of leaving a 1px black seam around windowed surfaces.
		if (scaledOutputX >= w - 1 && scaledOutputY >= h - 1)
		{
			scaledOutputX = w;
			scaledOutputY = h;
		}
	}
	else
	{
		scaledOutputX = w;
		scaledOutputY = h;
	}

	*x = (w - scaledOutputX) / 2;
	*y = (h - scaledOutputY) / 2;
	*width = scaledOutputX;
	*height = scaledOutputY;
	if (fullWidth)
		*fullWidth = w;
	if (fullHeight)
		*fullHeight = h;
}

void LatteRenderTarget_copyToBackbuffer(LatteTextureView* textureView, bool isPadView, sint32 sourceVisibleWidth, sint32 sourceVisibleHeight)
{
	if (kUsePresentHeuristics && !isPadView && textureView->baseTexture->physAddress == 0xF4000800 && LatteRenderTarget_isLastTVContentActive())
	{
		uint32 lastTVPhys = s_lastTVColorPhys.load();
		if (cemuLog_spam()) cemuLog_log(LogType::Force, "BackbufferTVCheck: srcPhys={:08x} lastTV={:08x} lastTVActive=1", textureView->baseTexture->physAddress, lastTVPhys);
		if (lastTVPhys != 0 && lastTVPhys != 0xF4000800)
		{
			std::vector<LatteTexture*> lastTVTextures;
			LatteTC_LookupTexturesByPhysAddr(lastTVPhys, lastTVTextures);
			if (!lastTVTextures.empty() && lastTVTextures[0]->baseView)
			{
				textureView = lastTVTextures[0]->baseView;
				if (cemuLog_spam()) cemuLog_log(LogType::Force, "BackbufferUseLastTV: lastTVPhys={:08x} {}x{}", lastTVPhys, textureView->baseTexture->width, textureView->baseTexture->height);
			}
		}
	}
	// make sure texture is updated to latest data in cache
	if (textureView->baseTexture->physAddress == 0xF4000800)
	{
		WyHleTimer wyHleTexUp(7); // OE350b: scanCpy texture re-upload cost
		LatteTexture_UpdateDataToLatest(textureView->baseTexture);
	}
	if (isPadView)
		LatteRenderTarget_setPadSurfacePhys(textureView->baseTexture->physAddress);
	// mark source texture as still in use
	LatteTC_MarkTextureStillInUse(textureView->baseTexture);

	sint32 effectiveWidth, effectiveHeight;
	textureView->baseTexture->GetEffectiveSize(effectiveWidth, effectiveHeight, 0);
	{
		static std::atomic<uint32> s_copyLog{0};
	uint32 copyIndex = s_copyLog.fetch_add(1);
		if (copyIndex < 20 || (copyIndex % 300) == 0)
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "BackbufferCopy#{} pad={} phys={:08x} fmt={:04x} {}x{} lastUpdate={} tile={}", copyIndex, isPadView, textureView->baseTexture->physAddress, (uint32)textureView->baseTexture->format, effectiveWidth, effectiveHeight, textureView->baseTexture->lastUpdateEventCounter, (uint32)textureView->baseTexture->tileMode);
		if (!isPadView && copyIndex == 1500 && textureView->baseTexture->physAddress == 0xf4000800)
		{
			FILE* dumpFile = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/screenbuf_1500.rgba", "wb");
			if (dumpFile)
			{
				fwrite(memory_getPointerFromVirtualOffset(0xf4000800), 1, effectiveWidth * effectiveHeight * 4, dumpFile);
				fclose(dumpFile);
				if (cemuLog_spam()) cemuLog_log(LogType::Force, "ScreenbufDump: wrote {}x{} at copyIndex {}", effectiveWidth, effectiveHeight, copyIndex);
			}
		}
	}
	// Scan buffers are often allocated with alignment padding (e.g. TV 1920x1088 for a
	// 1920x1080 image, DRC 864x480 for 854x480). Those extra rows/columns are black and
	// must not be presented as part of the image, otherwise keep-aspect scaling shrinks
	// the picture and leaves a black seam around windowed surfaces.
	sint32 visibleW = sourceVisibleWidth;
	sint32 visibleH = sourceVisibleHeight;
	if (visibleW <= 0 || visibleH <= 0)
	{
		const uint32 phys = textureView->baseTexture->physAddress;
		if (isPadView && s_lastPadVisibleWidth > 0 && s_lastPadVisibleHeight > 0 &&
			(s_lastPadScanPhys == 0 || s_lastPadScanPhys == phys))
		{
			visibleW = (sint32)s_lastPadVisibleWidth;
			visibleH = (sint32)s_lastPadVisibleHeight;
		}
		else if (!isPadView && s_lastTVVisibleWidth > 0 && s_lastTVVisibleHeight > 0 &&
			(s_lastTVScanPhys == 0 || s_lastTVScanPhys == phys))
		{
			visibleW = (sint32)s_lastTVVisibleWidth;
			visibleH = (sint32)s_lastTVVisibleHeight;
		}
	}
	sint32 presentSourceWidth = effectiveWidth;
	sint32 presentSourceHeight = effectiveHeight;
	if (visibleW > 0 && visibleH > 0 &&
		visibleW <= effectiveWidth && visibleH <= effectiveHeight &&
		(visibleW < effectiveWidth || visibleH < effectiveHeight) &&
		!textureView->baseTexture->overwriteInfo.hasResolutionOverwrite)
	{
		const sint32 padX = effectiveWidth - visibleW;
		const sint32 padY = effectiveHeight - visibleH;
		if (padX <= 64 && padY <= 64)
		{
			presentSourceWidth = visibleW;
			presentSourceHeight = visibleH;
		}
	}
	_currentOutputImageWidth = presentSourceWidth;
	_currentOutputImageHeight = presentSourceHeight;

	sint32 imageX, imageY;
	sint32 imageWidth, imageHeight;
	sint32 fullscreenWidth, fullscreenHeight;

	LatteRenderTarget_getScreenImageArea(&imageX, &imageY, &imageWidth, &imageHeight, &fullscreenWidth, &fullscreenHeight, isPadView);

	bool clearBackground = false;
	if (imageWidth != fullscreenWidth || imageHeight != fullscreenHeight)
		clearBackground = true;

	bool renderUpsideDown = ActiveSettings::RenderUpsideDownEnabled();
#ifdef __ANDROID__
	{
		static std::atomic<uint32> s_wyBbLogN{0};
		char wyBbProp[PROP_VALUE_MAX] = { 0 };
		const bool wyBbDump = __system_property_get("debug.andwellu.bbdump", wyBbProp) > 0 && wyBbProp[0] == '1';
		const bool wyBbLog = wyBbDump || (__system_property_get("debug.andwellu.bblog", wyBbProp) > 0 && wyBbProp[0] == '1');
		if (wyBbLog)
		{
			const uint32 wyBbN = s_wyBbLogN.fetch_add(1, std::memory_order_relaxed);
			if (wyBbN < 30 || wyBbDump)
				cemuLog_log(LogType::Force, "WYBBLOG #{} pad={} phys={:08x} fmt={:04x} eff={}x{} vis={}x{} src={}x{} area={},{},{},{} full={}x{} tile={} overwrite={}",
					wyBbN, isPadView, textureView->baseTexture->physAddress, (uint32)textureView->baseTexture->format,
					effectiveWidth, effectiveHeight, visibleW, visibleH, presentSourceWidth, presentSourceHeight,
					imageX, imageY, imageWidth, imageHeight, fullscreenWidth, fullscreenHeight,
					(uint32)textureView->baseTexture->tileMode, textureView->baseTexture->overwriteInfo.hasResolutionOverwrite ? 1 : 0);
			static std::atomic<bool> s_wyBbDumped{false};
			if (wyBbDump && !s_wyBbDumped.exchange(true))
			{
				FILE* dumpFile = fopen("/storage/emulated/0/Android/data/dev.andwellu.emulator.debug/files/bbdump.rgba", "wb");
				if (dumpFile)
				{
					void* srcPtr = memory_getPointerFromVirtualOffset(textureView->baseTexture->physAddress);
					if (srcPtr)
						fwrite(srcPtr, 1, (size_t)effectiveWidth * (size_t)effectiveHeight * 4, dumpFile);
					fclose(dumpFile);
				}
			}
		}
	}
#endif
	// Android uses a positive-height viewport for the final blit (Adreno cannot handle negative height here).
	// The scanout source is already stored in the normal PC orientation, so no extra
	// UV flip is needed here. Flipping only the shader produced a 180-degree image.
#ifdef __ANDROID__
	renderUpsideDown = false;
#endif
	// force disable bicubic scaling if output resolution is equal/smaller than input resolution
	const bool downscaling = (imageWidth <= effectiveWidth || imageHeight <= effectiveHeight);
	// check for graphic pack shaders
	RendererOutputShader* shader = nullptr;
	LatteTextureView::MagFilter filter = LatteTextureView::MagFilter::kLinear;
	for(const auto& gp : GraphicPack2::GetActiveGraphicPacks())
	{
		if(downscaling)
		{
			shader = gp->GetDownscalingShader(renderUpsideDown);
			if (shader)
			{
				filter = gp->GetDownscalingMagFilter();
				break;
			}
		}
		else
		{
			shader = gp->GetUpscalingShader(renderUpsideDown);
			if (shader)
			{
				filter = gp->GetUpscalingMagFilter();
				break;
			}
		}

		shader = gp->GetOuputShader(renderUpsideDown);
		if (shader)
		{
			filter = downscaling ? gp->GetDownscalingMagFilter() : gp->GetUpscalingMagFilter();
			break;
		}
	}

	if (shader == nullptr)
	{
		sint32 scaling_filter = downscaling ? GetConfig().downscale_filter : GetConfig().upscale_filter;

		if (scaling_filter == kLinearFilter)
		{
			if(renderUpsideDown)
				shader = RendererOutputShader::s_copy_shader_ud;
			else
				shader = RendererOutputShader::s_copy_shader;

			filter = LatteTextureView::MagFilter::kLinear;
		}
		else if (scaling_filter == kBicubicFilter)
		{
			if (renderUpsideDown)
				shader = RendererOutputShader::s_bicubic_shader_ud;
			else
				shader = RendererOutputShader::s_bicubic_shader;

			filter = LatteTextureView::MagFilter::kLinear;
		}
		else if (scaling_filter == kBicubicHermiteFilter)
		{
			if (renderUpsideDown)
				shader = RendererOutputShader::s_hermit_shader_ud;
			else
				shader = RendererOutputShader::s_hermit_shader;

			filter = LatteTextureView::MagFilter::kLinear;
		}
		else if (scaling_filter == kNearestNeighborFilter)
		{
			if (renderUpsideDown)
				shader = RendererOutputShader::s_copy_shader_ud;
			else
				shader = RendererOutputShader::s_copy_shader;

			filter = LatteTextureView::MagFilter::kNearestNeighbor;
		}
	}
	cemu_assert(shader);
	{
		WyHleTimer wyHleT(8); // OE350b: scanCpy backbuffer quad (acquire+submit+record)
		g_renderer->DrawBackbufferQuad(textureView, shader, filter==LatteTextureView::MagFilter::kLinear, imageX, imageY, imageWidth, imageHeight, isPadView, clearBackground, presentSourceWidth, presentSourceHeight);
	}
	g_renderer->HandleScreenshotRequest(textureView, isPadView);
	{
		WyHleTimer wyHleT(9); // OE350b: scanCpy imgui/overlay
		if (!g_renderer->ImguiBegin(!isPadView))
			return;
		swkbd_render(!isPadView);
		nn::erreula::render(!isPadView);
		LatteOverlay_render(isPadView);
		g_renderer->ImguiEnd();
	}
}

void LatteRenderTarget_itHLECopyColorBufferToScanBuffer(MPTR colorBufferPtr, uint32 colorBufferWidth, uint32 colorBufferHeight, uint32 colorBufferSliceIndex, uint32 colorBufferFormat, uint32 colorBufferPitch, Latte::E_HWTILEMODE colorBufferTilemode, uint32 colorBufferSwizzle, uint32 renderTarget)
{
	WyHleTimer wyHleT(2); // OE350b
	{
		static std::atomic<uint32> s_scanCopyLog{0};
		uint32 callIndex = s_scanCopyLog.fetch_add(1);
		if (callIndex < 40 || colorBufferWidth >= 1920 || colorBufferHeight >= 1080 || colorBufferPtr == 0xF4000800)
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "CopyColorBufferToScanBuffer#{} phys={:08x} {}x{} fmt={:04x} rt={:08x}", callIndex, colorBufferPtr, colorBufferWidth, colorBufferHeight, colorBufferFormat, renderTarget);
	}
	cemu_assert_debug(colorBufferSliceIndex == 0); // todo - support for non-zero slice
	LatteTextureView* texView = LatteTC_GetTextureSliceViewOrTryCreate(colorBufferPtr, MPTR_NULL, (Latte::E_GX2SURFFMT)colorBufferFormat, colorBufferTilemode, colorBufferWidth, colorBufferHeight, 1, colorBufferPitch, colorBufferSwizzle, 0, 0, true);
	if (!texView)
	{
		// OE349o49: scan copy found no texture mapping - sample-log the full parameters
		static std::atomic<uint32> s_o49NullLog{0};
		uint32 o49NullIdx = s_o49NullLog.fetch_add(1);
		if (o49NullIdx < 20 || (o49NullIdx % 600) == 0)
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o49: ScanCopyNoView phys={:08x} {}x{} pitch={} tile={} swz={} n={}", colorBufferPtr, colorBufferWidth, colorBufferHeight, colorBufferPitch, (uint32)colorBufferTilemode, colorBufferSwizzle, o49NullIdx);
		return;
	}
	// OE349o49: same-phys alias convergence - present the most recently GPU-updated texture.
	// MH3G TV scan buffers exist as two aliases (GX2CopySurface dst 1920x1088 vs scan-copy exact
	// view 1920x1080). Presenting the exact alias shows a never-updated stale texture (black TV)
	// while the GPU blit keeps writing the 1088-high alias. Restrict to compatible 2D color aliases
	// (same format, same width, height within 16px tile padding) so an unrelated same-phys intermediate
	// buffer (e.g. R11G11B10_FLOAT HDR RT aliasing an R10G10B10A2_UNORM scanbuffer during loading)
	// cannot hijack scanout.
	{
		std::vector<LatteTexture*> o49PhysTex;
		LatteTC_LookupTexturesByPhysAddr(colorBufferPtr, o49PhysTex);
		const Latte::E_GX2SURFFMT reqFmt = (Latte::E_GX2SURFFMT)colorBufferFormat;
		const sint32 reqMaxH = (sint32)((colorBufferHeight + 15u) & ~15u);
		LatteTexture* o49Best = texView->baseTexture;
		for (auto* o49T : o49PhysTex)
		{
			if (!o49T || !o49T->baseView)
				continue;
			if (o49T->isDepth || o49T->dim != Latte::E_DIM::DIM_2D || o49T->format != reqFmt)
				continue;
			if (o49T->width != (sint32)colorBufferWidth || o49T->height < (sint32)colorBufferHeight || o49T->height > reqMaxH)
				continue;
			if (o49T->lastUpdateEventCounter > o49Best->lastUpdateEventCounter)
				o49Best = o49T;
		}
		if (o49Best && o49Best != texView->baseTexture)
		{
			static std::atomic<uint32> s_o49AliasLog{0};
			uint32 o49AliasIdx = s_o49AliasLog.fetch_add(1);
			if (o49AliasIdx < 20 || (o49AliasIdx % 600) == 0)
				if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o49: AliasSwitch copyPhys={:08x} old={:08x}({}x{} fmt={:04x} lu={}) new={:08x}({}x{} fmt={:04x} lu={}) n={}",
					colorBufferPtr, texView->baseTexture->physAddress, texView->baseTexture->width, texView->baseTexture->height, (uint32)texView->baseTexture->format, texView->baseTexture->lastUpdateEventCounter,
					o49Best->physAddress, o49Best->width, o49Best->height, (uint32)o49Best->format, o49Best->lastUpdateEventCounter, o49AliasIdx);
			texView = o49Best->baseView;
		}
	}
	LatteTextureView* activeC0 = LatteMRT::GetColorAttachment(0);
	if (kUsePresentHeuristics && activeC0)
	{
		if (cemuLog_spam()) cemuLog_log(LogType::Force, "ScanActiveC0: copyPhys={:08x} activePhys={:08x} activeFmt={:04x} active={}x{}", colorBufferPtr, activeC0->baseTexture->physAddress, (uint32)activeC0->baseTexture->format, activeC0->baseTexture->width, activeC0->baseTexture->height);
		if (activeC0->baseTexture->physAddress != colorBufferPtr &&
			activeC0->baseTexture->width == (sint32)colorBufferWidth &&
			activeC0->baseTexture->height == (sint32)colorBufferHeight &&
			activeC0->baseTexture->format == (Latte::E_GX2SURFFMT)colorBufferFormat &&
			!activeC0->baseTexture->isDepth)
		{
			texView = activeC0;
		}
	}
	if (kUsePresentHeuristics && colorBufferPtr == 0xF4000800 && colorBufferWidth == 1920 && colorBufferHeight == 1080 && LatteRenderTarget_isLastTVContentActive())
	{
		uint32 lastTVPhys = s_lastTVColorPhys.load();
		if (lastTVPhys != 0 && lastTVPhys != colorBufferPtr)
		{
			std::vector<LatteTexture*> lastTVTextures;
			LatteTC_LookupTexturesByPhysAddr(lastTVPhys, lastTVTextures);
			if (!lastTVTextures.empty() && lastTVTextures[0]->baseView)
			{
				texView = lastTVTextures[0]->baseView;
				if (cemuLog_spam()) cemuLog_log(LogType::Force, "ScanPresentLastTV: copyPhys={:08x} lastTVPhys={:08x} {}x{}", colorBufferPtr, lastTVPhys, texView->baseTexture->width, texView->baseTexture->height);
			}
		}
	}

	auto getVPADScreenActive = [](size_t n) -> std::pair<bool, bool> {
		auto controller = InputManager::instance().get_vpad_controller(n);
		if (!controller)
			return {false,false};
		auto pressed = controller->is_screen_active();
		auto toggle = controller->is_screen_active_toggle();
		return {pressed && !toggle, pressed && toggle};
	};

	const bool tabPressed = WindowSystem::IsKeyDown(WindowSystem::PlatformKeyCodes::TAB);
	const bool ctrlPressed = WindowSystem::IsKeyDown(WindowSystem::PlatformKeyCodes::LCONTROL);
	const auto [vpad0Active, vpad0Toggle] = getVPADScreenActive(0);
	const auto [vpad1Active, vpad1Toggle] = getVPADScreenActive(1);

	const bool altScreenRequested = (!ctrlPressed && tabPressed) || vpad0Active || vpad1Active;
	const bool togglePressed = (ctrlPressed && tabPressed) || vpad0Toggle || vpad1Toggle;
	static bool togglePressedLast = false;

	bool& isDRCPrimary = LatteGPUState.isDRCPrimary;

	if(togglePressed && !togglePressedLast)
		isDRCPrimary = !isDRCPrimary;
	togglePressedLast = togglePressed;

	bool showDRC = swkbd_hasKeyboardInputHook() == false && (isDRCPrimary ^ altScreenRequested);
	const uint32 l_drcFrame = LatteGPUState.frameCounter;
	WyDrcSkip_SetDrcVisible(showDRC || g_renderer->IsPadWindowActive());
	if ((renderTarget & RENDER_TARGET_DRC) && !(renderTarget & RENDER_TARGET_TV))
	{
		if (LatteTexture_IsDrcTrackable(texView->baseTexture))
		{
			uint32 l_drcStart = 0, l_drcSize = 0;
			LatteTexture_GetPhysicalRange(texView->baseTexture, l_drcStart, l_drcSize);
			WyDrcSkip_NoteDrcPresent(l_drcStart, l_drcSize, l_drcFrame);
		}
	}
	if (renderTarget & RENDER_TARGET_TV)
	{
		uint32 l_tvStart = 0, l_tvSize = 0;
		LatteTexture_GetPhysicalRange(texView->baseTexture, l_tvStart, l_tvSize);
		WyDrcSkip_NoteTvPresent(l_tvStart, l_tvSize, l_drcFrame);
	}
	{
		static std::atomic<uint32> s_drcLogFrame{ 0 };
		if (l_drcFrame > 0 && (l_drcFrame % 1000u) == 0u && s_drcLogFrame.exchange(l_drcFrame) != l_drcFrame)
		{
			auto& dst = WyDrcSkip_GetState();
			cemuLog_log(LogType::Force, "WYDRCSKIP sum: f={} en={} vis={} probe={} shot={} tracked={} skipDraws={} skipCopies={} taints={}",
				l_drcFrame, WyDrcSkip_Enabled() ? 1 : 0, dst.drcVisible.load() ? 1 : 0,
				dst.padProbePending.load() ? 1 : 0, dst.screenshotPending.load() ? 1 : 0,
				dst.activeTrackedCount.load(), dst.skipDraws.load(), dst.skipCopies.load(), dst.taints.load());
			std::lock_guard<std::mutex> lk(dst.mtx);
			for (uint32 i = 0; i < WyDrcSkipState::kMaxEntries; ++i)
			{
				const auto& e = dst.entries[i];
				if (e.phys != 0)
					cemuLog_log(LogType::Force, "WYDRCSKIP ent[{}]: phys={:08x} streak={} drc={} tv={} rd={}",
						i, e.phys, e.drcStreak, e.lastDrcFrame, e.lastTvFrame, e.lastNonDrcReadFrame);
			}
		}
	}

	if (renderTarget & RENDER_TARGET_DRC)
	{
		// Record the DRC source even when the Pad window is not open yet. The
		// pixel probe needs this address to decide whether a Pad window should be
		// created at all; gating the copy on IsPadWindowActive() would deadlock.
		if (colorBufferWidth > 0 && colorBufferHeight > 0)
		{
			s_lastPadVisibleWidth = colorBufferWidth;
			s_lastPadVisibleHeight = colorBufferHeight;
			s_lastPadScanPhys = texView->baseTexture->physAddress;
		}
		LatteRenderTarget_setPadSurfacePhys(texView->baseTexture->physAddress);
		if (g_renderer->IsPadWindowActive())
			LatteRenderTarget_copyToBackbuffer(texView, true, colorBufferWidth, colorBufferHeight);
	}
	if (((renderTarget & RENDER_TARGET_TV) && !showDRC) || ((renderTarget & RENDER_TARGET_DRC) && showDRC))
	{
		if (renderTarget & RENDER_TARGET_TV)
		{
			if (colorBufferWidth > 0 && colorBufferHeight > 0)
			{
				s_lastTVVisibleWidth = colorBufferWidth;
				s_lastTVVisibleHeight = colorBufferHeight;
				s_lastTVScanPhys = texView->baseTexture->physAddress;
			}
		}
		LatteRenderTarget_copyToBackbuffer(texView, false, colorBufferWidth, colorBufferHeight);
	}
}



// returns the current size of the virtual viewport (not the same as effective size, which can be influenced by texture rules)
void LatteRenderTarget_GetCurrentVirtualViewportSize(sint32* viewportWidth, sint32* viewportHeight)
{
	*viewportWidth = sLatteRenderTargetState.currentGuestViewport.width;
	*viewportHeight = sLatteRenderTargetState.currentGuestViewport.height;
}

void LatteRenderTarget_updateViewport()
{
	float vpWidth = LatteGPUState.contextNew.PA_CL_VPORT_XSCALE.get_SCALE() / 0.5f;
	float vpX = LatteGPUState.contextNew.PA_CL_VPORT_XOFFSET.get_OFFSET() - LatteGPUState.contextNew.PA_CL_VPORT_XSCALE.get_SCALE();
	float vpHeight = LatteGPUState.contextNew.PA_CL_VPORT_YSCALE.get_SCALE() / -0.5f;
	float vpY = LatteGPUState.contextNew.PA_CL_VPORT_YOFFSET.get_OFFSET() + LatteGPUState.contextNew.PA_CL_VPORT_YSCALE.get_SCALE();

	bool halfZ = LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_DX_CLIP_SPACE_DEF();

	// calculate near/far
	float farZ;
	float nearZ;
	float s = LatteGPUState.contextNew.PA_CL_VPORT_ZSCALE.get_SCALE();
	float b = LatteGPUState.contextNew.PA_CL_VPORT_ZOFFSET.get_OFFSET();
	if (halfZ == false)
	{
		farZ = s + b;
		nearZ = b - s;
	}
	else
	{
		farZ = s + b;
		nearZ = b;
	}

	sLatteRenderTargetState.currentGuestViewport.width = vpWidth;
	sLatteRenderTargetState.currentGuestViewport.height = vpHeight;
	if (sLatteRenderTargetState.renderTargetIsResized)
	{
		vpX *= ((float)sLatteRenderTargetState.currentEffectiveSize.width / (float)sLatteRenderTargetState.currentRenderSize.width);
		vpY *= ((float)sLatteRenderTargetState.currentEffectiveSize.height / (float)sLatteRenderTargetState.currentRenderSize.height);
		vpWidth *= ((float)sLatteRenderTargetState.currentEffectiveSize.width / (float)sLatteRenderTargetState.currentRenderSize.width);
		vpHeight *= ((float)sLatteRenderTargetState.currentEffectiveSize.height / (float)sLatteRenderTargetState.currentRenderSize.height);
	}
	g_renderer->renderTarget_setViewport(vpX, vpY, vpWidth, vpHeight, nearZ, farZ, halfZ);
}

void LatteRenderTarget_updateScissorBox()
{
	// update scissor box
	uint32 scissorX = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_TL.get_TL_X();
	uint32 scissorY = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_TL.get_TL_Y();
	uint32 scissorWidth = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_BR.get_BR_X() - scissorX;
	uint32 scissorHeight = LatteGPUState.contextNew.PA_SC_GENERIC_SCISSOR_BR.get_BR_Y() - scissorY;
	if( sLatteRenderTargetState.renderTargetIsResized )
	{
		scissorX = (sint32)((float)scissorX * ((float)sLatteRenderTargetState.currentEffectiveSize.width / (float)sLatteRenderTargetState.currentRenderSize.width));
		scissorY = (sint32)((float)scissorY * ((float)sLatteRenderTargetState.currentEffectiveSize.height / (float)sLatteRenderTargetState.currentRenderSize.height));
		scissorWidth = (sint32)((float)scissorWidth * ((float)sLatteRenderTargetState.currentEffectiveSize.width / (float)sLatteRenderTargetState.currentRenderSize.width));
		scissorHeight = (sint32)((float)scissorHeight * ((float)sLatteRenderTargetState.currentEffectiveSize.height / (float)sLatteRenderTargetState.currentRenderSize.height));
	}

	if( scissorX != prevScissorX || scissorY != prevScissorY || scissorWidth != prevScissorWidth || scissorHeight != prevScissorHeight )
	{
		g_renderer->renderTarget_setScissor(scissorX, scissorY, scissorWidth, scissorHeight);
		prevScissorX = scissorX;
		prevScissorY = scissorY;
		prevScissorWidth = scissorWidth;
		prevScissorHeight = scissorHeight;
	}
}

void LatteRenderTarget_unloadAll()
{
	if (g_emptyFBO)
	{
		LatteMRT::DeleteCachedFBO(g_emptyFBO);
		g_emptyFBO = nullptr;
	}
}
