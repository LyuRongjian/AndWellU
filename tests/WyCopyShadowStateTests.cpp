#include <cassert>
#include <cstdint>
#include <cstdio>
#include "Cafe/HW/Latte/Core/WyCopyShadowState.h"

using namespace WyCopyShadow;

static const uint64_t FboP = 0x1111000011110000ULL;
static const uint64_t FboQ = 0x2222000022220000ULL;

static void TestAThenNoDrawThenSubmit()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA();
	assert(!s.actualOpen && s.shadowOpen && s.pending);
	assert(s.c.aQueued == 1 && s.c.aFlushed == 0 && s.c.completeIntervals == 0);
	s.SubmitOrCmdBoundary();
	assert(s.IsAligned());
	assert(s.c.aFlushed == 1 && s.c.flush[(size_t)Reason::Submit] == 1);
	assert(s.c.completeIntervals == 1);
	assert(s.c.completeActualBegins == 1 && s.c.completeShadowBegins == 1 && s.c.completeABreaks == 1);
	assert(s.CompleteNetSaving() == 0);
}

static void TestADrawThenBMaxSaving()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA();
	assert(s.pending && s.shadowOpen);
	s.BeginActualPass(FboP); // real reopen; shadow reuses its open pass
	assert(s.c.skippedReuseBegins == 1 && s.pending);
	s.EndActualPassCopyOther(); // B forces flush
	assert(s.IsAligned());
	assert(s.c.flush[(size_t)Reason::CopyOther] == 1);
	assert(s.c.aIssued == 0 && s.c.aFlushed == 1);
	assert(s.c.completeIntervals == 1);
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 1 && s.c.completeABreaks == 1);
	assert(s.CompleteNetSaving() == 1);
}

static void TestConsecutiveADoesNotCompound()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA(); // A1 pending
	s.BeginActualPass(FboP); // reused
	s.EndActualPassCopyA(); // A2: flush A1, do not defer A2
	assert(s.IsAligned());
	assert(s.c.aNotDeferredSecondA == 1);
	assert(s.c.flush[(size_t)Reason::SecondA] == 1);
	assert(s.c.aFlushed == 1 && s.c.aQueued == 1);
	assert(s.c.completeIntervals == 1);
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 1 && s.c.completeABreaks == 2);
	assert(s.CompleteNetSaving() == 1);

	// next pass is a normal aligned pass
	s.BeginActualPass(FboP);
	s.EndActualPassNormal();
	assert(s.c.completeIntervals == 2);
	assert(s.c.completeActualBegins == 3 && s.c.completeShadowBegins == 2);
	assert(s.CompleteNetSaving() == 1);
}

static void TestDependentAccessBeforeReopen()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA();
	s.DrawAccess(true); // conflict while real pass closed
	assert(s.IsAligned() && !s.shadowOpen && !s.pending && !s.actualOpen);
	// DrawAccess ended aligned -> TryFinalize should have finalized the interval
	assert(s.c.completeIntervals == 1);
	assert(s.c.completeActualBegins == 1 && s.c.completeShadowBegins == 1);
	assert(s.CompleteNetSaving() == 0);
	assert(s.c.flush[(size_t)Reason::Resource] == 1);
	assert(s.c.accessConflict == 1);

	s.BeginActualPass(FboP);
	assert(s.c.shadowBegins == 2 && s.c.skippedReuseBegins == 0);
	s.EndActualPassNormal();
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 2);
	assert(s.CompleteNetSaving() == 0);
}

static void TestDependentAccessAfterReopenReopensShadow()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA();
	s.BeginActualPass(FboP); // real pass open, shadow reused
	assert(s.pending && s.actualOpen && s.shadowOpen);
	s.DrawAccess(true);
	assert(s.actualOpen && s.shadowOpen && !s.pending);
	assert(s.c.reopenedAfterFlush == 1 && s.c.shadowBegins == 2);
	assert(s.c.flush[(size_t)Reason::Resource] == 1);
	s.EndActualPassNormal();
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 2);
	assert(s.CompleteNetSaving() == 0);
}

static void TestSafeDrawKeepsPending()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA();
	s.DrawAccess(false);
	assert(s.pending && s.shadowOpen);
	s.BeginActualPass(FboP);
	s.DrawAccess(false);
	assert(s.pending && s.c.accessSafe == 2);
	s.EndActualPassCopyOther();
	assert(s.IsAligned());
	assert(s.CompleteNetSaving() == 1);
	assert(s.c.flush[(size_t)Reason::CopyOther] == 1);
}

static void TestNoopSameRequestVsExternal()
{
	{
		State s;
		s.BeginActualPass(FboP);
		s.EndActualPassCopyA();
		s.NoopPassEnd(true); // draw_setRenderPass requesting same shadow FBO
		assert(s.pending && s.shadowOpen && s.c.noopReuseSkips == 1);
		assert(s.c.noopCalls == 1 && s.c.flush[(size_t)Reason::Noop] == 0);
		s.BeginActualPass(FboP);
		assert(s.c.skippedReuseBegins == 1);
		s.EndActualPassNormal();
		assert(s.IsAligned());
		assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 1);
		assert(s.CompleteNetSaving() == 1);
	}
	{
		State s;
		s.BeginActualPass(FboP);
		s.EndActualPassCopyA();
		s.NoopPassEnd(false); // external no-op: close and flush
		assert(s.IsAligned());
		assert(s.c.flush[(size_t)Reason::Noop] == 1);
		assert(s.c.completeActualBegins == 1 && s.c.completeShadowBegins == 1);
		assert(s.CompleteNetSaving() == 0);
	}
}

static void TestDifferentFboForcesFlush()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA();
	s.BeginActualPass(FboQ); // switch cannot reuse shadow P
	assert(s.IsAligned() == false && !s.pending);
	assert(s.c.flush[(size_t)Reason::FboSwitch] == 1);
	assert(s.shadowOpen && s.shadowKey == FboQ);
	s.EndActualPassNormal();
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 2);
	assert(s.CompleteNetSaving() == 0);
}

static void TestBarrierAfterReopenCountsNewBegin()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA();
	s.BeginActualPass(FboP);
	s.ExternalAccess(true, true, Reason::Barrier);
	assert(s.actualOpen && s.shadowOpen && !s.pending);
	assert(s.c.reopenedAfterFlush == 1 && s.c.shadowBegins == 2);
	assert(s.c.flush[(size_t)Reason::Barrier] == 1);
	s.EndActualPassNormal();
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 2);
	assert(s.CompleteNetSaving() == 0);
}

static void TestSkippedCopyCancelsWithoutSaving()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA();
	s.DeferredSkipped();
	assert(s.IsAligned());
	assert(s.c.aCancelled == 1 && s.c.aFlushed == 0);
	assert(s.c.completeActualBegins == 1 && s.c.completeShadowBegins == 1);
	assert(s.CompleteNetSaving() == 0);
}

static void TestInvalidStateInvalidatesOnlyThatInterval()
{
	State s;
	s.BeginActualPass(FboP);
	s.BeginActualPass(FboP); // protocol violation -> invalid
	assert(s.c.protoError == 1 && !s.intervalValid);
	s.EndActualPassNormal();
	assert(s.c.completeIntervals == 0 && s.c.invalidIntervals == 1);
	assert(s.c.completeActualBegins == 0 && s.c.completeShadowBegins == 0);
	// next interval is valid again and carries no stale state
	s.BeginActualPass(FboP);
	s.EndActualPassNormal();
	assert(s.c.completeIntervals == 1 && s.c.invalidIntervals == 1);
	assert(s.c.completeActualBegins == 1 && s.c.completeShadowBegins == 1);
}

static void TestStatsCarryAcrossSeconds()
{
	State s;
	for (int i = 0; i < 3; ++i)
	{
		s.BeginActualPass(FboP);
		s.EndActualPassCopyA();
		s.BeginActualPass(FboP);
		s.EndActualPassCopyOther();
	}
	assert(s.c.completeIntervals == 3);
	assert(s.c.completeActualBegins == 6 && s.c.completeShadowBegins == 3 && s.c.completeABreaks == 3);
	assert(s.CompleteNetSaving() == 3);
	assert(s.c.actualBegins == 6 && s.c.actualEnds == 6);
	assert(s.c.aBreaks == 3 && s.c.aQueued == 3 && s.c.aFlushed == 3);
	assert(s.c.flush[(size_t)Reason::CopyOther] == 3);
	// partial tail is excluded from complete totals until aligned
	s.BeginActualPass(FboP);
	s.EndActualPassCopyA();
	assert(s.c.completeActualBegins == 6 && s.cur.actualBegins == 1 && s.cur.aBreaks == 1);
}

static void TestBCopyReuseBasic()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyB();
	assert(s.pending && s.shadowOpen && !s.actualOpen);
	s.BeginActualPass(FboP); // real reopen skipped in shadow
	assert(s.c.skippedReuseBegins == 1 && s.pending && s.actualOpen);
	s.EndActualPassNormal();
	assert(s.IsAligned());
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 1);
	assert(s.CompleteNetSaving() == 1);
	assert(s.CompleteNetSavingSigned() == 1);
}

static void TestBSameFboForcedSplitAtDraw()
{
	// Actual pass still open, shadow pending: forced split closes/flushes and opens a
	// fresh shadow pass for the same draw; actual path ends hidden, then reopens same FBO.
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyB();
	s.BeginActualPass(FboP); // actualOpen=true, shadow reused, pending stays
	assert(s.pending && s.actualOpen && s.shadowOpen && s.c.shadowBegins == 1);
	s.ForcedSplitAtDraw(Reason::ForcedSplit, true);
	assert(s.actualOpen && s.shadowOpen && !s.pending);
	assert(s.c.flush[(size_t)Reason::ForcedSplit] == 1);
	assert(s.c.shadowBegins == 2 && s.c.reopenedAfterFlush == 1);
	s.EndActualPassHiddenForShadowReuse();
	assert(!s.actualOpen && s.shadowOpen);
	s.BeginActualPass(FboP);
	assert(s.c.skippedReuseBegins == 1 && s.actualOpen && s.shadowOpen && !s.pending);
	s.EndActualPassNormal();
	assert(s.IsAligned());
	assert(s.c.completeActualBegins == 3 && s.c.completeShadowBegins == 2);
	assert(s.CompleteNetSavingSigned() == 1);
}

static void TestBSameFboForcedSplitBeforeActualBegin()
{
	// Normal B case: actual pass closed after copy; decision forces split -> flush pending,
	// next actual begin opens a fresh shadow pass (no reuse).
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyB();
	assert(s.pending && !s.actualOpen);
	s.ForcedSplitAtDraw(Reason::ForcedSplit, true);
	assert(!s.pending && !s.shadowOpen && !s.actualOpen);
	assert(s.c.flush[(size_t)Reason::ForcedSplit] == 1);
	s.BeginActualPass(FboP);
	assert(s.c.shadowBegins == 2 && s.c.skippedReuseBegins == 0);
	s.EndActualPassNormal();
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 2);
	assert(s.CompleteNetSavingSigned() == 0);
}

static void TestBSameFboReusableAfterForcedSplit()
{
	// After a forced split, the fresh shadow pass is open; a following draw on the same
	// FBO with no override can reuse it (no extra shadow begin) and continue pending.
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyB();
	s.BeginActualPass(FboP); // reused shadow, pending
	s.ForcedSplitAtDraw(Reason::ForcedSplit, true);
	s.EndActualPassHiddenForShadowReuse();
	s.BeginActualPass(FboP); // reuses fresh shadow as its actual counterpart
	assert(s.c.shadowBegins == 2 && s.c.skippedReuseBegins == 1);
	s.EndActualPassCopyOther(); // no pending (B flushed at forced split)
	assert(s.IsAligned());
	assert(s.c.flush[(size_t)Reason::ForcedSplit] == 1);
	assert(s.c.completeActualBegins == 3 && s.c.completeShadowBegins == 2);
	assert(s.CompleteNetSavingSigned() == 1);
}

static void TestBUnknownAccessInvalidatesAndFlushes()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyB();
	s.DrawAccess(Access::Unknown);
	assert(s.IsAligned());
	assert(s.c.unknown == 1 && s.c.invalidEvents == 1 && s.c.invalidIntervals == 1);
	assert(s.c.flush[(size_t)Reason::Unknown] == 1);
	assert(s.c.completeIntervals == 0 && s.c.invalidIntervals == 1);
	// next complete interval is valid again
	s.BeginActualPass(FboP);
	s.EndActualPassCopyB();
	s.BeginActualPass(FboP);
	s.EndActualPassNormal();
	assert(s.c.completeIntervals == 1 && s.c.invalidIntervals == 1);
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 1);
	assert(s.CompleteNetSavingSigned() == 1);
}

static void TestBConflictAfterReuseReopensPass()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyB();
	s.BeginActualPass(FboP); // reused while actual open
	s.DrawAccess(Access::Conflict);
	assert(s.actualOpen && s.shadowOpen && !s.pending);
	assert(s.c.reopenedAfterFlush == 1 && s.c.shadowBegins == 2);
	assert(s.c.flush[(size_t)Reason::Resource] == 1);
	s.EndActualPassNormal();
	assert(s.IsAligned());
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 2);
	assert(s.CompleteNetSavingSigned() == 0);
}

static void TestBConsecutiveBreaksConservative()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyB(); // B1 pending
	s.BeginActualPass(FboP); // reused
	s.EndActualPassCopyB(); // B2: flush B1, do not compound
	assert(s.IsAligned());
	assert(s.c.aNotDeferredSecondA == 1);
	assert(s.c.flush[(size_t)Reason::SecondA] == 1);
	assert(s.c.completeActualBegins == 2 && s.c.completeShadowBegins == 1);
	assert(s.CompleteNetSavingSigned() == 1);
}

static void TestBUnknownForcedSplitInvalidates()
{
	State s;
	s.BeginActualPass(FboP);
	s.EndActualPassCopyB();
	s.MarkUnknown();
	s.ForcedSplitAtDraw(Reason::Unknown, true);
	assert(s.IsAligned());
	assert(s.c.unknown == 1 && s.c.flush[(size_t)Reason::Unknown] == 1);
	assert(s.c.invalidIntervals == 1 && s.c.completeIntervals == 0);
}

int main()
{
	TestAThenNoDrawThenSubmit();
	TestADrawThenBMaxSaving();
	TestConsecutiveADoesNotCompound();
	TestDependentAccessBeforeReopen();
	TestDependentAccessAfterReopenReopensShadow();
	TestSafeDrawKeepsPending();
	TestNoopSameRequestVsExternal();
	TestDifferentFboForcesFlush();
	TestBarrierAfterReopenCountsNewBegin();
	TestSkippedCopyCancelsWithoutSaving();
	TestInvalidStateInvalidatesOnlyThatInterval();
	TestStatsCarryAcrossSeconds();
	TestBCopyReuseBasic();
	TestBSameFboForcedSplitAtDraw();
	TestBSameFboForcedSplitBeforeActualBegin();
	TestBSameFboReusableAfterForcedSplit();
	TestBUnknownAccessInvalidatesAndFlushes();
	TestBConflictAfterReuseReopensPass();
	TestBConsecutiveBreaksConservative();
	TestBUnknownForcedSplitInvalidates();
	puts("WyCopyShadowStateTests: all passed");
	return 0;
}