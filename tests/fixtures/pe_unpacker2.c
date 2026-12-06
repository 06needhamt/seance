/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Binds an import late, as Armadillo binds a protected DLL's (cinevfw.dll):
 * its DllMain is in a second code section that is read-execute only, not
 * writable, and fails if GetProcAddress gives NULL for a function kernel32
 * doesn't have. Code in the first code section probing for the same
 * function gets NULL.
 */
#include "fixture.h"

/* Declared before the compiler's own use of it, so these flags stand. */
__asm__(".section .text2,\"x\"\n\t.text");

static FARPROC late;

__attribute__((section(".text2")))
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
	(void)inst;
	(void)reserved;
	if (reason == DLL_PROCESS_ATTACH) {
		late = GetProcAddress(GetModuleHandleA("kernel32.dll"),
				      "SeanceNoSuchFunction");
		if (!late)
			return FALSE;
	}
	return TRUE;
}

/* Whether DllMain bound the function. */
EXPORT int up_bound(void)
{
	return late != NULL;
}

/* 1 if a probe from ordinary code gets NULL for it. */
EXPORT int up_probe(void)
{
	return GetProcAddress(GetModuleHandleA("kernel32.dll"),
			      "SeanceNoSuchFunction") == NULL;
}
