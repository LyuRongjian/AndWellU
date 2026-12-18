#pragma once

#include <string>

void LatteOverlay_init();
void LatteOverlay_render(bool pad_view);
void LatteOverlay_updateStats(double fps, sint32 drawcalls, sint32 fastDrawcalls);
// Formatted stats panel text for the Android screen-level Compose overlay (the native ImGui
// stats panel is not drawn on Android because it would live inside the TV surface and be
// captured by the blurred backdrop).
std::string LatteOverlay_getStatsText();
// Stops the background sensor sampler (call when the Latte thread shuts down).
void LatteOverlay_shutdown();

void LatteOverlay_pushNotification(const std::string& text, sint32 duration);