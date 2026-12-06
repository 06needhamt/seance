/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * VFW_CPU: hide instruction-set extensions from codecs, to run the code
 * paths an older CPU would take. VFW_CPU=nosse2 makes the codec see a CPU
 * without SSE2; VFW_CPU=nommx one with no MMX at all. Each extension
 * builds on the one before - mmx, sse, sse2, sse3, ssse3, sse4.1, sse4.2,
 * avx, avx2 - so turning one off turns off those after it too; 3dnow is
 * separate (and goes with mmx). Several are separated by commas.
 *
 * IsProcessorFeaturePresent answers from the mask. A codec that runs the
 * CPUID instruction itself gets the masked answer too: with anything
 * masked, the process turns on CPUID faulting (arch_prctl ARCH_SET_CPUID,
 * Intel since Ivy Bridge and AMD Zen 2 under Linux 4.12 and later), each
 * CPUID then raises #GP, and the fault handler carries it out with the
 * bits cleared. Where the CPU or kernel can't fault on CPUID, only
 * IsProcessorFeaturePresent is masked, and seance says so.
 *
 * The mask hides what the codec is told; it doesn't stop the codec from
 * running an instruction it was told isn't there.
 */
#ifndef VFW_RUNTIME_CPUMASK_H
#define VFW_RUNTIME_CPUMASK_H

/* What the CPUID instruction would answer, with VFW_CPU's mask applied. */
void cpu_cpuid(unsigned leaf, unsigned subleaf, unsigned r[4]);

/* Whether VFW_CPU masks anything; -1 if it is malformed. */
int cpu_masked(void);

/* Whether VFW_CPU is well formed: -1 (reported) if not. */
int cpu_mask_check(void);

/*
 * Checks VFW_CPU and, if it masks anything, turns on CPUID faulting for
 * the process (threads made afterwards inherit it). Call once the fault
 * handler is installed. -1 for a malformed VFW_CPU (reported).
 */
int cpu_mask_install(void);

/*
 * If the instruction at the context's program counter is CPUID and the
 * fault is the #GP CPUID faulting raises, carries it out with the mask
 * applied and steps past it: returns 1. For the fault handler.
 */
int cpu_cpuid_emulate(int sig, int si_code, void *ucontext);

#endif
