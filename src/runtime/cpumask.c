/* SPDX-License-Identifier: GPL-2.0-only */
/* VFW_CPU: see cpumask.h. */
#include <cpuid.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "runtime/cpumask.h"

#ifndef ARCH_SET_CPUID
#define ARCH_SET_CPUID 0x1012
#endif

/* The extensions in the order each builds on the last. */
enum { L_MMX, L_SSE, L_SSE2, L_SSE3, L_SSSE3, L_SSE41, L_SSE42, L_AVX, L_AVX2,
       L_NONE };

static const char *const level_names[] = {
	"mmx", "sse", "sse2", "sse3", "ssse3", "sse4.1", "sse4.2", "avx", "avx2",
};

static int parsed;		/* 0 not yet, 1 fine, -1 malformed */
static int off = L_NONE;	/* the first extension hidden */
static int no3dnow;
static int faulting;		/* CPUID faulting is on */

#define BIT(n) (1u << (n))

static int parse(void)
{
	if (parsed)
		return parsed;
	const char *env = getenv("VFW_CPU");
	parsed = 1;
	if (!env || !*env)
		return parsed;

	char buf[256];
	snprintf(buf, sizeof(buf), "%s", env);
	for (char *save = NULL, *t = strtok_r(buf, ", ", &save); t;
	     t = strtok_r(NULL, ", ", &save)) {
		int found = 0;
		if (strncmp(t, "no", 2)) {
			parsed = -1;
			break;
		}
		const char *name = t + 2;
		if (!strcmp(name, "3dnow")) {
			no3dnow = found = 1;
		} else {
			for (int i = 0; i < L_NONE; i++)
				if (!strcmp(name, level_names[i])) {
					if (i < off)
						off = i;
					found = 1;
				}
		}
		if (!found) {
			parsed = -1;
			break;
		}
	}
	if (off <= L_MMX)
		no3dnow = 1;
	if (parsed < 0) {
		off = L_NONE;
		no3dnow = 0;
	}
	return parsed;
}

int cpu_masked(void)
{
	if (parse() < 0)
		return -1;
	return off != L_NONE || no3dnow;
}

/* The real CPUID, with faulting lifted for it on this thread. */
static void raw_cpuid(unsigned leaf, unsigned subleaf, unsigned r[4])
{
	if (faulting)
		syscall(SYS_arch_prctl, ARCH_SET_CPUID, 1);
	__cpuid_count(leaf, subleaf, r[0], r[1], r[2], r[3]);
	if (faulting)
		syscall(SYS_arch_prctl, ARCH_SET_CPUID, 0);
}

/* r is EAX, EBX, ECX, EDX. */
static void mask(unsigned leaf, unsigned subleaf, unsigned r[4])
{
	parse();
	if (leaf == 1) {
		if (off <= L_MMX)
			r[3] &= ~BIT(23);
		if (off <= L_SSE)
			r[3] &= ~BIT(25);
		if (off <= L_SSE2)
			r[3] &= ~BIT(26);
		if (off <= L_SSE3)
			r[2] &= ~(BIT(0) | BIT(1));		/* SSE3, PCLMULQDQ */
		if (off <= L_SSSE3)
			r[2] &= ~BIT(9);
		if (off <= L_SSE41)
			r[2] &= ~BIT(19);
		if (off <= L_SSE42)
			r[2] &= ~(BIT(20) | BIT(25));		/* SSE4.2, AES */
		if (off <= L_AVX)	/* FMA, XSAVE, OSXSAVE, AVX, F16C */
			r[2] &= ~(BIT(12) | BIT(26) | BIT(27) | BIT(28) | BIT(29));
	} else if (leaf == 7 && subleaf == 0) {
		if (off <= L_AVX) {	/* AVX-512 and its relatives */
			r[1] &= ~(BIT(16) | BIT(17) | BIT(21) | BIT(26) |
				  BIT(27) | BIT(28) | BIT(30) | BIT(31));
			r[2] &= ~(BIT(1) | BIT(6) | BIT(11) | BIT(12) | BIT(14));
			r[3] &= ~(BIT(2) | BIT(3) | BIT(8) | BIT(23));
		}
		if (off <= L_AVX2)
			r[1] &= ~BIT(5);
	} else if (leaf == 0x80000001) {
		if (no3dnow)	/* 3DNow!, its extensions, AMD's MMX additions */
			r[3] &= ~(BIT(31) | BIT(30) | BIT(22));
		if (off <= L_SSE41)
			r[2] &= ~BIT(6);			/* SSE4a */
		if (off <= L_AVX)
			r[2] &= ~(BIT(11) | BIT(16));		/* XOP, FMA4 */
	}
}

void cpu_cpuid(unsigned leaf, unsigned subleaf, unsigned r[4])
{
	raw_cpuid(leaf, subleaf, r);
	mask(leaf, subleaf, r);
}

int cpu_mask_check(void)
{
	if (cpu_masked() >= 0)
		return 0;
	fprintf(stderr, "seance: VFW_CPU wants a list like "
		"\"nosse2,no3dnow\" (each of mmx sse sse2 sse3 ssse3 "
		"sse4.1 sse4.2 avx avx2 3dnow with \"no\" before it), "
		"not '%s'\n", getenv("VFW_CPU"));
	return -1;
}

int cpu_mask_install(void)
{
	if (cpu_mask_check())
		return -1;
	if (!cpu_masked() || faulting)
		return 0;
	if (syscall(SYS_arch_prctl, ARCH_SET_CPUID, 0)) {
		fprintf(stderr, "seance: warning: this CPU or kernel can't trap "
			"CPUID (%s): VFW_CPU hides the extensions from "
			"IsProcessorFeaturePresent only\n", strerror(errno));
		return 0;
	}
	faulting = 1;
	return 0;
}

int cpu_cpuid_emulate(int sig, int si_code, void *ucontext)
{
	ucontext_t *uc = ucontext;
	greg_t *g = uc->uc_mcontext.gregs;
#ifdef __x86_64__
	const int pc = REG_RIP, ax = REG_RAX, bx = REG_RBX, cx = REG_RCX,
		  dx = REG_RDX;
#else
	const int pc = REG_EIP, ax = REG_EAX, bx = REG_EBX, cx = REG_ECX,
		  dx = REG_EDX;
#endif
	/* CPUID faulting raises #GP, which comes as a kernel SIGSEGV. */
	if (!faulting || sig != SIGSEGV || si_code != SI_KERNEL)
		return 0;
	const uint8_t *code = (const uint8_t *)(uintptr_t)g[pc];
	if (code[0] != 0x0f || code[1] != 0xa2)
		return 0;

	int saved = errno;
	unsigned r[4];
	cpu_cpuid((unsigned)g[ax], (unsigned)g[cx], r);
	g[ax] = (greg_t)r[0];
	g[bx] = (greg_t)r[1];
	g[cx] = (greg_t)r[2];
	g[dx] = (greg_t)r[3];
	g[pc] += 2;
	errno = saved;
	return 1;
}
