/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * secur32.dll, wtsapi32.dll and userenv.dll, as far as codecs import them
 * (G2M.dll, GoToMeeting's codec, imports all three statically).
 *
 * secur32 names the user as a standalone machine does: SAM-compatible
 * ("COMPUTER\user") and display forms, nothing that needs a domain.
 * wtsapi32 has no terminal-services sessions to report. userenv's
 * environment blocks are the process's own environment, and the profile
 * directory is %USERPROFILE%.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime/builtin.h"
#include "win32/codepage.h"
#include "win32/internal.h"

extern const struct builtin_dll builtin_kernel32, builtin_advapi32;

static void *k32(const char *name)
{
	return builtin_export(&builtin_kernel32, name);
}

/* EXTENDED_NAME_FORMAT */
#define NameDisplay		3
#define NameSamCompatible	2

/*
 * GetUserNameEx: *size counts characters; on success it gets the length
 * without the NUL, if the buffer is too small the length with it. The
 * wide form asks the wide APIs, so a name outside the ANSI code page
 * stays as it is.
 */
/* ASCII s into dst from character at, as wide or ANSI: where it ends. */
static DWORD put_ascii(void *dst, DWORD at, const char *s, int wide)
{
	for (; *s; s++, at++)
		if (wide)
			((WCHAR *)dst)[at] = (WCHAR)*s;
		else
			((char *)dst)[at] = *s;
	return at;
}

static BOOL user_name_ex(int format, void *buf, ULONG *size, int wide)
{
	BOOL (WINAPI *get_user)(void *, LPDWORD) =
		builtin_export(&builtin_advapi32, wide ? "GetUserNameW" : "GetUserNameA");
	BOOL (WINAPI *get_computer)(void *, LPDWORD) =
		k32(wide ? "GetComputerNameW" : "GetComputerNameA");
	WCHAR user[256], computer[64], name[330];
	size_t u = wide ? sizeof(WCHAR) : 1;
	DWORD n, nu, nc, len;

	if (!size) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	if (format != NameSamCompatible && format != NameDisplay) {
		/* The rest need a domain or directory service. */
		win_set_error(ERROR_NONE_MAPPED);
		return FALSE;
	}
	/* Each as wide or ANSI characters, whichever the form is. */
	n = sizeof(user) / u;
	if (get_user && get_user(user, &n) && n)
		nu = n - 1;		/* GetUserName counts the NUL */
	else
		nu = put_ascii(user, 0, "user", wide);
	n = sizeof(computer) / u;
	nc = get_computer && get_computer(computer, &n) ? n :
	     put_ascii(computer, 0, "SEANCE", wide);
	len = 0;
	if (format == NameSamCompatible) {
		memcpy(name, computer, nc * u);
		len = put_ascii(name, nc, "\\", wide);
	}
	memcpy((BYTE *)name + len * u, user, nu * u);
	len += nu;
	if (!buf || *size <= len) {
		*size = len + 1;
		win_set_error(ERROR_MORE_DATA);
		return FALSE;
	}
	memcpy(buf, name, len * u);
	memset((BYTE *)buf + len * u, 0, u);
	*size = len;
	return TRUE;
}

WINFN(BOOLEAN) sec_GetUserNameExA(int format, LPSTR buf, ULONG *size)
{
	return (BOOLEAN)user_name_ex(format, buf, size, 0);
}

WINFN(BOOLEAN) sec_GetUserNameExW(int format, LPWSTR buf, ULONG *size)
{
	return (BOOLEAN)user_name_ex(format, buf, size, 1);
}

#define E(name) { #name, 0, (void *)sec_##name }

static const struct builtin_export sec_exports[] = {
	E(GetUserNameExA),
	E(GetUserNameExW),
	BUILTIN_END
};

static const struct builtin_export *const sec_tables[] = { sec_exports, NULL };

const struct builtin_dll builtin_secur32 = { "secur32.dll", NULL, sec_tables, 0 };

/* wtsapi32.dll: no terminal server, so nothing to query or enumerate. */

WINFN(BOOL) wts_WTSQuerySessionInformationA(HANDLE server, DWORD session,
					    int info, LPSTR *buf, DWORD *bytes)
{
	if (buf)
		*buf = NULL;
	if (bytes)
		*bytes = 0;
	win_set_error(ERROR_NOT_SUPPORTED);
	return FALSE;
}

WINFN(BOOL) wts_WTSQuerySessionInformationW(HANDLE server, DWORD session,
					    int info, LPWSTR *buf, DWORD *bytes)
{
	return wts_WTSQuerySessionInformationA(server, session, info,
					       (LPSTR *)buf, bytes);
}

WINFN(BOOL) wts_WTSEnumerateSessionsA(HANDLE server, DWORD reserved,
				      DWORD version, void **info, DWORD *count)
{
	if (info)
		*info = NULL;
	if (count)
		*count = 0;
	win_set_error(ERROR_NOT_SUPPORTED);
	return FALSE;
}

WINFN(BOOL) wts_WTSEnumerateSessionsW(HANDLE server, DWORD reserved,
				      DWORD version, void **info, DWORD *count)
{
	return wts_WTSEnumerateSessionsA(server, reserved, version, info, count);
}

WINFN(void) wts_WTSFreeMemory(void *p)
{
	free(p);
}

/* No session changes will come, so registering for them is harmless. */
WINFN(BOOL) wts_WTSRegisterSessionNotification(HWND hwnd, DWORD flags)
{
	return TRUE;
}

WINFN(BOOL) wts_WTSUnRegisterSessionNotification(HWND hwnd)
{
	return TRUE;
}

#undef E
#define E(name) { #name, 0, (void *)wts_##name }

static const struct builtin_export wts_exports[] = {
	E(WTSEnumerateSessionsA),
	E(WTSEnumerateSessionsW),
	E(WTSFreeMemory),
	E(WTSQuerySessionInformationA),
	E(WTSQuerySessionInformationW),
	E(WTSRegisterSessionNotification),
	E(WTSUnRegisterSessionNotification),
	BUILTIN_END
};

static const struct builtin_export *const wts_tables[] = { wts_exports, NULL };

const struct builtin_dll builtin_wtsapi32 = { "wtsapi32.dll", NULL, wts_tables, 0 };

/* userenv.dll */

/* The calling process's environment, as a block of its own (UTF-16). */
WINFN(BOOL) ue_CreateEnvironmentBlock(void **env, HANDLE token, BOOL inherit)
{
	LPWSTR (WINAPI *get)(void) = k32("GetEnvironmentStringsW");
	BOOL (WINAPI *release)(LPWSTR) = k32("FreeEnvironmentStringsW");

	if (!env) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	LPWSTR all = get();
	if (!all) {
		win_set_error(ERROR_NOT_ENOUGH_MEMORY);
		return FALSE;
	}
	size_t n = 0;
	while (all[n] || all[n + 1])
		n++;
	n += 2;
	*env = malloc(n * sizeof(WCHAR));
	if (*env)
		memcpy(*env, all, n * sizeof(WCHAR));
	release(all);
	if (!*env) {
		win_set_error(ERROR_NOT_ENOUGH_MEMORY);
		return FALSE;
	}
	return TRUE;
}

WINFN(BOOL) ue_DestroyEnvironmentBlock(void *env)
{
	free(env);
	return TRUE;
}

/* %USERPROFILE%; *size counts characters, the NUL included. */
static BOOL profile_dir(void *buf, DWORD *size, int wide)
{
	DWORD (WINAPI *get_a)(LPCSTR, LPSTR, DWORD) = k32("GetEnvironmentVariableA");
	DWORD (WINAPI *get_w)(LPCWSTR, LPWSTR, DWORD) = k32("GetEnvironmentVariableW");
	static const WCHAR wname[] = { 'U', 'S', 'E', 'R', 'P', 'R', 'O', 'F',
				       'I', 'L', 'E', 0 };

	if (!size) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	DWORD need = wide ? get_w(wname, NULL, 0) : get_a("USERPROFILE", NULL, 0);
	if (!need) {
		win_set_error(ERROR_FILE_NOT_FOUND);
		return FALSE;
	}
	if (!buf || *size < need) {
		*size = need;
		win_set_error(ERROR_INSUFFICIENT_BUFFER);
		return FALSE;
	}
	DWORD len = wide ? get_w(wname, buf, *size) : get_a("USERPROFILE", buf, *size);
	/* Read twice: another thread may have changed it in between. */
	if (!len) {
		win_set_error(ERROR_FILE_NOT_FOUND);
		return FALSE;
	}
	if (len >= *size) {
		*size = len + 1;
		win_set_error(ERROR_INSUFFICIENT_BUFFER);
		return FALSE;
	}
	*size = len + 1;
	return TRUE;
}

WINFN(BOOL) ue_GetUserProfileDirectoryA(HANDLE token, LPSTR buf, DWORD *size)
{
	return profile_dir(buf, size, 0);
}

WINFN(BOOL) ue_GetUserProfileDirectoryW(HANDLE token, LPWSTR buf, DWORD *size)
{
	return profile_dir(buf, size, 1);
}

#undef E
#define E(name) { #name, 0, (void *)ue_##name }

static const struct builtin_export ue_exports[] = {
	E(CreateEnvironmentBlock),
	E(DestroyEnvironmentBlock),
	E(GetUserProfileDirectoryA),
	E(GetUserProfileDirectoryW),
	BUILTIN_END
};

static const struct builtin_export *const ue_tables[] = { ue_exports, NULL };

const struct builtin_dll builtin_userenv = { "userenv.dll", NULL, ue_tables, 0 };
