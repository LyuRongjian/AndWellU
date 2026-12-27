#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace WySubpassPp
{
	inline bool Enabled()
	{
#if defined(__ANDROID__)
		static const bool s_en = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			return !(__system_property_get("debug.andwellu.subpasspp", p) > 0 && p[0] == '0');
		}();
		return s_en;
#else
		return false;
#endif
	}

	inline bool ReorderEnabled()
	{
#if defined(__ANDROID__)
		static const bool s_en = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			return (__system_property_get("debug.andwellu.subpassreorder", p) > 0 && p[0] == '1');
		}();
		return s_en;
#else
		return false;
#endif
	}

	// Minimal SPIR-V opcodes used by analyzer/rewriter.
	constexpr uint32_t kSpvMagic = 0x07230203u;
	constexpr uint32_t kOpCapability = 17u;
	constexpr uint32_t kOpTypeVoid = 19u;
	constexpr uint32_t kOpTypeInt = 21u;
	constexpr uint32_t kOpTypeFloat = 22u;
	constexpr uint32_t kOpTypeVector = 23u;
	constexpr uint32_t kOpTypeImage = 25u;
	constexpr uint32_t kOpTypeSampledImage = 27u;
	constexpr uint32_t kOpTypePointer = 32u;
	constexpr uint32_t kOpConstantTrue = 41u;
	constexpr uint32_t kOpConstantFalse = 42u;
	constexpr uint32_t kOpConstant = 43u;
	constexpr uint32_t kOpConstantComposite = 44u;
	constexpr uint32_t kOpConstantSampler = 45u;
	constexpr uint32_t kOpConstantNull = 46u;
	constexpr uint32_t kOpSpecConstant = 48u;
	constexpr uint32_t kOpSpecConstantComposite = 49u;
	constexpr uint32_t kOpSpecConstantOp = 50u;
	constexpr uint32_t kOpFunction = 54u;
	constexpr uint32_t kOpFunctionCall = 57u;
	constexpr uint32_t kOpVariable = 59u;
	constexpr uint32_t kOpLoad = 61u;
	constexpr uint32_t kOpStore = 62u;
	constexpr uint32_t kOpAccessChain = 65u;
	constexpr uint32_t kOpDecorate = 71u;
	constexpr uint32_t kOpVectorShuffle = 79u;
	constexpr uint32_t kOpCompositeConstruct = 80u;
	constexpr uint32_t kOpCompositeExtract = 81u;
	constexpr uint32_t kOpImageSampleImplicitLod = 87u;
	constexpr uint32_t kOpImageRead = 98u;
	constexpr uint32_t kOpImageWrite = 99u;
	constexpr uint32_t kOpPhi = 245u;
	constexpr uint32_t kOpLoopMerge = 246u;
	constexpr uint32_t kOpSelectionMerge = 247u;
	constexpr uint32_t kOpBranchConditional = 250u;
	constexpr uint32_t kOpSwitch = 251u;
	constexpr uint32_t kOpBitcast = 124u;
	constexpr uint32_t kOpShiftRightLogical = 194u;
	constexpr uint32_t kOpShiftLeftLogical = 196u;
	constexpr uint32_t kOpBitwiseOr = 197u;
	constexpr uint32_t kOpBitwiseAnd = 199u;
	constexpr uint32_t kOpKill = 252u;
	constexpr uint32_t kOpDemoteToHelper = 5380u;

	constexpr uint32_t kCapInputAttachment = 40u;
	constexpr uint32_t kDecRelaxedPrecision = 0u;
	constexpr uint32_t kDecLocation = 30u;
	constexpr uint32_t kDecBinding = 33u;
	constexpr uint32_t kDecDescriptorSet = 34u;
	constexpr uint32_t kDecInputAttachmentIndex = 43u;
	constexpr uint32_t kStorageUniformConstant = 0u;
	constexpr uint32_t kStorageInput = 1u;
	constexpr uint32_t kStorageOutput = 3u;
	constexpr uint32_t kStorageFunction = 7u;
	constexpr uint32_t kDim2D = 1u;
	constexpr uint32_t kDimSubpassData = 6u;

	inline uint32_t MakeWord0(uint16_t wc, uint16_t op)
	{
		return (uint32_t(wc) << 16) | uint32_t(op);
	}

	// Checks a fragment SPIR-V module for a single unmodified Input(Location L).xy ->
	// OpImageSampleImplicitLod on (set=1, binding=targetBinding), with no kills/writes.
	// If valid, returns true and sets outUvLoc.
	inline bool AnalyzeFragSimpleSample(std::span<const uint32_t> spv, uint32_t targetBinding, uint32_t& outUvLoc, const char** outReason = nullptr)
	{
		outUvLoc = 0xFFFFFFFFu;
		auto rej = [&](const char* r) { if (outReason) *outReason = r; return false; };
		if (spv.size() < 5 || spv[0] != kSpvMagic)
			return rej("bad_hdr");

		std::unordered_map<uint32_t, uint32_t> decSet, decBinding, decLoc;
		std::unordered_map<uint32_t, uint32_t> intConstVal;
		std::unordered_set<uint32_t> constantIds;
		std::unordered_map<uint32_t, uint32_t> varStorage, varType;
		std::unordered_map<uint32_t, uint32_t> ptrPointee;
		std::unordered_map<uint32_t, uint32_t> sampledImgInner;
		std::unordered_map<uint32_t, std::array<uint32_t, 7>> imgInfo;
		uint32_t float32Ty = 0, v4floatTy = 0, v2floatTy = 0;

		struct LoadInfo { uint32_t ptr = 0; uint32_t resTy = 0; };
		std::unordered_map<uint32_t, LoadInfo> loads;
		struct AccessInfo { uint32_t base = 0; uint32_t idx0 = 0xFFFFFFFFu; };
		std::unordered_map<uint32_t, AccessInfo> accesses;
		std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> compConstruct2;
		std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> compExtract;
		std::unordered_map<uint32_t, std::vector<uint32_t>> funcVarStores; // funcVarId -> stored value IDs
		std::unordered_map<uint32_t, uint32_t> funcVarComp0Stores, funcVarComp1Stores;
		std::unordered_map<uint32_t, uint32_t> funcVarCompStoreCount0, funcVarCompStoreCount1;
		uint32_t targetVar = 0;

		// Pass 1: declarations, decorations, safety scan, instructions
		size_t pos = 5;
		while (pos < spv.size())
		{
			const uint32_t wc = spv[pos] >> 16;
			const uint32_t op = spv[pos] & 0xFFFFu;
			if (wc == 0 || pos + wc > spv.size())
				return rej("trunc");
			if (op == kOpKill || op == kOpDemoteToHelper || op == kOpImageWrite)
				return rej("side_eff");
			if (op == kOpDecorate && wc >= 4)
			{
				if (spv[pos + 2] == kDecDescriptorSet) decSet[spv[pos + 1]] = spv[pos + 3];
				else if (spv[pos + 2] == kDecBinding) decBinding[spv[pos + 1]] = spv[pos + 3];
				else if (spv[pos + 2] == kDecLocation) decLoc[spv[pos + 1]] = spv[pos + 3];
			}
			else if (op == kOpTypeFloat && wc == 3 && spv[pos + 2] == 32u)
				float32Ty = spv[pos + 1];
			else if (op == kOpTypeVector && wc == 4 && spv[pos + 2] == float32Ty)
			{
				if (spv[pos + 3] == 2u) v2floatTy = spv[pos + 1];
				else if (spv[pos + 3] == 4u) v4floatTy = spv[pos + 1];
			}
			else if (op == kOpTypeImage && wc >= 9)
			{
				std::array<uint32_t, 7> info{};
				for (uint32_t k = 0; k < 7; ++k) info[k] = spv[pos + 2 + k];
				imgInfo[spv[pos + 1]] = info;
			}
			else if (op == kOpTypeSampledImage && wc == 3)
				sampledImgInner[spv[pos + 1]] = spv[pos + 2];
			else if (op == kOpTypePointer && wc == 4)
				ptrPointee[spv[pos + 2] == kStorageFunction ? spv[pos + 1] : spv[pos + 1]] = spv[pos + 3];
			else if (op == kOpConstant && wc == 4)
			{
				intConstVal[spv[pos + 2]] = spv[pos + 3];
				constantIds.insert(spv[pos + 2]);
			}
			else if ((op == kOpConstantTrue || op == kOpConstantFalse || op == kOpConstantComposite ||
				op == kOpConstantSampler || op == kOpConstantNull || op == kOpSpecConstant ||
				op == kOpSpecConstantComposite || op == kOpSpecConstantOp) && wc >= 3)
				constantIds.insert(spv[pos + 2]);
			else if (op == kOpVariable && wc >= 4)
			{
				varType[spv[pos + 2]] = spv[pos + 1];
				varStorage[spv[pos + 2]] = spv[pos + 3];
			}
			else if (op == kOpLoad && wc >= 4)
				loads[spv[pos + 2]] = { spv[pos + 3], spv[pos + 1] };
			else if (op == kOpAccessChain && wc == 5)
			{
				auto it = intConstVal.find(spv[pos + 4]);
				accesses[spv[pos + 2]] = { spv[pos + 3], it != intConstVal.end() ? it->second : 0xFFFFFFFFu };
			}
			else if (op == kOpStore && wc >= 3)
			{
				const uint32_t dst = spv[pos + 1];
				const uint32_t val = spv[pos + 2];
				if (auto vs = varStorage.find(dst); vs != varStorage.end() && vs->second == kStorageFunction)
					funcVarStores[dst].push_back(val);
				else if (auto ac = accesses.find(dst); ac != accesses.end())
				{
					if (ac->second.idx0 == 0u) { funcVarComp0Stores[ac->second.base] = val; funcVarCompStoreCount0[ac->second.base]++; }
					else if (ac->second.idx0 == 1u) { funcVarComp1Stores[ac->second.base] = val; funcVarCompStoreCount1[ac->second.base]++; }
				}
			}
			else if (op == kOpCompositeConstruct && wc == 5)
				compConstruct2[spv[pos + 2]] = { spv[pos + 3], spv[pos + 4] };
			else if (op == kOpCompositeExtract && wc == 5)
				compExtract[spv[pos + 2]] = { spv[pos + 3], spv[pos + 4] };
			pos += wc;
		}

		// Locate exact target variable at (set=1, binding=targetBinding).
		for (const auto& [vid, st] : varStorage)
		{
			if (st != kStorageUniformConstant) continue;
			auto sIt = decSet.find(vid);
			auto bIt = decBinding.find(vid);
			if (sIt != decSet.end() && bIt != decBinding.end() && sIt->second == 1u && bIt->second == targetBinding)
			{
				if (targetVar != 0) return rej("dup_bind");
				targetVar = vid;
			}
		}
		if (targetVar == 0) return rej("no_bind");
		const uint32_t pTy = varType[targetVar];
		auto siTyIt = ptrPointee.find(pTy);
		if (siTyIt == ptrPointee.end()) return rej("no_ptr");
		auto imgTyIt = sampledImgInner.find(siTyIt->second);
		if (imgTyIt == sampledImgInner.end()) return rej("not_sampled_img");
		auto iiIt = imgInfo.find(imgTyIt->second);
		if (iiIt == imgInfo.end()) return rej("no_img_info");
		const auto& ii = iiIt->second;
		// float, 2D, depth=0, arrayed=0, MS=0, sampled=1, format=Unknown(0)
		if (ii[0] != float32Ty || ii[1] != kDim2D || ii[2] != 0u || ii[3] != 0u || ii[4] != 0u || ii[5] != 1u || ii[6] != 0u)
			return rej("bad_img_type");

		// Confirm targetVar is loaded exactly once and used in exactly one OpImageSampleImplicitLod.
		uint32_t targetLoadId = 0;
		uint32_t sampleUvId = 0;
		uint32_t sampleResTy = 0;
		uint32_t targetVarUses = 0;
		uint32_t targetLoadUses = 0;
		pos = 5;
		while (pos < spv.size())
		{
			const uint32_t wc = spv[pos] >> 16;
			const uint32_t op = spv[pos] & 0xFFFFu;
			if (op != kOpDecorate && op != kOpVariable && op != 5u)
			{
				for (uint32_t i = 1; i < wc; ++i)
				{
					// Skip result ID slots for instructions that have them.
					if (op == kOpLoad && i == 2) continue;
					if (op == kOpImageSampleImplicitLod && i == 2) continue;
					if (spv[pos + i] == targetVar)
					{
						targetVarUses++;
						if (op == kOpLoad && i == 3 && wc == 4)
							targetLoadId = spv[pos + 2];
						else
							return rej("var_other_use");
					}
					else if (targetLoadId != 0 && spv[pos + i] == targetLoadId)
					{
						targetLoadUses++;
						if (op == kOpImageSampleImplicitLod && i == 3 && wc == 5)
						{
							sampleResTy = spv[pos + 1];
							sampleUvId = spv[pos + 4];
						}
						else
							return rej("load_other_use");
					}
				}
			}
			pos += wc;
		}
		if (targetVarUses != 1 || targetLoadId == 0 || targetLoadUses != 1 || sampleResTy != v4floatTy || sampleUvId == 0)
			return rej("bad_sample_use");

		// Trace sampleUvId -> unmodified Input(Location L).xy.
		auto traceCompToInput = [&](uint32_t valId, uint32_t wantComp, uint32_t& outLoc) -> bool {
			uint32_t cur = valId;
			for (int step = 0; step < 8; ++step)
			{
				if (auto ce = compExtract.find(cur); ce != compExtract.end())
				{
					if (ce->second.second != wantComp) return false;
					cur = ce->second.first;
					continue;
				}
				auto ld = loads.find(cur);
				if (ld == loads.end()) return false;
				const uint32_t ptr = ld->second.ptr;
				if (auto vs = varStorage.find(ptr); vs != varStorage.end())
				{
					if (vs->second == kStorageInput)
					{
						auto li = decLoc.find(ptr);
						if (li == decLoc.end()) return false;
						outLoc = li->second;
						return true;
					}
					if (vs->second == kStorageFunction)
					{
						// Expect constant initialization stores + exactly 1 non-constant Input load store.
						// Any store of a non-load/non-constant value would make the passthrough proof invalid.
						uint32_t srcVal = 0;
						uint32_t nonConstStores = 0;
						for (uint32_t sv : funcVarStores[ptr])
						{
							if (loads.find(sv) != loads.end())
							{
								srcVal = sv;
								nonConstStores++;
							}
							else if (constantIds.find(sv) == constantIds.end())
								return false;
						}
						if (nonConstStores != 1) return false;
						// Must not be overwritten per-component before sample (for comp wantComp).
						if (wantComp == 0 && funcVarCompStoreCount0[ptr] != 0) return false;
						if (wantComp == 1 && funcVarCompStoreCount1[ptr] != 0) return false;
						cur = srcVal;
						continue;
					}
					return false;
				}
				if (auto ac = accesses.find(ptr); ac != accesses.end())
				{
					if (ac->second.idx0 != wantComp) return false;
					const uint32_t base = ac->second.base;
					auto bvs = varStorage.find(base);
					if (bvs == varStorage.end()) return false;
					if (bvs->second == kStorageInput)
					{
						auto li = decLoc.find(base);
						if (li == decLoc.end()) return false;
						outLoc = li->second;
						return true;
					}
					if (bvs->second == kStorageFunction)
					{
						// Either base stored once from an Input load (before any comp overwrite — note ps_f15e452e overwrites base %12 AFTER sampling %45/%57, which happens after the OpAccessChain/OpLoad in program order!).
						// Verify strictly in program order instead of just total counts!
						uint32_t lastInputLoc = 0xFFFFFFFFu;
						size_t p2 = 5;
						bool okOrder = false;
						while (p2 < spv.size())
						{
							const uint32_t wc2 = spv[p2] >> 16;
							const uint32_t op2 = spv[p2] & 0xFFFFu;
							if (op2 == kOpStore && wc2 >= 3)
							{
								const uint32_t dst2 = spv[p2 + 1];
								const uint32_t val2 = spv[p2 + 2];
								if (dst2 == base)
								{
									lastInputLoc = 0xFFFFFFFFu;
									if (auto ld2 = loads.find(val2); ld2 != loads.end())
									{
										auto vs2 = varStorage.find(ld2->second.ptr);
										if (vs2 != varStorage.end() && vs2->second == kStorageInput)
										{
											if (auto li2 = decLoc.find(ld2->second.ptr); li2 != decLoc.end())
												lastInputLoc = li2->second;
										}
									}
								}
								else if (auto ac2 = accesses.find(dst2); ac2 != accesses.end() && ac2->second.base == base && ac2->second.idx0 == wantComp)
								{
									lastInputLoc = 0xFFFFFFFFu;
								}
							}
							else if (op2 == kOpLoad && wc2 == 4 && spv[p2 + 2] == cur)
							{
								if (lastInputLoc != 0xFFFFFFFFu)
								{
									outLoc = lastInputLoc;
									okOrder = true;
								}
								break;
							}
							p2 += wc2;
						}
						return okOrder;
					}
					return false;
				}
				return false;
			}
			return false;
		};

		auto cc = compConstruct2.find(sampleUvId);
		if (cc == compConstruct2.end()) return rej("uv_not_cc2");
		uint32_t locX = 0xFFFFFFFFu, locY = 0xFFFFFFFFu;
		if (!traceCompToInput(cc->second.first, 0u, locX) || !traceCompToInput(cc->second.second, 1u, locY))
			return rej("uv_not_input");
		if (locX != locY) return rej("uv_loc_mismatch");
		outUvLoc = locX;
		if (outReason) *outReason = "ok";
		return true;
	}

	// Rewrites (set=1, binding=targetBinding) OpImageSampleImplicitLod -> SubpassData OpImageRead
	// with exact component swizzle (compSel[0..3]: 0=R,1=G,2=B,3=A,4/6/7=0.0,5=1.0).
	inline bool PatchFragToInputAtt(std::span<const uint32_t> src, uint32_t targetBinding,
		const uint32_t compSel[4], std::vector<uint32_t>& outSpv, const char** outReason = nullptr)
	{
		outSpv.clear();
		uint32_t dummyLoc = 0;
		if (!AnalyzeFragSimpleSample(src, targetBinding, dummyLoc, outReason))
			return false;

		auto rej = [&](const char* r) { if (outReason) *outReason = r; return false; };
		bool hasInputAttCap = false;
		std::unordered_map<uint32_t, uint32_t> decSet, decBinding;
		std::unordered_map<uint32_t, uint32_t> varStorage;
		std::unordered_set<uint32_t> relaxedIds;
		uint32_t float32Ty = 0, v4floatTy = 0, int32Ty = 0, v2intTy = 0;
		uint32_t int0Id = 0, float0Id = 0, float1Id = 0;
		uint32_t targetVar = 0, targetLoadId = 0, targetSampleResId = 0;
		size_t firstFuncPos = src.size();
		size_t firstTypePos = src.size();
		size_t lastCapPos = 5;
		size_t lastDecoratePos = 5;

		size_t pos = 5;
		while (pos < src.size())
		{
			const uint32_t wc = src[pos] >> 16;
			const uint32_t op = src[pos] & 0xFFFFu;
			if (op == kOpCapability && wc == 2)
			{
				lastCapPos = pos + wc;
				if (src[pos + 1] == kCapInputAttachment) hasInputAttCap = true;
			}
			else if (op == kOpDecorate && wc >= 3)
			{
				lastDecoratePos = pos + wc;
				if (wc >= 4 && src[pos + 2] == kDecDescriptorSet) decSet[src[pos + 1]] = src[pos + 3];
				else if (wc >= 4 && src[pos + 2] == kDecBinding) decBinding[src[pos + 1]] = src[pos + 3];
				else if (src[pos + 2] == kDecRelaxedPrecision) relaxedIds.insert(src[pos + 1]);
			}
			else if (op == kOpTypeFloat && wc == 3 && src[pos + 2] == 32u)
				float32Ty = src[pos + 1];
			else if (op == kOpTypeInt && wc == 4 && src[pos + 2] == 32u && src[pos + 3] == 1u)
				int32Ty = src[pos + 1];
			else if (op == kOpTypeVector && wc == 4)
			{
				if (src[pos + 2] == float32Ty && src[pos + 3] == 4u) v4floatTy = src[pos + 1];
				else if (int32Ty != 0 && src[pos + 2] == int32Ty && src[pos + 3] == 2u) v2intTy = src[pos + 1];
			}
			else if (op == kOpConstant && wc == 4)
			{
				if (int32Ty != 0 && src[pos + 1] == int32Ty && src[pos + 3] == 0u) int0Id = src[pos + 2];
				else if (float32Ty != 0 && src[pos + 1] == float32Ty && src[pos + 3] == 0x00000000u) float0Id = src[pos + 2];
				else if (float32Ty != 0 && src[pos + 1] == float32Ty && src[pos + 3] == 0x3F800000u) float1Id = src[pos + 2];
			}
			else if (op == kOpVariable && wc >= 4)
				varStorage[src[pos + 2]] = src[pos + 3];
			else if (op == kOpFunction && firstFuncPos == src.size())
				firstFuncPos = pos;
			if (firstTypePos == src.size() && op >= 19 && op < 71 && op != 59)
				firstTypePos = pos;
			pos += wc;
		}
		if (!float32Ty || !v4floatTy || firstFuncPos == src.size())
			return rej("missing_types");

		for (const auto& [vid, st] : varStorage)
		{
			if (st == kStorageUniformConstant && decSet[vid] == 1u && decBinding[vid] == targetBinding)
				targetVar = vid;
		}
		pos = 5;
		while (pos < src.size())
		{
			const uint32_t wc = src[pos] >> 16;
			const uint32_t op = src[pos] & 0xFFFFu;
			if (op == kOpLoad && wc == 4 && src[pos + 3] == targetVar) targetLoadId = src[pos + 2];
			else if (op == kOpImageSampleImplicitLod && wc == 5 && targetLoadId != 0 && src[pos + 3] == targetLoadId)
				targetSampleResId = src[pos + 2];
			pos += wc;
		}
		if (!targetVar || !targetLoadId || !targetSampleResId)
			return rej("missing_ids");

		const bool isIdentity = (compSel[0] == 0u && compSel[1] == 1u && compSel[2] == 2u && compSel[3] == 3u);
		const bool needFloat0 = !isIdentity && (compSel[0] == 4u || compSel[1] == 4u || compSel[2] == 4u || compSel[3] == 4u ||
			compSel[0] >= 6u || compSel[1] >= 6u || compSel[2] >= 6u || compSel[3] >= 6u);
		const bool needFloat1 = !isIdentity && (compSel[0] == 5u || compSel[1] == 5u || compSel[2] == 5u || compSel[3] == 5u);

		uint32_t nextId = src[3];
		const uint32_t newSubpassImgTy = nextId++;
		const uint32_t newPtrSubpassImgTy = nextId++;
		const uint32_t newVarId = nextId++;
		const uint32_t newLoadId = nextId++;
		const uint32_t newInt32Ty = int32Ty ? int32Ty : nextId++;
		const uint32_t newV2IntTy = v2intTy ? v2intTy : nextId++;
		const uint32_t newInt0Id = int0Id ? int0Id : nextId++;
		const uint32_t newIvec2ZeroId = nextId++;
		const uint32_t newFloat0Id = (needFloat0 && !float0Id) ? nextId++ : float0Id;
		const uint32_t newFloat1Id = (needFloat1 && !float1Id) ? nextId++ : float1Id;
		const uint32_t rawReadId = isIdentity ? targetSampleResId : nextId++;
		uint32_t swizzCompIds[4]{};
		if (!isIdentity)
		{
			for (int c = 0; c < 4; ++c)
			{
				if (compSel[c] <= 3u) swizzCompIds[c] = nextId++;
				else if (compSel[c] == 5u) swizzCompIds[c] = newFloat1Id;
				else swizzCompIds[c] = newFloat0Id;
			}
		}

		// Ensure decorations go before types/vars; if no OpDecorate existed, place right before the first type/constant
		// declaration (never after types/globals, which violates SPIR-V logical module layout).
		const size_t decInsertPos = (lastDecoratePos > 5) ? lastDecoratePos :
			(firstTypePos < src.size() ? firstTypePos : firstFuncPos);
		const bool resRelaxed = (relaxedIds.find(targetSampleResId) != relaxedIds.end());

		outSpv.reserve(src.size() + 64);
		for (int i = 0; i < 5; ++i) outSpv.push_back(src[i]);

		pos = 5;
		while (pos < src.size())
		{
			const uint32_t wc = src[pos] >> 16;
			const uint32_t op = src[pos] & 0xFFFFu;

			bool skip = false;
			if (op == kOpDecorate && wc >= 3 && src[pos + 1] == targetVar)
				skip = true;
			else if (op == 5u && wc >= 2 && src[pos + 1] == targetVar)
				skip = true;
			else if (op == kOpVariable && wc >= 4 && src[pos + 2] == targetVar)
				skip = true;

			if (!skip)
			{
				if (op == kOpLoad && wc == 4 && src[pos + 2] == targetLoadId)
				{
					outSpv.push_back(MakeWord0(4, kOpLoad));
					outSpv.push_back(newSubpassImgTy);
					outSpv.push_back(newLoadId);
					outSpv.push_back(newVarId);
				}
				else if (op == kOpImageSampleImplicitLod && wc == 5 && src[pos + 2] == targetSampleResId)
				{
					outSpv.push_back(MakeWord0(5, kOpImageRead));
					outSpv.push_back(v4floatTy);
					outSpv.push_back(rawReadId);
					outSpv.push_back(newLoadId);
					outSpv.push_back(newIvec2ZeroId);
					if (!isIdentity)
					{
						for (int c = 0; c < 4; ++c)
						{
							if (compSel[c] <= 3u)
							{
								outSpv.push_back(MakeWord0(5, kOpCompositeExtract));
								outSpv.push_back(float32Ty);
								outSpv.push_back(swizzCompIds[c]);
								outSpv.push_back(rawReadId);
								outSpv.push_back(compSel[c]);
							}
						}
						outSpv.push_back(MakeWord0(7, kOpCompositeConstruct));
						outSpv.push_back(v4floatTy);
						outSpv.push_back(targetSampleResId);
						for (int c = 0; c < 4; ++c)
							outSpv.push_back(swizzCompIds[c]);
					}
				}
				else
				{
					for (uint32_t i = 0; i < wc; ++i)
						outSpv.push_back(src[pos + i]);
				}
			}

			const size_t nextPos = pos + wc;
			if (!hasInputAttCap && nextPos == lastCapPos)
			{
				outSpv.push_back(MakeWord0(2, kOpCapability));
				outSpv.push_back(kCapInputAttachment);
			}
			if (nextPos == decInsertPos)
			{
				outSpv.push_back(MakeWord0(4, kOpDecorate));
				outSpv.push_back(newVarId);
				outSpv.push_back(kDecDescriptorSet);
				outSpv.push_back(1u);
				outSpv.push_back(MakeWord0(4, kOpDecorate));
				outSpv.push_back(newVarId);
				outSpv.push_back(kDecBinding);
				outSpv.push_back(targetBinding);
				outSpv.push_back(MakeWord0(4, kOpDecorate));
				outSpv.push_back(newVarId);
				outSpv.push_back(kDecInputAttachmentIndex);
				outSpv.push_back(0u);
				if (!isIdentity && resRelaxed)
				{
					outSpv.push_back(MakeWord0(3, kOpDecorate));
					outSpv.push_back(rawReadId);
					outSpv.push_back(kDecRelaxedPrecision);
					for (int c = 0; c < 4; ++c)
					{
						if (compSel[c] <= 3u)
						{
							outSpv.push_back(MakeWord0(3, kOpDecorate));
							outSpv.push_back(swizzCompIds[c]);
							outSpv.push_back(kDecRelaxedPrecision);
						}
					}
				}
			}
			if (nextPos == firstFuncPos)
			{
				// Types, constants, and the replacement UniformConstant subpassInput variable.
				outSpv.push_back(MakeWord0(9, kOpTypeImage));
				outSpv.push_back(newSubpassImgTy);
				outSpv.push_back(float32Ty);
				outSpv.push_back(kDimSubpassData);
				outSpv.push_back(0u); // Depth
				outSpv.push_back(0u); // Arrayed
				outSpv.push_back(0u); // MS
				outSpv.push_back(2u); // Sampled = storage/input attachment (no sampler)
				outSpv.push_back(0u); // Format = Unknown
				outSpv.push_back(MakeWord0(4, kOpTypePointer));
				outSpv.push_back(newPtrSubpassImgTy);
				outSpv.push_back(kStorageUniformConstant);
				outSpv.push_back(newSubpassImgTy);
				if (!int32Ty)
				{
					outSpv.push_back(MakeWord0(4, kOpTypeInt));
					outSpv.push_back(newInt32Ty);
					outSpv.push_back(32u);
					outSpv.push_back(1u);
				}
				if (!v2intTy)
				{
					outSpv.push_back(MakeWord0(4, kOpTypeVector));
					outSpv.push_back(newV2IntTy);
					outSpv.push_back(newInt32Ty);
					outSpv.push_back(2u);
				}
				if (!int0Id)
				{
					outSpv.push_back(MakeWord0(4, kOpConstant));
					outSpv.push_back(newInt32Ty);
					outSpv.push_back(newInt0Id);
					outSpv.push_back(0u);
				}
				outSpv.push_back(MakeWord0(5, kOpConstantComposite));
				outSpv.push_back(newV2IntTy);
				outSpv.push_back(newIvec2ZeroId);
				outSpv.push_back(newInt0Id);
				outSpv.push_back(newInt0Id);
				if (needFloat0 && !float0Id)
				{
					outSpv.push_back(MakeWord0(4, kOpConstant));
					outSpv.push_back(float32Ty);
					outSpv.push_back(newFloat0Id);
					outSpv.push_back(0x00000000u);
				}
				if (needFloat1 && !float1Id)
				{
					outSpv.push_back(MakeWord0(4, kOpConstant));
					outSpv.push_back(float32Ty);
					outSpv.push_back(newFloat1Id);
					outSpv.push_back(0x3F800000u);
				}
				outSpv.push_back(MakeWord0(4, kOpVariable));
				outSpv.push_back(newPtrSubpassImgTy);
				outSpv.push_back(newVarId);
				outSpv.push_back(kStorageUniformConstant);
			}
			pos = nextPos;
		}
		outSpv[3] = nextId;
		if (outReason) *outReason = "ok";
		return true;
	}

	// Checks whether a Vertex SPIR-V module copies Output(Location uvOutLoc).xy unmodified
	// from Input(Location outAttrLoc).xy (supporting either direct float Input or Cemu's
	// u32 BE->LE byte-swap + bitcast float pattern, as seen in fullscreen blit shaders).
	inline bool AnalyzeVsUvPassthrough(std::span<const uint32_t> spv, uint32_t uvOutLoc, uint32_t& outAttrLoc, bool& outByteSwapped, const char** outReason = nullptr)
	{
		outAttrLoc = 0xFFFFFFFFu;
		outByteSwapped = false;
		auto rej = [&](const char* r) { if (outReason) *outReason = r; return false; };
		if (spv.size() < 5 || spv[0] != kSpvMagic)
			return rej("bad_hdr");

		std::unordered_map<uint32_t, uint32_t> decLoc, varStorage, intConst;
		std::unordered_map<uint32_t, uint32_t> outVarByLoc;
		struct ScalarSrc
		{
			enum Kind : uint8_t { Unknown = 0, RawInput, FloatBitcastInput, SwappedInput, CopyVar };
			Kind kind = Unknown;
			uint32_t attrLoc = 0xFFFFFFFFu;
			uint8_t comp = 0;
		};
		// Simple forward abstract interpretation over scalar & vector Function/SSA values.
		std::unordered_map<uint32_t, std::array<ScalarSrc, 4>> ssaVal;
		std::unordered_map<uint32_t, std::array<ScalarSrc, 4>> varVal;
		struct AccPtr { uint32_t base = 0; uint32_t idx = 0xFFFFFFFFu; };
		std::unordered_map<uint32_t, AccPtr> accPtrs;
		std::unordered_map<uint32_t, uint32_t> bitcastSrc;
		struct ShiftOrInfo { uint32_t op = 0; uint32_t a = 0; uint32_t b = 0; };
		std::unordered_map<uint32_t, ShiftOrInfo> bitwiseInfo;
		std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> extractSrc;
		std::unordered_map<uint32_t, uint32_t> vecBase; // vector id -> origin scalar array tracked in ssaVal
		std::unordered_map<uint32_t, std::vector<uint32_t>> shuffleSrc;
		std::unordered_map<uint32_t, std::vector<uint32_t>> ccArgs;
		std::unordered_map<uint32_t, uint32_t> loadPtr;

		auto makeRaw = [&](uint32_t loc, uint8_t c) {
			ScalarSrc s; s.kind = ScalarSrc::RawInput; s.attrLoc = loc; s.comp = c; return s;
		};
		// Recognizes exact BE->LE byte-swap on a scalar component:
		// ((x >> 24) | ((x >> 8) & 0xff00)) | ((x << 8) & 0xff0000) | (x << 24)
		auto recognizeBswap = [&](uint32_t id, ScalarSrc& out, auto&& self) -> bool {
			// Also allow vector component extracted from a vector bswap.
			auto it = bitwiseInfo.find(id);
			if (it == bitwiseInfo.end() || it->second.op != kOpBitwiseOr) return false;
			uint32_t terms[4]{};
			uint32_t nTerms = 0;
			auto collectOr = [&](uint32_t nid, auto&& cself) -> bool {
				auto bi = bitwiseInfo.find(nid);
				if (bi != bitwiseInfo.end() && bi->second.op == kOpBitwiseOr)
					return cself(bi->second.a, cself) && cself(bi->second.b, cself);
				if (nTerms >= 4) return false;
				terms[nTerms++] = nid;
				return true;
			};
			if (!collectOr(id, collectOr) || nTerms != 4) return false;
			uint8_t foundMask = 0;
			ScalarSrc base{};
			auto checkShift = [&](uint32_t tid, uint32_t wantOp, uint32_t wantShift, bool needMask, uint32_t wantMaskVal, uint8_t bitFlag) -> bool {
				uint32_t x = tid;
				if (needMask)
				{
					auto bi = bitwiseInfo.find(x);
					if (bi == bitwiseInfo.end() || bi->second.op != kOpBitwiseAnd) return false;
					auto ci = intConst.find(bi->second.b);
					if (ci == intConst.end() || ci->second != wantMaskVal) return false;
					x = bi->second.a;
				}
				auto si = bitwiseInfo.find(x);
				if (si == bitwiseInfo.end() || si->second.op != wantOp) return false;
				auto ci = intConst.find(si->second.b);
				if (ci == intConst.end() || ci->second != wantShift) return false;
				auto sv = ssaVal.find(si->second.a);
				if (sv == ssaVal.end() || sv->second[0].kind != ScalarSrc::RawInput) return false;
				if (foundMask == 0) base = sv->second[0];
				else if (base.attrLoc != sv->second[0].attrLoc || base.comp != sv->second[0].comp) return false;
				foundMask |= bitFlag;
				return true;
			};
			for (uint32_t k = 0; k < 4; ++k)
			{
				if (checkShift(terms[k], kOpShiftRightLogical, 24u, false, 0u, 1u)) continue;
				if (checkShift(terms[k], kOpShiftRightLogical, 8u, true, 0x0000FF00u, 2u)) continue;
				if (checkShift(terms[k], kOpShiftLeftLogical, 8u, true, 0x00FF0000u, 4u)) continue;
				if (checkShift(terms[k], kOpShiftLeftLogical, 24u, false, 0u, 8u)) continue;
				return false;
			}
			if (foundMask != 0xFu) return false;
			out = base;
			out.kind = ScalarSrc::SwappedInput;
			return true;
		};
		(void)recognizeBswap;

		// Two-pass simplicity: first gather declarations, then trace instructions in order.
		std::unordered_map<uint32_t, std::array<uint32_t, 4>> vecConstInt;
		size_t pos = 5;
		while (pos < spv.size())
		{
			const uint32_t wc = spv[pos] >> 16;
			const uint32_t op = spv[pos] & 0xFFFFu;
			if (wc == 0 || pos + wc > spv.size()) return rej("trunc");
			if (op == kOpDecorate && wc >= 4 && spv[pos + 2] == kDecLocation)
				decLoc[spv[pos + 1]] = spv[pos + 3];
			else if (op == kOpVariable && wc >= 4)
				varStorage[spv[pos + 2]] = spv[pos + 3];
			else if (op == kOpConstant && wc == 4)
				intConst[spv[pos + 2]] = spv[pos + 3];
			else if (op == kOpConstantComposite && wc >= 4)
			{
				std::array<uint32_t, 4> cv{};
				for (uint32_t k = 0; k < std::min<uint32_t>(4u, wc - 3); ++k)
					if (auto ci = intConst.find(spv[pos + 3 + k]); ci != intConst.end()) cv[k] = ci->second;
				vecConstInt[spv[pos + 2]] = cv;
			}
			pos += wc;
		}
		for (const auto& [vid, st] : varStorage)
			if (st == kStorageOutput && decLoc.count(vid))
				outVarByLoc[decLoc[vid]] = vid;
		auto outIt = outVarByLoc.find(uvOutLoc);
		if (outIt == outVarByLoc.end()) return rej("no_out_loc");
		const uint32_t targetOutVar = outIt->second;

		// Require a single straight-line function that writes targetOutVar exactly once.
		// This rejects conditional writes, loops, helper calls and component-wise overwrites
		// that a linear instruction scan would otherwise miss.
		{
			uint32_t functionCount = 0;
			uint32_t targetStoreCount = 0;
			size_t scan = 5;
			while (scan < spv.size())
			{
				const uint32_t wc = spv[scan] >> 16;
				const uint32_t op = spv[scan] & 0xFFFFu;
				if (wc == 0 || scan + wc > spv.size()) return rej("trunc");
				if (op == kOpFunction)
				{
					if (++functionCount > 1) return rej("multi_func");
				}
				else if (op == kOpFunctionCall || op == kOpPhi || op == kOpLoopMerge || op == kOpSelectionMerge ||
					op == kOpBranchConditional || op == kOpSwitch)
					return rej("control_flow");
				else if (op == kOpAccessChain && wc >= 4 && spv[scan + 3] == targetOutVar)
					return rej("out_access_chain");
				else if (op == kOpStore && wc >= 3 && spv[scan + 1] == targetOutVar)
				{
					targetStoreCount++;
					for (uint32_t i = 2; i < wc; ++i)
						if (spv[scan + i] == targetOutVar) return rej("out_self_store");
				}
				else if (op != kOpVariable && op != kOpDecorate && op > 16u)
				{
					for (uint32_t i = 1; i < wc; ++i)
						if (spv[scan + i] == targetOutVar) return rej("out_other_use");
				}
				scan += wc;
			}
			if (functionCount != 1 || targetStoreCount != 1)
				return rej("out_store_count");
		}

		// Vector-component aware bswap tracker: tracks per-component (kind, attrLoc, comp)
		// plus bitcast chains. Note vs_c1178e4e uses v2uint shifts/masks directly before extracting 0/1.
		struct VecBswap { uint32_t op = 0; uint32_t a = 0; uint32_t b = 0; };
		std::unordered_map<uint32_t, VecBswap> vecOps;
		std::unordered_map<uint32_t, std::array<uint32_t, 4>> vecConstOrCC;
		auto getConstComp = [&](uint32_t id, uint32_t comp, uint32_t& outC) -> bool {
			if (auto ci = vecConstOrCC.find(id); ci != vecConstOrCC.end() && comp < 4) { outC = ci->second[comp]; return true; }
			if (auto ci = vecConstInt.find(id); ci != vecConstInt.end() && comp < 4) { outC = ci->second[comp]; return true; }
			if (auto ci = intConst.find(id); ci != intConst.end()) { outC = ci->second; return true; }
			return false;
		};
		auto traceBswapComp = [&](uint32_t id, uint32_t comp, ScalarSrc& out) -> bool {
			uint32_t terms[4]{};
			uint32_t nTerms = 0;
			auto collect = [&](uint32_t nid, auto&& cself) -> bool {
				auto bi = vecOps.find(nid);
				if (bi != vecOps.end() && bi->second.op == kOpBitwiseOr)
					return cself(bi->second.a, cself) && cself(bi->second.b, cself);
				if (nTerms >= 4) return false;
				terms[nTerms++] = nid;
				return true;
			};
			if (!collect(id, collect) || nTerms != 4) return false;
			uint8_t foundMask = 0;
			ScalarSrc base{};
			auto check = [&](uint32_t tid, uint32_t wantOp, uint32_t wantShift, bool needMask, uint32_t wantMaskVal, uint8_t bitFlag) -> bool {
				uint32_t x = tid;
				if (needMask)
				{
					auto bi = vecOps.find(x);
					if (bi == vecOps.end() || bi->second.op != kOpBitwiseAnd) return false;
					uint32_t mv = 0;
					if (!getConstComp(bi->second.b, comp, mv) || mv != wantMaskVal) return false;
					x = bi->second.a;
				}
				auto si = vecOps.find(x);
				if (si == vecOps.end() || si->second.op != wantOp) return false;
				uint32_t sv = 0;
				if (!getConstComp(si->second.b, comp, sv) || sv != wantShift) return false;
				auto srcIt = ssaVal.find(si->second.a);
				if (srcIt == ssaVal.end() || srcIt->second[comp].kind != ScalarSrc::RawInput) return false;
				if (foundMask == 0) base = srcIt->second[comp];
				else if (base.attrLoc != srcIt->second[comp].attrLoc || base.comp != srcIt->second[comp].comp) return false;
				foundMask |= bitFlag;
				return true;
			};
			for (uint32_t k = 0; k < 4; ++k)
			{
				if (check(terms[k], kOpShiftRightLogical, 24u, false, 0u, 1u)) continue;
				if (check(terms[k], kOpShiftRightLogical, 8u, true, 0x0000FF00u, 2u)) continue;
				if (check(terms[k], kOpShiftLeftLogical, 8u, true, 0x00FF0000u, 4u)) continue;
				if (check(terms[k], kOpShiftLeftLogical, 24u, false, 0u, 8u)) continue;
				return false;
			}
			if (foundMask != 0xFu) return false;
			out = base;
			out.kind = ScalarSrc::SwappedInput;
			return true;
		};

		pos = 5;
		bool proved = false;
		while (pos < spv.size())
		{
			const uint32_t wc = spv[pos] >> 16;
			const uint32_t op = spv[pos] & 0xFFFFu;
			if (op == kOpAccessChain && wc == 5)
			{
				auto ci = intConst.find(spv[pos + 4]);
				accPtrs[spv[pos + 2]] = { spv[pos + 3], ci != intConst.end() ? ci->second : 0xFFFFFFFFu };
			}
			else if (op == kOpLoad && wc == 4)
			{
				const uint32_t res = spv[pos + 2];
				const uint32_t ptr = spv[pos + 3];
				loadPtr[res] = ptr;
				if (auto vs = varStorage.find(ptr); vs != varStorage.end())
				{
					if (vs->second == kStorageInput && decLoc.count(ptr))
					{
						const uint32_t loc = decLoc[ptr];
						ssaVal[res] = { makeRaw(loc, 0), makeRaw(loc, 1), makeRaw(loc, 2), makeRaw(loc, 3) };
					}
					else if (vs->second == kStorageFunction)
						ssaVal[res] = varVal[ptr];
				}
				else if (auto ac = accPtrs.find(ptr); ac != accPtrs.end() && ac->second.idx < 4)
				{
					auto vIt = varVal.find(ac->second.base);
					if (vIt != varVal.end())
						ssaVal[res][0] = vIt->second[ac->second.idx];
				}
			}
			else if (op == kOpVectorShuffle && wc >= 6)
			{
				const uint32_t res = spv[pos + 2];
				const uint32_t v1 = spv[pos + 3];
				const uint32_t v2 = spv[pos + 4];
				auto it1 = ssaVal.find(v1);
				auto it2 = ssaVal.find(v2);
				std::array<ScalarSrc, 4> out{};
				for (uint32_t k = 0; k < std::min<uint32_t>(4u, wc - 5); ++k)
				{
					const uint32_t sel = spv[pos + 5 + k];
					if (sel < 4 && it1 != ssaVal.end()) out[k] = it1->second[sel];
					else if (sel >= 4 && sel < 8 && it2 != ssaVal.end()) out[k] = it2->second[sel - 4];
				}
				ssaVal[res] = out;
			}
			else if (op == kOpCompositeConstruct && wc >= 4)
			{
				const uint32_t res = spv[pos + 2];
				std::array<ScalarSrc, 4> out{};
				std::array<uint32_t, 4> cv{};
				bool allConst = true;
				for (uint32_t k = 0; k < std::min<uint32_t>(4u, wc - 3); ++k)
				{
					const uint32_t a = spv[pos + 3 + k];
					if (auto it = ssaVal.find(a); it != ssaVal.end()) out[k] = it->second[0];
					if (auto ci = intConst.find(a); ci != intConst.end()) cv[k] = ci->second;
					else allConst = false;
				}
				ssaVal[res] = out;
				if (allConst) vecConstOrCC[res] = cv;
			}
			else if (op == kOpCompositeExtract && wc == 5)
			{
				const uint32_t res = spv[pos + 2];
				const uint32_t src = spv[pos + 3];
				const uint32_t idx = spv[pos + 4];
				if (idx < 4)
				{
					ScalarSrc sw{};
					if (traceBswapComp(src, idx, sw))
						ssaVal[res][0] = sw;
					else if (auto it = ssaVal.find(src); it != ssaVal.end())
						ssaVal[res][0] = it->second[idx];
				}
			}
			else if ((op == kOpShiftRightLogical || op == kOpShiftLeftLogical || op == kOpBitwiseOr || op == kOpBitwiseAnd) && wc == 5)
			{
				vecOps[spv[pos + 2]] = { op, spv[pos + 3], spv[pos + 4] };
			}
			else if (op == kOpBitcast && wc == 4)
			{
				const uint32_t res = spv[pos + 2];
				const uint32_t src = spv[pos + 3];
				if (auto it = ssaVal.find(src); it != ssaVal.end())
				{
					auto arr = it->second;
					for (int k = 0; k < 4; ++k)
						if (arr[k].kind == ScalarSrc::RawInput) arr[k].kind = ScalarSrc::FloatBitcastInput;
					ssaVal[res] = arr;
				}
			}
			else if (op == kOpStore && wc == 3)
			{
				const uint32_t dst = spv[pos + 1];
				const uint32_t val = spv[pos + 2];
				if (dst == targetOutVar)
				{
					auto it = ssaVal.find(val);
					if (it != ssaVal.end())
					{
						const auto& s0 = it->second[0];
						const auto& s1 = it->second[1];
						const bool k0Ok = (s0.kind == ScalarSrc::RawInput || s0.kind == ScalarSrc::FloatBitcastInput || s0.kind == ScalarSrc::SwappedInput);
						if (k0Ok && s0.kind == s1.kind && s0.attrLoc == s1.attrLoc && s0.comp == 0u && s1.comp == 1u)
						{
							outAttrLoc = s0.attrLoc;
							outByteSwapped = (s0.kind == ScalarSrc::SwappedInput);
							proved = true;
						}
					}
				}
				else if (auto vs = varStorage.find(dst); vs != varStorage.end() && vs->second == kStorageFunction)
				{
					if (auto it = ssaVal.find(val); it != ssaVal.end()) varVal[dst] = it->second;
					else varVal[dst] = {};
				}
				else if (auto ac = accPtrs.find(dst); ac != accPtrs.end() && ac->second.idx < 4)
				{
					if (auto it = ssaVal.find(val); it != ssaVal.end()) varVal[ac->second.base][ac->second.idx] = it->second[0];
					else varVal[ac->second.base][ac->second.idx] = {};
				}
			}
			pos += wc;
		}
		if (!proved) return rej("not_passthrough");
		if (outReason) *outReason = "ok";
		return true;
	}
}
