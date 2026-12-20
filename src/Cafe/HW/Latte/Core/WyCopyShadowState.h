#pragma once
// OE383i: pure, host-testable shadow-render-pass state machine for the copy-break
// diagnostic (debug.andwellu.cpyshadow=1, default off).
//
// It models ONLY an analysis timeline. It never changes the real Vulkan command
// stream. The target operation (copy A) is kept pending while the shadow pass
// stays open; the pending copy is flushed in original order before any external
// operation that cannot be proven independent of its source/destination.
//
// State invariants when aligned/closed:
//   actualOpen == false && shadowOpen == false && pending == false
// Counters are split into:
//   - global counters (monotonic, for sanity checking / reconciliation)
//   - complete synchronized closure intervals (both timelines closed and aligned)
// Net saving is computed only from complete intervals.

#include <cstdint>
#include <cstring>

namespace WyCopyShadow
{
enum class Reason : uint8_t
{
	None = 0,
	Resource,
	Barrier,
	NormalEnd,
	FboSwitch,
	CopyOther,
	Clear,
	Query,
	Submit,
	Destroy,
	SecondA,
	Noop,
	Unknown,
	ForcedSplit,
	Count
};

// Three-state outcome of an access check while a copy is pending.
enum class Access : uint8_t
{
	Safe = 0,
	Conflict = 1,
	Unknown = 2
};

inline const char* ReasonName(Reason r)
{
	switch (r)
	{
	case Reason::Resource: return "res";
	case Reason::Barrier: return "bar";
	case Reason::NormalEnd: return "end";
	case Reason::FboSwitch: return "fbo";
	case Reason::CopyOther: return "copy";
	case Reason::Clear: return "clr";
	case Reason::Query: return "qry";
	case Reason::Submit: return "sub";
	case Reason::Destroy: return "del";
	case Reason::SecondA: return "a2";
	case Reason::Noop: return "noop";
	case Reason::Unknown: return "unk";
	case Reason::ForcedSplit: return "split";
	default: return "none";
	}
}

struct IntervalCounters
{
	uint64_t actualBegins = 0;
	uint64_t shadowBegins = 0;
	uint64_t aBreaks = 0;
};

struct Counters
{
	// global actual vs shadow pass accounting
	uint64_t actualBegins = 0;
	uint64_t actualEnds = 0;
	uint64_t shadowBegins = 0;
	uint64_t shadowOpens = 0;
	uint64_t shadowCloses = 0;

	// target A copy accounting
	uint64_t aBreaks = 0;
	uint64_t aQueued = 0;
	uint64_t aIssued = 0;
	uint64_t aFlushed = 0;
	uint64_t aCancelled = 0;
	uint64_t aNotDeferredSecondA = 0;
	uint64_t aNoShadow = 0;
	uint64_t aIssuedWithoutPending = 0;
	uint64_t aSkippedWithoutPending = 0;

	// pass request / reuse / conflict accounting
	uint64_t skippedReuseBegins = 0;
	uint64_t reopenedAfterFlush = 0;
	uint64_t noopCalls = 0;
	uint64_t noopReuseSkips = 0;
	uint64_t accessSafe = 0;
	uint64_t accessConflict = 0;
	uint64_t submits = 0;
	uint64_t destroys = 0;

	// diagnostics for invalid / uncovered events
	uint64_t protoError = 0;
	uint64_t unknown = 0;
	uint64_t invalidEvents = 0;
	uint64_t actualAbortedAtBoundary = 0;

	uint64_t flush[static_cast<size_t>(Reason::Count)]{};

	// finalized synchronized closure intervals only
	uint64_t completeIntervals = 0;
	uint64_t invalidIntervals = 0;
	uint64_t completeActualBegins = 0;
	uint64_t completeShadowBegins = 0;
	uint64_t completeABreaks = 0;
};

class State
{
public:
	bool actualOpen = false;
	bool shadowOpen = false;
	bool pending = false;
	bool intervalValid = true;
	// Set when a forced split opened a shadow pass while the actual pass was still open
	// (the hypothetical split happened before the actual reopen). The next actual begin
	// on the same key is the real counterpart of that shadow begin, not a skipped reuse.
	bool shadowBeginUnpaired = false;
	uint64_t actualKey = 0;
	uint64_t shadowKey = 0;
	uint64_t pendingSeq = 0;

	Counters c{};
	IntervalCounters cur{};

	State() { Reset(); }

	void Reset()
	{
		std::memset(static_cast<void*>(this), 0, sizeof(*this));
		intervalValid = true;
	}

	// Real render-pass begin was emitted.
	void BeginActualPass(uint64_t key)
	{
		if (actualOpen)
		{
			c.protoError++;
			Invalidate();
			return;
		}
		actualOpen = true;
		actualKey = key;
		c.actualBegins++;
		cur.actualBegins++;

		if (shadowOpen)
		{
			if (shadowKey == key)
			{
				if (shadowBeginUnpaired)
					shadowBeginUnpaired = false;
				else
					c.skippedReuseBegins++; // Hypothetical deferred copy keeps this pass open, so the real reopen is skipped.
			}
			else
			{
				if (pending)
					Flush(Reason::FboSwitch, false);
				if (shadowOpen)
					CloseShadow();
				OpenShadow(key);
			}
		}
		else
		{
			if (pending)
			{
				c.protoError++;
				Invalidate();
				pending = false;
			}
			OpenShadow(key);
		}
		TryFinalize();
	}

	// Real active pass ended for a non-copy (normal) reason.
	void EndActualPassNormal(Reason reason = Reason::NormalEnd)
	{
		if (!actualOpen)
		{
			c.protoError++;
			Invalidate();
			return;
		}
		actualOpen = false;
		c.actualEnds++;
		if (pending)
			Flush(reason, false);
		else if (shadowOpen)
			CloseShadow();
		TryFinalize();
	}

	// Real active pass ended because target copy A (or B, via alias) is about to be issued.
	void EndActualPassCopyA()
	{
		if (!actualOpen)
		{
			c.protoError++;
			Invalidate();
			return;
		}
		actualOpen = false;
		c.actualEnds++;
		c.aBreaks++;
		cur.aBreaks++;

		if (pending)
		{
			// Conservative: at most one pending. Flush the first in order and do not
			// compound a second deferral onto a re-opened shadow pass.
			Flush(Reason::SecondA, false);
			c.aNotDeferredSecondA++;
		}
		else if (shadowOpen && shadowKey == actualKey)
		{
			pending = true;
			pendingSeq++;
			c.aQueued++;
		}
		else
		{
			c.aNoShadow++;
			Invalidate();
		}
		TryFinalize();
	}

	// Same state transition for the independently modeled B copy.
	void EndActualPassCopyB() { EndActualPassCopyA(); }

	// The actual pass ended for a same-FBO forced split while the shadow pass for
	// this draw remains open (the hypothetical path still reuses/owns a shadow pass).
	// Only the actual timeline advances; shadow/pending stay untouched.
	void EndActualPassHiddenForShadowReuse()
	{
		if (!actualOpen)
		{
			c.protoError++;
			Invalidate();
			return;
		}
		actualOpen = false;
		c.actualEnds++;
		TryFinalize();
	}

	// Force a hypothetical split of the shadow pass before the current draw.
	// If pending copy exists it is flushed first. If reopenForActualOpen and the
	// actual pass is currently open, a fresh shadow pass begin is counted for the
	// same draw; otherwise the next actual begin will open the new shadow pass.
	void ForcedSplitAtDraw(Reason reason, bool reopenForActualOpen = true)
	{
		const bool l_flushed = pending;
		if (pending)
			Flush(reason, false);
		else if (shadowOpen)
			CloseShadow();
		if (reopenForActualOpen && actualOpen)
		{
			OpenShadow(actualKey);
			shadowBeginUnpaired = true;
			if (l_flushed)
				c.reopenedAfterFlush++;
		}
		TryFinalize();
	}

	// Record an event that could not be classified; the current closure interval
	// becomes undecidable even if we conservatively flush/close below.
	void MarkUnknown()
	{
		c.unknown++;
		Invalidate();
	}

	// Real active pass ended because a non-A outside-pass copy is about to be issued.
	void EndActualPassCopyOther()
	{
		if (!actualOpen)
		{
			c.protoError++;
			Invalidate();
			return;
		}
		actualOpen = false;
		c.actualEnds++;
		if (pending)
			Flush(Reason::CopyOther, false);
		else if (shadowOpen)
			CloseShadow();
		TryFinalize();
	}

	// A draw starts (or is checked for reuse) and some resource it samples/attaches
	// was compared against the pending copy. If conflict, the shadow pass must be
	// closed to replay the copy; when the real pass is still open, a new shadow pass
	// begin is counted because the hypothetical draw needs a fresh pass.
	void DrawAccess(bool conflict) { DrawAccess(conflict ? Access::Conflict : Access::Safe); }

	void DrawAccess(Access access)
	{
		if (!pending)
			return;
		if (access == Access::Safe)
		{
			c.accessSafe++;
			return;
		}
		if (access == Access::Unknown)
		{
			c.unknown++;
			Invalidate();
			Flush(Reason::Unknown, actualOpen);
			TryFinalize();
			return;
		}
		c.accessConflict++;
		Flush(Reason::Resource, actualOpen);
		TryFinalize();
	}

	// External operation (barrier, readback/upload/destroy/alias touch...).
	// willContinue: if the real pass is open, the operation can be followed by more
	// draws in the same real pass (so a new shadow pass begin is counted on flush).
	void ExternalAccess(bool conflict, bool willContinue, Reason reason)
	{
		ExternalAccess(conflict ? Access::Conflict : Access::Safe, willContinue, reason);
	}

	void ExternalAccess(Access access, bool willContinue, Reason reason)
	{
		if (!pending)
			return;
		if (access == Access::Safe)
		{
			c.accessSafe++;
			return;
		}
		if (access == Access::Unknown)
		{
			c.unknown++;
			Invalidate();
			Flush(Reason::Unknown, actualOpen && willContinue);
			TryFinalize();
			return;
		}
		c.accessConflict++;
		Flush(reason, actualOpen && willContinue);
		TryFinalize();
	}

	// draw_endRenderPass() was a no-op because the real pass was already closed.
	// sameRequest: this no-op came from draw_setRenderPass() targeting the exact FBO
	// whose shadow pass is still open. The hypothetical path would reuse that pass.
	void NoopPassEnd(bool sameRequest)
	{
		c.noopCalls++;
		if (!shadowOpen)
			return;
		if (sameRequest)
		{
			c.noopReuseSkips++;
			return;
		}
		if (pending)
			Flush(Reason::Noop, false);
		else
			CloseShadow();
		TryFinalize();
	}

	void SubmitOrCmdBoundary()
	{
		c.submits++;
		if (pending)
			Flush(Reason::Submit, false);
		else if (shadowOpen)
			CloseShadow();
		if (actualOpen)
		{
			// Submission must never happen inside a pass; if it does, abandon the interval.
			c.actualAbortedAtBoundary++;
			actualOpen = false;
			Invalidate();
		}
		TryFinalize();
	}

	void DestroyBoundary()
	{
		c.destroys++;
		if (pending)
			Flush(Reason::Destroy, false);
		else if (shadowOpen)
			CloseShadow();
		if (actualOpen)
		{
			c.actualAbortedAtBoundary++;
			actualOpen = false;
			Invalidate();
		}
		TryFinalize();
	}

	// The real copy A was actually emitted after its break.
	void DeferredIssued()
	{
		if (pending)
			c.aIssued++;
		else
			c.aIssuedWithoutPending++;
	}

	// The real call broke the pass but returned before emitting a copy (e.g. format
	// mismatch). Cancel the pending model conservatively without claiming savings.
	void DeferredSkipped()
	{
		if (pending)
		{
			pending = false;
			if (shadowOpen)
				CloseShadow();
			c.aCancelled++;
		}
		else
		{
			c.aSkippedWithoutPending++;
		}
		TryFinalize();
	}

	bool IsAligned() const
	{
		return !actualOpen && !shadowOpen && !pending;
	}

	uint64_t CompleteNetSaving() const
	{
		return c.completeActualBegins >= c.completeShadowBegins ? c.completeActualBegins - c.completeShadowBegins : 0;
	}

	int64_t CompleteNetSavingSigned() const
	{
		return static_cast<int64_t>(c.completeActualBegins) - static_cast<int64_t>(c.completeShadowBegins);
	}

private:
	void OpenShadow(uint64_t key)
	{
		if (shadowOpen)
		{
			shadowKey = key;
			return;
		}
		shadowOpen = true;
		shadowKey = key;
		c.shadowBegins++;
		c.shadowOpens++;
		cur.shadowBegins++;
	}

	void CloseShadow()
	{
		if (!shadowOpen)
			return;
		shadowOpen = false;
		shadowBeginUnpaired = false;
		c.shadowCloses++;
	}

	void Flush(Reason reason, bool reopenIfRealOpen)
	{
		if (!pending)
			return;
		if (shadowOpen)
			CloseShadow();
		pending = false;
		c.aFlushed++;
		c.flush[static_cast<size_t>(reason)]++;
		if (reopenIfRealOpen && actualOpen)
		{
			OpenShadow(actualKey);
			c.reopenedAfterFlush++;
		}
	}

	void Invalidate()
	{
		if (intervalValid)
			c.invalidEvents++;
		intervalValid = false;
	}

	void TryFinalize()
	{
		if (!IsAligned())
			return;
		if (cur.actualBegins == 0 && cur.shadowBegins == 0 && cur.aBreaks == 0)
			return;
		if (intervalValid)
		{
			c.completeIntervals++;
			c.completeActualBegins += cur.actualBegins;
			c.completeShadowBegins += cur.shadowBegins;
			c.completeABreaks += cur.aBreaks;
		}
		else
		{
			c.invalidIntervals++;
		}
		cur = IntervalCounters{};
		intervalValid = true;
	}
};
} // namespace WyCopyShadow