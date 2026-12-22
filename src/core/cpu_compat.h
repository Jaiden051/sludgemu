#pragma once

// Instructions the console's CPU has and the host's may not.
//
// The console runs a Zen 2 CPU, and titles are compiled for it. Where the host lacks one of its
// instructions, the title faults on it and an exception handler carries it out instead.

// Installs the handler if the host needs it. Call after crash_install, so the handler sees the
// fault before crash reporting does.
void cpu_compat_init();

// Detects hybrid CPUs (P-cores vs E-cores) and allows critical rendering threads to be steered
// onto P-core logical processors without oversubscribing them. No-op on homogeneous CPUs.
void cpu_hybrid_init();
void cpu_steer_render_thread();

// Work one of our own threads does for a thread of priority `priority`, which may come to wait for it (at a
// lock it holds): until cpu_end_work_for, the calling thread runs at that priority, if higher than its own, and
// on the P-cores as threads that render do. Left at a pool thread's own priority, it could be kept off the CPU
// by threads the waiting one goes before. Returns its own priority, for cpu_end_work_for.
int cpu_begin_work_for(int priority);
void cpu_end_work_for(int own_priority);
