// Full-screen transition state shared between window.mm (owns the
// NSWindowDelegate transition hooks) and renderer.mm (owns the CAMetalLayer's
// presentsWithTransaction toggle). See window.mm for the design notes.
#pragma once
#include <atomic>

// 0 = no transition in flight; 1 = entering full screen; 2 = exiting.
// Only the main (UI) thread touches it, but it crosses the window/renderer
// boundary, so it is a global atomic.
extern std::atomic<int> g_fsPhase;
