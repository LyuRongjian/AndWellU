#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Standard-Vulkan generic SPIR-V fragment output write-mask verifier and
// vertex-shader gl_Position backward-slice evaluator.
// Used strictly to prove that the first draw of a color-only render pass covers
// the entire NDC [-1,1]^2 viewport with opaque full-channel writes so the pass
// may safely open with VK_ATTACHMENT_LOAD_OP_DONT_CARE + UNDEFINED initialLayout.
// Any unrecognized construct fails closed.

inline uint32_t WySpirvDecodeFloat16ToBits(uint16_t h)
{
	const uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
	const uint32_t exp = (h >> 10) & 0x1Fu;
	const uint32_t mant = h & 0x03FFu;
	if (exp == 0)
	{
		if (mant == 0)
			return sign;
		uint32_t m = mant;
		uint32_t e = 127u - 15u + 1u;
		while ((m & 0x0400u) == 0)
		{
			m <<= 1;
			--e;
		}
		m &= 0x03FFu;
		return sign | (e << 23) | (m << 13);
	}
	if (exp == 31)
		return sign | 0x7F800000u | (mant << 13);
	return sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
}

inline uint32_t WySpirvAnalyzeFragFullWriteMask(std::span<const uint32_t> words)
{
	if (words.size() < 5 || words[0] != 0x07230203u)
		return 0;
	const uint32_t version = words[1];
	const uint32_t bound = words[3];
	if (version < 0x00010000u || version > 0x00010600u || bound == 0 || bound > (1u << 22))
		return 0;

	uint32_t fragEntryId = 0;
	uint32_t fragEntryCount = 0;
	std::unordered_map<uint32_t, uint32_t> locOfVar;
	std::unordered_map<uint32_t, uint32_t> typeKind;      // 0=other,1=float,2=int,3=vec,4=ptr
	std::unordered_map<uint32_t, uint32_t> typeLen;       // vec component count
	std::unordered_map<uint32_t, uint32_t> typeSub;       // ptr pointee or vec elem
	std::unordered_map<uint32_t, uint32_t> ptrStorage;    // storage class of ptr type
	std::unordered_map<uint32_t, uint32_t> varType;
	std::unordered_map<uint32_t, uint32_t> varStorage;
	std::unordered_map<uint32_t, uint32_t> constU32;
	std::unordered_set<uint32_t> outputVars;
	std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> acComp; // id -> (baseVar, compIdx or 0xFF)

	size_t pos = 5;
	while (pos < words.size())
	{
		const uint32_t insn = words[pos];
		const uint32_t wc = insn >> 16;
		const uint32_t op = insn & 0xFFFFu;
		if (wc == 0 || pos + wc > words.size())
			return 0;
		const size_t end = pos + wc;
		switch (op)
		{
		case 14: // OpMemoryModel
			if (wc != 3 || words[pos + 1] != 0u || words[pos + 2] != 1u)
				return 0;
			break;
		case 15: // OpEntryPoint
			if (wc < 4) return 0;
			if (words[pos + 1] == 4u) // Fragment
			{
				fragEntryId = words[pos + 2];
				++fragEntryCount;
			}
			break;
		case 71: // OpDecorate
			if (wc >= 4 && words[pos + 2] == 30u /*Location*/)
				locOfVar[words[pos + 1]] = words[pos + 3];
			break;
		case 21: // OpTypeInt
			if (wc >= 4 && words[pos + 2] == 32u)
				typeKind[words[pos + 1]] = 2;
			break;
		case 22: // OpTypeFloat
			if (wc >= 3 && words[pos + 2] == 32u)
				typeKind[words[pos + 1]] = 1;
			break;
		case 23: // OpTypeVector
			if (wc >= 4)
			{
				typeKind[words[pos + 1]] = 3;
				typeSub[words[pos + 1]] = words[pos + 2];
				typeLen[words[pos + 1]] = words[pos + 3];
			}
			break;
		case 32: // OpTypePointer
			if (wc >= 4)
			{
				typeKind[words[pos + 1]] = 4;
				ptrStorage[words[pos + 1]] = words[pos + 2];
				typeSub[words[pos + 1]] = words[pos + 3];
			}
			break;
		case 43: // OpConstant
			if (wc == 4)
			{
				auto kt = typeKind.find(words[pos + 1]);
				if (kt != typeKind.end() && kt->second == 2)
					constU32[words[pos + 2]] = words[pos + 3];
			}
			break;
		case 59: // OpVariable
			if (wc >= 4)
			{
				varType[words[pos + 2]] = words[pos + 1];
				varStorage[words[pos + 2]] = words[pos + 3];
				if (words[pos + 3] == 3u /*Output*/)
					outputVars.insert(words[pos + 2]);
			}
			break;
		default:
			break;
		}
		pos = end;
	}
	if (fragEntryCount != 1 || fragEntryId == 0)
		return 0;

	// Forward must-write analysis over the fragment entry function's CFG:
	// IsPureColorOutputOnly() already proved no kill/demote/terminate/SSBO/imageStore
	// anywhere in the module (including helpers). Here we prove every path from entry
	// to any OpReturn unconditionally writes the returned output components.
	struct CfgBlock
	{
		uint32_t label = 0;
		uint32_t genMask = 0;
		bool endsInReturn = false;
		bool invalidTerm = false;
		std::vector<uint32_t> succs;
	};
	std::vector<CfgBlock> blocks;
	std::unordered_map<uint32_t, size_t> labelToBlock;
	bool inEntry = false;
	int curBlock = -1;
	pos = 5;
	while (pos < words.size())
	{
		const uint32_t wc = words[pos] >> 16;
		const uint32_t op = words[pos] & 0xFFFFu;
		const size_t end = pos + wc;
		if (op == 54 /*OpFunction*/)
		{
			inEntry = (wc >= 5 && words[pos + 2] == fragEntryId);
			curBlock = -1;
		}
		else if (op == 56 /*OpFunctionEnd*/)
		{
			if (inEntry)
				break;
		}
		else if (inEntry)
		{
			if (op == 248 /*OpLabel*/)
			{
				if (wc < 2 || blocks.size() >= 256)
					return 0;
				labelToBlock[words[pos + 1]] = blocks.size();
				CfgBlock b{};
				b.label = words[pos + 1];
				blocks.push_back(std::move(b));
				curBlock = (int)(blocks.size() - 1);
			}
			else if (op == 252 /*OpKill*/ || op == 254 /*OpTerminateInvocation*/ || op == 4416 /*OpDemoteToHelperInvocation*/)
			{
				return 0;
			}
			else if (curBlock >= 0)
			{
				auto& blk = blocks[curBlock];
				if (op == 249 /*OpBranch*/)
				{
					if (wc < 2) return 0;
					blk.succs.push_back(words[pos + 1]);
				}
				else if (op == 250 /*OpBranchConditional*/)
				{
					if (wc < 4) return 0;
					blk.succs.push_back(words[pos + 2]);
					blk.succs.push_back(words[pos + 3]);
				}
				else if (op == 251 /*OpSwitch*/)
				{
					if (wc < 3 || ((wc - 3) % 2) != 0) return 0;
					blk.succs.push_back(words[pos + 2]);
					for (size_t k = 4; k < wc; k += 2)
						blk.succs.push_back(words[pos + k]);
				}
				else if (op == 253 /*OpReturn*/)
				{
					blk.endsInReturn = true;
				}
				else if (op == 255 /*OpUnreachable*/)
				{
					blk.invalidTerm = true;
				}
				else if (op == 65 /*OpAccessChain*/ || op == 66 /*OpInBoundsAccessChain*/)
				{
					if (wc == 5)
					{
						const uint32_t id = words[pos + 2];
						const uint32_t base = words[pos + 3];
						if (outputVars.count(base))
						{
							auto ci = constU32.find(words[pos + 4]);
							if (ci == constU32.end() || ci->second >= 4u)
								return 0;
							acComp[id] = { base, ci->second };
						}
					}
					else if (wc >= 4 && outputVars.count(words[pos + 3]))
					{
						return 0;
					}
				}
				else if (op == 62 /*OpStore*/)
				{
					if (wc < 3) return 0;
					const uint32_t dst = words[pos + 1];
					if (outputVars.count(dst))
					{
						auto li = locOfVar.find(dst);
						if (li != locOfVar.end() && li->second < 8u)
						{
							auto vt = varType.find(dst);
							if (vt != varType.end())
							{
								auto pt = typeSub.find(vt->second);
								if (pt != typeSub.end())
								{
									const uint32_t valType = pt->second;
									auto kt = typeKind.find(valType);
									if (kt != typeKind.end())
									{
										uint32_t n = 0;
										if (kt->second == 1 || kt->second == 2) n = 1;
										else if (kt->second == 3) n = std::min(typeLen[valType], 4u);
										if (n > 0)
											blk.genMask |= (((1u << n) - 1u) << (li->second * 4u));
									}
								}
							}
						}
					}
					else
					{
						auto ac = acComp.find(dst);
						if (ac != acComp.end())
						{
							auto li = locOfVar.find(ac->second.first);
							if (li != locOfVar.end() && li->second < 8u && ac->second.second < 4u)
								blk.genMask |= (1u << (li->second * 4u + ac->second.second));
						}
					}
				}
			}
		}
		pos = end;
	}
	if (blocks.empty())
		return 0;
	// Convert succ labels to indices and compute predecessors.
	const size_t nb = blocks.size();
	std::vector<std::vector<size_t>> preds(nb);
	for (size_t i = 0; i < nb; ++i)
	{
		for (uint32_t lbl : blocks[i].succs)
		{
			auto it = labelToBlock.find(lbl);
			if (it == labelToBlock.end()) return 0;
			preds[it->second].push_back(i);
		}
	}
	// BFS reachability from entry block 0.
	std::vector<uint8_t> reachable(nb, 0);
	std::vector<size_t> q;
	reachable[0] = 1;
	q.push_back(0);
	for (size_t qi = 0; qi < q.size(); ++qi)
	{
		const size_t u = q[qi];
		for (uint32_t lbl : blocks[u].succs)
		{
			const size_t v = labelToBlock[lbl];
			if (!reachable[v]) { reachable[v] = 1; q.push_back(v); }
		}
	}
	// Forward must-write fixed-point (greatest fixed point over reachable blocks).
	std::vector<uint32_t> inMask(nb, 0xFFFFFFFFu);
	std::vector<uint32_t> outMask(nb, 0xFFFFFFFFu);
	inMask[0] = 0u;
	outMask[0] = blocks[0].genMask;
	bool changed = true;
	for (int iter = 0; iter < 512 && changed; ++iter)
	{
		changed = false;
		for (size_t i = 1; i < nb; ++i)
		{
			if (!reachable[i]) continue;
			uint32_t m = 0xFFFFFFFFu;
			bool anyPred = false;
			for (size_t p : preds[i])
			{
				if (!reachable[p]) continue;
				m &= outMask[p];
				anyPred = true;
			}
			const uint32_t ni = anyPred ? m : 0u;
			const uint32_t no = ni | blocks[i].genMask;
			if (ni != inMask[i] || no != outMask[i])
			{
				inMask[i] = ni;
				outMask[i] = no;
				changed = true;
			}
		}
	}
	if (changed)
		return 0;
	uint32_t retMask = 0xFFFFFFFFu;
	uint32_t retCount = 0;
	for (size_t i = 0; i < nb; ++i)
	{
		if (!reachable[i]) continue;
		if (blocks[i].invalidTerm) return 0;
		if (blocks[i].endsInReturn)
		{
			retMask &= outMask[i];
			++retCount;
		}
	}
	return (retCount > 0 && retMask != 0xFFFFFFFFu) ? retMask : 0;
}

struct WySpirvPosProgram
{
	struct Val
	{
		uint32_t u[4]{};
		uint8_t n = 0; // 1..4
	};

	enum class Op : uint8_t
	{
		Const = 0,
		LoadInput,
		LoadVertexIndex,
		LoadInstanceIndex,
		LoadUniformWord,
		Copy,
		CompositeConstruct,
		CompositeExtract,
		CompositeInsert,
		VectorShuffle,
		FAdd, FSub, FMul, FDiv, FNeg, SNeg,
		VectorTimesScalar, Dot,
		IAdd, ISub, IMul,
		Shl, ShrL, ShrA,
		BitAnd, BitOr, BitXor, BitNot,
		BitFieldUExtract, BitFieldSExtract, BitFieldInsert,
		ConvertSToF, ConvertUToF, ConvertFToS, ConvertFToU,
		IEq, INe, SLt, SLe, SGt, SGe, ULt, ULe, UGt, UGe,
		FEq, FNe, FLt, FLe, FGt, FGe,
		LAnd, LOr, LNot,
		Select,
		FAbs, FMin, FMax, FClamp, Fma, Floor, Trunc, Fract,
		SMin, SMax, UMin, UMax,
		UnpackHalf2x16, UnpackUnorm2x16, UnpackSnorm2x16,
		Ldexp,
		WritePosAll,
		WritePosComp
	};

	struct Insn
	{
		Op op = Op::Const;
		uint8_t n = 1;      // result width 1..4
		uint8_t aux0 = 0;   // component index / shuffle len / uniform set
		uint8_t aux1 = 0;   // shuffle indices or binding
		uint16_t a = 0xFFFF;
		uint16_t b = 0xFFFF;
		uint16_t c = 0xFFFF;
		uint16_t d = 0xFFFF;
		uint32_t imm = 0;   // byte offset / location / const idx / packed shuffle
	};

	struct Env
	{
		int32_t vertexIndex = 0;
		int32_t instanceIndex = 0;
		void* user = nullptr;
		bool (*readInput)(void* user, uint32_t location, uint32_t outWords[4]) = nullptr;
		bool (*readUniformWord)(void* user, uint32_t set, uint32_t binding, uint32_t byteOffset, uint32_t& outWord) = nullptr;
	};

	bool valid = false;
	const char* rejectReason = "unchecked";
	uint32_t rejectDetail = 0;
	uint32_t regCount = 0;
	std::vector<Val> consts;
	std::vector<Insn> code;

	bool CompileFromSpirv(std::span<const uint32_t> words)
	{
		valid = false;
		regCount = 0;
		consts.clear();
		code.clear();

		auto fail = [&](const char* r, uint32_t d = 0) -> bool {
			rejectReason = r;
			rejectDetail = d;
			consts.clear();
			code.clear();
			regCount = 0;
			return false;
		};

		if (words.size() < 5 || words[0] != 0x07230203u)
			return fail("bad_header");
		const uint32_t version = words[1];
		const uint32_t bound = words[3];
		if (version < 0x00010000u || version > 0x00010600u || bound == 0 || bound > (1u << 22))
			return fail("bad_version");

		auto decodeString = [&](size_t startWord, size_t endWord, std::string_view& outStr) -> bool {
			if (startWord >= endWord) return false;
			const char* bytes = reinterpret_cast<const char*>(words.data() + startWord);
			const size_t maxBytes = (endWord - startWord) * 4;
			size_t len = 0;
			while (len < maxBytes && bytes[len] != '\0') ++len;
			if (len >= maxBytes) return false;
			outStr = std::string_view(bytes, len);
			return true;
		};

		enum TypeKind : uint8_t { TK_OTHER = 0, TK_BOOL, TK_INT, TK_UINT, TK_FLOAT, TK_VEC, TK_ARRAY, TK_STRUCT, TK_PTR };
		struct TypeInfo
		{
			TypeKind kind = TK_OTHER;
			uint8_t width = 0; // vec len or bit width
			uint32_t sub = 0;
			uint32_t arrLenId = 0;
			uint32_t arrayStride = 0;
			uint32_t storageClass = 0;
			std::vector<uint32_t> members;
			std::unordered_map<uint32_t, uint32_t> memberOffset;
			std::unordered_map<uint32_t, uint32_t> memberBuiltIn;
		};

		uint32_t glslExtId = 0;
		uint32_t vertEntryId = 0;
		uint32_t vertEntryCount = 0;
		std::unordered_map<uint32_t, TypeInfo> types;
		std::unordered_map<uint32_t, uint32_t> decBuiltIn;
		std::unordered_map<uint32_t, uint32_t> decLocation;
		std::unordered_map<uint32_t, uint32_t> decSet;
		std::unordered_map<uint32_t, uint32_t> decBinding;
		std::unordered_map<uint32_t, uint32_t> decArrayStride;
		std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint32_t>> memOffset;
		std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint32_t>> memBuiltIn;
		std::unordered_map<uint32_t, Val> constVals;
		std::unordered_map<uint32_t, uint32_t> varType;
		std::unordered_map<uint32_t, uint32_t> varStorage;

		// Pass 1: metadata / types / constants / variables
		size_t pos = 5;
		while (pos < words.size())
		{
			const uint32_t wc = words[pos] >> 16;
			const uint32_t op = words[pos] & 0xFFFFu;
			if (wc == 0 || pos + wc > words.size())
				return fail("bad_insn");
			const size_t end = pos + wc;
			switch (op)
			{
			case 11: // OpExtInstImport
			{
				if (wc < 3) return fail("bad_extinst");
				std::string_view name;
				if (decodeString(pos + 2, end, name) && name == "GLSL.std.450")
					glslExtId = words[pos + 1];
				break;
			}
			case 14: // OpMemoryModel
				if (wc != 3 || words[pos + 1] != 0u || words[pos + 2] != 1u)
					return fail("bad_memmodel");
				break;
			case 15: // OpEntryPoint
				if (wc < 4) return fail("bad_entry");
				if (words[pos + 1] == 0u /*Vertex*/)
				{
					vertEntryId = words[pos + 2];
					++vertEntryCount;
				}
				break;
			case 71: // OpDecorate
				if (wc >= 4)
				{
					const uint32_t id = words[pos + 1];
					const uint32_t dec = words[pos + 2];
					if (dec == 11u /*BuiltIn*/) decBuiltIn[id] = words[pos + 3];
					else if (dec == 30u /*Location*/) decLocation[id] = words[pos + 3];
					else if (dec == 34u /*DescriptorSet*/) decSet[id] = words[pos + 3];
					else if (dec == 33u /*Binding*/) decBinding[id] = words[pos + 3];
					else if (dec == 6u /*ArrayStride*/) decArrayStride[id] = words[pos + 3];
				}
				break;
			case 72: // OpMemberDecorate
				if (wc >= 5)
				{
					const uint32_t tid = words[pos + 1];
					const uint32_t mem = words[pos + 2];
					const uint32_t dec = words[pos + 3];
					if (dec == 35u /*Offset*/) memOffset[tid][mem] = words[pos + 4];
					else if (dec == 11u /*BuiltIn*/) memBuiltIn[tid][mem] = words[pos + 4];
				}
				break;
			case 20: // OpTypeBool
				if (wc >= 2) types[words[pos + 1]].kind = TK_BOOL;
				break;
			case 21: // OpTypeInt
				if (wc >= 4 && words[pos + 2] == 32u)
					types[words[pos + 1]].kind = words[pos + 3] ? TK_INT : TK_UINT;
				break;
			case 22: // OpTypeFloat
				if (wc >= 3 && words[pos + 2] == 32u)
					types[words[pos + 1]].kind = TK_FLOAT;
				break;
			case 23: // OpTypeVector
				if (wc >= 4)
				{
					auto& ti = types[words[pos + 1]];
					ti.kind = TK_VEC;
					ti.sub = words[pos + 2];
					ti.width = (uint8_t)words[pos + 3];
				}
				break;
			case 28: // OpTypeArray
				if (wc >= 4)
				{
					auto& ti = types[words[pos + 1]];
					ti.kind = TK_ARRAY;
					ti.sub = words[pos + 2];
					ti.arrLenId = words[pos + 3];
				}
				break;
			case 29: // OpTypeRuntimeArray
				if (wc >= 3)
				{
					auto& ti = types[words[pos + 1]];
					ti.kind = TK_ARRAY;
					ti.sub = words[pos + 2];
				}
				break;
			case 30: // OpTypeStruct
				if (wc >= 2)
				{
					auto& ti = types[words[pos + 1]];
					ti.kind = TK_STRUCT;
					for (size_t k = 2; k < wc; ++k)
						ti.members.push_back(words[pos + k]);
				}
				break;
			case 32: // OpTypePointer
				if (wc >= 4)
				{
					auto& ti = types[words[pos + 1]];
					ti.kind = TK_PTR;
					ti.storageClass = words[pos + 2];
					ti.sub = words[pos + 3];
				}
				break;
			case 41: // OpConstantTrue
				if (wc >= 3) { Val v{}; v.n = 1; v.u[0] = 1u; constVals[words[pos + 2]] = v; }
				break;
			case 42: // OpConstantFalse
				if (wc >= 3) { Val v{}; v.n = 1; v.u[0] = 0u; constVals[words[pos + 2]] = v; }
				break;
			case 43: // OpConstant
				if (wc == 4)
				{
					auto it = types.find(words[pos + 1]);
					if (it != types.end() && (it->second.kind == TK_INT || it->second.kind == TK_UINT || it->second.kind == TK_FLOAT))
					{
						Val v{}; v.n = 1; v.u[0] = words[pos + 3];
						constVals[words[pos + 2]] = v;
					}
				}
				break;
			case 44: // OpConstantComposite
				if (wc >= 4)
				{
					auto it = types.find(words[pos + 1]);
					if (it != types.end() && it->second.kind == TK_VEC && it->second.width >= 1 && it->second.width <= 4 && (wc - 3) == it->second.width)
					{
						Val v{}; v.n = it->second.width;
						bool ok = true;
						for (uint32_t k = 0; k < v.n; ++k)
						{
							auto ci = constVals.find(words[pos + 3 + k]);
							if (ci == constVals.end() || ci->second.n != 1) { ok = false; break; }
							v.u[k] = ci->second.u[0];
						}
						if (ok) constVals[words[pos + 2]] = v;
					}
				}
				break;
			case 46: // OpConstantNull
				if (wc >= 3)
				{
					auto it = types.find(words[pos + 1]);
					if (it != types.end())
					{
						uint8_t n = 0;
						if (it->second.kind == TK_BOOL || it->second.kind == TK_INT || it->second.kind == TK_UINT || it->second.kind == TK_FLOAT) n = 1;
						else if (it->second.kind == TK_VEC && it->second.width >= 1 && it->second.width <= 4) n = it->second.width;
						if (n > 0) { Val v{}; v.n = n; constVals[words[pos + 2]] = v; }
					}
				}
				break;
			case 59: // OpVariable
				if (wc >= 4)
				{
					varType[words[pos + 2]] = words[pos + 1];
					varStorage[words[pos + 2]] = words[pos + 3];
				}
				break;
			default:
				break;
			}
			pos = end;
		}
		if (vertEntryCount != 1 || vertEntryId == 0)
			return fail("entry_count", vertEntryCount);

		for (auto& [tid, stride] : decArrayStride)
			types[tid].arrayStride = stride;
		for (auto& [tid, mp] : memOffset)
			types[tid].memberOffset = mp;
		for (auto& [tid, mp] : memBuiltIn)
			types[tid].memberBuiltIn = mp;

		auto typeWidth = [&](uint32_t tid) -> uint8_t {
			auto it = types.find(tid);
			if (it == types.end()) return 0;
			if (it->second.kind == TK_BOOL || it->second.kind == TK_INT || it->second.kind == TK_UINT || it->second.kind == TK_FLOAT) return 1;
			if (it->second.kind == TK_VEC && it->second.width >= 1 && it->second.width <= 4) return it->second.width;
			return 0;
		};
		auto isFloatType = [&](uint32_t tid) -> bool {
			auto it = types.find(tid);
			if (it == types.end()) return false;
			if (it->second.kind == TK_FLOAT) return true;
			if (it->second.kind == TK_VEC)
			{
				auto sub = types.find(it->second.sub);
				return sub != types.end() && sub->second.kind == TK_FLOAT;
			}
			return false;
		};

		// Symbolic value representing either a runtime value or a pointer provenance.
		enum PtrKind : uint8_t { PK_NONE = 0, PK_INPUT_LOC, PK_VERTEX_ID, PK_INSTANCE_ID, PK_UNIFORM_WORD, PK_POS_OUT, PK_LOCAL };
		struct PtrInfo
		{
			PtrKind kind = PK_NONE;
			uint32_t set = 0;
			uint32_t binding = 0;
			uint32_t base = 0;      // location / local var id
			uint32_t byteOff = 0;   // byte offset for uniform
			uint32_t comp = 0xFFu;  // 0..3 or 0xFF=whole
			uint32_t pointeeType = 0;
		};

		std::unordered_map<uint32_t, PtrInfo> ptrMap;
		for (auto& [vid, sc] : varStorage)
		{
			auto vt = varType.find(vid);
			if (vt == varType.end()) continue;
			auto pt = types.find(vt->second);
			if (pt == types.end() || pt->second.kind != TK_PTR) continue;
			const uint32_t pointee = pt->second.sub;
			PtrInfo pi{};
			pi.pointeeType = pointee;
			if (sc == 1u /*Input*/)
			{
				auto bi = decBuiltIn.find(vid);
				if (bi != decBuiltIn.end())
				{
					if (bi->second == 42u /*VertexIndex*/) pi.kind = PK_VERTEX_ID;
					else if (bi->second == 43u /*InstanceIndex*/) pi.kind = PK_INSTANCE_ID;
				}
				else
				{
					auto li = decLocation.find(vid);
					if (li != decLocation.end()) { pi.kind = PK_INPUT_LOC; pi.base = li->second; }
				}
			}
			else if (sc == 2u /*Uniform*/)
			{
				auto bi = decBinding.find(vid);
				if (bi != decBinding.end())
				{
					pi.kind = PK_UNIFORM_WORD;
					pi.set = decSet.count(vid) ? decSet[vid] : 0u;
					pi.binding = bi->second;
				}
			}
			else if (sc == 3u /*Output*/)
			{
				auto bi = decBuiltIn.find(vid);
				if (bi != decBuiltIn.end() && bi->second == 0u /*Position*/)
				{
					pi.kind = PK_POS_OUT;
					pi.comp = 0xFFu;
				}
				else
				{
					auto bt = types.find(pointee);
					if (bt != types.end() && bt->second.kind == TK_STRUCT)
					{
						for (auto& [mi, bval] : bt->second.memberBuiltIn)
						{
							if (bval == 0u /*Position*/)
							{
								pi.kind = PK_POS_OUT;
								pi.comp = 0xFEu; // PerVertex struct awaiting member access chain
								break;
							}
						}
					}
				}
			}
			else if (sc == 6u /*Private*/ || sc == 7u /*Function*/)
			{
				pi.kind = PK_LOCAL;
				pi.base = vid;
			}
			if (pi.kind != PK_NONE)
				ptrMap[vid] = pi;
		}

		// Record a linear list of emitted ops (we'll check backward slice or keep compact).
		struct LocalState { uint16_t reg = 0xFFFF; uint8_t n = 0; };
		std::unordered_map<uint32_t, LocalState> localState;
		uint16_t posWholeReg = 0xFFFF;
		uint16_t posCompReg[4] = { 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF };
		std::unordered_map<uint32_t, uint16_t> idToReg;
		std::unordered_map<uint32_t, uint8_t> idWidth;
		std::unordered_map<uint32_t, uint32_t> idType;
		std::unordered_map<uint32_t, uint16_t> constToReg;
		std::unordered_map<uint32_t, uint32_t> idOp;
		std::unordered_map<uint32_t, uint32_t> idFailOp;
		std::vector<uint32_t> rawInsnOffsets;

		auto emitConst = [&](const Val& v) -> uint16_t {
			if (consts.size() >= 256) return 0xFFFF;
			const uint32_t ci = (uint32_t)consts.size();
			consts.push_back(v);
			if (code.size() >= 512 || regCount >= 512) return 0xFFFF;
			const uint16_t r = (uint16_t)regCount++;
			Insn in{};
			in.op = Op::Const;
			in.n = v.n;
			in.imm = ci;
			code.push_back(in);
			return r;
		};
		auto getReg = [&](uint32_t id, uint8_t* outN = nullptr) -> uint16_t {
			auto it = idToReg.find(id);
			if (it != idToReg.end())
			{
				if (outN) *outN = idWidth[id];
				return it->second;
			}
			auto ct = constToReg.find(id);
			if (ct != constToReg.end())
			{
				if (outN) *outN = constVals[id].n;
				return ct->second;
			}
			auto cv = constVals.find(id);
			if (cv != constVals.end())
			{
				const uint16_t r = emitConst(cv->second);
				if (r == 0xFFFF) return 0xFFFF;
				constToReg[id] = r;
				if (outN) *outN = cv->second.n;
				return r;
			}
			return 0xFFFF;
		};
		auto newReg = [&](uint32_t id, uint32_t tid, uint8_t n) -> uint16_t {
			if (code.size() >= 512 || regCount >= 512) return 0xFFFF;
			const uint16_t r = (uint16_t)regCount++;
			idToReg[id] = r;
			idWidth[id] = n;
			idType[id] = tid;
			return r;
		};

		// Pass 2: walk Vertex entry function (single basic block; track Position writes only).
		bool inEntry = false;
		uint32_t blockCount = 0;
		uint32_t posWriteMask = 0;
		uint32_t posWrittenSinceFail = 0;
		(void)posWrittenSinceFail;

		// Note: non-position statements (e.g. computing v_uv from attr1) are ignored on failure
		// ONLY when they don't feed Position; to stay super simple we build a dependency-tolerant
		// table: an instruction whose inputs aren't available is simply skipped, and we fail closed
		// ONLY if a Position OpStore reads an unavailable value!
		// Forward-only constant branch folding: decompiled Latte VS often wraps the body in
		// constant-true predicates (e.g. activeMaskStackC). Pre-scan OpLabel linear positions
		// in the entry function so we only fold strictly-forward branches whose untaken block
		// precedes the taken block; otherwise fail closed with "branch_order".
		std::unordered_map<uint32_t, size_t> labelPos;
		{
			bool scanInEntry = false;
			size_t scanPos = 5;
			while (scanPos < words.size())
			{
				const uint32_t swc = words[scanPos] >> 16;
				const uint32_t sop = words[scanPos] & 0xFFFFu;
				if (swc == 0 || scanPos + swc > words.size())
					break;
				if (sop == 54 /*OpFunction*/)
					scanInEntry = (swc >= 5 && words[scanPos + 2] == vertEntryId);
				else if (sop == 56 /*OpFunctionEnd*/)
				{
					if (scanInEntry) break;
				}
				else if (scanInEntry && sop == 248 /*OpLabel*/ && swc >= 2)
					labelPos[words[scanPos + 1]] = scanPos;
				scanPos += swc;
			}
		}
		uint32_t skipUntilLabel = 0;
		pos = 5;
		while (pos < words.size())
		{
			const uint32_t wc = words[pos] >> 16;
			const uint32_t op = words[pos] & 0xFFFFu;
			const size_t end = pos + wc;
			if (op == 54 /*OpFunction*/)
			{
				inEntry = (wc >= 5 && words[pos + 2] == vertEntryId);
			}
			else if (op == 56 /*OpFunctionEnd*/)
			{
				if (inEntry) break;
			}
			else if (inEntry)
			{
				if (op == 248 /*OpLabel*/)
				{
					const uint32_t lbl = (wc >= 2) ? words[pos + 1] : 0u;
					if (skipUntilLabel != 0)
					{
						if (lbl == skipUntilLabel)
							skipUntilLabel = 0;
						pos = end;
						continue;
					}
					if (++blockCount > 32) return fail("multi_block", blockCount);
				}
				else if (skipUntilLabel != 0)
				{
					pos = end;
					continue;
				}
				else if (op == 245 /*OpPhi*/)
				{
					return fail("control_flow", op);
				}
				else if (op == 249 /*OpBranch*/)
				{
					if (wc < 2)
						return fail("control_flow", op);
					const uint32_t targetLbl = words[pos + 1];
					auto tit = labelPos.find(targetLbl);
					if (tit == labelPos.end() || tit->second <= pos)
						return fail("branch_order", op);
					skipUntilLabel = targetLbl;
					pos = end;
					continue;
				}
				else if (op == 250 /*OpBranchConditional*/)
				{
					uint32_t condVal = 0;
					bool condKnown = false;
					if (wc >= 4)
					{
						auto cit = constVals.find(words[pos + 1]);
						if (cit != constVals.end())
						{
							condVal = cit->second.u[0];
							condKnown = true;
						}
						else
						{
							auto rit = idToReg.find(words[pos + 1]);
							if (rit != idToReg.end() && rit->second < code.size() && code[rit->second].op == Op::Const)
							{
								condVal = consts[code[rit->second].imm].u[0];
								condKnown = true;
							}
						}
					}
					if (!condKnown)
						return fail("control_flow", op);
					const uint32_t takenLbl = condVal ? words[pos + 2] : words[pos + 3];
					const uint32_t untakenLbl = condVal ? words[pos + 3] : words[pos + 2];
					auto tit = labelPos.find(takenLbl);
					auto uit = labelPos.find(untakenLbl);
					if (tit == labelPos.end() || uit == labelPos.end() || tit->second <= pos)
						return fail("branch_order", op);
					if (takenLbl != untakenLbl && uit->second > tit->second)
						return fail("branch_order", op);
					skipUntilLabel = takenLbl;
					pos = end;
					continue;
				}
				else if (op == 251 /*OpSwitch*/ || op == 57 /*OpFunctionCall*/)
				{
					return fail("control_flow", op);
				}
				else if (op == 59 /*OpVariable*/)
				{
					if (wc >= 4)
					{
						varType[words[pos + 2]] = words[pos + 1];
						varStorage[words[pos + 2]] = words[pos + 3];
						auto pt = types.find(words[pos + 1]);
						if (pt != types.end() && pt->second.kind == TK_PTR)
						{
							PtrInfo pi{};
							pi.kind = PK_LOCAL;
							pi.base = words[pos + 2];
							pi.pointeeType = pt->second.sub;
							ptrMap[words[pos + 2]] = pi;
						}
					}
				}
				else if (op == 65 /*OpAccessChain*/ || op == 66 /*OpInBoundsAccessChain*/)
				{
					if (wc >= 4)
					{
						const uint32_t id = words[pos + 2];
						const uint32_t baseId = words[pos + 3];
						auto pit = ptrMap.find(baseId);
						if (pit != ptrMap.end())
						{
							PtrInfo pi = pit->second;
							uint32_t curT = pi.pointeeType;
							bool ok = true;
							// Output PerVertex struct member BuiltIn Position
							auto baseVt = varType.find(baseId);
							if (baseVt != varType.end() && varStorage[baseId] == 3u /*Output*/)
							{
								auto bt = types.find(curT);
								if (bt != types.end() && bt->second.kind == TK_STRUCT && wc >= 5)
								{
									auto ci = constVals.find(words[pos + 4]);
									if (ci == constVals.end() || ci->second.n != 1) { ok = false; }
									else
									{
										const uint32_t mi = ci->second.u[0];
										auto mbi = bt->second.memberBuiltIn.find(mi);
										if (mbi != bt->second.memberBuiltIn.end() && mbi->second == 0u /*Position*/ && mi < bt->second.members.size())
										{
											pi.kind = PK_POS_OUT;
											pi.comp = 0xFFu;
											curT = bt->second.members[mi];
											for (size_t k = 5; k < wc; ++k)
											{
												auto ci2 = constVals.find(words[pos + k]);
												if (ci2 == constVals.end() || ci2->second.n != 1 || ci2->second.u[0] >= 4u) { ok = false; break; }
												pi.comp = ci2->second.u[0];
												auto tt = types.find(curT);
												curT = (tt != types.end() && tt->second.kind == TK_VEC) ? tt->second.sub : 0;
											}
										}
										else ok = false;
									}
								}
								else if (pi.kind == PK_POS_OUT && wc == 5)
								{
									auto ci = constVals.find(words[pos + 4]);
									if (ci == constVals.end() || ci->second.n != 1 || ci->second.u[0] >= 4u) ok = false;
									else
									{
										pi.comp = ci->second.u[0];
										auto tt = types.find(curT);
										curT = (tt != types.end() && tt->second.kind == TK_VEC) ? tt->second.sub : 0;
									}
								}
								else ok = false;
							}
							else if (pi.kind == PK_UNIFORM_WORD)
							{
								for (size_t k = 4; k < wc; ++k)
								{
									auto ci = constVals.find(words[pos + k]);
									if (ci == constVals.end() || ci->second.n != 1) { ok = false; break; }
									const uint32_t idx = ci->second.u[0];
									auto tt = types.find(curT);
									if (tt == types.end()) { ok = false; break; }
									if (tt->second.kind == TK_STRUCT)
									{
										auto mo = tt->second.memberOffset.find(idx);
										if (mo == tt->second.memberOffset.end() || idx >= tt->second.members.size()) { ok = false; break; }
										pi.byteOff += mo->second;
										curT = tt->second.members[idx];
									}
									else if (tt->second.kind == TK_ARRAY)
									{
										if (tt->second.arrayStride == 0) { ok = false; break; }
										pi.byteOff += idx * tt->second.arrayStride;
										curT = tt->second.sub;
									}
									else if (tt->second.kind == TK_VEC)
									{
										if (idx >= tt->second.width) { ok = false; break; }
										pi.byteOff += idx * 4u;
										curT = tt->second.sub;
									}
									else { ok = false; break; }
								}
							}
							else if (pi.kind == PK_INPUT_LOC || pi.kind == PK_LOCAL || pi.kind == PK_POS_OUT)
							{
								for (size_t k = 4; k < wc; ++k)
								{
									auto ci = constVals.find(words[pos + k]);
									if (ci == constVals.end() || ci->second.n != 1 || ci->second.u[0] >= 4u) { ok = false; break; }
									auto tt = types.find(curT);
									if (tt == types.end() || tt->second.kind != TK_VEC) { ok = false; break; }
									pi.comp = ci->second.u[0];
									curT = tt->second.sub;
								}
							}
							else ok = false;

							if (ok && curT != 0)
							{
								pi.pointeeType = curT;
								ptrMap[id] = pi;
							}
						}
					}
				}
				else if (op == 61 /*OpLoad*/)
				{
					if (wc >= 4)
					{
						const uint32_t tid = words[pos + 1];
						const uint32_t id = words[pos + 2];
						const uint32_t ptrId = words[pos + 3];
						const uint8_t n = typeWidth(tid);
						auto pit = ptrMap.find(ptrId);
						if (n > 0 && pit != ptrMap.end())
						{
							const auto& pi = pit->second;
							if (pi.kind == PK_INPUT_LOC)
							{
								const uint16_t r = newReg(id, tid, n);
								if (r == 0xFFFF) return fail("too_many_regs");
								Insn in{}; in.op = Op::LoadInput; in.n = n; in.aux0 = (uint8_t)pi.comp; in.imm = pi.base;
								code.push_back(in);
							}
							else if (pi.kind == PK_VERTEX_ID && n == 1)
							{
								const uint16_t r = newReg(id, tid, 1);
								if (r == 0xFFFF) return fail("too_many_regs");
								Insn in{}; in.op = Op::LoadVertexIndex; in.n = 1;
								code.push_back(in);
							}
							else if (pi.kind == PK_INSTANCE_ID && n == 1)
							{
								const uint16_t r = newReg(id, tid, 1);
								if (r == 0xFFFF) return fail("too_many_regs");
								Insn in{}; in.op = Op::LoadInstanceIndex; in.n = 1;
								code.push_back(in);
							}
							else if (pi.kind == PK_UNIFORM_WORD && pi.set <= 255 && pi.binding <= 255)
							{
								const uint16_t r = newReg(id, tid, n);
								if (r == 0xFFFF) return fail("too_many_regs");
								Insn in{}; in.op = Op::LoadUniformWord; in.n = n;
								in.aux0 = (uint8_t)pi.set; in.aux1 = (uint8_t)pi.binding; in.imm = pi.byteOff;
								code.push_back(in);
							}
							else if (pi.kind == PK_POS_OUT)
							{
								if (pi.comp == 0xFFu && n == 4 && posWholeReg != 0xFFFF)
								{
									idToReg[id] = posWholeReg;
									idWidth[id] = 4;
									idType[id] = tid;
								}
								else if (pi.comp < 4u && n == 1)
								{
									if (posCompReg[pi.comp] != 0xFFFF)
									{
										idToReg[id] = posCompReg[pi.comp];
										idWidth[id] = 1;
										idType[id] = tid;
									}
									else if (posWholeReg != 0xFFFF)
									{
										const uint16_t r = newReg(id, tid, 1);
										if (r == 0xFFFF) return fail("too_many_regs");
										Insn in{}; in.op = Op::CompositeExtract; in.n = 1; in.a = posWholeReg; in.aux0 = (uint8_t)pi.comp;
										code.push_back(in);
									}
									else
										idFailOp[id] = (61u << 16) | 0xF001u;
								}
								else
									idFailOp[id] = (61u << 16) | 0xF002u;
							}
							else if (pi.kind == PK_LOCAL)
							{
								auto ls = localState.find(pi.base);
								if (ls != localState.end() && ls->second.reg != 0xFFFF)
								{
									if (pi.comp == 0xFFu && ls->second.n == n)
									{
										idToReg[id] = ls->second.reg;
										idWidth[id] = n;
										idType[id] = tid;
									}
									else if (pi.comp < ls->second.n && n == 1)
									{
										const uint16_t r = newReg(id, tid, 1);
										if (r == 0xFFFF) return fail("too_many_regs");
										Insn in{}; in.op = Op::CompositeExtract; in.n = 1; in.a = ls->second.reg; in.aux0 = (uint8_t)pi.comp;
										code.push_back(in);
									}
								}
							}
						}
					}
				}
				else if (op == 62 /*OpStore*/)
				{
					if (wc >= 3)
					{
						const uint32_t ptrId = words[pos + 1];
						const uint32_t valId = words[pos + 2];
						auto pit = ptrMap.find(ptrId);
						if (pit != ptrMap.end())
						{
							const auto& pi = pit->second;
							if (pi.kind == PK_POS_OUT)
							{
								uint8_t vn = 0;
								const uint16_t vr = getReg(valId, &vn);
								if (vr == 0xFFFF)
								{
									uint32_t det = valId;
									auto fo = idFailOp.find(valId);
									if (fo != idFailOp.end()) det = fo->second;
									else if (idOp.count(valId)) det = (idOp[valId] << 16) | (valId & 0xFFFFu);
									return fail("pos_dep_unavail", det);
								}
								if (pi.comp == 0xFFu && vn == 4)
								{
									Insn in{}; in.op = Op::WritePosAll; in.n = 4; in.a = vr;
									if (code.size() >= 512) return fail("too_many_insns");
									code.push_back(in);
									posWholeReg = vr;
									posCompReg[0] = posCompReg[1] = posCompReg[2] = posCompReg[3] = 0xFFFF;
									posWriteMask = 0xFu;
								}
								else if (pi.comp < 4u && vn == 1)
								{
									Insn in{}; in.op = Op::WritePosComp; in.n = 1; in.aux0 = (uint8_t)pi.comp; in.a = vr;
									if (code.size() >= 512) return fail("too_many_insns");
									code.push_back(in);
									posCompReg[pi.comp] = vr;
									posWriteMask |= (1u << pi.comp);
								}
								else
									return fail("pos_shape", vn);
							}
							else if (pi.kind == PK_LOCAL)
							{
								uint8_t vn = 0;
								const uint16_t vr = getReg(valId, &vn);
								if (vr == 0xFFFF)
								{
									localState.erase(pi.base);
								}
								else if (pi.comp == 0xFFu)
								{
									localState[pi.base] = { vr, vn };
								}
								else if (pi.comp < 4u && vn == 1)
								{
									auto& ls = localState[pi.base];
									const uint8_t targetW = std::max<uint8_t>(typeWidth(varType.count(pi.base) ? types[varType[pi.base]].sub : 0), ls.n);
									if (targetW >= 1 && targetW <= 4)
									{
										uint16_t baseR = ls.reg;
										if (baseR == 0xFFFF || ls.n != targetW)
										{
											Val z{}; z.n = targetW;
											baseR = emitConst(z);
										}
										if (baseR != 0xFFFF && code.size() < 512 && regCount < 512)
										{
											const uint16_t nr = (uint16_t)regCount++;
											Insn in{}; in.op = Op::CompositeInsert; in.n = targetW; in.aux0 = (uint8_t)pi.comp; in.a = baseR; in.b = vr;
											code.push_back(in);
											ls = { nr, targetW };
										}
									}
								}
							}
						}
					}
				}
				else if (op == 83 /*OpCopyObject*/ || op == 124 /*OpBitcast*/)
				{
					if (wc >= 4)
					{
						uint8_t an = 0;
						const uint16_t ar = getReg(words[pos + 3], &an);
						const uint8_t rn = typeWidth(words[pos + 1]);
						if (ar != 0xFFFF && rn == an && rn > 0)
						{
							idToReg[words[pos + 2]] = ar;
							idWidth[words[pos + 2]] = rn;
							idType[words[pos + 2]] = words[pos + 1];
						}
					}
				}
				else if (op == 80 /*OpCompositeConstruct*/)
				{
					if (wc >= 4)
					{
						const uint8_t rn = typeWidth(words[pos + 1]);
						if (rn >= 1 && rn <= 4)
						{
							Insn in{}; in.op = Op::CompositeConstruct; in.n = rn;
							uint8_t outK = 0;
							bool ok = true;
							for (size_t k = 3; k < wc; ++k)
							{
								uint8_t an = 0;
								const uint16_t ar = getReg(words[pos + k], &an);
								if (ar == 0xFFFF || an == 0 || outK + an > rn) { ok = false; break; }
								// Flatten packed args into a/b/c/d using imm nibbles for component offsets only if all scalar; otherwise extract.
								for (uint8_t c = 0; c < an; ++c)
								{
									uint16_t sr = ar;
									if (an > 1)
									{
										if (code.size() >= 512 || regCount >= 512) { ok = false; break; }
										sr = (uint16_t)regCount++;
										Insn ex{}; ex.op = Op::CompositeExtract; ex.n = 1; ex.a = ar; ex.aux0 = c;
										code.push_back(ex);
									}
									if (outK == 0) in.a = sr;
									else if (outK == 1) in.b = sr;
									else if (outK == 2) in.c = sr;
									else in.d = sr;
									++outK;
								}
								if (!ok) break;
							}
							if (ok && outK == rn)
							{
								if (newReg(words[pos + 2], words[pos + 1], rn) != 0xFFFF)
									code.push_back(in);
							}
						}
					}
				}
				else if (op == 81 /*OpCompositeExtract*/)
				{
					if (wc == 5)
					{
						uint8_t an = 0;
						const uint16_t ar = getReg(words[pos + 3], &an);
						const uint32_t ci = words[pos + 4];
						if (ar != 0xFFFF && ci < an && typeWidth(words[pos + 1]) == 1)
						{
							if (newReg(words[pos + 2], words[pos + 1], 1) != 0xFFFF)
							{
								Insn in{}; in.op = Op::CompositeExtract; in.n = 1; in.a = ar; in.aux0 = (uint8_t)ci;
								code.push_back(in);
							}
						}
					}
				}
				else if (op == 82 /*OpCompositeInsert*/)
				{
					if (wc == 6)
					{
						uint8_t objN = 0, valN = 0;
						const uint16_t valR = getReg(words[pos + 3], &valN);
						const uint16_t objR = getReg(words[pos + 4], &objN);
						const uint32_t ci = words[pos + 5];
						if (valR != 0xFFFF && objR != 0xFFFF && valN == 1 && ci < objN)
						{
							if (newReg(words[pos + 2], words[pos + 1], objN) != 0xFFFF)
							{
								Insn in{}; in.op = Op::CompositeInsert; in.n = objN; in.aux0 = (uint8_t)ci; in.a = objR; in.b = valR;
								code.push_back(in);
							}
						}
					}
				}
				else if (op == 79 /*OpVectorShuffle*/)
				{
					if (wc >= 6)
					{
						const uint8_t rn = typeWidth(words[pos + 1]);
						uint8_t an = 0, bn = 0;
						const uint16_t ar = getReg(words[pos + 3], &an);
						const uint16_t br = getReg(words[pos + 4], &bn);
						if (rn >= 1 && rn <= 4 && (wc - 5) == rn && ar != 0xFFFF && br != 0xFFFF)
						{
							uint32_t packed = 0;
							bool ok = true;
							for (uint32_t k = 0; k < rn; ++k)
							{
								const uint32_t sel = words[pos + 5 + k];
								if (sel != 0xFFFFFFFFu && sel >= (uint32_t)(an + bn)) { ok = false; break; }
								packed |= ((sel == 0xFFFFFFFFu ? 0xFFu : sel) << (k * 8u));
							}
							if (ok && newReg(words[pos + 2], words[pos + 1], rn) != 0xFFFF)
							{
								Insn in{}; in.op = Op::VectorShuffle; in.n = rn; in.aux0 = an; in.a = ar; in.b = br; in.imm = packed;
								code.push_back(in);
							}
						}
					}
				}
				else if (op == 12 /*OpExtInst*/)
				{
					if (wc >= 6 && words[pos + 3] == glslExtId)
					{
						const uint32_t ei = words[pos + 4];
						const uint8_t rn = typeWidth(words[pos + 1]);
						Op mop = Op::Const;
						uint8_t argc = 0;
						switch (ei)
						{
						case 3: mop = Op::Trunc; argc = 1; break;
						case 4: mop = Op::FAbs; argc = 1; break;
						case 8: mop = Op::Floor; argc = 1; break;
						case 10: mop = Op::Fract; argc = 1; break;
						case 37: mop = Op::FMin; argc = 2; break;
						case 38: mop = Op::UMin; argc = 2; break;
						case 39: mop = Op::SMin; argc = 2; break;
						case 40: mop = Op::FMax; argc = 2; break;
						case 41: mop = Op::UMax; argc = 2; break;
						case 42: mop = Op::SMax; argc = 2; break;
						case 43: mop = Op::FClamp; argc = 3; break;
						case 50: mop = Op::Fma; argc = 3; break;
						case 60: mop = Op::UnpackSnorm2x16; argc = 1; break;
						case 61: mop = Op::UnpackUnorm2x16; argc = 1; break;
						case 62: mop = Op::UnpackHalf2x16; argc = 1; break;
						default: break;
						}
						if (mop == Op::Const)
							idFailOp[words[pos + 2]] = (12u << 16) | (ei & 0xFFFFu);
						if (mop != Op::Const && rn > 0 && wc == (size_t)(5 + argc))
						{
							uint16_t args[3] = { 0xFFFF, 0xFFFF, 0xFFFF };
							bool ok = true;
							for (uint8_t k = 0; k < argc; ++k)
							{
								args[k] = getReg(words[pos + 5 + k]);
								if (args[k] == 0xFFFF) { ok = false; break; }
							}
							if (ok && newReg(words[pos + 2], words[pos + 1], rn) != 0xFFFF)
							{
								Insn in{}; in.op = mop; in.n = rn; in.a = args[0]; in.b = args[1]; in.c = args[2];
								code.push_back(in);
							}
						}
					}
				}
				else
				{
					Op mop = Op::Const;
					uint8_t argc = 0;
					switch (op)
					{
					case 109: mop = Op::ConvertFToU; argc = 1; break;
					case 110: mop = Op::ConvertFToS; argc = 1; break;
					case 111: mop = Op::ConvertSToF; argc = 1; break;
					case 112: mop = Op::ConvertUToF; argc = 1; break;
					case 126: mop = Op::SNeg; argc = 1; break;
					case 127: mop = Op::FNeg; argc = 1; break;
					case 128: mop = Op::IAdd; argc = 2; break;
					case 129: mop = Op::FAdd; argc = 2; break;
					case 130: mop = Op::ISub; argc = 2; break;
					case 131: mop = Op::FSub; argc = 2; break;
					case 132: mop = Op::IMul; argc = 2; break;
					case 133: mop = Op::FMul; argc = 2; break;
					case 136: mop = Op::FDiv; argc = 2; break;
					case 142: mop = Op::VectorTimesScalar; argc = 2; break;
					case 148: mop = Op::Dot; argc = 2; break;
					case 166: mop = Op::LOr; argc = 2; break;
					case 167: mop = Op::LAnd; argc = 2; break;
					case 168: mop = Op::LNot; argc = 1; break;
					case 169: mop = Op::Select; argc = 3; break;
					case 170: mop = Op::IEq; argc = 2; break;
					case 171: mop = Op::INe; argc = 2; break;
					case 172: mop = Op::UGt; argc = 2; break;
					case 173: mop = Op::SGt; argc = 2; break;
					case 174: mop = Op::UGe; argc = 2; break;
					case 175: mop = Op::SGe; argc = 2; break;
					case 176: mop = Op::ULt; argc = 2; break;
					case 177: mop = Op::SLt; argc = 2; break;
					case 178: mop = Op::ULe; argc = 2; break;
					case 179: mop = Op::SLe; argc = 2; break;
					case 180: mop = Op::FEq; argc = 2; break;
					case 182: mop = Op::FNe; argc = 2; break;
					case 184: mop = Op::FLt; argc = 2; break;
					case 186: mop = Op::FGt; argc = 2; break;
					case 188: mop = Op::FLe; argc = 2; break;
					case 190: mop = Op::FGe; argc = 2; break;
					case 194: mop = Op::ShrL; argc = 2; break;
					case 195: mop = Op::ShrA; argc = 2; break;
					case 196: mop = Op::Shl; argc = 2; break;
					case 197: mop = Op::BitOr; argc = 2; break;
					case 198: mop = Op::BitXor; argc = 2; break;
					case 199: mop = Op::BitAnd; argc = 2; break;
					case 200: mop = Op::BitNot; argc = 1; break;
					case 201: mop = Op::BitFieldInsert; argc = 4; break;
					case 202: mop = Op::BitFieldSExtract; argc = 3; break;
					case 203: mop = Op::BitFieldUExtract; argc = 3; break;
					default: break;
					}
					if (mop != Op::Const && wc == (size_t)(3 + argc))
					{
						const uint8_t rn = typeWidth(words[pos + 1]);
						uint16_t args[4] = { 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF };
						bool ok = (rn > 0);
						for (uint8_t k = 0; ok && k < argc; ++k)
						{
							args[k] = getReg(words[pos + 3 + k]);
							if (args[k] == 0xFFFF) ok = false;
						}
						if (ok && newReg(words[pos + 2], words[pos + 1], rn) != 0xFFFF)
						{
							Insn in{}; in.op = mop; in.n = rn;
							in.a = args[0]; in.b = args[1]; in.c = args[2]; in.d = args[3];
							code.push_back(in);
						}
						else if (wc >= 3)
						{
							uint32_t det = (op << 16) | 0xEEEEu;
							for (uint8_t k = 0; k < argc; ++k)
							{
								if (args[k] == 0xFFFF)
								{
									const uint32_t cid = words[pos + 3 + k];
									auto fo = idFailOp.find(cid);
									if (fo != idFailOp.end()) det = fo->second;
									else if (idOp.count(cid)) det = (idOp[cid] << 16) | (cid & 0xFFFFu);
									break;
								}
							}
							idFailOp[words[pos + 2]] = det;
						}
					}
					else if (wc >= 3 && op != 59 && op != 62 && op != 65 && op != 66 && op != 247 && op != 253)
					{
						idOp[words[pos + 2]] = op;
					}
					(void)isFloatType;
				}
			}
			pos = end;
		}

		if (blockCount != 1)
			return fail("no_block", blockCount);
		if (posWriteMask != 0xFu)
			return fail("pos_incomplete", posWriteMask);
		valid = true;
		rejectReason = "ok";
		rejectDetail = (uint32_t)code.size();
		return true;
	}

	bool Evaluate(const Env& env, float outPos[4]) const
	{
		if (!valid || regCount == 0 || regCount > 512)
			return false;
		std::array<Val, 512> regs;
		uint32_t rIdx = 0;
		Val posOut{};
		posOut.n = 4;

		auto f32 = [](uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; };
		auto u32 = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
		auto i32 = [](uint32_t u) { return (int32_t)u; };

		for (const auto& in : code)
		{
			if (in.op == Op::WritePosAll)
			{
				if (in.a >= rIdx) return false;
				posOut = regs[in.a];
				continue;
			}
			if (in.op == Op::WritePosComp)
			{
				if (in.a >= rIdx || in.aux0 >= 4) return false;
				posOut.u[in.aux0] = regs[in.a].u[0];
				continue;
			}
			if (rIdx >= 512) return false;
			Val& dst = regs[rIdx++];
			dst.n = in.n;
			switch (in.op)
			{
			case Op::Const: dst = consts[in.imm]; break;
			case Op::LoadInput:
			{
				uint32_t w[4]{};
				if (!env.readInput || !env.readInput(env.user, in.imm, w)) return false;
				if (in.aux0 == 0xFFu) { for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = w[k]; }
				else if (in.aux0 < 4) dst.u[0] = w[in.aux0];
				else return false;
				break;
			}
			case Op::LoadVertexIndex: dst.u[0] = (uint32_t)env.vertexIndex; break;
			case Op::LoadInstanceIndex: dst.u[0] = (uint32_t)env.instanceIndex; break;
			case Op::LoadUniformWord:
			{
				if (!env.readUniformWord) return false;
				for (uint8_t k = 0; k < in.n; ++k)
					if (!env.readUniformWord(env.user, in.aux0, in.aux1, in.imm + k * 4u, dst.u[k]))
						return false;
				break;
			}
			case Op::Copy: dst = regs[in.a]; break;
			case Op::CompositeConstruct:
				if (in.n >= 1) dst.u[0] = regs[in.a].u[0];
				if (in.n >= 2) dst.u[1] = regs[in.b].u[0];
				if (in.n >= 3) dst.u[2] = regs[in.c].u[0];
				if (in.n >= 4) dst.u[3] = regs[in.d].u[0];
				break;
			case Op::CompositeExtract: dst.u[0] = regs[in.a].u[in.aux0]; break;
			case Op::CompositeInsert:
				dst = regs[in.a];
				dst.n = in.n;
				dst.u[in.aux0] = regs[in.b].u[0];
				break;
			case Op::VectorShuffle:
			{
				const Val& va = regs[in.a];
				const Val& vb = regs[in.b];
				const uint8_t an = in.aux0;
				for (uint8_t k = 0; k < in.n; ++k)
				{
					const uint32_t sel = (in.imm >> (k * 8u)) & 0xFFu;
					if (sel == 0xFFu) dst.u[k] = 0;
					else if (sel < an) dst.u[k] = va.u[sel];
					else dst.u[k] = vb.u[sel - an];
				}
				break;
			}
			case Op::VectorTimesScalar:
				for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(f32(regs[in.a].u[k]) * f32(regs[in.b].u[0]));
				break;
			case Op::Dot:
			{
				float s = 0.0f;
				for (uint8_t k = 0; k < regs[in.a].n; ++k) s += f32(regs[in.a].u[k]) * f32(regs[in.b].u[k]);
				dst.u[0] = u32(s);
				break;
			}
			case Op::FNeg: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(-f32(regs[in.a].u[k])); break;
			case Op::SNeg: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = (uint32_t)(0u - regs[in.a].u[k]); break;
			case Op::FAdd: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(f32(regs[in.a].u[k]) + f32(regs[in.b].u[k])); break;
			case Op::FSub: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(f32(regs[in.a].u[k]) - f32(regs[in.b].u[k])); break;
			case Op::FMul: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(f32(regs[in.a].u[k]) * f32(regs[in.b].u[k])); break;
			case Op::FDiv: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(f32(regs[in.a].u[k]) / f32(regs[in.b].u[k])); break;
			case Op::Fma: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(std::fma(f32(regs[in.a].u[k]), f32(regs[in.b].u[k]), f32(regs[in.c].u[k]))); break;
			case Op::FAbs: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(std::fabs(f32(regs[in.a].u[k]))); break;
			case Op::Floor: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(std::floor(f32(regs[in.a].u[k]))); break;
			case Op::Trunc: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(std::trunc(f32(regs[in.a].u[k]))); break;
			case Op::Fract: for (uint8_t k = 0; k < in.n; ++k) { float x = f32(regs[in.a].u[k]); dst.u[k] = u32(x - std::floor(x)); } break;
			case Op::FMin: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(std::fmin(f32(regs[in.a].u[k]), f32(regs[in.b].u[k]))); break;
			case Op::FMax: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(std::fmax(f32(regs[in.a].u[k]), f32(regs[in.b].u[k]))); break;
			case Op::FClamp: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32(std::fmin(std::fmax(f32(regs[in.a].u[k]), f32(regs[in.b].u[k])), f32(regs[in.c].u[k]))); break;
			case Op::SMin: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = (uint32_t)std::min(i32(regs[in.a].u[k]), i32(regs[in.b].u[k])); break;
			case Op::SMax: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = (uint32_t)std::max(i32(regs[in.a].u[k]), i32(regs[in.b].u[k])); break;
			case Op::UMin: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = std::min(regs[in.a].u[k], regs[in.b].u[k]); break;
			case Op::UMax: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = std::max(regs[in.a].u[k], regs[in.b].u[k]); break;
			case Op::IAdd: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] + regs[in.b].u[k]; break;
			case Op::ISub: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] - regs[in.b].u[k]; break;
			case Op::IMul: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] * regs[in.b].u[k]; break;
			case Op::Shl: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] << (regs[in.b].u[k] & 31u); break;
			case Op::ShrL: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] >> (regs[in.b].u[k] & 31u); break;
			case Op::ShrA: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = (uint32_t)(i32(regs[in.a].u[k]) >> (regs[in.b].u[k] & 31u)); break;
			case Op::BitAnd: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] & regs[in.b].u[k]; break;
			case Op::BitOr: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] | regs[in.b].u[k]; break;
			case Op::BitXor: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] ^ regs[in.b].u[k]; break;
			case Op::BitNot: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = ~regs[in.a].u[k]; break;
			case Op::BitFieldUExtract:
				for (uint8_t k = 0; k < in.n; ++k)
				{
					const uint32_t off = regs[in.b].u[0] & 31u;
					const uint32_t cnt = regs[in.c].u[0];
					dst.u[k] = (cnt == 0) ? 0u : ((cnt >= 32u) ? (regs[in.a].u[k] >> off) : ((regs[in.a].u[k] >> off) & ((1u << cnt) - 1u)));
				}
				break;
			case Op::BitFieldSExtract:
				for (uint8_t k = 0; k < in.n; ++k)
				{
					const uint32_t off = regs[in.b].u[0] & 31u;
					const uint32_t cnt = regs[in.c].u[0];
					if (off + cnt > 32u) return false;
					if (cnt == 0) dst.u[k] = 0u;
					else if (cnt == 32u) dst.u[k] = regs[in.a].u[k];
					else { const uint32_t sh = 32u - cnt; dst.u[k] = (uint32_t)((int32_t)(regs[in.a].u[k] << (32u - off - cnt)) >> sh); }
				}
				break;
			case Op::BitFieldInsert:
				for (uint8_t k = 0; k < in.n; ++k)
				{
					const uint32_t off = regs[in.c].u[0] & 31u;
					const uint32_t cnt = regs[in.d].u[0];
					const uint32_t mask = (cnt == 0) ? 0u : ((cnt >= 32u) ? (~0u << off) : (((1u << cnt) - 1u) << off));
					dst.u[k] = (regs[in.a].u[k] & ~mask) | ((regs[in.b].u[k] << off) & mask);
				}
				break;
			case Op::ConvertSToF: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32((float)i32(regs[in.a].u[k])); break;
			case Op::ConvertUToF: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = u32((float)regs[in.a].u[k]); break;
			case Op::ConvertFToS: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = (uint32_t)(int32_t)f32(regs[in.a].u[k]); break;
			case Op::ConvertFToU: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = (uint32_t)f32(regs[in.a].u[k]); break;
			case Op::IEq: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] == regs[in.b].u[k] ? 1u : 0u; break;
			case Op::INe: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] != regs[in.b].u[k] ? 1u : 0u; break;
			case Op::SLt: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = i32(regs[in.a].u[k]) < i32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::SLe: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = i32(regs[in.a].u[k]) <= i32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::SGt: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = i32(regs[in.a].u[k]) > i32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::SGe: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = i32(regs[in.a].u[k]) >= i32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::ULt: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] < regs[in.b].u[k] ? 1u : 0u; break;
			case Op::ULe: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] <= regs[in.b].u[k] ? 1u : 0u; break;
			case Op::UGt: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] > regs[in.b].u[k] ? 1u : 0u; break;
			case Op::UGe: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] >= regs[in.b].u[k] ? 1u : 0u; break;
			case Op::FEq: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = f32(regs[in.a].u[k]) == f32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::FNe: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = f32(regs[in.a].u[k]) != f32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::FLt: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = f32(regs[in.a].u[k]) < f32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::FLe: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = f32(regs[in.a].u[k]) <= f32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::FGt: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = f32(regs[in.a].u[k]) > f32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::FGe: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = f32(regs[in.a].u[k]) >= f32(regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::LAnd: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = (regs[in.a].u[k] && regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::LOr: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = (regs[in.a].u[k] || regs[in.b].u[k]) ? 1u : 0u; break;
			case Op::LNot: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] ? 0u : 1u; break;
			case Op::Select: for (uint8_t k = 0; k < in.n; ++k) dst.u[k] = regs[in.a].u[k] ? regs[in.b].u[k] : regs[in.c].u[k]; break;
			case Op::UnpackHalf2x16:
			{
				const uint32_t v = regs[in.a].u[0];
				dst.u[0] = WySpirvDecodeFloat16ToBits((uint16_t)(v & 0xFFFFu));
				dst.u[1] = WySpirvDecodeFloat16ToBits((uint16_t)(v >> 16));
				break;
			}
			case Op::UnpackUnorm2x16:
			{
				const uint32_t v = regs[in.a].u[0];
				dst.u[0] = u32((float)(v & 0xFFFFu) / 65535.0f);
				dst.u[1] = u32((float)(v >> 16) / 65535.0f);
				break;
			}
			case Op::UnpackSnorm2x16:
			{
				const uint32_t v = regs[in.a].u[0];
				dst.u[0] = u32(std::fmax(-1.0f, (float)(int16_t)(v & 0xFFFFu) / 32767.0f));
				dst.u[1] = u32(std::fmax(-1.0f, (float)(int16_t)(v >> 16) / 32767.0f));
				break;
			}
			default: return false;
			}
		}
		for (int i = 0; i < 4; ++i)
			outPos[i] = f32(posOut.u[i]);
		return true;
	}
};

// Exact proof that 1 or 2 triangles in clip space cover the entire [-1, 1]^2 NDC rectangle
// without culling (accounting for negative-height Y-flip viewport) and with z in [0, 1].
inline bool WyNdcTrianglesCoverUnitQuad(const float clipPos[][4], uint32_t triCount, bool cullFront, bool cullBack, bool frontCCW)
{
	if (triCount == 0 || triCount > 2)
		return false;
	static constexpr float kCorners[4][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
	uint32_t triMask[2] = { 0, 0 };
	for (uint32_t t = 0; t < triCount; ++t)
	{
		float x[3], y[3];
		for (uint32_t k = 0; k < 3; ++k)
		{
			const float* p = clipPos[t * 3 + k];
			if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]) || !std::isfinite(p[3]) || p[3] <= 0.0f)
				return false;
			const float invW = 1.0f / p[3];
			x[k] = p[0] * invW;
			y[k] = p[1] * invW;
			const float z = p[2] * invW;
			if (!std::isfinite(x[k]) || !std::isfinite(y[k]) || !std::isfinite(z) || z < 0.0f || z > 1.0f)
				return false;
		}
		// NDC signed area (positive = CCW in NDC). Because VulkanRenderer uses negative-height
		// Y-flipped viewport, Vulkan spec signed area a = -0.5 * areaFb = +0.5 * areaNdc,
		// so areaNdc > 0 is CCW in framebuffer space.
		const float areaNdc = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
		if (std::fabs(areaNdc) < 1e-4f)
			return false;
		const bool isFront = (areaNdc > 0.0f) ? frontCCW : !frontCCW;
		if ((isFront && cullFront) || (!isFront && cullBack))
			continue; // culled triangle contributes nothing

		const float sign = (areaNdc > 0.0f) ? 1.0f : -1.0f;
		constexpr float kEps = 1e-5f;
		uint32_t m = 0;
		for (uint32_t c = 0; c < 4; ++c)
		{
			const float cx = kCorners[c][0];
			const float cy = kCorners[c][1];
			const float e0 = ((x[1] - x[0]) * (cy - y[0]) - (y[1] - y[0]) * (cx - x[0])) * sign;
			const float e1 = ((x[2] - x[1]) * (cy - y[1]) - (y[2] - y[1]) * (cx - x[1])) * sign;
			const float e2 = ((x[0] - x[2]) * (cy - y[2]) - (y[0] - y[2]) * (cx - x[2])) * sign;
			if (e0 >= -kEps && e1 >= -kEps && e2 >= -kEps)
				m |= (1u << c);
		}
		triMask[t] = m;
	}
	if (triMask[0] == 0xFu || triMask[1] == 0xFu)
		return true;
	if (triCount == 2 && (triMask[0] | triMask[1]) == 0xFu)
	{
		const uint32_t both = triMask[0] & triMask[1];
		// Two convex triangles sharing either opposite-corner diagonal {0,2} or {1,3}
		// have union containing conv(0,1,2) U conv(0,2,3) = [-1,1]^2.
		if ((both & 0x5u) == 0x5u || (both & 0xAu) == 0xAu)
			return true;
	}
	return false;
}
