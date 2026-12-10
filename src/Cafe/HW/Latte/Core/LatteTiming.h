#pragma once

void LatteTiming_setCustomVsyncFrequency(sint32 frequency);
void LatteTiming_disableCustomVsyncFrequency();
bool LatteTiming_getCustomVsyncFrequency(sint32& customFrequency);

void LatteTiming_EnableHostDrivenVSync();

// OE349o55e: free-running vsync pacer (debug.andwellu.vsyncpacer)
void LatteTiming_StartVsyncPacerIfEnabled();
void LatteTiming_StopVsyncPacer();
