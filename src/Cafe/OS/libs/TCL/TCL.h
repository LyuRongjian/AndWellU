#include "Cafe/OS/RPL/COSModule.h"

namespace TCL
{
	enum class TCLTimestampId
	{
		TIMESTAMP_LAST_BUFFER_RETIRED = 1,
	};

	enum class TCLSubmissionFlag : uint32
	{
		SURFACE_SYNC = 0x400000, // submit surface sync packet before cmd
		NO_MARKER_INTERRUPT = 0x200000,
		USE_RETIRED_MARKER = 0x20000000, // Controls whether the timer is updated before or after (retired) the cmd. Also controls which timestamp is returned for the submission. Before and after using separate counters
	};

	int TCLTimestamp(TCLTimestampId id, uint64be* timestampOut);
	int TCLWaitTimestamp(TCLTimestampId id, uint64 waitTs, uint64 timeout);
	int TCLSubmitToRing(uint32be* cmd, uint32 cmdLen, betype<TCLSubmissionFlag>* controlFlags, uint64be* timestampValueOut);

	// OE397: S1(b) opt-in read-only GX2DrawDone attribution (debug.andwellu.ddprof=1).
	// Records the CP-side TSC at which the EOP retirement marker for a submission is processed.
	void TCLRecordMarkerCompletion(uint64 markerValue);
	uint64 TCLGetMarkerCompletionTsc(uint64 markerValue);

	// called from Latte code
	bool TCLGPUReadRBWord(uint32& cmdWord);
	void TCLGPUNotifyNewRetirementTimestamp();
	// OE364: 命令环写入计数 + 有界等待（替代 Latte CP idle 循环的 10 万次/秒 yield 空转）
	uint32 TCLGetRingChangeCounter();
	bool TCLWaitForRingChange(uint32& prevCounter, uint32 timeoutUs);

	COSModule* GetModule();
}
ENABLE_BITMASK_OPERATORS(TCL::TCLSubmissionFlag);
