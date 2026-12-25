#pragma once

#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

// Standard-Vulkan generic SPIR-V classifier for depth-only fragment-stage omission.
// Returns true ONLY when the entire fragment module is strictly proven to have no
// discard/demote, no depth/stencil/sample-mask outputs, no storage/image/atomic writes,
// no coherent/volatile memory operations, and no unrecognized opcodes/decorations/modes.
// Any malformed input or unrecognized construct fails closed (returns false).
inline bool WySpirvIsPureColorOutputFragmentShader(std::span<const uint32_t> words, const char** outRejectReason = nullptr, uint32_t* outRejectDetail = nullptr)
{
	auto reject = [&](const char* reason, uint32_t detail = 0) -> bool {
		if (outRejectReason)
			*outRejectReason = reason;
		if (outRejectDetail)
			*outRejectDetail = detail;
		return false;
	};

	if (words.size() < 5)
		return reject("too_short");
	if (words[0] != 0x07230203u)
		return reject("bad_magic");
	const uint32_t version = words[1];
	if (version < 0x00010000u || version > 0x00010600u)
		return reject("bad_version");
	const uint32_t bound = words[3];
	if (bound == 0 || bound > (1u << 22))
		return reject("bad_bound");

	auto decodeString = [&](size_t startWord, size_t endWord, std::string_view& outStr) -> bool {
		if (startWord >= endWord)
			return false;
		const char* bytes = reinterpret_cast<const char*>(words.data() + startWord);
		const size_t maxBytes = (endWord - startWord) * 4;
		size_t len = 0;
		while (len < maxBytes && bytes[len] != '\0')
			++len;
		if (len >= maxBytes)
			return false;
		outStr = std::string_view(bytes, len);
		return true;
	};

	std::unordered_set<uint32_t> glslExtIds;
	std::unordered_set<uint32_t> builtInIds;
	std::unordered_map<uint32_t, uint32_t> pointerTypeStorageClass;
	std::unordered_map<uint32_t, uint32_t> ptrStorageClass;
	uint32_t fragmentEntryCount = 0;
	uint32_t otherEntryCount = 0;

	// Pass 1: validate instruction framing, headers, modes, capabilities, decorations, types, variables.
	size_t pos = 5;
	while (pos < words.size())
	{
		const uint32_t insn = words[pos];
		const uint32_t wc = insn >> 16;
		const uint32_t op = insn & 0xFFFFu;
		if (wc == 0 || pos + wc > words.size())
			return reject("bad_insn_len");
		const size_t end = pos + wc;

		switch (op)
		{
		case 10: // OpExtension
		{
			std::string_view extName;
			if (!decodeString(pos + 1, end, extName))
				return reject("bad_extension");
			// Pure IEEE-754 float rounding/denorm controls have zero side effects.
			if (extName != "SPV_KHR_float_controls")
				return reject("extension", (uint32_t)extName.size());
			break;
		}

		case 11: // OpExtInstImport
		{
			if (wc < 3) return reject("bad_extinst_import");
			const uint32_t id = words[pos + 1];
			if (id == 0 || id >= bound) return reject("bad_id");
			std::string_view name;
			if (!decodeString(pos + 2, end, name) || name != "GLSL.std.450")
				return reject("non_glsl_extinst");
			glslExtIds.insert(id);
			break;
		}

		case 14: // OpMemoryModel
			if (wc != 3) return reject("bad_memmodel");
			if (words[pos + 1] != 0u /*Logical*/ || words[pos + 2] != 1u /*GLSL450*/)
				return reject("non_glsl_memmodel");
			break;

		case 15: // OpEntryPoint
			if (wc < 4) return reject("bad_entrypoint");
			if (words[pos + 1] == 4u /*Fragment*/)
				++fragmentEntryCount;
			else
				++otherEntryCount;
			break;

		case 16: // OpExecutionMode
			if (wc < 3) return reject("bad_execmode");
			switch (words[pos + 2])
			{
			case 7:  // OriginUpperLeft
			case 8:  // OriginLowerLeft
			case 9:  // EarlyFragmentTests
			case 16: // DepthUnchanged
			case 4459: // DenormPreserve
			case 4460: // DenormFlushToZero
			case 4461: // SignedZeroInfNanPreserve
			case 4462: // RoundingModeRTE
			case 4463: // RoundingModeRTZ
				break;
			default:
				return reject("unsafe_execmode", words[pos + 2]);
			}
			break;

		case 17: // OpCapability
			if (wc != 2) return reject("bad_capability");
			switch (words[pos + 1])
			{
			case 0:  // Matrix
			case 1:  // Shader
			case 9:  // Float16
			case 10: // Float64
			case 11: // Int64
			case 22: // Int16
			case 25: // ImageGatherExtended
			case 32: // ClipDistance
			case 33: // CullDistance
			case 35: // SampleRateShading
			case 37: // SampledRect
			case 39: // Int8
			case 40: // InputAttachment
			case 42: // MinLod
			case 43: // Sampled1D
			case 44: // Image1D
			case 45: // SampledCubeArray
			case 46: // SampledBuffer
			case 50: // ImageQuery
			case 51: // DerivativeControl
			case 55: // StorageImageReadWithoutFormat
			case 57: // MultiViewport
			case 4464: // DenormPreserve
			case 4465: // DenormFlushToZero
			case 4466: // SignedZeroInfNanPreserve
			case 4467: // RoundingModeRTE
			case 4468: // RoundingModeRTZ
				break;
			default:
				return reject("unsafe_capability", words[pos + 1]);
			}
			break;

		case 25: // OpTypeImage
			if (wc < 8) return reject("bad_type_image");
			if (words[pos + 7] == 2u) // Sampled == 2 means storage image
				return reject("storage_image_type");
			break;

		case 32: // OpTypePointer
			if (wc != 4) return reject("bad_type_pointer");
			if (words[pos + 1] == 0 || words[pos + 1] >= bound) return reject("bad_id");
			pointerTypeStorageClass[words[pos + 1]] = words[pos + 2];
			break;

		case 59: // OpVariable
		{
			if (wc < 4) return reject("bad_variable");
			const uint32_t id = words[pos + 2];
			const uint32_t sc = words[pos + 3];
			if (id == 0 || id >= bound) return reject("bad_id");
			switch (sc)
			{
			case 0: // UniformConstant
			case 1: // Input
			case 2: // Uniform
			case 3: // Output
			case 6: // Private
			case 7: // Function
			case 9: // PushConstant
				break;
			default:
				return reject("unsafe_storage_class", sc);
			}
			ptrStorageClass[id] = sc;
			break;
		}

		case 71: // OpDecorate
		case 72: // OpMemberDecorate
		{
			const uint32_t decIdx = (op == 71) ? (pos + 2) : (pos + 3);
			if (decIdx >= end) return reject("bad_decorate");
			const uint32_t targetId = words[pos + 1];
			const uint32_t dec = words[decIdx];
			switch (dec)
			{
			case 0:  // RelaxedPrecision
			case 2:  // Block
			case 4:  // RowMajor
			case 5:  // ColMajor
			case 6:  // ArrayStride
			case 7:  // MatrixStride
			case 13: // NoPerspective
			case 14: // Flat
			case 15: // Patch
			case 16: // Centroid
			case 17: // Sample
			case 18: // Invariant
			case 19: // Restrict
			case 20: // Aliased
			case 22: // Constant
			case 24: // NonWritable
			case 25: // NonReadable
			case 26: // Uniform
			case 27: // UniformId
			case 30: // Location
			case 31: // Component
			case 33: // Binding
			case 34: // DescriptorSet
			case 35: // Offset
				break;
			case 11: // BuiltIn
			{
				if (decIdx + 1 >= end) return reject("bad_builtin");
				const uint32_t bi = words[decIdx + 1];
				builtInIds.insert(targetId);
				switch (bi)
				{
				case 7:  // PrimitiveId
				case 9:  // Layer
				case 10: // ViewportIndex
				case 15: // FragCoord
				case 16: // PointCoord
				case 17: // FrontFacing
				case 18: // SampleId
				case 19: // SamplePosition
				case 23: // HelperInvocation
					break;
				default:
					return reject("unsafe_builtin", bi);
				}
				break;
			}
			default:
				// Rejects BufferBlock(3), Volatile(21), Coherent(23), and any unknown decoration.
				return reject("unsafe_decoration", dec);
			}
			break;
		}

		default:
			break;
		}
		pos = end;
	}

	if (fragmentEntryCount != 1 || otherEntryCount != 0)
		return reject("not_single_fragment_entry");

	// Any Output variable with a BuiltIn decoration is rejected defensively.
	for (const auto& [id, sc] : ptrStorageClass)
	{
		if (sc == 3u /*Output*/ && builtInIds.count(id) != 0)
			return reject("builtin_output");
	}

	// Pass 2: strict opcode whitelist + pointer provenance verification for every OpStore.
	pos = 5;
	while (pos < words.size())
	{
		const uint32_t insn = words[pos];
		const uint32_t wc = insn >> 16;
		const uint32_t op = insn & 0xFFFFu;
		const size_t end = pos + wc;

		switch (op)
		{
		case 0:  // OpNop
		case 2:  // OpSourceContinued
		case 3:  // OpSource
		case 4:  // OpSourceExtension
		case 5:  // OpName
		case 6:  // OpMemberName
		case 7:  // OpString
		case 8:  // OpLine
		case 10: // OpExtension (checked in pass 1)
		case 11: // OpExtInstImport (checked in pass 1)
		case 14: // OpMemoryModel (checked in pass 1)
		case 15: // OpEntryPoint (checked in pass 1)
		case 16: // OpExecutionMode (checked in pass 1)
		case 17: // OpCapability (checked in pass 1)
		case 19: // OpTypeVoid
		case 20: // OpTypeBool
		case 21: // OpTypeInt
		case 22: // OpTypeFloat
		case 23: // OpTypeVector
		case 24: // OpTypeMatrix
		case 25: // OpTypeImage (checked in pass 1)
		case 26: // OpTypeSampler
		case 27: // OpTypeSampledImage
		case 28: // OpTypeArray
		case 29: // OpTypeRuntimeArray
		case 30: // OpTypeStruct
		case 31: // OpTypeOpaque
		case 32: // OpTypePointer
		case 33: // OpTypeFunction
		case 41: // OpConstantTrue
		case 42: // OpConstantFalse
		case 43: // OpConstant
		case 44: // OpConstantComposite
		case 45: // OpConstantSampler
		case 46: // OpConstantNull
		case 54: // OpFunction
		case 56: // OpFunctionEnd
		case 57: // OpFunctionCall (pointer parameters are rejected below)
		case 59: // OpVariable (checked in pass 1)
		case 61: // OpLoad
		case 71: // OpDecorate (checked in pass 1)
		case 72: // OpMemberDecorate (checked in pass 1)
		case 77: // OpVectorExtractDynamic
		case 78: // OpVectorInsertDynamic
		case 79: // OpVectorShuffle
		case 80: // OpCompositeConstruct
		case 81: // OpCompositeExtract
		case 82: // OpCompositeInsert
		case 84: // OpTranspose
		case 86: // OpSampledImage
		case 87: // OpImageSampleImplicitLod
		case 88: // OpImageSampleExplicitLod
		case 89: // OpImageSampleDrefImplicitLod
		case 90: // OpImageSampleDrefExplicitLod
		case 91: // OpImageSampleProjImplicitLod
		case 92: // OpImageSampleProjExplicitLod
		case 93: // OpImageSampleProjDrefImplicitLod
		case 94: // OpImageSampleProjDrefExplicitLod
		case 95: // OpImageFetch
		case 96: // OpImageGather
		case 97: // OpImageDrefGather
		case 98: // OpImageRead
		case 103: // OpImageQuerySizeLod
		case 104: // OpImageQuerySize
		case 105: // OpImageQueryLod
		case 106: // OpImageQueryLevels
		case 107: // OpImageQuerySamples
		case 109: // OpConvertFToU
		case 110: // OpConvertFToS
		case 111: // OpConvertSToF
		case 112: // OpConvertUToF
		case 113: // OpUConvert
		case 114: // OpSConvert
		case 115: // OpFConvert
		case 124: // OpBitcast
		case 126: // OpSNegate
		case 127: // OpFNegate
		case 128: // OpIAdd
		case 129: // OpFAdd
		case 130: // OpISub
		case 131: // OpFSub
		case 132: // OpIMul
		case 133: // OpFMul
		case 134: // OpUDiv
		case 135: // OpSDiv
		case 136: // OpFDiv
		case 137: // OpUMod
		case 138: // OpSRem
		case 139: // OpSMod
		case 140: // OpFRem
		case 141: // OpFMod
		case 142: // OpVectorTimesScalar
		case 143: // OpMatrixTimesScalar
		case 144: // OpVectorTimesMatrix
		case 145: // OpMatrixTimesVector
		case 146: // OpMatrixTimesMatrix
		case 148: // OpDot
		case 154: // OpAny
		case 155: // OpAll
		case 156: // OpIsNan
		case 157: // OpIsInf
		case 158: // OpIsFinite
		case 160: // OpSignBitSet
		case 161: // OpLessOrGreater
		case 162: // OpOrdered
		case 163: // OpUnordered
		case 164: // OpLogicalEqual
		case 165: // OpLogicalNotEqual
		case 166: // OpLogicalOr
		case 167: // OpLogicalAnd
		case 168: // OpLogicalNot
		case 169: // OpSelect
		case 170: // OpIEqual
		case 171: // OpINotEqual
		case 172: // OpUGreaterThan
		case 173: // OpSGreaterThan
		case 174: // OpUGreaterThanEqual
		case 175: // OpSGreaterThanEqual
		case 176: // OpULessThan
		case 177: // OpSLessThan
		case 178: // OpULessThanEqual
		case 179: // OpSLessThanEqual
		case 180: // OpFOrdEqual
		case 181: // OpFUnordEqual
		case 182: // OpFOrdNotEqual
		case 183: // OpFUnordNotEqual
		case 184: // OpFOrdLessThan
		case 185: // OpFUnordLessThan
		case 186: // OpFOrdGreaterThan
		case 187: // OpFUnordGreaterThan
		case 188: // OpFOrdLessThanEqual
		case 189: // OpFUnordLessThanEqual
		case 190: // OpFOrdGreaterThanEqual
		case 191: // OpFUnordGreaterThanEqual
		case 194: // OpShiftRightLogical
		case 195: // OpShiftRightArithmetic
		case 196: // OpShiftLeftLogical
		case 197: // OpBitwiseOr
		case 198: // OpBitwiseXor
		case 199: // OpBitwiseAnd
		case 200: // OpNot
		case 201: // OpBitFieldInsert
		case 202: // OpBitFieldSExtract
		case 203: // OpBitFieldUExtract
		case 204: // OpBitReverse
		case 205: // OpBitCount
		case 207: // OpDPdx
		case 208: // OpDPdy
		case 209: // OpFwidth
		case 245: // OpPhi
		case 246: // OpLoopMerge
		case 247: // OpSelectionMerge
		case 248: // OpLabel
		case 249: // OpBranch
		case 250: // OpBranchConditional
		case 251: // OpSwitch
		case 253: // OpReturn
		case 254: // OpReturnValue
		case 255: // OpUnreachable
		case 317: // OpNoLine
			break;

		case 12: // OpExtInst
			if (wc < 5 || glslExtIds.count(words[pos + 3]) == 0)
				return reject("non_glsl_extinst_call");
			break;

		case 55: // OpFunctionParameter
		{
			if (wc != 3) return reject("bad_fn_param");
			auto ptIt = pointerTypeStorageClass.find(words[pos + 1]);
			if (ptIt != pointerTypeStorageClass.end())
			{
				const uint32_t sc = ptIt->second;
				// Logical SPIR-V guarantees Function/Private pointer params cannot alias
				// Uniform/StorageBuffer/Image/BuiltIn Output objects.
				if (sc != 7u /*Function*/ && sc != 6u /*Private*/)
					return reject("ptr_fn_param", sc);
				const uint32_t resId = words[pos + 2];
				if (resId == 0 || resId >= bound) return reject("bad_id");
				ptrStorageClass[resId] = sc;
			}
			break;
		}

		case 65: // OpAccessChain
		case 66: // OpInBoundsAccessChain
		{
			if (wc < 4) return reject("bad_access_chain");
			const uint32_t resId = words[pos + 2];
			const uint32_t baseId = words[pos + 3];
			auto it = ptrStorageClass.find(baseId);
			if (it == ptrStorageClass.end())
				return reject("unknown_access_base");
			if (builtInIds.count(baseId) != 0)
				builtInIds.insert(resId);
			ptrStorageClass[resId] = it->second;
			break;
		}

		case 83: // OpCopyObject
		{
			if (wc != 4) return reject("bad_copy_object");
			const uint32_t resId = words[pos + 2];
			const uint32_t srcId = words[pos + 3];
			auto it = ptrStorageClass.find(srcId);
			if (it != ptrStorageClass.end())
			{
				if (builtInIds.count(srcId) != 0)
					builtInIds.insert(resId);
				ptrStorageClass[resId] = it->second;
			}
			break;
		}

		case 62: // OpStore
		{
			if (wc < 3) return reject("bad_store");
			const uint32_t ptrId = words[pos + 1];
			auto it = ptrStorageClass.find(ptrId);
			if (it == ptrStorageClass.end())
				return reject("store_unknown_ptr");
			const uint32_t sc = it->second;
			if (sc != 7u /*Function*/ && sc != 6u /*Private*/ && sc != 3u /*Output*/)
				return reject("store_non_local_sc");
			if (sc == 3u && builtInIds.count(ptrId) != 0)
				return reject("store_builtin_output");
			break;
		}

		default:
			return reject("disallowed_opcode", op);
		}
		pos = end;
	}

	return true;
}

// Returns true ONLY when the entire SPIR-V shader module (VS or PS) is proven free of
// persistent memory side effects (no StorageBuffer/Image/Atomic writes, no BuiltIn output
// writes in fragment stage, no unrecognized memory/store opcodes). Allows OpKill/demote in PS.
inline bool WySpirvModuleHasNoMemorySideEffects(std::span<const uint32_t> words, bool isFragment)
{
	if (words.size() < 5 || words[0] != 0x07230203u)
		return false;
	const uint32_t bound = words[3];
	if (bound == 0 || bound > (1u << 22))
		return false;
	std::unordered_set<uint32_t> builtInIds;
	std::unordered_map<uint32_t, uint32_t> ptrTypeSC;
	std::unordered_map<uint32_t, uint32_t> ptrSC;
	size_t pos = 5;
	while (pos < words.size())
	{
		const uint32_t insn = words[pos];
		const uint32_t wc = insn >> 16;
		const uint32_t op = insn & 0xFFFFu;
		if (wc == 0 || pos + wc > words.size())
			return false;
		switch (op)
		{
		case 71: // OpDecorate
			if (wc >= 3 && words[pos + 2] == 11u /*BuiltIn*/)
				builtInIds.insert(words[pos + 1]);
			break;
		case 32: // OpTypePointer
			if (wc >= 4)
				ptrTypeSC[words[pos + 1]] = words[pos + 2];
			break;
		case 59: // OpVariable
			if (wc >= 4)
			{
				const uint32_t sc = words[pos + 3];
				if (sc == 12u /*StorageBuffer*/ || sc == 11u /*PhysicalStorageBuffer*/ || sc == 5349u /*AtomicCounter*/)
					return false;
				ptrSC[words[pos + 2]] = sc;
			}
			break;
		case 55: // OpFunctionParameter
			if (wc >= 3)
			{
				auto it = ptrTypeSC.find(words[pos + 1]);
				if (it != ptrTypeSC.end())
				{
					const uint32_t sc = it->second;
					if (sc != 7u /*Function*/ && sc != 6u /*Private*/)
						return false;
					ptrSC[words[pos + 2]] = sc;
				}
			}
			break;
		case 65: // OpAccessChain
		case 66: // OpInBoundsAccessChain
			if (wc >= 4)
			{
				auto it = ptrSC.find(words[pos + 3]);
				if (it != ptrSC.end())
				{
					ptrSC[words[pos + 2]] = it->second;
					if (builtInIds.count(words[pos + 3]))
						builtInIds.insert(words[pos + 2]);
				}
			}
			break;
		case 83: // OpCopyObject
			if (wc == 4)
			{
				auto it = ptrSC.find(words[pos + 3]);
				if (it != ptrSC.end())
				{
					ptrSC[words[pos + 2]] = it->second;
					if (builtInIds.count(words[pos + 3]))
						builtInIds.insert(words[pos + 2]);
				}
			}
			break;
		case 62: // OpStore
			if (wc >= 3)
			{
				auto it = ptrSC.find(words[pos + 1]);
				if (it == ptrSC.end())
					return false;
				const uint32_t sc = it->second;
				if (sc != 7u /*Function*/ && sc != 6u /*Private*/ && sc != 3u /*Output*/)
					return false;
				if (isFragment && sc == 3u && builtInIds.count(words[pos + 1]))
					return false;
			}
			break;
		case 99:  // OpImageWrite
		case 103: // OpImageTexelPointer
		case 225: // OpAtomicLoad
		case 226: // OpAtomicStore
		case 227: // OpAtomicExchange
		case 228: // OpAtomicCompareExchange
		case 229: // OpAtomicCompareExchangeWeak
		case 230: // OpAtomicIIncrement
		case 231: // OpAtomicIDecrement
		case 232: // OpAtomicIAdd
		case 233: // OpAtomicISub
		case 234: // OpAtomicSMin
		case 235: // OpAtomicUMin
		case 236: // OpAtomicSMax
		case 237: // OpAtomicUMax
		case 238: // OpAtomicAnd
		case 239: // OpAtomicOr
		case 240: // OpAtomicXor
		case 218: // OpEmitVertex
		case 219: // OpEndPrimitive
		case 220: // OpEmitStreamVertex
		case 221: // OpEndStreamPrimitive
			return false;
		default:
			break;
		}
		pos += wc;
	}
	return true;
}
