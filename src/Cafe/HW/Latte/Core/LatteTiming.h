#pragma once

void LatteTiming_setCustomVsyncFrequency(sint32 frequency);
void LatteTiming_disableCustomVsyncFrequency();
bool LatteTiming_getCustomVsyncFrequency(sint32& customFrequency);

void LatteTiming_EnableHostDrivenVSync();
bool LatteTiming_IsUsingHostDrivenVSync();
void LatteTiming_NotifyHostVSync();

// OE350p26: display-locked vsync via Android Choreographer (debug.andwellu.vsyncdriver=1)
void LatteTiming_EnableDisplayLockedVSync();

// OE349o55e: free-running vsync pacer (debug.andwellu.vsyncpacer)
void LatteTiming_StartVsyncPacerIfEnabled();
void LatteTiming_StopVsyncPacer();
