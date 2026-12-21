#pragma once
#include <cstdint>

// OE385: pure decision helper for the vertex-snapshot publication old-key guard.
// Kept dependency-free so tests/WyVtxSnapGuardTests.cpp can exercise it without Vulkan.
namespace WyVtxSnapGuard
{
static constexpr uint32_t kInvalidGen = 0xFFFFFFFFu;

// Guard prototype skips the two old-key map lookups/erase checks only when the reused slot
// is from an older generation. When the current generation is 0xFFFFFFFF the local-invalidation
// sentinel equals a legitimate current gen, so the guard must take the original path.
inline bool WouldSkipOldKeyLookup(bool guardEnabled, uint32_t oldGen, uint32_t currentGen)
{
	if (!guardEnabled)
		return false;
	if (currentGen == kInvalidGen)
		return false;
	return oldGen != currentGen;
}
}