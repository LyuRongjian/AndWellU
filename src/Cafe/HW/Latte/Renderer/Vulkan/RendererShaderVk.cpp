#include "Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WySpirvDepthOnlyGuard.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WySpirvPosEval.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WySubpassPp.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyR17DiagProbes.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "config/ActiveSettings.h"
#include "config/CemuConfig.h"
#include "util/helpers/ConcurrentQueue.h"
#include "Cemu/FileCache/FileCache.h"

#include <glslang/Public/ShaderLang.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#if defined(WY_ENABLE_SPIRV_OPT) && WY_ENABLE_SPIRV_OPT
#include <spirv-tools/optimizer.hpp>
#endif
#include "util/helpers/helpers.h"
#include <cmath>
#include <cstring>
#if defined(__ANDROID__)
#include <cerrno>
#include <sys/resource.h>
#include <sys/system_properties.h>
#endif

bool s_isLoadingShadersVk{ false };
class FileCache* s_spirvCache{nullptr};

static bool WySpvFlagEnabled(const char* propName)
{
#if defined(__ANDROID__)
	char p[PROP_VALUE_MAX] = { 0 };
	return __system_property_get(propName, p) > 0 && p[0] == '1';
#else
	(void)propName;
	return false;
#endif
}

static bool WySpvOptEnabled()
{
#if defined(WY_ENABLE_SPIRV_OPT) && WY_ENABLE_SPIRV_OPT
	static const bool s_enabled = []() {
#if defined(__ANDROID__)
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.spvopt", p) > 0 && p[0] == '0')
			return false;
#endif
		return true;
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool WySpvXEnabled()
{
#if defined(WY_ENABLE_SPIRV_OPT) && WY_ENABLE_SPIRV_OPT
	static const bool s_enabled = WySpvFlagEnabled("debug.andwellu.spvx");
	return s_enabled;
#else
	return false;
#endif
}

bool WySpvB1Enabled()
{
	// G-2B Round 57: default ON (opt-out via debug.andwellu.spvb1=0). Disables glslang optimizeSize
	// so SPIR-V uses full speed optimizations (-2.68ms/f WYGPUPROF at 596MHz, Wp95 58.21ms on Odin).
	static const bool s_enabled = []() {
#if defined(__ANDROID__)
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.spvb1", p) > 0 && p[0] == '0')
			return false;
#endif
		return true;
	}();
	return s_enabled;
}

// G-2B Round 61 (G38): Replace branched mul_nonIEEE and clampFI32 helpers with direct
// FMUL/FFMA and clamp (.sat) so Adreno/Mali/PowerVR fuse multiply-adds and keep full wave occupancy.
// Opt-out via debug.andwellu.fastmul=0.
static bool WySpvFastMulEnabled()
{
	// These source-to-source float rewrites alter IEEE edge-case semantics; keep them Android-only.
#if defined(__ANDROID__)
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.fastmul", p) > 0 && p[0] == '0')
			return false;
		return true;
	}();
	return s_enabled;
#else
	return false;
#endif
}

// G-2B Round 62 (G39): Replace 1.0 / sqrt(x) with native inversesqrt(x) (1-cycle SFU RSQ)
// and strip redundant isinf() clamp branches after RCP/RSQ/LOG2.
// Opt-out via debug.andwellu.fastmath2=0.
static bool WySpvFastMath2Enabled()
{
	// Keep fast-math GLSL rewrites Android-only so desktop compilers retain exact semantics.
#if defined(__ANDROID__)
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.fastmath2", p) > 0 && p[0] == '0')
			return false;
		return true;
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool WySpvRewriteFastMath2(std::string& src)
{
	bool changed = false;
	auto replaceAll = [&](const char* from, const char* to) {
		const size_t flen = strlen(from);
		const size_t tlen = strlen(to);
		size_t pos = 0;
		while ((pos = src.find(from, pos)) != std::string::npos)
		{
			src.replace(pos, flen, to);
			pos += tlen;
			changed = true;
		}
	};
	replaceAll("tempResultf = 1.0 / sqrt(", "tempResultf = inversesqrt(");
	replaceAll("if (isinf(tempResultf)) tempResultf = uintBitsToFloat((floatBitsToUint(tempResultf) & 0x80000000u) | 0x7f7fffffu);\r\n", "");
	replaceAll("if( isinf(tempResultf) == true && (floatBitsToInt(tempResultf)&0x80000000) == 0 ) tempResultf = 0.0;\r\n", "");
	replaceAll("else if( isinf(tempResultf) == true && (floatBitsToInt(tempResultf)&0x80000000) != 0 ) tempResultf = -0.0;\r\n", "");
	replaceAll("if( isinf(tempResultf) == true && (floatBitsToInt(tempResultf)&0x80000000) != 0 ) tempResultf = -3.40282347E+38F;\r\n", "");
	replaceAll("else if( isinf(tempResultf) == true && (floatBitsToInt(tempResultf)&0x80000000) == 0 ) tempResultf = 3.40282347E+38F;\r\n", "");
	replaceAll("if( isinf(tempResultf) == true && (floatBitsToInt(tempResultf)&0x80000000) != 0 ) tempResultf = -0.0;\r\n", "");
	replaceAll("else if( isinf(tempResultf) == true && (floatBitsToInt(tempResultf)&0x80000000) == 0 ) tempResultf = 0.0;\r\n", "");
	replaceAll("if( isinf(tempResultf) == true ) tempResultf = -3.40282347E+38F;\r\n", "");
	replaceAll("floatBitsToInt(0.0)", "0");
	replaceAll("floatBitsToInt(1.0)", "0x3f800000");
	return changed;
}

static bool WySpvRewriteFastMath(std::string& src)
{
	// Keep the upstream single-evaluation helper functions (mul_nonIEEE / clampFI32)
	// intact. Replacing them with macros changed NaN*0 and 0x7FFFFFFF/0xFFFFFFFF edge
	// semantics, and even a corrected macro would evaluate its arguments multiple times.
	(void)src;
	return false;
}

bool WySpvB2Enabled()
{
	// Default ON (opt-out via debug.andwellu.spvb2=0). Fail-closed: only injected when
	// WySpvSourceUnsafeForEarly(m_glslCode) is false (no discard/fragDepth/imageStore/SSBO/atomics).
	static const bool s_enabled = []() {
#if defined(__ANDROID__)
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.spvb2", p) > 0 && p[0] == '0')
			return false;
		return true;
#else
		return false;
#endif
	}();
	return s_enabled;
}

// Standard Vulkan SPIR-V RelaxedPrecision (FP16) decoration for fragment-shader color/lighting ALU.
// Preserves full FP32 on BuiltIns, image coordinates/dref/grad/lod/offset, comparisons, branches,
// kill, float->int conversions, and truly non-float-used OpBitcast via fixed-point backward taint closure.
// Default ON at mode 10 (opt-out via debug.andwellu.spvfp16=0).
static int WySpvFp16Mode()
{
#if defined(__ANDROID__)
	static const int s_mode = []() -> int {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.spvfp16", p) <= 0 || p[0] == '\0')
			return 10;
		const int v = std::atoi(p);
		if (v == 0)
			return 0;
		return (v >= 1 && v <= 11) ? v : 10;
	}();
	return s_mode;
#else
	return 0;
#endif
}

static uint32 WySpvInjectRelaxedPrecision(std::vector<uint32>& spv, int mode)
{
	if (mode <= 0 || spv.size() < 5 || spv[0] != 0x07230203u)
		return 0;
	const uint32 bound = spv[3];
	if (bound == 0 || bound > (1u << 20))
		return 0;

	std::vector<uint8> isF32Type(bound, 0);
	std::vector<uint8> isF32OutPtr(bound, 0);
	std::vector<uint8> isF32InPtr(bound, 0);
	std::vector<uint8> isF32FuncPtr(bound, 0);
	std::vector<uint8> isInOrFuncVar(bound, 0);
	std::vector<uint8> alreadyRelaxed(bound, 0);
	std::vector<uint8> protectedId(bound, 0);
	std::vector<uint8> candidateId(bound, 0);
	uint32 glslExtId = 0;
	size_t annotationInsertPos = 5;
	bool foundTypeSection = false;

	// Pass 1: inspect types, annotations, BuiltIns, and protect bitcast/coord/FragDepth operands
	struct InstRef { size_t off; uint16 op; uint16 wc; };
	std::vector<InstRef> funcInsts;
	bool inFunction = false;

	size_t pos = 5;
	while (pos < spv.size())
	{
		const uint32 header = spv[pos];
		const uint16 wc = (uint16)(header >> 16);
		const uint16 op = (uint16)(header & 0xFFFFu);
		if (wc == 0 || pos + wc > spv.size())
			return 0;

		if (!foundTypeSection && (op == 19 || op == 20 || op == 21 || op == 22 || op == 23 || op == 24 ||
			op == 32 || op == 41 || op == 43 || op == 54 || op == 59))
		{
			annotationInsertPos = pos;
			foundTypeSection = true;
		}

		if (op == 11 && wc >= 3) // OpExtInstImport
		{
			const uint32 id = spv[pos + 1];
			const char* name = (const char*)&spv[pos + 2];
			const size_t maxBytes = (size_t)(wc - 2) * 4;
			if (maxBytes >= 12 && strncmp(name, "GLSL.std.450", 12) == 0)
				glslExtId = id;
		}
		else if (op == 71 && wc >= 3) // OpDecorate
		{
			const uint32 target = spv[pos + 1];
			const uint32 dec = spv[pos + 2];
			if (target < bound)
			{
				if (dec == 0) // RelaxedPrecision
					alreadyRelaxed[target] = 1;
				else if (dec == 11) // BuiltIn
					protectedId[target] = 1;
			}
		}
		else if (op == 22 && wc >= 3) // OpTypeFloat
		{
			const uint32 id = spv[pos + 1];
			if (id < bound && spv[pos + 2] == 32u)
				isF32Type[id] = 1;
		}
		else if (op == 23 && wc >= 4) // OpTypeVector
		{
			const uint32 id = spv[pos + 1];
			const uint32 comp = spv[pos + 2];
			if (id < bound && comp < bound && isF32Type[comp])
				isF32Type[id] = 1;
		}
		else if (op == 24 && wc >= 4) // OpTypeMatrix
		{
			const uint32 id = spv[pos + 1];
			const uint32 col = spv[pos + 2];
			if (id < bound && col < bound && isF32Type[col])
				isF32Type[id] = 1;
		}
		else if (op == 32 && wc >= 4) // OpTypePointer
		{
			const uint32 id = spv[pos + 1];
			const uint32 sc = spv[pos + 2];
			const uint32 pt = spv[pos + 3];
			if (id < bound && pt < bound && isF32Type[pt])
			{
				if (sc == 3u) // Output
					isF32OutPtr[id] = 1;
				else if (sc == 1u) // Input
					isF32InPtr[id] = 1;
				else if (sc == 7u) // Function
					isF32FuncPtr[id] = 1;
			}
		}
		else if (op == 59 && wc >= 4) // OpVariable
		{
			const uint32 resType = spv[pos + 1];
			const uint32 resId = spv[pos + 2];
			const uint32 sc = spv[pos + 3];
			if (resId < bound && resType < bound && !protectedId[resId])
			{
				if (sc == 3u && isF32OutPtr[resType])
					candidateId[resId] = 1;
				else if (sc == 1u && isF32InPtr[resType])
					isInOrFuncVar[resId] = 1;
				else if (sc == 7u && isF32FuncPtr[resType])
					isInOrFuncVar[resId] = 1;
			}
		}
		else if (op == 54) // OpFunction
		{
			inFunction = true;
		}
		else if (op == 56) // OpFunctionEnd
		{
			inFunction = false;
		}
		else if (inFunction)
		{
			funcInsts.push_back({ pos, op, wc });
			// Mark direct protected operands (ImageSample coords/Dref, BuiltIn stores/accesses).
			// Note: OpBitcast itself is excluded from candidates, but its float input is NOT protected
			// because Cemu's GPR model wraps float SSA values in floatBitsToInt/intBitsToFloat.
			if ((op == 87 || op == 88 || op == 89 || op == 90 || op == 91 || op == 92 || op == 95 || op == 96 || op == 97) && wc >= 5)
			{
				// Coordinate is operand index 4 (after resType, resId, sampledImage)
				const uint32 coordId = spv[pos + 4];
				if (coordId < bound) protectedId[coordId] = 1;
				if ((op == 89 || op == 90 || op == 97) && wc >= 6) // Dref
				{
					const uint32 drefId = spv[pos + 5];
					if (drefId < bound) protectedId[drefId] = 1;
				}
			}
			else if (op == 65 && wc >= 4) // OpAccessChain
			{
				const uint32 resId = spv[pos + 2];
				const uint32 baseId = spv[pos + 3];
				if (resId < bound && baseId < bound && protectedId[baseId])
					protectedId[resId] = 1;
			}
			else if (op == 62 && wc >= 3) // OpStore
			{
				const uint32 ptrId = spv[pos + 1];
				const uint32 objId = spv[pos + 2];
				if (ptrId < bound && objId < bound && protectedId[ptrId])
					protectedId[objId] = 1;
			}
		}
		pos += wc;
	}
	if (!foundTypeSection)
		return 0;

	// Propagate protection 6 hops backward so entire UV / depth chains (including Input varyings) stay FP32
	for (int hop = 0; hop < 6; ++hop)
	{
		for (auto it = funcInsts.rbegin(); it != funcInsts.rend(); ++it)
		{
			const uint16 op = it->op;
			const uint16 wc = it->wc;
			if (wc < 4) continue;
			if (op == 61) // OpLoad: propagate protection to source pointer / varying
			{
				const uint32 resId = spv[it->off + 2];
				const uint32 ptrId = spv[it->off + 3];
				if (resId < bound && ptrId < bound && protectedId[resId])
					protectedId[ptrId] = 1;
			}
			else if (op == 65) // OpAccessChain: propagate protection to base variable
			{
				const uint32 resId = spv[it->off + 2];
				const uint32 baseId = spv[it->off + 3];
				if (resId < bound && baseId < bound && protectedId[resId])
					protectedId[baseId] = 1;
			}
			else if (op == 127 || op == 129 || op == 131 || op == 133 || op == 136 || op == 142 || op == 148 ||
				op == 79 || op == 80 || op == 81 || op == 169 || op == 245 || op == 12)
			{
				const uint32 resId = spv[it->off + 2];
				if (resId < bound && protectedId[resId])
				{
					const uint32 firstOp = (op == 12) ? 5u : 3u;
					for (uint32 k = firstOp; k < wc; ++k)
					{
						if (op == 79 && k >= 5) break; // OpVectorShuffle literals
						if (op == 81 && k >= 4) break; // OpCompositeExtract indices
						if (op == 245 && ((k - 3) & 1u) != 0) continue; // OpPhi block label
						const uint32 oid = spv[it->off + k];
						if (oid < bound) protectedId[oid] = 1;
					}
				}
			}
		}
	}

	// Non-UV Input varyings (normals, colors, lighting) can be interpolated directly at FP16 in mode 1
	if (mode == 1)
	{
		for (uint32 id = 1; id < bound; ++id)
			if (isInOrFuncVar[id] && !protectedId[id] && !alreadyRelaxed[id])
				candidateId[id] = 1;
	}

	// Pass 2: select safe FP32 fragment instructions to decorate with RelaxedPrecision
	for (const auto& ir : funcInsts)
	{
		if (ir.wc < 4) continue;
		const uint32 resType = spv[ir.off + 1];
		const uint32 resId = spv[ir.off + 2];
		if (resType >= bound || resId >= bound || !isF32Type[resType] || protectedId[resId] || alreadyRelaxed[resId])
			continue;

		bool ok = false;
		switch (ir.op)
		{
		case 61:  // OpLoad from non-protected Input/Function varying
			if (mode == 1)
			{
				const uint32 ptrId = spv[ir.off + 3];
				if (ptrId < bound && isInOrFuncVar[ptrId] && !protectedId[ptrId])
					ok = true;
			}
			break;
		case 245: // OpPhi
		case 127: // OpFNegate
		case 129: // OpFAdd
		case 131: // OpFSub
		case 133: // OpFMul
		case 136: // OpFDiv
		case 142: // OpVectorTimesScalar
		case 143: // OpMatrixTimesScalar
		case 144: // OpVectorTimesMatrix
		case 145: // OpMatrixTimesVector
		case 148: // OpDot
		case 79:  // OpVectorShuffle
		case 80:  // OpCompositeConstruct
		case 81:  // OpCompositeExtract
		case 169: // OpSelect
			ok = true;
			break;
		case 87:  // OpImageSampleImplicitLod
		case 88:  // OpImageSampleExplicitLod
		case 89:  // OpImageSampleDrefImplicitLod
		case 90:  // OpImageSampleDrefExplicitLod
		case 91:  // OpImageSampleProjImplicitLod
		case 92:  // OpImageSampleProjExplicitLod
			ok = (mode == 1);
			break;
		case 12:  // OpExtInst
			if (ir.wc >= 5 && glslExtId != 0 && spv[ir.off + 3] == glslExtId)
			{
				const uint32 extOp = spv[ir.off + 4];
				switch (extOp)
				{
				case 4:  // FAbs
				case 8:  // Floor
				case 10: // Fract
				case 13: // Sin
				case 14: // Cos
				case 26: // Pow
				case 29: // Exp2
				case 30: // Log2
				case 31: // Sqrt
				case 32: // InverseSqrt
				case 37: // FMin
				case 40: // FMax
				case 43: // FClamp
				case 46: // FMix
				case 48: // Step
				case 49: // SmoothStep
				case 50: // Fma
				case 69: // Normalize
				case 71: // Reflect
					ok = true;
					break;
				default:
					break;
				}
			}
			break;
		default:
			break;
		}
		if (ok)
			candidateId[resId] = 1;
	}

	std::vector<uint32> decWords;
	uint32 added = 0;
	for (uint32 id = 1; id < bound; ++id)
	{
		if (candidateId[id] && !alreadyRelaxed[id] && !protectedId[id])
		{
			decWords.push_back((3u << 16) | 71u); // OpDecorate, wordCount=3
			decWords.push_back(id);
			decWords.push_back(0u); // DecorationRelaxedPrecision
			added++;
		}
	}
	if (added == 0)
		return 0;

	spv.insert(spv.begin() + (ptrdiff_t)annotationInsertPos, decWords.begin(), decWords.end());
	return added;
}

// Strict fixed-point dataflow-safe RelaxedPrecision (FP16) pass intended for SPIRV-Tools-optimized SSA.
// Mode 6: safe color ALU + bitcast round-trip recovery (float->int->float clampFI32). Div/trig/pow/exp/log stay FP32 and still propagate protection to their inputs.
// Mode 7: mode 6 + non-tainted Sample* results, Sqrt/InverseSqrt/Normalize, OpPhi, non-BuiltIn Output.
// Mode 8: mode 7 + non-tainted Input varying loads.
// Mode 9: mode 8 + non-tainted Function-local OpLoad (R0f..R127f) and non-tainted int->float OpBitcast (uf_remappedPS/const loads) to eliminate cov.f32f16/cov.f16f32 round-trips inside safe color blocks.
// Mode 10: mode 9 + OpImageSample*Dref* results (opcodes 89/90/93/94, shadow factor 0..1) + memory-safe unprotected Function-local float OpVariables (so R0f..R127f slots allocate in half regs).
// Mode 11: kept as an alias of mode 10. Comparison back-taint is always preserved because relaxing comparison operands can change branch/kill/coordinate decisions.
static uint32 WySpvInjectRelaxedPrecisionSafe(std::vector<uint32>& spv, int mode)
{
	if (mode < 3 || spv.size() < 5 || spv[0] != 0x07230203u)
		return 0;
	const uint32 bound = spv[3];
	if (bound == 0 || bound > (1u << 20))
		return 0;

	const bool recoverBitcast = (mode >= 6);
	const bool allowSamplePhiOut = (mode == 4 || mode == 5 || mode >= 7);
	const bool allowInput = (mode == 5 || mode >= 8);
	const bool allowFuncLoadBitcast = (mode >= 9);
	const bool allowDrefAndFuncVar = (mode >= 10);

	std::vector<uint8> isF32Type(bound, 0);
	std::vector<uint8> hasConstWord32(bound, 0);
	std::vector<uint32> constWord32(bound, 0);
	std::vector<uint8> isF32OutPtr(bound, 0);
	std::vector<uint8> isF32InPtr(bound, 0);
	std::vector<uint8> isF32FuncPtr(bound, 0);
	std::vector<uint8> isNonLocalNonInputPtr(bound, 0);
	std::vector<uint8> isVarPtr(bound, 0);
	std::vector<uint8> isInVar(bound, 0);
	std::vector<uint8> isOutVar(bound, 0);
	std::vector<uint8> isFuncVar(bound, 0);
	std::vector<uint32> funcVarRoot(bound, 0);
	std::vector<uint8> alreadyRelaxed(bound, 0);
	std::vector<uint8> protectedId(bound, 0);
	std::vector<uint8> candidateId(bound, 0);
	std::vector<uint8> isBuiltIn(bound, 0);
	std::vector<uint32> ptrSC(bound, 0xFFu);
	std::vector<uint32> ptrTypeSC(bound, 0xFFu);
	uint32 glslExtId = 0;
	size_t annotationInsertPos = 5;
	bool foundTypeSection = false;

	struct InstRef { size_t off; uint16 op; uint16 wc; };
	std::vector<InstRef> funcInsts;
	bool inFunction = false;

	auto markProt = [&](uint32 id) {
		if (id > 0 && id < bound)
			protectedId[id] = 1;
	};
	auto isExcludedExtOp = [&](uint32 extOp) -> bool {
		switch (extOp)
		{
		case 4:  // FAbs
		case 37: // FMin
		case 40: // FMax
		case 43: // FClamp
		case 46: // FMix
		case 48: // Step
		case 49: // SmoothStep
		case 50: // Fma
		case 71: // Reflect
			return false;
		case 31: // Sqrt
		case 32: // InverseSqrt
		case 69: // Normalize
			return !allowSamplePhiOut;
		default:
			return true;
		}
	};
	auto isAllowedSafeAlu = [&](uint16 op, size_t off, uint16 wc) -> bool {
		switch (op)
		{
		case 127: // OpFNegate
		case 129: // OpFAdd
		case 131: // OpFSub
		case 133: // OpFMul
		case 142: // OpVectorTimesScalar
		case 143: // OpMatrixTimesScalar
		case 144: // OpVectorTimesMatrix
		case 145: // OpMatrixTimesVector
		case 148: // OpDot
		case 79:  // OpVectorShuffle
		case 80:  // OpCompositeConstruct
		case 81:  // OpCompositeExtract
		case 169: // OpSelect
		case 83:  // OpCopyObject
			return true;
		case 245: // OpPhi
			return allowSamplePhiOut;
		case 87:  // OpImageSampleImplicitLod
		case 88:  // OpImageSampleExplicitLod
		case 91:  // OpImageSampleProjImplicitLod
		case 92:  // OpImageSampleProjExplicitLod
			return allowSamplePhiOut;
		case 89:  // OpImageSampleDrefImplicitLod (shadow compare result 0..1)
		case 90:  // OpImageSampleDrefExplicitLod
		case 93:  // OpImageSampleProjDrefImplicitLod
		case 94:  // OpImageSampleProjDrefExplicitLod
			return allowDrefAndFuncVar;
		case 61:  // OpLoad from non-protected Input varying (mode >= 8) or Function-local reg (mode >= 9)
			if (wc >= 4)
			{
				const uint32 pId = spv[off + 3];
				if (pId < bound && !protectedId[pId])
				{
					if (allowInput && isInVar[pId])
						return true;
					if (allowFuncLoadBitcast && ptrSC[pId] == 7u)
					{
						const uint32 root = funcVarRoot[pId];
						if (root != 0 && !protectedId[root])
							return true;
					}
				}
			}
			return false;
		case 124: // OpBitcast int->float (mode >= 9) when proven only consumed by safe color ALU
			return allowFuncLoadBitcast;
		case 12:  // OpExtInst
			return (wc >= 5 && glslExtId != 0 && spv[off + 3] == glslExtId && !isExcludedExtOp(spv[off + 4]));
		default:
			return false;
		}
	};

	size_t pos = 5;
	while (pos < spv.size())
	{
		const uint32 header = spv[pos];
		const uint16 wc = (uint16)(header >> 16);
		const uint16 op = (uint16)(header & 0xFFFFu);
		if (wc == 0 || pos + wc > spv.size())
			return 0;

		if (!foundTypeSection && (op == 19 || op == 20 || op == 21 || op == 22 || op == 23 || op == 24 ||
			op == 32 || op == 41 || op == 43 || op == 54 || op == 59))
		{
			annotationInsertPos = pos;
			foundTypeSection = true;
		}

		if (op == 11 && wc >= 3)
		{
			const uint32 id = spv[pos + 1];
			const char* name = (const char*)&spv[pos + 2];
			if ((size_t)(wc - 2) * 4 >= 12 && strncmp(name, "GLSL.std.450", 12) == 0)
				glslExtId = id;
		}
		else if (op == 71 && wc >= 3) // OpDecorate
		{
			const uint32 target = spv[pos + 1];
			const uint32 dec = spv[pos + 2];
			if (target < bound)
			{
				if (dec == 0) alreadyRelaxed[target] = 1;
				else if (dec == 11) { isBuiltIn[target] = 1; protectedId[target] = 1; }
			}
		}
		else if (op == 43 && wc == 4 && spv[pos + 2] < bound) // 32-bit scalar OpConstant
		{
			hasConstWord32[spv[pos + 2]] = 1;
			constWord32[spv[pos + 2]] = spv[pos + 3];
		}
		else if (op == 22 && wc >= 3 && spv[pos + 1] < bound && spv[pos + 2] == 32u)
			isF32Type[spv[pos + 1]] = 1;
		else if (op == 23 && wc >= 4 && spv[pos + 1] < bound && spv[pos + 3] > 0 && spv[pos + 2] < bound && isF32Type[spv[pos + 2]])
			isF32Type[spv[pos + 1]] = 1;
		else if (op == 24 && wc >= 4 && spv[pos + 1] < bound && spv[pos + 2] < bound && isF32Type[spv[pos + 2]])
			isF32Type[spv[pos + 1]] = 1;
		else if (op == 32 && wc >= 4)
		{
			const uint32 id = spv[pos + 1], sc = spv[pos + 2], pt = spv[pos + 3];
			if (id < bound)
			{
				ptrTypeSC[id] = sc;
				if (pt < bound && isF32Type[pt])
				{
					if (sc == 3u) isF32OutPtr[id] = 1;
					else if (sc == 1u) isF32InPtr[id] = 1;
					else if (sc == 7u) isF32FuncPtr[id] = 1;
				}
			}
		}
		else if (op == 59 && wc >= 4)
		{
			const uint32 resType = spv[pos + 1], resId = spv[pos + 2], sc = spv[pos + 3];
			if (resId < bound && resType < bound)
			{
				ptrSC[resId] = sc;
				isVarPtr[resId] = 1;
				if (sc == 1u && isF32InPtr[resType] && !isBuiltIn[resId]) isInVar[resId] = 1;
				else if (sc == 3u && isF32OutPtr[resType] && !isBuiltIn[resId]) isOutVar[resId] = 1;
				else if (sc == 7u && isF32FuncPtr[resType]) { isFuncVar[resId] = 1; funcVarRoot[resId] = resId; }
				else if (sc != 1u && sc != 3u && sc != 7u) isNonLocalNonInputPtr[resId] = 1;
			}
		}
		else if (op == 54) inFunction = true;
		else if (op == 56) inFunction = false;
		else if (inFunction)
		{
			funcInsts.push_back({ pos, op, wc });
			if ((op == 65 || op == 66) && wc >= 4)
			{
				const uint32 resId = spv[pos + 2], baseId = spv[pos + 3];
				if (resId < bound && baseId < bound)
				{
					ptrSC[resId] = ptrSC[baseId];
					if (isBuiltIn[baseId]) { isBuiltIn[resId] = 1; protectedId[resId] = 1; }
					if (isInVar[baseId]) isInVar[resId] = 1;
					if (isOutVar[baseId]) isOutVar[resId] = 1;
					if (funcVarRoot[baseId] != 0) funcVarRoot[resId] = funcVarRoot[baseId];
					for (uint32 k = 4; k < wc; ++k) markProt(spv[pos + k]);
				}
			}
			else if (op == 55 && wc >= 3)
			{
				if (spv[pos + 1] < bound && spv[pos + 2] < bound && ptrTypeSC[spv[pos + 1]] != 0xFFu)
					ptrSC[spv[pos + 2]] = ptrTypeSC[spv[pos + 1]];
			}
		}
		pos += wc;
	}
	if (!foundTypeSection)
		return 0;

	// For modes >= 6, prove which OpBitcast results are truly consumed by real integer/memory/control-flow ops
	// (vs harmless float->int->float round-trips emitted by clampFI32 / GPR register storage).
	std::vector<uint8> realNonFloatUse(bound, 0);
	if (recoverBitcast)
	{
		for (const auto& ir : funcInsts)
		{
			const uint16 op = ir.op, wc = ir.wc;
			if (op == 124 || op == 61 || op == 62 || op == 83 || op == 79 || op == 80 || op == 81 || op == 169 || op == 245 || op == 248 || op == 249 || op == 246 || op == 247 || op == 253)
				continue;
			uint32 firstOp = 3u;
			if (op == 12) firstOp = 5u;
			else if (op == 250 || op == 251 || op == 254) firstOp = 1u;
			else if (op == 99) firstOp = 2u;
			for (uint32 k = firstOp; k < wc; ++k)
			{
				if (op == 79 && k >= 5) break;
				if (op == 81 && k >= 4) break;
				const uint32 oid = spv[ir.off + k];
				if (oid > 0 && oid < bound) realNonFloatUse[oid] = 1;
			}
			if (op == 62 && wc >= 3)
			{
				const uint32 pId = spv[ir.off + 1];
				if (pId < bound && (isBuiltIn[pId] || (ptrSC[pId] != 7u && ptrSC[pId] != 6u && ptrSC[pId] != 3u)))
					if (spv[ir.off + 2] < bound) realNonFloatUse[spv[ir.off + 2]] = 1;
			}
		}
		for (int iter = 0; iter < 64; ++iter)
		{
			bool changed = false;
			auto markUse = [&](uint32 id) {
				if (id > 0 && id < bound && !realNonFloatUse[id]) { realNonFloatUse[id] = 1; changed = true; }
			};
			for (auto it = funcInsts.rbegin(); it != funcInsts.rend(); ++it)
			{
				const uint16 op = it->op, wc = it->wc;
				if (op == 62 && wc >= 3)
				{
					if (spv[it->off + 1] < bound && realNonFloatUse[spv[it->off + 1]])
						markUse(spv[it->off + 2]);
					continue;
				}
				if (wc < 4) continue;
				const uint32 resType = spv[it->off + 1], resId = spv[it->off + 2];
				if (resId >= bound || !realNonFloatUse[resId]) continue;
				if (op == 124)
				{
					// Stop realNonFloatUse propagation across int->float bitcast when operand is non-float,
					// only propagate across int<->int / uint<->int or float->int bitcasts.
					if (resType < bound && !isF32Type[resType])
						markUse(spv[it->off + 3]);
				}
				else if (op == 61 || op == 83 || op == 81)
					markUse(spv[it->off + 3]);
				else if (op == 79) { markUse(spv[it->off + 3]); if (wc >= 5) markUse(spv[it->off + 4]); }
				else if (op == 245) { for (uint32 k = 3; k < wc; k += 2) markUse(spv[it->off + k]); }
				else if (op == 80 || op == 169) { for (uint32 k = 3; k < wc; ++k) markUse(spv[it->off + k]); }
			}
			if (!changed) break;
		}
	}

	// Seed exact protection roots.
	for (const auto& ir : funcInsts)
	{
		const uint16 op = ir.op, wc = ir.wc;
		const size_t p = ir.off;
		if ((op >= 87 && op <= 98) || op == 100 || op == 101 || op == 102)
		{
			if (wc >= 5) markProt(spv[p + 4]);
			if ((op == 89 || op == 90 || op == 93 || op == 94 || op == 97) && wc >= 6) markProt(spv[p + 5]);
			const uint32 extraStart = (op == 89 || op == 90 || op == 93 || op == 94 || op == 97) ? 7u : 6u;
			for (uint32 k = extraStart; k < wc; ++k) markProt(spv[p + k]);
		}
		else if (op == 99)
		{
			for (uint32 k = 2; k < wc; ++k) markProt(spv[p + k]);
		}
		else if (op == 124 && wc >= 4) // OpBitcast
		{
			const uint32 resType = spv[p + 1], resId = spv[p + 2], srcId = spv[p + 3];
			if (!recoverBitcast || (resType < bound && !isF32Type[resType] && resId < bound && realNonFloatUse[resId]))
			{
				markProt(resId);
				markProt(srcId);
			}
			// An int->float bitcast from a 32-bit constant whose value is not exactly representable
			// in FP16 (subnormal/overflow) must stay FP32 when it can be selected as a safe-ALU load.
			if (recoverBitcast && resType < bound && isF32Type[resType] && srcId < bound && hasConstWord32[srcId])
			{
				const uint32 bits = constWord32[srcId];
				float f = 0.0f;
				std::memcpy(&f, &bits, sizeof(f));
				if (f != 0.0f && (std::fabs(f) < 6.103515625e-5f || std::fabs(f) > 65504.0f))
				{
					markProt(resId);
					markProt(srcId);
				}
			}
		}
		else if (op == 180 || op == 181 || op == 182 || op == 183 || op == 184 || op == 185 ||
			op == 186 || op == 187 || op == 188 || op == 189 || op == 190 || op == 191)
		{
			if (wc >= 4)
			{
				markProt(spv[p + 2]);
				for (uint32 k = 3; k < wc; ++k) markProt(spv[p + k]);
			}
		}
		else if (op == 109 || op == 110 || op == 111 || op == 112 || op == 115 || op == 116 ||
			op == 156 || op == 157 || op == 207 || op == 208 || op == 209)
		{
			if (wc >= 4)
			{
				markProt(spv[p + 2]);
				for (uint32 k = 3; k < wc; ++k) markProt(spv[p + k]);
			}
		}
		else if (op == 136 || op == 138 || op == 139 || op == 140)
		{
			if (wc >= 4)
			{
				markProt(spv[p + 2]);
				for (uint32 k = 3; k < wc; ++k) markProt(spv[p + k]);
			}
		}
		else if (op == 12 && wc >= 5 && glslExtId != 0 && spv[p + 3] == glslExtId && isExcludedExtOp(spv[p + 4]))
		{
			markProt(spv[p + 2]);
			for (uint32 k = 5; k < wc; ++k) markProt(spv[p + k]);
		}
		else if (op == 62 && wc >= 3)
		{
			const uint32 ptrId = spv[p + 1], objId = spv[p + 2];
			// Protect values stored into Output variables as well: allowing the producer ALU
			// result of an exported color to be RelaxedPrecision can truncate it to FP16.
			if (ptrId < bound && (isBuiltIn[ptrId] || (ptrSC[ptrId] != 7u && ptrSC[ptrId] != 6u)))
				markProt(objId);
		}
		else if (op == 61 && wc >= 4)
		{
			if (spv[p + 3] < bound && isBuiltIn[spv[p + 3]])
				markProt(spv[p + 2]);
		}
		else if (op == 250 && wc >= 2)
			markProt(spv[p + 1]);
		else if (op == 245 && !allowSamplePhiOut && wc >= 4)
		{
			markProt(spv[p + 2]);
			for (uint32 k = 3; k < wc; k += 2) markProt(spv[p + k]);
		}
		else if (op == 254 && wc >= 2)
			markProt(spv[p + 1]);
		else if (op == 57 && wc >= 4)
		{
			markProt(spv[p + 2]);
			for (uint32 k = 4; k < wc; ++k) markProt(spv[p + k]);
		}
	}

	// Full fixed-point backward taint closure (capped at 64 iterations for safety).
	for (int iter = 0; iter < 64; ++iter)
	{
		bool changed = false;
		auto taint = [&](uint32 id) {
			if (id > 0 && id < bound && !protectedId[id])
			{
				protectedId[id] = 1;
				changed = true;
			}
		};
		for (auto it = funcInsts.rbegin(); it != funcInsts.rend(); ++it)
		{
			const uint16 op = it->op, wc = it->wc;
			if (op == 62 && wc >= 3)
			{
				const uint32 ptrId = spv[it->off + 1], objId = spv[it->off + 2];
				if (ptrId < bound && protectedId[ptrId]) taint(objId);
				if (ptrId < bound && objId < bound && !isBuiltIn[ptrId] && ptrSC[ptrId] == 7u &&
					protectedId[objId] && funcVarRoot[ptrId] != 0)
				{
					// Function-local variables inherit FP32 protection from any value stored into them,
					// otherwise an FP32-required result can be truncated on load via the half variable.
					taint(ptrId);
					taint(funcVarRoot[ptrId]);
				}
				continue;
			}
			if (wc < 4) continue;
			const uint32 resId = spv[it->off + 2];
			if (resId >= bound) continue;
			if (op == 65 || op == 66)
			{
				const uint32 baseId = spv[it->off + 3];
				if (baseId < bound && protectedId[baseId]) taint(resId);
			}
			else if (op == 59)
			{
				if (wc >= 5)
				{
					const uint32 initId = spv[it->off + 4];
					if (initId > 0 && initId < bound)
					{
						if (protectedId[resId]) taint(initId);
						if (protectedId[initId]) taint(resId);
					}
				}
			}
			if (!protectedId[resId]) continue;
			if (op == 61 || op == 65 || op == 66) taint(spv[it->off + 3]);
			else if (op == 77 || op == 78 || op == 82)
			{
				taint(spv[it->off + 3]);
				if (wc >= 5) taint(spv[it->off + 4]);
			}
			else if (op == 124 && recoverBitcast) taint(spv[it->off + 3]);
			else if (op == 12 && wc >= 5)
			{
				for (uint32 k = 5; k < wc; ++k) taint(spv[it->off + k]);
			}
			else if (op == 79)
			{
				taint(spv[it->off + 3]);
				if (wc >= 5) taint(spv[it->off + 4]);
			}
			else if (op == 81)
				taint(spv[it->off + 3]);
			else if (op == 245)
			{
				for (uint32 k = 3; k < wc; k += 2) taint(spv[it->off + k]);
			}
			else if (op == 83 || op == 127 || op == 129 || op == 131 || op == 133 || op == 136 ||
				op == 142 || op == 143 || op == 144 || op == 145 || op == 148 || op == 80 || op == 169)
			{
				for (uint32 k = 3; k < wc; ++k) taint(spv[it->off + k]);
			}
		}
		if (!changed) break;
	}

	// Keep fragment output variables strictly FP32: decorating an Output pointer with
	// RelaxedPrecision lets the driver lower the exported color to FP16.
	(void)allowSamplePhiOut;
	if (allowInput)
	{
		for (uint32 id = 1; id < bound; ++id)
			if (isInVar[id] && !protectedId[id] && !alreadyRelaxed[id])
				candidateId[id] = 1;
	}
	if (allowDrefAndFuncVar)
	{
		for (uint32 id = 1; id < bound; ++id)
			if (isFuncVar[id] && !protectedId[id] && !alreadyRelaxed[id])
				candidateId[id] = 1;
	}
	for (const auto& ir : funcInsts)
	{
		if (ir.wc < 4) continue;
		const uint32 resType = spv[ir.off + 1];
		const uint32 resId = spv[ir.off + 2];
		if (resType >= bound || resId >= bound || !isF32Type[resType] || protectedId[resId] || alreadyRelaxed[resId])
			continue;
		if (isAllowedSafeAlu(ir.op, ir.off, ir.wc))
			candidateId[resId] = 1;
	}

	std::vector<uint32> decWords;
	uint32 added = 0;
	for (uint32 id = 1; id < bound; ++id)
	{
		if (candidateId[id] && !alreadyRelaxed[id] && !protectedId[id])
		{
			decWords.push_back((3u << 16) | 71u);
			decWords.push_back(id);
			decWords.push_back(0u);
			added++;
		}
	}
	if (added == 0)
		return 0;
	spv.insert(spv.begin() + (ptrdiff_t)annotationInsertPos, decWords.begin(), decWords.end());
	return added;
}

static bool WySpvCubeSelectEnabled()
{
	static const bool s_enabled = []() {
#if defined(__ANDROID__)
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.cubeselect", p) > 0 && p[0] == '0')
			return false;
		return true;
#else
		return false;
#endif
	}();
	return s_enabled;
}

static bool WySpvRewriteCubeSelect(std::string& src)
{
	bool changed = false;
	const char* oldCube =
		"void redcCUBE(vec4 src0, vec4 src1, out vec3 stm, out int faceId)\r\n"
		"{\r\n"
		"float x = src1.y, y = src1.x, z = src0.x;\r\n"
		"float ax = abs(x);\r\n"
		"float ay = abs(y);\r\n"
		"float az = abs(z);\r\n"
		"if (az >= ax && az >= ay)\r\n"
		"{\r\n"
		"stm = vec3(-y, z < 0.0 ? -x : x, z * 2.0);\r\n"
		"faceId = z < 0.0 ? 5 : 4;\r\n"
		"}\r\n"
		"else if (ay >= ax)\r\n"
		"{\r\n"
		"stm = vec3(y < 0.0 ? -z : z, x, y * 2.0);\r\n"
		"faceId = y < 0.0 ? 3 : 2;\r\n"
		"}\r\n"
		"else\r\n"
		"{\r\n"
		"stm = vec3(-y, x < 0.0 ? z : -z, x * 2.0);\r\n"
		"faceId = x < 0.0 ? 1 : 0;\r\n"
		"}\r\n"
		"}\r\n";
	const char* newCube =
		"void redcCUBE(vec4 src0, vec4 src1, out vec3 stm, out int faceId)\r\n"
		"{\r\n"
		"float x = src1.y, y = src1.x, z = src0.x;\r\n"
		"float ax = abs(x), ay = abs(y), az = abs(z);\r\n"
		"bool useZ = all(bvec2(az >= ax, az >= ay));\r\n"
		"bool useY = all(bvec2(!useZ, ay >= ax));\r\n"
		"bool xn = (x < 0.0), yn = (y < 0.0), zn = (z < 0.0);\r\n"
		"vec3 stmX = vec3(-y, mix(-z, z, xn), x * 2.0);\r\n"
		"vec3 stmY = vec3(mix(z, -z, yn), x, y * 2.0);\r\n"
		"vec3 stmZ = vec3(-y, mix(x, -x, zn), z * 2.0);\r\n"
		"stm = mix(mix(stmX, stmY, bvec3(useY)), stmZ, bvec3(useZ));\r\n"
		"float fX = float(xn);\r\n"
		"float fY = 2.0 + float(yn);\r\n"
		"float fZ = 4.0 + float(zn);\r\n"
		"faceId = int(mix(mix(fX, fY, useY), fZ, useZ));\r\n"
		"}\r\n";
	size_t p = src.find(oldCube);
	if (p != std::string::npos)
	{
		src.replace(p, strlen(oldCube), newCube);
		changed = true;
	}
	const char* oldRev =
		"vec3 redcCUBEReverse(vec2 st, int faceId)\r\n"
		"{\r\n"
		"vec2 tc = (st - vec2(1.5)) * 2.0;\r\n"
		"if (faceId == 0) return vec3(1.0, -tc.y, -tc.x);\r\n"
		"if (faceId == 1) return vec3(-1.0, -tc.y, tc.x);\r\n"
		"if (faceId == 2) return vec3(tc.x, 1.0, tc.y);\r\n"
		"if (faceId == 3) return vec3(tc.x, -1.0, -tc.y);\r\n"
		"if (faceId == 4) return vec3(tc.x, -tc.y, 1.0);\r\n"
		"return vec3(-tc.x, -tc.y, -1.0);\r\n"
		"}\r\n";
	const char* newRev =
		"vec3 redcCUBEReverse(vec2 st, int faceId)\r\n"
		"{\r\n"
		"vec2 tc = (st - vec2(1.5)) * 2.0;\r\n"
		"bool f0 = (faceId == 0), f1 = (faceId == 1), f2 = (faceId == 2);\r\n"
		"bool f3 = (faceId == 3), f4 = (faceId == 4);\r\n"
		"vec3 r = vec3(-tc.x, -tc.y, -1.0);\r\n"
		"r = mix(r, vec3(tc.x, -tc.y, 1.0), bvec3(f4));\r\n"
		"r = mix(r, vec3(tc.x, -1.0, -tc.y), bvec3(f3));\r\n"
		"r = mix(r, vec3(tc.x, 1.0, tc.y), bvec3(f2));\r\n"
		"r = mix(r, vec3(-1.0, -tc.y, tc.x), bvec3(f1));\r\n"
		"r = mix(r, vec3(1.0, -tc.y, -tc.x), bvec3(f0));\r\n"
		"return r;\r\n"
		"}\r\n";
	p = src.find(oldRev);
	if (p != std::string::npos)
	{
		src.replace(p, strlen(oldRev), newRev);
		changed = true;
	}
	return changed;
}

uint64 WySpvCacheFlagSalt()
{
	uint64 salt = 0;
	if (WySpvB1Enabled())
		salt ^= 0x9E3779B97F4A7C15ULL;
	if (WySpvB2Enabled())
		salt ^= 0xC2B2AE3D27D4EB4FULL;
	if (WySpvFastMulEnabled())
		salt ^= 0xA5A55A5A3333CCCCULL;
	if (WySpvFastMath2Enabled())
		salt ^= 0x517CC1B727220A95ULL;
	if (WySpvCubeSelectEnabled())
		salt ^= 0x3D6A4E19B2C85F07ULL;
	const int fp16Mode = WySpvFp16Mode();
	if (fp16Mode != 0)
		salt ^= (0xD6E8FEB86659FD93ULL * (uint64)fp16Mode) ^ 0x8D4C6E2A1F7B9035ULL ^ 0x51F0C3A7D29E6B41ULL; // v6: protect Output OpStore producer values from RelaxedPrecision FP16 truncation
	if (WySpvOptEnabled())
		salt ^= 0x7A91C3E5B8D2F041ULL; // real Khronos SPIRV-Tools optimizer enabled
	if (WySpvXEnabled())
		salt ^= 0x4F2E8B6D1A9C3057ULL; // extra SPIRV-Tools passes
	salt ^= 0x9F4B2D81C3E7A015ULL; // G-2B Round 64 (G40): macro-inlined mul_nonIEEE/clampFI32 + const bitcast fold
	salt ^= 0x2C91E4A7B6D3F805ULL; // AndWellU: restore NaN*0 and clampFI32 0x7FFFFFFF/0xFFFFFFFF semantics
	return salt;
}

static bool WySpvInvEnabled()
{
#if defined(__ANDROID__)
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.spvinv", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool WySpvSourceUnsafeForEarly(const std::string& src)
{
	return src.find("discard") != std::string::npos ||
		src.find("gl_FragDepth") != std::string::npos ||
		src.find("gl_SampleMask") != std::string::npos ||
		src.find("imageStore") != std::string::npos ||
		src.find("sb_buffer[") != std::string::npos ||
		src.find("sb0[") != std::string::npos ||
		src.find("sb1[") != std::string::npos;
}

static std::string WySpvInjectEarlyFragmentTests(const std::string& src)
{
	size_t insertPos = src.find('\n');
	if (insertPos == std::string::npos)
		return src;
	insertPos += 1;
	size_t scan = insertPos;
	while (scan < src.size())
	{
		size_t eol = src.find('\n', scan);
		if (eol == std::string::npos)
			break;
		size_t p = scan;
		while (p < eol && (src[p] == ' ' || src[p] == '\t' || src[p] == '\r'))
			p++;
		bool isVersionOrExt = src.compare(p, 8, "#version") == 0 || src.compare(p, 10, "#extension") == 0;
		if (!isVersionOrExt)
			break;
		insertPos = eol + 1;
		scan = insertPos;
	}
	std::string out = src;
	out.insert(insertPos, "layout(early_fragment_tests) in;\r\n");
	return out;
}

extern std::atomic_int g_compiled_shaders_total;
extern std::atomic_int g_compiled_shaders_async;

consteval TBuiltInResource GetDefaultBuiltInResource()
{
	TBuiltInResource defaultResource = {};
	defaultResource.maxLights = 32;
	defaultResource.maxClipPlanes = 6;
	defaultResource.maxTextureUnits = 32;
	defaultResource.maxTextureCoords = 32;
	defaultResource.maxVertexAttribs = 64;
	defaultResource.maxVertexUniformComponents = 4096;
	defaultResource.maxVaryingFloats = 64;
	defaultResource.maxVertexTextureImageUnits = 32;
	defaultResource.maxCombinedTextureImageUnits = 80;
	defaultResource.maxTextureImageUnits = 32;
	defaultResource.maxFragmentUniformComponents = 4096;
	defaultResource.maxDrawBuffers = 32;
	defaultResource.maxVertexUniformVectors = 128;
	defaultResource.maxVaryingVectors = 8;
	defaultResource.maxFragmentUniformVectors = 16;
	defaultResource.maxVertexOutputVectors = 16;
	defaultResource.maxFragmentInputVectors = 15;
	defaultResource.minProgramTexelOffset = -8;
	defaultResource.maxProgramTexelOffset = 7;
	defaultResource.maxClipDistances = 8;
	defaultResource.maxComputeWorkGroupCountX = 65535;
	defaultResource.maxComputeWorkGroupCountY = 65535;
	defaultResource.maxComputeWorkGroupCountZ = 65535;
	defaultResource.maxComputeWorkGroupSizeX = 1024;
	defaultResource.maxComputeWorkGroupSizeY = 1024;
	defaultResource.maxComputeWorkGroupSizeZ = 64;
	defaultResource.maxComputeUniformComponents = 1024;
	defaultResource.maxComputeTextureImageUnits = 16;
	defaultResource.maxComputeImageUniforms = 8;
	defaultResource.maxComputeAtomicCounters = 8;
	defaultResource.maxComputeAtomicCounterBuffers = 1;
	defaultResource.maxVaryingComponents = 60;
	defaultResource.maxVertexOutputComponents = 64;
	defaultResource.maxGeometryInputComponents = 64;
	defaultResource.maxGeometryOutputComponents = 128;
	defaultResource.maxFragmentInputComponents = 128;
	defaultResource.maxImageUnits = 8;
	defaultResource.maxCombinedImageUnitsAndFragmentOutputs = 8;
	defaultResource.maxCombinedShaderOutputResources = 8;
	defaultResource.maxImageSamples = 0;
	defaultResource.maxVertexImageUniforms = 0;
	defaultResource.maxTessControlImageUniforms = 0;
	defaultResource.maxTessEvaluationImageUniforms = 0;
	defaultResource.maxGeometryImageUniforms = 0;
	defaultResource.maxFragmentImageUniforms = 8;
	defaultResource.maxCombinedImageUniforms = 8;
	defaultResource.maxGeometryTextureImageUnits = 16;
	defaultResource.maxGeometryOutputVertices = 256;
	defaultResource.maxGeometryTotalOutputComponents = 1024;
	defaultResource.maxGeometryUniformComponents = 1024;
	defaultResource.maxGeometryVaryingComponents = 64;
	defaultResource.maxTessControlInputComponents = 128;
	defaultResource.maxTessControlOutputComponents = 128;
	defaultResource.maxTessControlTextureImageUnits = 16;
	defaultResource.maxTessControlUniformComponents = 1024;
	defaultResource.maxTessControlTotalOutputComponents = 4096;
	defaultResource.maxTessEvaluationInputComponents = 128;
	defaultResource.maxTessEvaluationOutputComponents = 128;
	defaultResource.maxTessEvaluationTextureImageUnits = 16;
	defaultResource.maxTessEvaluationUniformComponents = 1024;
	defaultResource.maxTessPatchComponents = 120;
	defaultResource.maxPatchVertices = 32;
	defaultResource.maxTessGenLevel = 64;
	defaultResource.maxViewports = 16;
	defaultResource.maxVertexAtomicCounters = 0;
	defaultResource.maxTessControlAtomicCounters = 0;
	defaultResource.maxTessEvaluationAtomicCounters = 0;
	defaultResource.maxGeometryAtomicCounters = 0;
	defaultResource.maxFragmentAtomicCounters = 8;
	defaultResource.maxCombinedAtomicCounters = 8;
	defaultResource.maxAtomicCounterBindings = 1;
	defaultResource.maxVertexAtomicCounterBuffers = 0;
	defaultResource.maxTessControlAtomicCounterBuffers = 0;
	defaultResource.maxTessEvaluationAtomicCounterBuffers = 0;
	defaultResource.maxGeometryAtomicCounterBuffers = 0;
	defaultResource.maxFragmentAtomicCounterBuffers = 1;
	defaultResource.maxCombinedAtomicCounterBuffers = 1;
	defaultResource.maxAtomicCounterBufferSize = 16384;
	defaultResource.maxTransformFeedbackBuffers = 4;
	defaultResource.maxTransformFeedbackInterleavedComponents = 64;
	defaultResource.maxCullDistances = 8;
	defaultResource.maxCombinedClipAndCullDistances = 8;
	defaultResource.maxSamples = 4;
	defaultResource.maxMeshOutputVerticesNV = 256;
	defaultResource.maxMeshOutputPrimitivesNV = 512;
	defaultResource.maxMeshWorkGroupSizeX_NV = 32;
	defaultResource.maxMeshWorkGroupSizeY_NV = 1;
	defaultResource.maxMeshWorkGroupSizeZ_NV = 1;
	defaultResource.maxTaskWorkGroupSizeX_NV = 32;
	defaultResource.maxTaskWorkGroupSizeY_NV = 1;
	defaultResource.maxTaskWorkGroupSizeZ_NV = 1;
	defaultResource.maxMeshViewCountNV = 4;

	defaultResource.limits = {};
	defaultResource.limits.nonInductiveForLoops = true;
	defaultResource.limits.whileLoops = true;
	defaultResource.limits.doWhileLoops = true;
	defaultResource.limits.generalUniformIndexing = true;
	defaultResource.limits.generalAttributeMatrixVectorIndexing = true;
	defaultResource.limits.generalVaryingIndexing = true;
	defaultResource.limits.generalSamplerIndexing = true;
	defaultResource.limits.generalVariableIndexing = true;
	defaultResource.limits.generalConstantMatrixVectorIndexing = true;
	return defaultResource;
};

#if defined(__ANDROID__)
#include "util/helpers/HostCpuAffinity.h"
#endif

class _ShaderVkThreadPool
{
public:
	void StartThreads()
	{
		if (m_threadsActive.exchange(true))
			return;
		// create thread pool
		const uint32 threadCount = 2;
		for (uint32 i = 0; i < threadCount; ++i)
			s_threads.emplace_back(&_ShaderVkThreadPool::CompilerThreadFunc, this, i);
	}

	void StopThreads()
	{
		if (!m_threadsActive.exchange(false))
			return;
		for (uint32 i = 0; i < s_threads.size(); ++i)
			s_compilationQueueCount.increment();
		for (auto& it : s_threads)
			it.join();
		s_threads.clear();
	}

	~_ShaderVkThreadPool()
	{
		StopThreads();
	}

	void CompilerThreadFunc(uint32 threadIndex)
	{
		SetThreadName("vkShaderComp");
#if defined(__ANDROID__)
		static const bool s_lowerPrio = []() -> bool {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.compprio", p) > 0 && p[0] == '0')
				return false;
			return true;
		}();
		if (s_lowerPrio && setpriority(PRIO_PROCESS, 0, (threadIndex == 0) ? 5 : 10) != 0)
			cemuLog_log(LogType::Force, "Failed to lower vkShaderComp priority: errno={}", errno);
		WyHostAffinity::PinCurrentThreadToLittleCores();
#else
		(void)threadIndex;
#endif
		while (m_threadsActive.load(std::memory_order::relaxed))
		{
			s_compilationQueueCount.decrementWithWait();
			s_compilationQueueMutex.lock();
			if (s_compilationQueue.empty())
			{
				// queue empty again, shaders compiled synchronously via PreponeCompilation()
				s_compilationQueueMutex.unlock();
				continue;
			}
			RendererShaderVk* job = s_compilationQueue.front();
			s_compilationQueue.pop_front();
			// set compilation state
			cemu_assert_debug(job->m_compilationState.getValue() == RendererShaderVk::COMPILATION_STATE::QUEUED);
			job->m_compilationState.setValue(RendererShaderVk::COMPILATION_STATE::COMPILING);
			s_compilationQueueMutex.unlock();
			// compile
			job->CompileInternal(false);
			++g_compiled_shaders_async;
			// mark as compiled
			cemu_assert_debug(job->m_compilationState.getValue() == RendererShaderVk::COMPILATION_STATE::COMPILING);
			job->m_compilationState.setValue(RendererShaderVk::COMPILATION_STATE::DONE);
		}
	}

	bool HasThreadsRunning() const { return m_threadsActive; }

public:
	std::vector<std::thread> s_threads;

	std::deque<RendererShaderVk*> s_compilationQueue;
	CounterSemaphore s_compilationQueueCount;
	std::mutex s_compilationQueueMutex;

private:
	std::atomic<bool> m_threadsActive;
}ShaderVkThreadPool;

RendererShaderVk::RendererShaderVk(ShaderType type, uint64 baseHash, uint64 auxHash, bool isGameShader, bool isGfxPackShader, const std::string& glslCode)
	: RendererShader(type, baseHash, auxHash, isGameShader, isGfxPackShader), m_glslCode(glslCode)
{
	// start async compilation
	ShaderVkThreadPool.s_compilationQueueMutex.lock();
	m_compilationState.setValue(COMPILATION_STATE::QUEUED);
	ShaderVkThreadPool.s_compilationQueue.push_back(this);
	ShaderVkThreadPool.s_compilationQueueCount.increment();
	ShaderVkThreadPool.s_compilationQueueMutex.unlock();
	cemu_assert_debug(ShaderVkThreadPool.HasThreadsRunning()); // make sure .StartThreads() was called
}

RendererShaderVk::~RendererShaderVk()
{
	while (!list_pipelineInfo.empty())
		delete list_pipelineInfo[0];

	VkDevice vkDev = VulkanRenderer::GetInstance()->GetLogicalDevice();
	vkDestroyShaderModule(vkDev, m_shader_module, nullptr);
}

void RendererShaderVk::Init()
{
	// OE340 R7 pipefail dump: retain SPIR-V words for diagnostic dumping only when the
	// user asks for it via marker file; probed once here, default off => zero cost.
	try
	{
		std::ifstream dumpFlag(ActiveSettings::GetUserDataPath("pipefaildumpfile"));
		int v = 0;
		if (dumpFlag >> v && v == 1)
			s_spirvDumpEnabled = true;
	}
	catch (const std::exception&)
	{
	}
	ShaderVkThreadPool.StartThreads();
}

void RendererShaderVk::Shutdown()
{
	ShaderVkThreadPool.StopThreads();
}

void RendererShaderVk::CreateVkShaderModule(std::span<uint32> spirvBuffer)
{
	if (s_spirvDumpEnabled)
		m_spirvDump.assign(spirvBuffer.begin(), spirvBuffer.end());
	VkShaderModuleCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	createInfo.codeSize = spirvBuffer.size_bytes();
	createInfo.pCode = spirvBuffer.data();

	VulkanRenderer* vkr = (VulkanRenderer*)g_renderer.get();

	if (m_type == ShaderType::kFragment)
	{
		const char* rejectReason = nullptr;
		uint32_t rejectDetail = 0;
		const std::span<const uint32_t> spvSpan(spirvBuffer.data(), spirvBuffer.size());
		m_isPureColorOutputOnly = WySpirvIsPureColorOutputFragmentShader(spvSpan, &rejectReason, &rejectDetail);
		m_depthOnlyRejectReason = m_isPureColorOutputOnly ? "ok" : (rejectReason ? rejectReason : "unknown");
		m_depthOnlyRejectDetail = m_isPureColorOutputOnly ? 0u : rejectDetail;
		m_fragFullWriteMask = m_isPureColorOutputOnly ? WySpirvAnalyzeFragFullWriteMask(spvSpan) : 0u;
		m_hasNoMemSideEffects = m_isPureColorOutputOnly || WySpirvModuleHasNoMemorySideEffects(spvSpan, true);
		if ((WySubpassPp::Enabled() && m_isPureColorOutputOnly && spirvBuffer.size() <= 2048u) ||
			(WyR17Probes::SpvDumpEnabled() && spirvBuffer.size() <= 65536u) ||
			(WyR17Probes::S1kEnabled() && spirvBuffer.size() <= 524288u))
			m_wySubpassSpv.assign(spirvBuffer.begin(), spirvBuffer.end());
	}
	else if (m_type == ShaderType::kVertex)
	{
		const std::span<const uint32_t> spvSpan(spirvBuffer.data(), spirvBuffer.size());
		m_hasNoMemSideEffects = WySpirvModuleHasNoMemorySideEffects(spvSpan, false);
		auto prog = std::make_unique<WySpirvPosProgram>();
		prog->CompileFromSpirv(spvSpan);
		if (WySubpassPp::Enabled() && prog->valid && spirvBuffer.size() <= 2048u)
			m_wySubpassSpv.assign(spirvBuffer.begin(), spirvBuffer.end());
		m_posProgram = std::move(prog);
	}

	VkDevice m_device = vkr->GetLogicalDevice();

	VkResult result = vkCreateShaderModule(m_device, &createInfo, nullptr, &m_shader_module);
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Vulkan: Shader error");
		throw std::runtime_error(fmt::format("Failed to create shader module: {}", result));
	}

	// set debug name
	if (vkr->IsDebugMarkersEnabled())
	{
		VkDebugUtilsObjectNameInfoEXT objName{};
		objName.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
		objName.objectType = VK_OBJECT_TYPE_SHADER_MODULE;
		objName.pNext = nullptr;
		objName.objectHandle = (uint64_t)m_shader_module;
		auto objNameStr = fmt::format("shader_{:016x}_{:016x}", m_baseHash, m_auxHash);
		objName.pObjectName = objNameStr.c_str();
		vkSetDebugUtilsObjectNameEXT(vkr->GetLogicalDevice(), &objName);
	}
}

void RendererShaderVk::FinishCompilation()
{
	m_glslCode.clear();
	m_glslCode.shrink_to_fit();
}

bool WyCompileGlslToSpirv(bool isFrag, const char* glsl, std::vector<uint32>& outSpv)
{
	outSpv.clear();
	if (!glsl) return false;
	const EShLanguage stage = isFrag ? EShLangFragment : EShLangVertex;
	glslang::TShader shader(stage);
	shader.setStrings(&glsl, 1);
	shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
	shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetClientVersion::EShTargetVulkan_1_1);
	shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetLanguageVersion::EShTargetSpv_1_3);
	TBuiltInResource resources = GetDefaultBuiltInResource();
	const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
	if (!shader.parse(&resources, 450, ENoProfile, false, false, msgs))
	{
		cemuLog_log(LogType::Force, "WyCompileGlslToSpirv parse failed: {}", shader.getInfoLog());
		return false;
	}
	glslang::TProgram prog;
	prog.addShader(&shader);
	if (!prog.link(msgs) || !prog.mapIO())
	{
		cemuLog_log(LogType::Force, "WyCompileGlslToSpirv link failed: {}", prog.getInfoLog());
		return false;
	}
	spv::SpvBuildLogger logger;
	glslang::SpvOptions opts;
	opts.disableOptimizer = false;
	opts.validate = false;
	opts.stripDebugInfo = true;
	GlslangToSpv(*prog.getIntermediate(stage), outSpv, &logger, &opts);
	return outSpv.size() >= 5;
}

void RendererShaderVk::CompileInternal(bool isRenderThread)
{
	const bool compileWithDebugInfo = ((VulkanRenderer*)g_renderer.get())->IsTracingToolEnabled();

	// OE404 read-only SPIR-V inventory (debug.andwellu.spvinv=1, default off): log PS source traits
	const bool l_fragUnsafe = (m_type == ShaderType::kFragment) ? WySpvSourceUnsafeForEarly(m_glslCode) : false;
	if (m_type == ShaderType::kFragment && WySpvInvEnabled())
	{
		const bool l_discard = m_glslCode.find("discard") != std::string::npos;
		const bool l_fragDepth = m_glslCode.find("gl_FragDepth") != std::string::npos;
		const bool l_imageStore = m_glslCode.find("imageStore") != std::string::npos;
		const bool l_ssbo = m_glslCode.find("sb_buffer[") != std::string::npos || m_glslCode.find("sb0[") != std::string::npos || m_glslCode.find("sb1[") != std::string::npos;
		cemuLog_log(LogType::Force, "SPVINV ps={:016x} aux={:016x} discard={} fragdepth={} imagestore={} ssbo={} earlysafe={}",
			m_baseHash, m_auxHash, l_discard ? 1 : 0, l_fragDepth ? 1 : 0, l_imageStore ? 1 : 0, l_ssbo ? 1 : 0,
			(!l_fragUnsafe) ? 1 : 0);
	}

	// try to retrieve SPIR-V module from cache
	if (s_isLoadingShadersVk && (m_isGameShader && !m_isGfxPackShader) && s_spirvCache && !compileWithDebugInfo)
	{
		cemu_assert_debug(m_baseHash != 0);
		uint64 h1, h2;
		GenerateShaderPrecompiledCacheFilename(m_type, m_baseHash, m_auxHash, h1, h2);
		const uint64 l_cacheSalt = WySpvCacheFlagSalt();
		if (l_cacheSalt != 0)
		{
			h1 ^= l_cacheSalt;
			h2 ^= (l_cacheSalt * 0x9E3779B97F4A7C15ULL) ^ (l_cacheSalt >> 7);
		}
		std::vector<uint8> cacheFileData;
		if (s_spirvCache->GetFile({ h1, h2 }, cacheFileData))
		{
			// generate shader from cached SPIR-V buffer
			CreateVkShaderModule(std::span<uint32>((uint32*)cacheFileData.data(), cacheFileData.size() / sizeof(uint32)));
			FinishCompilation();
			return;
		}
	}

	std::string l_compileSource;
	if (m_type == ShaderType::kFragment && WySpvB2Enabled() && !l_fragUnsafe)
	{
		l_compileSource = WySpvInjectEarlyFragmentTests(m_glslCode);
		cemuLog_log(LogType::Force, "SPVEXP b2 inject ps={:016x} aux={:016x}", m_baseHash, m_auxHash);
	}
	if (WySpvFastMulEnabled())
	{
		if (l_compileSource.empty())
			l_compileSource = m_glslCode;
		static std::atomic<uint32> s_wyFmLog{ 0 };
		if (WySpvRewriteFastMath(l_compileSource) && s_wyFmLog.fetch_add(1) < 4)
			cemuLog_log(LogType::Force, "WYFASTMUL rewrite type={} base={:016x}", (int)m_type, m_baseHash);
	}
	if (WySpvFastMath2Enabled())
	{
		if (l_compileSource.empty())
			l_compileSource = m_glslCode;
		static std::atomic<uint32> s_wyFm2Log{ 0 };
		if (WySpvRewriteFastMath2(l_compileSource) && s_wyFm2Log.fetch_add(1) < 4)
			cemuLog_log(LogType::Force, "WYFASTMATH2 rewrite type={} base={:016x}", (int)m_type, m_baseHash);
	}
	if (WySpvCubeSelectEnabled())
	{
		if (l_compileSource.empty())
			l_compileSource = m_glslCode;
		static std::atomic<uint32> s_wyCsLog{ 0 };
		if (WySpvRewriteCubeSelect(l_compileSource) && s_wyCsLog.fetch_add(1) < 32)
			cemuLog_log(LogType::Force, "WYCUBESELECT rewrite type={} base={:016x}", (int)m_type, m_baseHash);
	}
	const std::string& l_source = l_compileSource.empty() ? m_glslCode : l_compileSource;

	EShLanguage state;
	switch (GetType())
	{
	case ShaderType::kVertex:
		state = EShLangVertex;
		break;
	case ShaderType::kFragment:
		state = EShLangFragment;
		break;
	case ShaderType::kGeometry:
		state = EShLangGeometry;
		break;
	default:
		cemu_assert_debug(false);
	}

	glslang::TShader Shader(state);
	const char* cstr = l_source.c_str();
	Shader.setStrings(&cstr, 1);
	Shader.setEnvInput(glslang::EShSourceGlsl, state, glslang::EShClientVulkan, 100);
	Shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetClientVersion::EShTargetVulkan_1_1);
	Shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetLanguageVersion::EShTargetSpv_1_3);

	std::string PreprocessedGLSL;
	glslang::TShader::ForbidIncluder Includer;
	TBuiltInResource Resources = GetDefaultBuiltInResource();
	EShMessages messagesPreprocess = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
	if (!Shader.preprocess(&Resources, 450, ENoProfile, false, false, messagesPreprocess, &PreprocessedGLSL, Includer))
	{
		cemuLog_log(LogType::Force, fmt::format("GLSL Preprocessing Failed For {:016x}_{:016x}: \"{}\"", m_baseHash, m_auxHash, Shader.getInfoLog()));
		FinishCompilation();
		return;
	}

	const char* PreprocessedCStr = PreprocessedGLSL.c_str();
	Shader.setStrings(&PreprocessedCStr, 1);
	EShMessages messagesParseLink = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
	if (!Shader.parse(&Resources, 100, false, messagesParseLink))
	{
		cemuLog_log(LogType::Force, fmt::format("GLSL parsing failed for {:016x}_{:016x}: \"{}\"", m_baseHash, m_auxHash, Shader.getInfoLog()));
		cemuLog_logDebug(LogType::Force, "GLSL source:\n{}", m_glslCode);
		cemu_assert_debug(false);
		FinishCompilation();
		return;
	}

	glslang::TProgram Program;
	Program.addShader(&Shader);

	if (!Program.link(messagesParseLink))
	{
		cemuLog_log(LogType::Force, fmt::format("GLSL linking failed for {:016x}_{:016x}: \"{}\"", m_baseHash, m_auxHash, Program.getInfoLog()));
		cemu_assert_debug(false);
		FinishCompilation();
		return;
	}

	if (!Program.mapIO())
	{
		cemuLog_log(LogType::Force, fmt::format("GLSL linking failed for {:016x}_{:016x}: \"{}\"", m_baseHash, m_auxHash, Program.getInfoLog()));
		FinishCompilation();
		return;
	}

	// temp storage for SPIR-V after translation
	std::vector<uint32> spirvBuffer;
	spv::SpvBuildLogger logger;

	glslang::SpvOptions spvOptions;
	const bool l_spvOpt = WySpvOptEnabled();
	spvOptions.disableOptimizer = !l_spvOpt;
	spvOptions.validate = false;
	spvOptions.optimizeSize = !WySpvB1Enabled();
	spvOptions.stripDebugInfo = !compileWithDebugInfo;
	if (compileWithDebugInfo)
	{
		spvOptions.generateDebugInfo = true;
		spvOptions.emitNonSemanticShaderDebugInfo = true;
		spvOptions.emitNonSemanticShaderDebugSource = true;

		Shader.addSourceText(l_source.c_str(), (uint32)l_source.size());
		Shader.setSourceFile(fmt::format("shader_{:016x}_{:016x}.glsl", m_baseHash, m_auxHash).c_str());
	}

	//auto beginTime = benchmarkTimer_start();

	GlslangToSpv(*Program.getIntermediate(state), spirvBuffer, &logger, &spvOptions);
#if defined(WY_ENABLE_SPIRV_OPT) && WY_ENABLE_SPIRV_OPT
	const uint32 l_wordsBeforeX = (uint32)spirvBuffer.size();
	if (WySpvXEnabled() && spirvBuffer.size() >= 5)
	{
		spvtools::Optimizer opt(SPV_ENV_VULKAN_1_1);
		opt.RegisterPass(spvtools::CreateCCPPass());
		opt.RegisterPass(spvtools::CreateRedundancyEliminationPass());
		opt.RegisterPass(spvtools::CreateCombineAccessChainsPass());
		opt.RegisterPass(spvtools::CreateCopyPropagateArraysPass());
		opt.RegisterPass(spvtools::CreateLocalMultiStoreElimPass());
		opt.RegisterPass(spvtools::CreateStrengthReductionPass());
		opt.RegisterPass(spvtools::CreateLoopInvariantCodeMotionPass());
		opt.RegisterPass(spvtools::CreateSimplificationPass());
		opt.RegisterPass(spvtools::CreateEliminateDeadInputComponentsSafePass());
		opt.RegisterPass(spvtools::CreateAggressiveDCEPass());
		opt.RegisterPass(spvtools::CreateVectorDCEPass());
		opt.RegisterPass(spvtools::CreateDeadInsertElimPass());
		opt.RegisterPass(spvtools::CreateBlockMergePass());
		opt.RegisterPass(spvtools::CreateCFGCleanupPass());
		opt.RegisterPass(spvtools::CreateCompactIdsPass());
		spvtools::OptimizerOptions oo;
		oo.set_run_validator(false);
		std::vector<uint32> outSpv;
		if (opt.Run(spirvBuffer.data(), spirvBuffer.size(), &outSpv, oo) && outSpv.size() >= 5)
			spirvBuffer.swap(outSpv);
	}
	{
		static std::atomic<uint32> s_optLog{ 0 };
		const uint32 li = s_optLog.fetch_add(1, std::memory_order_relaxed);
		if (li < 16)
			cemuLog_log(LogType::Force, "WYSPVOPT #{}: opt={} spvx={} optSize={} type={} hash={:016x}_{:016x} words={}->{}",
				li, l_spvOpt ? 1 : 0, WySpvXEnabled() ? 1 : 0, spvOptions.optimizeSize ? 1 : 0, (int)m_type, m_baseHash, m_auxHash, l_wordsBeforeX, (uint32)spirvBuffer.size());
	}
#endif

	if (m_type == ShaderType::kFragment)
	{
		const int fp16Mode = WySpvFp16Mode();
		if (fp16Mode > 0)
		{
			const uint32 decorated = (fp16Mode >= 3)
				? WySpvInjectRelaxedPrecisionSafe(spirvBuffer, fp16Mode)
				: WySpvInjectRelaxedPrecision(spirvBuffer, fp16Mode);
			static std::atomic<uint32> s_fp16Log{ 0 };
			const uint32 li = s_fp16Log.fetch_add(1, std::memory_order_relaxed);
			if (li < 16)
				cemuLog_log(LogType::Force, "WYSPVFP16 #{}: mode={} ps={:016x} aux={:016x} relaxed={} words={}",
					li, fp16Mode, m_baseHash, m_auxHash, decorated, (uint32)spirvBuffer.size());
		}
	}

	//double timeDur = benchmarkTimer_stop(beginTime);
	//forceLogRemoveMe_printf("Shader GLSL-to-SPIRV compilation took %lfms Size %08x", timeDur, spirvBuffer.size()*4);

	// store in cache, unless it got compiled with debug info or is a modified shader from a gfx pack
	if (s_spirvCache && m_isGameShader && m_isGfxPackShader == false && !compileWithDebugInfo)
	{
		uint64 h1, h2;
		GenerateShaderPrecompiledCacheFilename(m_type, m_baseHash, m_auxHash, h1, h2);
		const uint64 l_cacheSalt = WySpvCacheFlagSalt();
		if (l_cacheSalt != 0)
		{
			h1 ^= l_cacheSalt;
			h2 ^= (l_cacheSalt * 0x9E3779B97F4A7C15ULL) ^ (l_cacheSalt >> 7);
		}
		s_spirvCache->AddFile({ h1, h2 }, (const uint8*)spirvBuffer.data(), spirvBuffer.size() * sizeof(uint32));
	}

	CreateVkShaderModule(spirvBuffer);

	// count compiled shader
	if (!s_isLoadingShadersVk)
	{
		if( m_isGameShader )
			++g_compiled_shaders_total;
	}

	FinishCompilation();
}

void RendererShaderVk::PreponeCompilation(bool isRenderThread)
{
	ShaderVkThreadPool.s_compilationQueueMutex.lock();
	bool isStillQueued = m_compilationState.hasState(COMPILATION_STATE::QUEUED);
	if (isStillQueued)
	{
		// remove from queue
		ShaderVkThreadPool.s_compilationQueue.erase(std::remove(ShaderVkThreadPool.s_compilationQueue.begin(), ShaderVkThreadPool.s_compilationQueue.end(), this), ShaderVkThreadPool.s_compilationQueue.end());
		m_compilationState.setValue(COMPILATION_STATE::COMPILING);
	}
	ShaderVkThreadPool.s_compilationQueueMutex.unlock();
	if (!isStillQueued)
	{
		const auto t0 = std::chrono::steady_clock::now();
		m_compilationState.waitUntilValue(COMPILATION_STATE::DONE);
		const auto dtUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
		--g_compiled_shaders_async; // compilation caused a stall so we don't consider this one async
		if (isRenderThread)
		{
			static const bool s_compProf = []() -> bool {
#ifdef __ANDROID__
				char p[PROP_VALUE_MAX] = { 0 };
				return __system_property_get("debug.andwellu.compprof", p) > 0 && p[0] == '1';
#else
				return false;
#endif
			}();
			if (s_compProf)
				cemuLog_log(LogType::Force, "[COMPPROF] sh WAIT durMs={:.2f} fr={}", dtUs / 1000.0, LatteGPUState.frameCounter);
		}
		return;
	}
	else
	{
		const auto t0 = std::chrono::steady_clock::now();
		// compile synchronously
		CompileInternal(isRenderThread);
		m_compilationState.setValue(COMPILATION_STATE::DONE);
		if (isRenderThread)
		{
			const auto dtUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
			static const bool s_compProf = []() -> bool {
#ifdef __ANDROID__
				char p[PROP_VALUE_MAX] = { 0 };
				return __system_property_get("debug.andwellu.compprof", p) > 0 && p[0] == '1';
#else
				return false;
#endif
			}();
			if (s_compProf)
				cemuLog_log(LogType::Force, "[COMPPROF] sh SYNC durMs={:.2f} fr={}", dtUs / 1000.0, LatteGPUState.frameCounter);
		}
	}
}

bool RendererShaderVk::IsCompiled()
{
	return m_compilationState.hasState(COMPILATION_STATE::DONE);
};

bool RendererShaderVk::WaitForCompiled()
{
	m_compilationState.waitUntilValue(COMPILATION_STATE::DONE);
	return true;
}

void RendererShaderVk::ShaderCacheLoading_begin(uint64 cacheTitleId)
{
	if (s_spirvCache)
	{
		delete s_spirvCache;
		s_spirvCache = nullptr;
	}
	uint32 spirvCacheMagic = GeneratePrecompiledCacheId();
	const std::string cacheFilename = fmt::format("{:016x}_spirv.bin", cacheTitleId);
	const fs::path cachePath = ActiveSettings::GetCachePath("shaderCache/precompiled/{}", cacheFilename);
	cemuLog_log(LogType::Force, "SPVEXP b1={} b2={} opt={} builtOpt={}", WySpvB1Enabled() ? 1 : 0, WySpvB2Enabled() ? 1 : 0, WySpvOptEnabled() ? 1 : 0,
#if defined(WY_ENABLE_SPIRV_OPT) && WY_ENABLE_SPIRV_OPT
		1
#else
		0
#endif
	);
	s_spirvCache = FileCache::Open(cachePath, true, spirvCacheMagic);
	if (s_spirvCache == nullptr)
		cemuLog_log(LogType::Force, "Unable to open SPIR-V cache {}", cacheFilename);
	s_isLoadingShadersVk = true;
}

void RendererShaderVk::ShaderCacheLoading_end()
{
	// keep g_spirvCache open since we will write to it while the game is running
	s_isLoadingShadersVk = false;
}

void RendererShaderVk::ShaderCacheLoading_Close()
{
    delete s_spirvCache;
    s_spirvCache = nullptr;
}
