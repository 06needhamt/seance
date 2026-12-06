/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * VFW_CPU (runtime/cpumask.c): the extensions it hides are gone from
 * cpu_cpuid, from IsProcessorFeaturePresent and - where the CPU can trap
 * CPUID - from the CPUID instruction itself, run as a codec runs it, on
 * this thread and on one started afterwards. A malformed VFW_CPU is
 * refused.
 */
#include <cpuid.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common/sanitizer.h"
#include "runtime/builtin.h"
#include "runtime/cpumask.h"
#include "runtime/crash.h"
#include "test.h"
#include "win32/winbase.h"

extern const struct builtin_dll builtin_kernel32;

#define ARCH_GET_CPUID 0x1011

/* What the instruction says, as a codec would run it. */
static void *leaf1(void *out)
{
	unsigned *r = out;
	__cpuid(1, r[0], r[1], r[2], r[3]);
	return NULL;
}

static int malformed(const char *value)
{
	pid_t pid = fork();
	if (!pid) {
		setenv("VFW_CPU", value, 1);
		/* crash_install refuses it too, sanitizer build or not. */
		_exit(cpu_mask_install() == -1 && cpu_masked() == -1 &&
		      crash_install() == -1 ? 0 : 1);
	}
	int status;
	waitpid(pid, &status, 0);
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int main(void)
{
	unsigned real[4], r[4];

	CHECK(malformed("sse2"));
	CHECK(malformed("nosse9"));
	CHECK(malformed("nommx,bogus"));

	__cpuid(1, real[0], real[1], real[2], real[3]);
	setenv("VFW_CPU", "nosse2", 1);
	CHECK_EQ(crash_install(), 0);
	CHECK_EQ(cpu_masked(), 1);

	/* SSE2 and all after it gone, MMX and SSE kept as they were. */
	cpu_cpuid(1, 0, r);
	CHECK_EQ(r[0], real[0]);
	CHECK(!(r[3] & (1u << 26)));
	CHECK_EQ(r[3] & (1u << 25), real[3] & (1u << 25));
	CHECK_EQ(r[3] & (1u << 23), real[3] & (1u << 23));
	CHECK(!(r[2] & 1));
	CHECK(!(r[2] & (1u << 28)));

	BOOL (WINAPI *present)(DWORD) =
		builtin_export(&builtin_kernel32, "IsProcessorFeaturePresent");
	CHECK(present != NULL);
	CHECK(!present(PF_XMMI64_INSTRUCTIONS_AVAILABLE));
	CHECK(!present(PF_SSE3_INSTRUCTIONS_AVAILABLE));
	CHECK(!present(PF_AVX_INSTRUCTIONS_AVAILABLE));
	CHECK_EQ(present(PF_XMMI_INSTRUCTIONS_AVAILABLE),
		 (BOOL)((real[3] >> 25) & 1));

	/* The instruction itself, where the CPU can trap it. */
	if (VFW_SANITIZER_BUILD || syscall(SYS_arch_prctl, ARCH_GET_CPUID, 0) != 0) {
		fprintf(stderr, "test_cpumask: CPUID isn't trapped here, so "
			"only IsProcessorFeaturePresent is masked\n");
		return test_summary("test_cpumask");
	}
	unsigned seen[4];
	leaf1(seen);
	CHECK_EQ(seen[0], real[0]);
	CHECK(!(seen[3] & (1u << 26)));
	CHECK_EQ(seen[3] & (1u << 25), real[3] & (1u << 25));

	/* Threads started afterwards trap it too. */
	pthread_t t;
	unsigned other[4] = { 0 };
	CHECK_EQ(pthread_create(&t, NULL, leaf1, other), 0);
	pthread_join(t, NULL);
	CHECK_EQ(other[0], real[0]);
	CHECK(!(other[3] & (1u << 26)));
	return test_summary("test_cpumask");
}
