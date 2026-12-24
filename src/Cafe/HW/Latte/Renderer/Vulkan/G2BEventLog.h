#pragma once
// G-2B M1-CAPTURE R1: default-off, read-only, portable Vulkan event recorder.
// Rules (v0.5): never issues/changes Vulkan commands, waits, fences or submissions.
// Only formats diagnostic text into a bounded in-memory ring buffer; dump is triggered
// by debug.andwellu.g2b_eventdump=1 (0->1 edge) to files/g2b_events.txt.
// No vendor-specific queries and no game-id checks.

#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <vector>
#include <unordered_map>
#include <chrono>
#include <algorithm>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include "config/ActiveSettings.h"

namespace G2B
{
	static constexpr uint32_t kRingCap = 24576;
	static constexpr uint32_t kLineMax = 768;
	static constexpr uint32_t kMaxSamples = 24;

	enum DsClass : uint8_t
	{
		DS_UNKNOWN = 0,
		DS_VOLATILE = 1,
		DS_FROZEN = 2,
		DS_IMMUTABLE = 3,
		DS_NONE = 4,
	};

	struct DsRec
	{
		uint64_t allocSeq{};
		uint64_t freeSeq{};
		uint64_t updates{};
		uint64_t copies{};
		uint32_t shaderType{};
		bool freed{};
	};

	struct State
	{
		std::mutex mu;
		char (*ring)[kLineMax]{};
		uint32_t head{};
		uint32_t count{};
		uint64_t dropped{};
		uint64_t seq{};
		uint32_t frame{ 0xFFFFFFFFu };
		bool overflow{};
		bool missing{};
		bool dumpedThisEdge{};
		uint64_t submitSeq{};
		char submitTag[32]{};
		// active pass
		uint32_t passOpen{};
		uint64_t passRp{};
		uint64_t passFb{};
		uint32_t passDraws{};
		// per-frame freeze-class accounting (observed evidence only)
		uint32_t fDraws{};
		uint32_t fPasses{};
		uint32_t fDsUnknown{};
		uint32_t fDsVolatile{};
		uint32_t fDsFrozen{};
		uint32_t fDsImmutable{};
		uint32_t fBufUnknown{};
		uint32_t fBufVolatile{};
		uint32_t fBufFrozen{};
		uint32_t fBufImmutable{};
		uint32_t fIncompleteDraws{};
		std::unordered_map<uint64_t, DsRec> ds;
	};

	inline State& S()
	{
		static State* s = new State();
		return *s;
	}

	inline bool Enabled()
	{
#ifdef __ANDROID__
		static const bool s_enabled = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.g2b_eventlog", p) > 0 && p[0] == '1';
		}();
		return s_enabled;
#else
		static const bool s_enabled = []() {
			const char* e = std::getenv("ANDWELLU_G2B_EVENTLOG");
			return e && e[0] == '1';
		}();
		return s_enabled;
#endif
	}

	inline void EnsureRing(State& s)
	{
		if (!s.ring)
			s.ring = new char[kRingCap][kLineMax]();
	}

	inline uint64_t CpuTickNs()
	{
		using namespace std::chrono;
		return (uint64_t)duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
	}

	inline void EmitLocked(State& s, const char* tag, const char* body)
	{
		EnsureRing(s);
		const uint64_t sq = ++s.seq;
		const uint64_t tick = CpuTickNs();
		char* dst = s.ring[s.head];
		int n = std::snprintf(dst, kLineMax, "seq=%llu f=%u t=%llu %s %s",
			(unsigned long long)sq, s.frame, (unsigned long long)tick, tag, body ? body : "");
		if (n < 0 || n >= (int)kLineMax)
			s.missing = true; // truncated line => missing fields, marks dump INCOMPLETE
		s.head = (s.head + 1) % kRingCap;
		if (s.count < kRingCap)
			s.count++;
		else
		{
			s.dropped++;
			s.overflow = true;
		}
	}

	inline void Event(const char* tag, const char* fmt, ...)
	{
		if (!Enabled())
			return;
		char body[kLineMax];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(body, sizeof(body), fmt, ap);
		va_end(ap);
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		EmitLocked(s, tag, body);
	}

	inline void DumpLocked(State& s)
	{
		std::string path = ActiveSettings::GetUserDataPath("g2b_events.txt").string();
		FILE* f = std::fopen(path.c_str(), "wb");
		if (!f)
			return;
		const bool incomplete = s.overflow || s.missing;
		std::fprintf(f, "G2B_EVENTLOG v1 retained=%u dropped=%llu overflow=%u missingFields=%u incomplete=%u %s\n",
			s.count, (unsigned long long)s.dropped, s.overflow ? 1u : 0u, s.missing ? 1u : 0u,
			incomplete ? 1u : 0u, incomplete ? "INCOMPLETE" : "COMPLETE");
		std::fprintf(f, "# evidence note: freeze classifications are OBSERVED_EVIDENCE_ONLY, not future-safety proof and not an upper bound; known_satisfied/total is a count of observed evidence, not coverage upper bound\n");
		const uint32_t start = (s.count < kRingCap) ? 0u : s.head;
		for (uint32_t i = 0; i < s.count; ++i)
		{
			const char* line = s.ring[(start + i) % kRingCap];
			if (incomplete)
				std::fprintf(f, "INCOMPLETE %s\n", line);
			else
				std::fprintf(f, "%s\n", line);
		}
		std::fclose(f);
		// keep the ring for subsequent inspection; reset only the overflow window so a later edge gets a fresh window
		s.head = 0;
		s.count = 0;
		s.dropped = 0;
		s.overflow = false;
		s.missing = false;
	}

	inline void CheckDumpLocked(State& s)
	{
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		const bool trig = __system_property_get("debug.andwellu.g2b_eventdump", p) > 0 && p[0] == '1';
		if (trig && !s.dumpedThisEdge)
		{
			s.dumpedThisEdge = true;
			DumpLocked(s);
		}
		else if (!trig)
			s.dumpedThisEdge = false;
#endif
	}

	inline void SetFrame(uint32_t frame)
	{
		if (!Enabled())
			return;
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		if (frame == s.frame)
		{
			CheckDumpLocked(s);
			return;
		}
		if (s.frame != 0xFFFFFFFFu)
		{
			char body[512];
			const uint32_t totalDs = s.fDsUnknown + s.fDsVolatile + s.fDsFrozen + s.fDsImmutable;
			const uint32_t totalBuf = s.fBufUnknown + s.fBufVolatile + s.fBufFrozen + s.fBufImmutable;
			std::snprintf(body, sizeof(body),
				"draws=%u passes=%u ds_total=%u ds_frozen=%u ds_immutable=%u ds_volatile=%u ds_unknown=%u buf_total=%u buf_frozen=%u buf_immutable=%u buf_volatile=%u buf_unknown=%u known_satisfied=%u unknown=%u incompleteDraws=%u evidence=OBSERVED_ONLY",
				s.fDraws, s.fPasses, totalDs, s.fDsFrozen, s.fDsImmutable, s.fDsVolatile, s.fDsUnknown,
				totalBuf, s.fBufFrozen, s.fBufImmutable, s.fBufVolatile, s.fBufUnknown,
				s.fDsFrozen + s.fDsImmutable + s.fBufFrozen + s.fBufImmutable,
				s.fDsUnknown + s.fBufUnknown + s.fDsVolatile + s.fBufVolatile, s.fIncompleteDraws);
			EmitLocked(s, "FRAME_SUMMARY", body);
		}
		s.frame = frame;
		s.fDraws = s.fPasses = 0;
		s.fDsUnknown = s.fDsVolatile = s.fDsFrozen = s.fDsImmutable = 0;
		s.fBufUnknown = s.fBufVolatile = s.fBufFrozen = s.fBufImmutable = 0;
		s.fIncompleteDraws = 0;
		char body[128];
		std::snprintf(body, sizeof(body), "frame=%u", frame);
		EmitLocked(s, "FRAME_BEGIN", body);
		CheckDumpLocked(s);
	}

	inline void MaybeDump()
	{
		if (!Enabled())
			return;
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		CheckDumpLocked(s);
	}

	// ---------- resource lifecycle ----------
	inline void ImageCreate(uint64_t img, uint32_t dim, uint32_t gx2fmt, uint32_t vkfmt, uint32_t w, uint32_t h, uint32_t d,
		uint32_t mips, uint32_t layers, uint32_t samples, uint32_t tiling, uint32_t usage, uint32_t flags,
		uint32_t isDepth, uint32_t compressed, uint32_t phys, uint32_t pitch)
	{
		if (!Enabled()) return;
		Event("RES_LIFECYCLE", "op=image_create img=%llu dim=%u gx2fmt=0x%x vkfmt=%u w=%u h=%u d=%u mips=%u layers=%u samples=%u tiling=%u usage=0x%x flags=0x%x depth=%u compressed=%u phys=0x%x pitch=%u",
			(unsigned long long)img, dim, gx2fmt, vkfmt, w, h, d, mips, layers, samples, tiling, usage, flags, isDepth, compressed, phys, pitch);
	}

	inline void ImageDestroy(uint64_t img)
	{
		if (!Enabled()) return;
		Event("RES_LIFECYCLE", "op=image_destroy img=%llu", (unsigned long long)img);
	}

	inline void ViewCreate(uint64_t view, uint64_t img, uint32_t viewType, uint32_t fmt, uint32_t aspect,
		uint32_t baseMip, uint32_t levelCount, uint32_t baseLayer, uint32_t layerCount)
	{
		if (!Enabled()) return;
		Event("RES_LIFECYCLE", "op=view_create view=%llu img=%llu viewType=%u fmt=%u aspect=0x%x baseMip=%u levels=%u baseLayer=%u layers=%u",
			(unsigned long long)view, (unsigned long long)img, viewType, fmt, aspect, baseMip, levelCount, baseLayer, layerCount);
	}

	inline void ViewDestroy(uint64_t view)
	{
		if (!Enabled()) return;
		Event("RES_LIFECYCLE", "op=view_destroy view=%llu", (unsigned long long)view);
	}

	inline void RpCreate(uint64_t rp, uint32_t clearMask, uint32_t nColor, uint32_t hasDepth, uint32_t hasStencil,
		const uint64_t* colorViews, const uint32_t* colorFmts, uint64_t depthView, uint32_t depthFmt)
	{
		if (!Enabled()) return;
		char body[kLineMax];
		int n = std::snprintf(body, sizeof(body), "op=rp_create rp=%llu clearMask=0x%x nColor=%u hasDepth=%u hasStencil=%u color=[",
			(unsigned long long)rp, clearMask, nColor, hasDepth, hasStencil);
		for (uint32_t i = 0; i < nColor && i < 8 && n > 0 && n < (int)sizeof(body) - 96; ++i)
			n += std::snprintf(body + n, sizeof(body) - n, "%s%llu:fmt%u%s", i ? "," : "", (unsigned long long)colorViews[i], colorFmts[i], (clearMask & (1u << i)) ? ":CLEAR" : ":LOAD");
		if (hasDepth && n > 0 && n < (int)sizeof(body) - 96)
			n += std::snprintf(body + n, sizeof(body) - n, "] depth=%llu:fmt%u:%s", (unsigned long long)depthView, depthFmt,
				(clearMask & (1u << 8)) ? "CLEAR" : "LOAD");
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		EmitLocked(s, "RES_LIFECYCLE", body);
	}

	inline void FbCreate(uint64_t fb, uint64_t rp, uint32_t w, uint32_t h, uint32_t attCount, const uint64_t* attViews)
	{
		if (!Enabled()) return;
		char body[kLineMax];
		int n = std::snprintf(body, sizeof(body), "op=fb_create fb=%llu rp=%llu w=%u h=%u views=[", (unsigned long long)fb, (unsigned long long)rp, w, h);
		for (uint32_t i = 0; i < attCount && i < 9 && n > 0 && n < (int)sizeof(body) - 96; ++i)
			n += std::snprintf(body + n, sizeof(body) - n, "%s%llu", i ? "," : "", (unsigned long long)attViews[i]);
		if (n > 0 && n < (int)sizeof(body) - 4)
			std::snprintf(body + n, sizeof(body) - n, "]");
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		EmitLocked(s, "RES_LIFECYCLE", body);
	}

	inline void RpDestroy(uint64_t rp)
	{
		if (!Enabled()) return;
		Event("RES_LIFECYCLE", "op=rp_destroy rp=%llu", (unsigned long long)rp);
	}

	inline void FbDestroy(uint64_t fb)
	{
		if (!Enabled()) return;
		Event("RES_LIFECYCLE", "op=fb_destroy fb=%llu", (unsigned long long)fb);
	}

	// ---------- descriptor lifecycle ----------
	inline void DsAlloc(uint64_t ds, uint32_t shaderType)
	{
		if (!Enabled()) return;
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		DsRec& r = s.ds[ds];
		r = DsRec{};
		r.allocSeq = s.seq + 1;
		r.shaderType = shaderType;
		char body[192];
		std::snprintf(body, sizeof(body), "op=alloc ds=%llu shader=%u", (unsigned long long)ds, shaderType);
		EmitLocked(s, "DESC_LIFECYCLE", body);
	}

	inline void DsUpdate(uint64_t ds, uint32_t writes, uint32_t copies)
	{
		if (!Enabled()) return;
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		DsRec& r = s.ds[ds];
		if (r.allocSeq == 0) r.allocSeq = s.seq + 1;
		r.updates++;
		r.copies += copies;
		char body[224];
		std::snprintf(body, sizeof(body), "op=update ds=%llu writes=%u copies=%u totalUpdates=%llu",
			(unsigned long long)ds, writes, copies, (unsigned long long)r.updates);
		EmitLocked(s, "DESC_LIFECYCLE", body);
	}

	inline void DsResetPool(uint64_t pool, uint32_t sets)
	{
		if (!Enabled()) return;
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		char body[192];
		std::snprintf(body, sizeof(body), "op=pool_reset pool=%llu sets=%u", (unsigned long long)pool, sets);
		EmitLocked(s, "DESC_LIFECYCLE", body);
	}

	inline void DsFree(uint64_t ds, uint32_t count)
	{
		if (!Enabled()) return;
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		DsRec& r = s.ds[ds];
		r.freed = true;
		r.freeSeq = s.seq + 1;
		char body[192];
		std::snprintf(body, sizeof(body), "op=free ds=%llu count=%u", (unsigned long long)ds, count);
		EmitLocked(s, "DESC_LIFECYCLE", body);
	}

	inline void DsPoolDestroy(uint64_t pool)
	{
		if (!Enabled()) return;
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		for (auto& it : s.ds)
			it.second.freed = true;
		char body[160];
		std::snprintf(body, sizeof(body), "op=pool_destroy pool=%llu (all sets implicitly freed; lifecycle coverage incomplete thereafter)", (unsigned long long)pool);
		EmitLocked(s, "DESC_LIFECYCLE", body);
	}

	inline DsClass ClassifyDs(uint64_t ds)
	{
		if (!ds) return DS_NONE;
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		auto it = s.ds.find(ds);
		if (it == s.ds.end())
			return DS_UNKNOWN;
		// v0.5 evidence rules: finite observation of no updates is NOT proof of frozen-until-consume-fence.
		// No immutable-version copy is created by R1, so FROZEN/IMMUTABLE are never claimed.
		if (it->second.updates > 0)
			return DS_VOLATILE;
		return DS_UNKNOWN;
	}

	inline const char* DsClassName(DsClass c)
	{
		switch (c)
		{
		case DS_VOLATILE: return "VOLATILE";
		case DS_FROZEN: return "FROZEN_UNTIL_CONSUME_FENCE";
		case DS_IMMUTABLE: return "IMMUTABLE_VERSION";
		case DS_NONE: return "NONE";
		default: return "UNKNOWN";
		}
	}

	// ---------- pass / draw ----------
	struct Att
	{
		uint64_t view{};
		uint64_t img{};
		uint32_t fmt{};
		uint32_t loadOp{};
		uint32_t storeOp{};
		uint32_t layout{};
		uint32_t finalLayout{};
	};

	inline const char* LoadOpName(uint32_t op)
	{
		switch (op)
		{
		case 0: return "LOAD";
		case 1: return "CLEAR";
		case 2: return "DONT_CARE";
		default: return "OP";
		}
	}

	inline const char* StoreOpName(uint32_t op)
	{
		switch (op)
		{
		case 0: return "STORE";
		case 1: return "DONT_CARE";
		default: return "OP";
		}
	}

	inline void RpBegin(uint32_t frame, uint64_t cmdId, uint32_t cmdBufIdx, uint64_t rp, uint64_t fb, uint32_t w, uint32_t h,
		const char* mode, uint32_t clearMask, uint32_t nColor, const Att* color, const Att* depth)
	{
		if (!Enabled()) return;
		SetFrame(frame);
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		char body[kLineMax];
		std::snprintf(body, sizeof(body), "cmd=%llu cb=%u rp=%llu fb=%llu w=%u h=%u mode=%s clearMask=0x%x nColor=%u depth=%u",
			(unsigned long long)cmdId, cmdBufIdx, (unsigned long long)rp, (unsigned long long)fb, w, h, mode, clearMask, nColor, depth ? 1u : 0u);
		EmitLocked(s, "RP_BEGIN", body);
		for (uint32_t i = 0; i < nColor && i < 8; ++i)
		{
			const Att& a = color[i];
			if (!a.view && !a.img) continue;
			std::snprintf(body, sizeof(body), "rp=%llu kind=color idx=%u view=%llu img=%llu fmt=%u load=%s store=%s initLayout=%u finalLayout=%u",
				(unsigned long long)rp, i, (unsigned long long)a.view, (unsigned long long)a.img, a.fmt,
				LoadOpName(a.loadOp), StoreOpName(a.storeOp), a.layout, a.finalLayout);
			EmitLocked(s, "RP_ATT", body);
		}
		if (depth && (depth->view || depth->img))
		{
			std::snprintf(body, sizeof(body), "rp=%llu kind=depth idx=8 view=%llu img=%llu fmt=%u load=%s store=%s initLayout=%u finalLayout=%u",
				(unsigned long long)rp, (unsigned long long)depth->view, (unsigned long long)depth->img, depth->fmt,
				LoadOpName(depth->loadOp), StoreOpName(depth->storeOp), depth->layout, depth->finalLayout);
			EmitLocked(s, "RP_ATT", body);
		}
		s.passOpen = 1;
		s.passRp = rp;
		s.passFb = fb;
		s.passDraws = 0;
		s.fPasses++;
	}

	inline void RpEnd(uint32_t frame, uint8_t reason, uint64_t cmdId)
	{
		if (!Enabled()) return;
		SetFrame(frame);
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		if (!s.passOpen)
		{
			char body[160];
			std::snprintf(body, sizeof(body), "rp=0 fb=0 reason=%u draws=0 noop=1", (uint32_t)reason);
			EmitLocked(s, "RP_END", body);
			return;
		}
		char body[256];
		std::snprintf(body, sizeof(body), "rp=%llu fb=%llu reason=%u draws=%u cmd=%llu",
			(unsigned long long)s.passRp, (unsigned long long)s.passFb, (uint32_t)reason, s.passDraws, (unsigned long long)cmdId);
		EmitLocked(s, "RP_END", body);
		s.passOpen = 0;
	}

	struct DrawInfo
	{
		uint32_t frame{};
		uint64_t cmdId{};
		uint32_t cmdBufIdx{};
		uint64_t rp{};
		uint64_t fb{};
		uint32_t indexed{};
		uint32_t count{};
		uint32_t indexCount{};
		uint32_t instanceCount{};
		int32_t firstIndex{};
		int32_t baseVertex{};
		uint32_t prim{};
		uint64_t vsHash{};
		uint64_t psHash{};
		uint64_t pipeHash{};
		uint32_t depthTest{};
		uint32_t depthWrite{};
		uint32_t depthCmp{};
		uint32_t stencilTest{};
		uint32_t stencilWrite{};
		uint32_t colorWriteMask{};
		uint32_t blendMask{};
		float vpX{}, vpY{}, vpW{}, vpH{};
		int32_t scX{}, scY{};
		uint32_t scW{}, scH{};
		uint64_t dsV{}, dsP{}, dsG{};
		DsClass dsVCls{ DS_NONE }, dsPCls{ DS_NONE }, dsGCls{ DS_NONE };
		uint32_t vbN{};
		uint64_t vbBuf[4]{};
		uint32_t vbOff[4]{};
		uint64_t ibBuf{};
		uint32_t ibOff{};
		uint32_t sampleN{};
		uint64_t sampleView[kMaxSamples]{};
		uint64_t sampleImg[kMaxSamples]{};
		uint32_t sampleBinding[kMaxSamples]{};
		uint32_t pushConstMarker{}; // 1 = push constant/dynamic state calls were issued in this draw setup
		uint32_t incompleteResourceState{};
		uint32_t nColor{};
		Att color[8]{};
		Att depth{};
	};

	inline void Draw(const DrawInfo& d)
	{
		if (!Enabled()) return;
		SetFrame(d.frame);
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		char body[kLineMax];
		// STATE marker: ordering of bind/descriptor/push/dynamic state before this draw
		int n = std::snprintf(body, sizeof(body), "cmd=%llu cb=%u dsV=%llu:%s dsP=%llu:%s dsG=%llu:%s vbN=%u ib=%llu:off%u push=%u vp=%.1f,%.1f,%.1f,%.1f sc=%d,%d,%u,%u",
			(unsigned long long)d.cmdId, d.cmdBufIdx,
			(unsigned long long)d.dsV, DsClassName(d.dsVCls),
			(unsigned long long)d.dsP, DsClassName(d.dsPCls),
			(unsigned long long)d.dsG, DsClassName(d.dsGCls),
			d.vbN, (unsigned long long)d.ibBuf, d.ibOff, d.pushConstMarker,
			d.vpX, d.vpY, d.vpW, d.vpH, d.scX, d.scY, d.scW, d.scH);
		for (uint32_t i = 0; i < d.vbN && i < 4 && n > 0 && n < (int)sizeof(body) - 80; ++i)
			n += std::snprintf(body + n, sizeof(body) - n, " vb%u=%llu:off%u", i, (unsigned long long)d.vbBuf[i], d.vbOff[i]);
		EmitLocked(s, "STATE", body);

		// SAMPLE lines: explicit ViewId/ImageId + binding for sampled textures (offline DAG)
		for (uint32_t i = 0; i < d.sampleN && i < kMaxSamples; ++i)
		{
			if (!d.sampleView[i] && !d.sampleImg[i]) continue;
			std::snprintf(body, sizeof(body), "cmd=%llu binding=%u view=%llu img=%llu use=SAMPLE",
				(unsigned long long)d.cmdId, d.sampleBinding[i], (unsigned long long)d.sampleView[i], (unsigned long long)d.sampleImg[i]);
			EmitLocked(s, "SAMPLE", body);
		}

		// DRAW summary: pipeline state + pipeline hash + RT attachments + resource read/write set summary
		n = std::snprintf(body, sizeof(body), "cmd=%llu cb=%u rp=%llu fb=%llu indexed=%u count=%u icount=%u inst=%u first=%d baseV=%d prim=%u vs=%016llx ps=%016llx pipe=%016llx depthTest=%u depthWrite=%u depthCmp=%u stencilTest=%u stencilWrite=%u colorMask=0x%x blendMask=0x%x",
			(unsigned long long)d.cmdId, d.cmdBufIdx, (unsigned long long)d.rp, (unsigned long long)d.fb,
			d.indexed, d.count, d.indexCount, d.instanceCount, d.firstIndex, d.baseVertex, d.prim,
			(unsigned long long)d.vsHash, (unsigned long long)d.psHash, (unsigned long long)d.pipeHash,
			d.depthTest, d.depthWrite, d.depthCmp, d.stencilTest, d.stencilWrite, d.colorWriteMask, d.blendMask);
		EmitLocked(s, "DRAW", body);

		// RES_ACCESS lines: render target write set and sampled read set (resource IDs / buffer intervals)
		for (uint32_t i = 0; i < d.nColor && i < 8; ++i)
		{
			const Att& a = d.color[i];
			if (!a.view && !a.img) continue;
			std::snprintf(body, sizeof(body), "cmd=%llu role=RT_WRITE kind=color idx=%u view=%llu img=%llu fmt=%u",
				(unsigned long long)d.cmdId, i, (unsigned long long)a.view, (unsigned long long)a.img, a.fmt);
			EmitLocked(s, "RES_ACCESS", body);
		}
		if (d.depth.view || d.depth.img)
		{
			std::snprintf(body, sizeof(body), "cmd=%llu role=RT_WRITE kind=depth idx=8 view=%llu img=%llu fmt=%u",
				(unsigned long long)d.cmdId, (unsigned long long)d.depth.view, (unsigned long long)d.depth.img, d.depth.fmt);
			EmitLocked(s, "RES_ACCESS", body);
		}
		for (uint32_t i = 0; i < d.vbN && i < 4; ++i)
		{
			std::snprintf(body, sizeof(body), "cmd=%llu role=READ kind=vertex_buffer idx=%u buf=%llu range=[%u,+INF)",
				(unsigned long long)d.cmdId, i, (unsigned long long)d.vbBuf[i], d.vbOff[i]);
			EmitLocked(s, "RES_ACCESS", body);
		}
		if (d.ibBuf)
		{
			std::snprintf(body, sizeof(body), "cmd=%llu role=READ kind=index_buffer buf=%llu range=[%u,+INF)",
				(unsigned long long)d.cmdId, (unsigned long long)d.ibBuf, d.ibOff);
			EmitLocked(s, "RES_ACCESS", body);
		}
		// freeze classification per draw (only observed evidence; UNKNOWN/VOLATILE never count as satisfied)
		const DsClass cls[3] = { d.dsVCls, d.dsPCls, d.dsGCls };
		for (int i = 0; i < 3; ++i)
		{
			if (cls[i] == DS_FROZEN) s.fDsFrozen++;
			else if (cls[i] == DS_IMMUTABLE) s.fDsImmutable++;
			else if (cls[i] == DS_VOLATILE) s.fDsVolatile++;
			else if (cls[i] != DS_NONE) s.fDsUnknown++;
		}
		// buffers: R1 does not create immutable copies nor track alias writes; conservative UNKNOWN/VOLATILE
		const uint32_t bufN = d.vbN + (d.ibBuf ? 1u : 0u);
		s.fBufUnknown += bufN; // no alias-write observation => UNKNOWN per v0.5 rule
		s.fDraws++;
		if (s.passOpen) s.passDraws++;
		if (d.incompleteResourceState) s.fIncompleteDraws++;
	}

	// ---------- copy / clear / barrier ----------
	inline void Copy(uint64_t srcImg, uint64_t dstImg, uint32_t srcFmt, uint32_t dstFmt,
		int32_t srcW, int32_t srcH, int32_t dstW, int32_t dstH,
		int32_t sx, int32_t sy, int32_t dx, int32_t dy, int32_t w, int32_t h,
		uint32_t srcMip, uint32_t dstMip, uint32_t srcLayer, uint32_t dstLayer, const char* tag)
	{
		if (!Enabled()) return;
		Event("COPY", "src=%llu dst=%llu srcFmt=%u dstFmt=%u srcExt=%dx%d dstExt=%dx%d xy=%d,%d->%d,%d wh=%dx%d mip=%u->%u layer=%u->%u tag=%s",
			(unsigned long long)srcImg, (unsigned long long)dstImg, srcFmt, dstFmt, srcW, srcH, dstW, dstH,
			sx, sy, dx, dy, w, h, srcMip, dstMip, srcLayer, dstLayer, tag ? tag : "unknown");
	}

	inline void Clear(uint64_t img, uint64_t view, uint32_t aspect, int32_t x, int32_t y, int32_t w, int32_t h,
		uint32_t baseMip, uint32_t mipCount, uint32_t baseLayer, uint32_t layerCount, const char* tag, uint32_t inPass)
	{
		if (!Enabled()) return;
		Event("CLEAR", "img=%llu view=%llu aspect=0x%x rect=%d,%d,%dx%d mip=%u+%u layer=%u+%u inPass=%u tag=%s",
			(unsigned long long)img, (unsigned long long)view, aspect, x, y, w, h, baseMip, mipCount, baseLayer, layerCount, inPass, tag ? tag : "unknown");
	}

	inline void Barrier(uint64_t img, uint64_t buf, uint32_t isBuffer, uint32_t oldLayout, uint32_t newLayout,
		uint32_t srcStage, uint32_t dstStage, uint32_t aspect, uint32_t baseMip, uint32_t levelCount,
		uint32_t baseLayer, uint32_t layerCount, const char* tag)
	{
		if (!Enabled()) return;
		Event("BARRIER", "%s=%llu oldLayout=%u newLayout=%u srcStage=0x%x dstStage=0x%x aspect=0x%x mip=%u+%u layer=%u+%u tag=%s",
			isBuffer ? "buf" : "img", (unsigned long long)(isBuffer ? buf : img), oldLayout, newLayout,
			srcStage, dstStage, aspect, baseMip, levelCount, baseLayer, layerCount, tag ? tag : "generic");
	}

	// ---------- submit / present / readback ----------
	inline void SetSubmitTag(const char* tag)
	{
		if (!Enabled()) return;
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		std::snprintf(s.submitTag, sizeof(s.submitTag), "%s", tag ? tag : "other");
	}

	inline void Submit(uint32_t frame, uint64_t cmdId, uint32_t cmdBufIdx, uint64_t signalSem, uint64_t waitSem, uint64_t fence)
	{
		if (!Enabled()) return;
		SetFrame(frame);
		State& s = S();
		std::lock_guard<std::mutex> lk(s.mu);
		const uint64_t n = ++s.submitSeq;
		char body[320];
		std::snprintf(body, sizeof(body), "submitSeq=%llu cmd=%llu cb=%u signalSem=%llu waitSem=%llu fence=%llu tag=%s crossSubmitDependency=%u",
			(unsigned long long)n, (unsigned long long)cmdId, cmdBufIdx, (unsigned long long)signalSem, (unsigned long long)waitSem,
			(unsigned long long)fence, s.submitTag[0] ? s.submitTag : "other", waitSem ? 1u : 0u);
		EmitLocked(s, "SUBMIT", body);
		s.submitTag[0] = 0;
	}

	inline void Present(uint32_t frame, uint64_t swapchain, uint32_t imageIndex, uint64_t presentId, int32_t result)
	{
		if (!Enabled()) return;
		SetFrame(frame);
		Event("PRESENT", "swapchain=%llu imageIndex=%u presentId=%llu result=%d tag=present",
			(unsigned long long)swapchain, imageIndex, (unsigned long long)presentId, result);
	}

	inline void Readback(uint32_t frame, uint64_t cmdId, uint64_t img, uint64_t view, uint32_t w, uint32_t h, uint32_t fmt, uint32_t off)
	{
		if (!Enabled()) return;
		SetFrame(frame);
		Event("READBACK", "cmd=%llu img=%llu view=%llu w=%u h=%u fmt=%u bufferOffset=%u tag=readback",
			(unsigned long long)cmdId, (unsigned long long)img, (unsigned long long)view, w, h, fmt, off);
	}

	// ---------- direct command markers ----------
	inline void DirectCmd(uint64_t cmdId, uint32_t cmdBufIdx, const char* type, const char* detail)
	{
		if (!Enabled()) return;
		Event("DIRECT_CMD", "cmd=%llu cb=%u type=%s %s", (unsigned long long)cmdId, cmdBufIdx, type ? type : "unknown", detail ? detail : "");
	}

	inline void Alias(uint32_t phys, uint32_t size, uint64_t img, const char* tag)
	{
		if (!Enabled()) return;
		Event("ALIAS", "phys=0x%x size=%u img=%llu tag=%s", phys, size, (unsigned long long)img, tag ? tag : "image");
	}
}