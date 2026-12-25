#pragma once

// The mixer without a device: what it mixes sample by sample (starts and ends by clock, ramps, pause, buses, fade
// points, pitch and resampling, skipped device time), its limits, and that rendering asks nothing of the heap and
// never waits for the Client thread.
int TestAudioMixer();
// Short stress: every voice in use, the command queue full, one sound restarted as fast as it can be. Prints how long
// a block takes.
int TestAudioMixerStress();
