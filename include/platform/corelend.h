#ifndef PLATFORM_CORELEND_H_
#define PLATFORM_CORELEND_H_

// The render thread on the game thread's core while that core is idle (setting render_lend).
//
// The display thread (Main_DisplayFrame, priority 64) and the render thread (65) share core 1, and the game thread
// waits on core 0 for the display call (10 ms of a race frame, 23 ms at a race launch). While it waits, core 0 runs
// nothing and the render thread stands ready behind the display thread: at a launch the two need 28 + 20 ms of a 37 ms
// frame on core 1, the render thread falls a frame behind and every third present takes 80-95 ms (runs hit2-hit7,
// 2026-12-26: its samples show status "standby" in the middle of its own code, 15 ms at a time).
//
// While the render thread stood by, the display thread ran on core 1 in 93 % of the samples and the game thread on
// core 0 in 40 % (run corel3).
//
// lend(true): the game thread, right before it blocks for the display call; the render thread moves to core 0.
// lend(false): the display thread at the end of its call, before it wakes the game thread (which would otherwise
// stand behind the render thread on its own core), and the game thread after its wait; back to core 1.
// Only with core 3 (CapUnlocker): without it the layout of core 1 is another one and was not measured.

namespace pf { namespace corelend
{

void lend(bool on);
// Since the last call: lends, and how often the render thread was on the game thread's core when it finished a
// frame's resolve or draw (per mille).
void counts(unsigned& lends, unsigned& onGameCorePerMille);

}}

#endif
