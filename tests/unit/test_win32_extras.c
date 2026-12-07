/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * bcrypt, crypt32 and d3d9, which hold just what video filters and the
 * libraries they carry call, and the msvcrt functions added for them
 * (descriptors, threads, gmtime, ...).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <netdb.h>
/* The tests call Winsock's own byte-order functions by these names. */
#undef htons
#undef ntohs
#undef htonl
#undef ntohl
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "loader/modules.h"
#include "runtime/runtime.h"
#include "test.h"

#define STATUS_SUCCESS       ((LONG)0x00000000)
#define STATUS_INVALID_HANDLE ((LONG)0xC0000008)
#define STATUS_NOT_FOUND     ((LONG)0xC0000225)

static size_t wcslen16(const WCHAR *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	return n;
}

static void *get(struct module *m, const char *name)
{
	void *p = mod_get_proc(m, name);
	if (!p) {
		fprintf(stderr, "no %s\n", name);
		exit(1);
	}
	return p;
}

#define FN(m, ret, name, ...) \
	ret (WINAPI *name)(__VA_ARGS__) = (ret (WINAPI *)(__VA_ARGS__))get(m, #name)
/* The C runtime's functions are cdecl. */
#define CFN(m, ret, name, ...) \
	ret (CDECL *name)(__VA_ARGS__) = (ret (CDECL *)(__VA_ARGS__))get(m, #name)

static void test_bcrypt(void)
{
	struct module *m = mod_load("bcrypt.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, LONG, BCryptOpenAlgorithmProvider, void **, LPCWSTR, LPCWSTR, ULONG);
	FN(m, LONG, BCryptCloseAlgorithmProvider, void *, ULONG);
	FN(m, LONG, BCryptGenRandom, void *, BYTE *, ULONG, ULONG);

	static const WCHAR rng[] = { 'r', 'N', 'g', 0 };
	static const WCHAR sha[] = { 'S', 'H', 'A', '2', '5', '6', 0 };
	void *h = NULL;
	BYTE a[64], b[64];

	CHECK_EQ(BCryptOpenAlgorithmProvider(&h, rng, NULL, 0), STATUS_SUCCESS);
	CHECK(h != NULL);
	memset(a, 0, sizeof(a));
	memset(b, 0, sizeof(b));
	CHECK_EQ(BCryptGenRandom(h, a, sizeof(a), 0), STATUS_SUCCESS);
	CHECK_EQ(BCryptGenRandom(h, b, sizeof(b), 0), STATUS_SUCCESS);
	CHECK(memcmp(a, b, sizeof(a)) != 0);
	CHECK(memcmp(a, b, sizeof(a)) != 0 && memcmp(a, "\0\0\0\0\0\0\0\0", 8) != 0);
	CHECK_EQ(BCryptCloseAlgorithmProvider(h, 0), STATUS_SUCCESS);

	/* The system RNG needs no provider; anything else needs a valid one. */
	CHECK_EQ(BCryptGenRandom(NULL, a, sizeof(a), 2), STATUS_SUCCESS);
	CHECK_EQ(BCryptGenRandom(NULL, a, sizeof(a), 0), STATUS_INVALID_HANDLE);
	CHECK_EQ(BCryptCloseAlgorithmProvider(NULL, 0), STATUS_INVALID_HANDLE);

	/* Other algorithms are unknown here. */
	CHECK_EQ(BCryptOpenAlgorithmProvider(&h, sha, NULL, 0), STATUS_NOT_FOUND);
	mod_free(m);
}

static void test_rpcrt4(void)
{
	struct module *m = mod_load("rpcrt4.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, LONG, UuidCreate, GUID *);
	FN(m, LONG, UuidToStringA, const GUID *, BYTE **);
	FN(m, LONG, UuidFromStringA, const BYTE *, GUID *);
	FN(m, LONG, RpcStringFreeA, BYTE **);
	FN(m, int, UuidCompare, const GUID *, const GUID *, LONG *);
	FN(m, int, UuidIsNil, const GUID *, LONG *);

	GUID a, b, c;
	LONG st = -1;
	BYTE *str = NULL;

	CHECK_EQ(UuidCreate(&a), 0);
	CHECK_EQ(UuidCreate(&b), 0);
	CHECK(memcmp(&a, &b, sizeof(a)) != 0);
	CHECK_EQ(a.Data3 >> 12, 4);			/* version 4 */
	CHECK_EQ(a.Data4[0] >> 6, 2);			/* RFC 4122 variant */
	CHECK_EQ(UuidIsNil(&a, &st), 0);
	CHECK_EQ(st, 0);

	CHECK_EQ(UuidToStringA(&a, &str), 0);
	CHECK(str && strlen((char *)str) == 36);
	CHECK_EQ(UuidFromStringA(str, &c), 0);
	CHECK_EQ(UuidCompare(&a, &c, &st), 0);
	CHECK_EQ(RpcStringFreeA(&str), 0);
	CHECK(str == NULL);

	static const BYTE fixed[] = "00112233-4455-6677-8899-AABBCCDDEEFF";
	CHECK_EQ(UuidFromStringA(fixed, &c), 0);
	CHECK_EQ(c.Data1, 0x00112233u);
	CHECK_EQ(c.Data3, 0x6677);
	CHECK_EQ(c.Data4[7], 0xff);
	CHECK_EQ(UuidFromStringA((const BYTE *)"{00112233-4455-6677-8899-AABBCCDDEEFF}", &c), 1705);
	CHECK_EQ(UuidFromStringA((const BYTE *)"nonsense", &c), 1705);
	CHECK(UuidCompare(&c, &a, &st) != 0);
	mod_free(m);
}

static void test_topology(void)
{
	struct module *m = mod_load("kernel32.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, BOOL, GetLogicalProcessorInformationEx, DWORD, void *, DWORD *);
	FN(m, BOOL, GetLogicalProcessorInformation, void *, DWORD *);
	FN(m, DWORD, GetActiveProcessorCount, WORD);

	DWORD n = GetActiveProcessorCount(0), len = 0;
	CHECK(n >= 1);
	CHECK_EQ(GetActiveProcessorCount(1), 0);	/* there is one group */

	/* Ask for the size, then the entries: each carries its own size. */
	CHECK(!GetLogicalProcessorInformationEx(0xffff, NULL, &len));
	CHECK(len > 0);
	BYTE *buf = malloc(len);
	CHECK(buf != NULL);
	if (buf) {
		DWORD got = len, cores = 0, numa = 0, l3 = 0, groups = 0, off = 0;

		CHECK(GetLogicalProcessorInformationEx(0xffff, buf, &got));
		CHECK_EQ(got, len);
		while (off + 8 <= got) {
			const DWORD *e = (const DWORD *)(buf + off);

			CHECK(e[1] >= 8 && off + e[1] <= got);
			if (e[0] == 0)
				cores++;
			else if (e[0] == 1)
				numa++;
			else if (e[0] == 4)
				groups++;
			else if (e[0] == 2 && buf[off + 8] == 3)
				l3++;
			off += e[1];
		}
		CHECK_EQ(off, got);
		CHECK_EQ(cores, n);
		CHECK_EQ(numa, 1);
		CHECK_EQ(groups, 1);
		CHECK_EQ(l3, 1);
		free(buf);
	}
	/* Cores alone; a relationship that doesn't exist. */
	len = 0;
	CHECK(!GetLogicalProcessorInformationEx(0, NULL, &len));
	CHECK(len >= n * 8);
	CHECK(!GetLogicalProcessorInformationEx(77, NULL, &len));
	/* The older form. */
	len = 0;
	CHECK(!GetLogicalProcessorInformation(NULL, &len));
	CHECK(len > 0 && len % (sizeof(void *) == 8 ? 32 : 24) == 0);
	mod_free(m);
}

static void test_crypt32(void)
{
	struct module *m = mod_load("crypt32.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, HANDLE, CertOpenStore, LPCSTR, DWORD, ULONG_PTR, DWORD, const void *);
	FN(m, BOOL, CertCloseStore, HANDLE, DWORD);
	FN(m, const void *, CertEnumCertificatesInStore, HANDLE, const void *);
	FN(m, const void *, CertEnumCRLsInStore, HANDLE, const void *);
	FN(m, const void *, CertFindCertificateInStore, HANDLE, DWORD, DWORD, DWORD,
	   const void *, const void *);
	FN(m, BOOL, CertFreeCertificateContext, const void *);
	FN(m, BOOL, CertGetCertificateContextProperty, const void *, DWORD, void *,
	   DWORD *);
	FN(m, HANDLE, PFXImportCertStore, const void *, LPCWSTR, DWORD);
	struct module *k = mod_load("kernel32.dll", NULL);
	DWORD (WINAPI *last)(void) = get(k, "GetLastError");

	HANDLE s = CertOpenStore((LPCSTR)10 /* CERT_STORE_PROV_SYSTEM_W */, 0, 0,
				 0x10000, NULL);
	CHECK(s != NULL);
	CHECK(CertEnumCertificatesInStore(s, NULL) == NULL);
	CHECK_EQ(last(), 0x80092004u);
	CHECK(CertEnumCRLsInStore(s, NULL) == NULL);
	CHECK(CertFindCertificateInStore(s, 0x10001, 0, 0, NULL, NULL) == NULL);
	DWORD n = 0;
	CHECK(!CertGetCertificateContextProperty((void *)1, 3, NULL, &n));
	CHECK(CertFreeCertificateContext(NULL));
	CHECK(CertCloseStore(s, 0));
	CHECK(PFXImportCertStore(NULL, NULL, 0) == NULL);
	mod_free(k);
	mod_free(m);
}

static void test_d3d9(void)
{
	struct module *m = mod_load("d3d9.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, void *, Direct3DCreate9, UINT);
	FN(m, HRESULT, Direct3DCreate9Ex, UINT, void **);

	/* No adapter: what a decoder takes as "decode in software". */
	CHECK(Direct3DCreate9(32) == NULL);
	void *d3d = (void *)1;
	CHECK_EQ(Direct3DCreate9Ex(32, &d3d), (HRESULT)0x8876086A);
	CHECK(d3d == NULL);
	mod_free(m);
}

static unsigned WINAPI thread_body(void *arg)
{
	*(int *)arg = 77;
	return 5;
}

static void test_msvcrt(void)
{
	struct module *c = mod_load("msvcrt.dll", NULL);
	struct module *k = mod_load("kernel32.dll", NULL);
	CHECK(c && k);
	if (!c || !k)
		return;

	/* Threads. */
	CFN(c, uintptr_t, _beginthreadex, void *, unsigned, unsigned (WINAPI *)(void *),
	    void *, unsigned, unsigned *);
	FN(k, DWORD, WaitForSingleObject, HANDLE, DWORD);
	FN(k, BOOL, GetExitCodeThread, HANDLE, LPDWORD);
	FN(k, BOOL, CloseHandle, HANDLE);
	int value = 0;
	unsigned tid = 0;
	uintptr_t t = _beginthreadex(NULL, 0, thread_body, &value, 0, &tid);
	CHECK(t != 0);
	CHECK(tid != 0);
	CHECK_EQ(WaitForSingleObject((HANDLE)t, 10000), WAIT_OBJECT_0);
	DWORD code = 0;
	CHECK(GetExitCodeThread((HANDLE)t, &code));
	CHECK_EQ(code, 5);
	CHECK_EQ(value, 77);
	CloseHandle((HANDLE)t);

	/* Descriptors, over a Windows path. */
	CFN(c, int, _open, const char *, int, ...);
	CFN(c, int, _close, int);
	CFN(c, int, _read, int, void *, unsigned);
	CFN(c, int, _write, int, const void *, unsigned);
	CFN(c, long long, _lseeki64, int, long long, int);
	CFN(c, int, _dup, int);
	CFN(c, int, _dup2, int, int);
	CFN(c, int, _isatty, int);
	CFN(c, int, _setmode, int, int);
	CFN(c, intptr_t, _get_osfhandle, int);
	CFN(c, int, _unlink, const char *);
	CFN(c, int, _mkdir, const char *);
	CFN(c, int, _rmdir, const char *);
	CFN(c, int, _sopen, const char *, int, int, ...);

	CHECK_EQ(_mkdir("C:\\WINDOWS\\TEMP\\lowio"), 0);
	int fd = _open("C:\\WINDOWS\\TEMP\\lowio\\f.bin",
		       0x0002 | 0x0100 | 0x8000, 0600);	/* RDWR|CREAT|BINARY */
	CHECK(fd >= 3);
	CHECK_EQ(_write(fd, "hello world", 11), 11);
	CHECK_EQ(_lseeki64(fd, 6, 0), 6);
	char buf[8] = { 0 };
	CHECK_EQ(_read(fd, buf, 5), 5);
	CHECK_STR(buf, "world");
	CHECK_EQ(_setmode(fd, 0x4000), 0x8000);
	CHECK_EQ(_setmode(9999, 0x4000), -1);
	CHECK(!_isatty(fd));
	int copy = _dup(fd);
	CHECK(copy >= 3 && copy != fd);
	CHECK_EQ(_lseeki64(copy, 0, 1), 11);	/* shares the position */
	CHECK_EQ(_dup2(copy, copy + 20), 0);
	CHECK_EQ(_close(copy + 20), 0);
	CHECK_EQ(_close(copy), 0);
	CHECK_EQ(_close(fd), 0);
	CHECK_EQ(_close(fd), -1);
	CHECK_EQ(_get_osfhandle(0), -1);	/* no Win32 handle stands behind it */

	/* O_EXCL refuses an existing file; sopen's sharing mode is ignored. */
	CHECK_EQ(_open("C:\\WINDOWS\\TEMP\\lowio\\f.bin", 0x0100 | 0x0400, 0600), -1);
	fd = _sopen("C:\\WINDOWS\\TEMP\\lowio\\f.bin", 0, 0x40);
	CHECK(fd >= 3);
	CHECK_EQ(_close(fd), 0);
	CHECK_EQ(_unlink("C:\\WINDOWS\\TEMP\\lowio\\f.bin"), 0);
	CHECK_EQ(_unlink("C:\\WINDOWS\\TEMP\\lowio\\f.bin"), -1);
	CHECK_EQ(_rmdir("C:\\WINDOWS\\TEMP\\lowio"), 0);

	/* Time: UTC, nine ints in MSVC's order. */
	CFN(c, int *, gmtime, const time_t *);
	CFN(c, int *, __p__daylight, void);
	CFN(c, LONG *, __p__timezone, void);
	CFN(c, int *, __p__dstbias, void);
	CFN(c, void, _tzset, void);
	time_t when = 1700000000;	/* 2023-11-14 22:13:20 UTC, a Tuesday */
	int *tm = gmtime(&when);
	CHECK(tm != NULL);
	if (tm) {
		CHECK_EQ(tm[0], 20);	/* sec */
		CHECK_EQ(tm[1], 13);	/* min */
		CHECK_EQ(tm[2], 22);	/* hour */
		CHECK_EQ(tm[3], 14);	/* mday */
		CHECK_EQ(tm[4], 10);	/* mon, from 0 */
		CHECK_EQ(tm[5], 123);	/* years since 1900 */
		CHECK_EQ(tm[6], 2);	/* wday */
		CHECK_EQ(tm[7], 317);	/* yday */
		CHECK_EQ(tm[8], 0);	/* isdst */
	}
	_tzset();
	CHECK_EQ(*__p__daylight(), 0);
	CHECK_EQ(*__p__timezone(), 0);
	CHECK_EQ(*__p__dstbias(), 0);

	/* Strings, allocation, stdio accessors. */
	CFN(c, WCHAR *, wcsrchr, const WCHAR *, WCHAR);
	static const WCHAR path[] = { 'a', '\\', 'b', '\\', 'c', 0 };
	CHECK(wcsrchr(path, '\\') == path + 3);
	CHECK(wcsrchr(path, 'z') == NULL);
	CHECK(wcsrchr(path, 0) == path + 5);
	CFN(c, WCHAR *, wcschr, const WCHAR *, WCHAR);
	CFN(c, WCHAR *, wcsstr, const WCHAR *, const WCHAR *);
	CFN(c, WCHAR *, wcsncpy, WCHAR *, const WCHAR *, size_t);
	CFN(c, WCHAR *, wcsncat, WCHAR *, const WCHAR *, size_t);
	CFN(c, size_t, wcsspn, const WCHAR *, const WCHAR *);
	CFN(c, size_t, wcscspn, const WCHAR *, const WCHAR *);
	CFN(c, WCHAR *, wcspbrk, const WCHAR *, const WCHAR *);
	CFN(c, WCHAR *, _wcsdup, const WCHAR *);
	CFN(c, int, _wcsicmp, const WCHAR *, const WCHAR *);
	CFN(c, int, _wcsnicmp, const WCHAR *, const WCHAR *, size_t);
	CFN(c, WCHAR *, _wcslwr, WCHAR *);
	CFN(c, WCHAR *, _wcsupr, WCHAR *);
	static const WCHAR seps[] = { '\\', 'c', 0 }, bc[] = { 'b', '\\', 'c', 0 };
	static const WCHAR upper[] = { 'A', '\\', 'B', 0 }, none[] = { 0 };
	CHECK(wcschr(path, '\\') == path + 1);
	CHECK(wcschr(path, 'z') == NULL);
	CHECK(wcschr(path, 0) == path + 5);
	CHECK(wcsstr(path, bc) == path + 2);
	CHECK(wcsstr(path, upper) == NULL);
	CHECK(wcsstr(path, none) == path);
	CHECK_EQ(wcsspn(path, (const WCHAR[]){ 'a', '\\', 0 }), 2);
	CHECK_EQ(wcscspn(path, seps), 1);
	CHECK(wcspbrk(path, seps) == path + 1);
	CHECK(wcspbrk(path, (const WCHAR[]){ 'q', 0 }) == NULL);
	WCHAR wbuf[8];
	memset(wbuf, 0xff, sizeof(wbuf));
	CHECK(wcsncpy(wbuf, path, 3) == wbuf);
	CHECK(wbuf[2] == 'b' && wbuf[3] == 0xffff);	/* not ended */
	wcsncpy(wbuf, bc, 6);
	CHECK(wbuf[3] == 0 && wbuf[5] == 0 && wbuf[6] == 0xffff);
	wcsncat(wbuf, path, 2);
	CHECK(wbuf[3] == 'a' && wbuf[4] == '\\' && wbuf[5] == 0);
	CHECK_EQ(_wcsicmp(path, (const WCHAR[]){ 'A', '\\', 'B', '\\', 'C', 0 }), 0);
	CHECK(_wcsicmp(path, upper) > 0);
	CHECK_EQ(_wcsnicmp(path, upper, 3), 0);
	CFN(c, void, free, void *);
	WCHAR *dup = _wcsdup(path);
	CHECK(dup && !_wcsicmp(dup, path));
	_wcsupr(dup);
	CHECK(dup[0] == 'A' && dup[1] == '\\' && dup[4] == 'C');
	_wcslwr(dup);
	CHECK(dup[0] == 'a' && dup[4] == 'c');
	free(dup);	/* the guest's free: _wcsdup's block is the heap's */
	CFN(c, void *, malloc, size_t);
	CFN(c, size_t, _msize, void *);
	void *p = malloc(100);
	CHECK(_msize(p) >= 100);
	free(p);
	CFN(c, void *, __p__iob, void);
	CFN(c, int *, __p___mb_cur_max, void);
	CFN(c, void *, __iob_func, void);
	CHECK(__p__iob() == __iob_func());
	CHECK_EQ(*__p___mb_cur_max(), 1);
	unsigned *codepage = get(c, "__lc_codepage");
	CHECK_EQ(*codepage, 0);
	CFN(c, void, __setusermatherr, void *);
	__setusermatherr(NULL);

	/* kernel32's copies of ntdll's (msrle32.dll imports RtlMoveMemory). */
	FN(k, void, RtlMoveMemory, void *, const void *, SIZE_T);
	FN(k, void, RtlZeroMemory, void *, SIZE_T);
	FN(k, void, RtlFillMemory, void *, SIZE_T, BYTE);
	BYTE mem[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	RtlMoveMemory(mem + 1, mem, 4);		/* overlapping */
	CHECK(mem[0] == 1 && mem[1] == 1 && mem[4] == 4 && mem[5] == 6);
	RtlFillMemory(mem, 3, 0xab);
	CHECK(mem[0] == 0xab && mem[2] == 0xab && mem[3] == 3);
	RtlZeroMemory(mem + 4, 4);
	CHECK(mem[3] == 3 && mem[4] == 0 && mem[7] == 0);

	mod_free(k);
	mod_free(c);
}

/* MIDL's proxy/stub tables, as small as NdrDllRegisterProxy reads them. */
struct t_stub_vtbl {
	const GUID *piid;
	const void *server_info;
	ULONG dispatch_count;
	const void *dispatch_table;
};

struct t_proxy_file_info {
	const void *const *proxy_vtbls;
	const struct t_stub_vtbl *const *stub_vtbls;
	const char *const *names;
	const GUID *const *delegated;
	void *lookup;
	unsigned short table_size, table_version;
	const GUID *const *async;
	LONG_PTR filler[3];
};

/* A *ps.dll's DllRegisterServer: its interfaces, served by its factory. */
static void test_ndr_register_proxy(void)
{
	struct module *m = mod_load("rpcrt4.dll", NULL);
	struct module *adv = mod_load("advapi32.dll", NULL);
	CHECK(m && adv);
	if (!m || !adv)
		return;
	FN(m, LONG, NdrDllRegisterProxy, HMODULE, const void *, const GUID *);
	FN(m, LONG, NdrDllUnregisterProxy, HMODULE, const void *, const GUID *);
	FN(adv, LONG, RegGetValueA, HKEY, LPCSTR, LPCSTR, DWORD, LPDWORD, PVOID, LPDWORD);
	static const GUID i1 = { 0x11112222, 0x3333, 0x4444,
				 { 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc } };
	static const GUID i2 = { 0xa1b2c3d4, 0x0001, 0x0002,
				 { 1, 2, 3, 4, 5, 6, 7, 8 } };
	static const struct t_stub_vtbl s1 = { &i1, NULL, 7, NULL };
	static const struct t_stub_vtbl s2 = { &i2, NULL, 4, NULL };
	static const struct t_stub_vtbl *const stubs[] = { &s1, &s2, NULL };
	static const char *const names[] = { "IFirst", "ISecond", NULL };
	static const struct t_proxy_file_info file = { NULL, stubs, names, NULL,
						       NULL, 2, 2, NULL, { 0 } };
	static const struct t_proxy_file_info *const files[] = { &file, NULL };
	char buf[300];
	DWORD n = sizeof(buf);

	CHECK_EQ(NdrDllRegisterProxy((HMODULE)m->base, files, NULL), 0);
	CHECK_EQ(RegGetValueA(HKEY_CLASSES_ROOT,
			      "Interface\\{A1B2C3D4-0001-0002-0102-030405060708}",
			      NULL, RRF_RT_REG_SZ, NULL, buf, &n), 0);
	CHECK_STR(buf, "ISecond");
	n = sizeof(buf);
	/* No CLSID given: the factory's is the first interface's IID. */
	CHECK_EQ(RegGetValueA(HKEY_CLASSES_ROOT,
			      "Interface\\{A1B2C3D4-0001-0002-0102-030405060708}\\ProxyStubClsid32",
			      NULL, RRF_RT_REG_SZ, NULL, buf, &n), 0);
	CHECK_STR(buf, "{11112222-3333-4444-5566-778899AABBCC}");
	n = sizeof(buf);
	CHECK_EQ(RegGetValueA(HKEY_CLASSES_ROOT,
			      "Interface\\{11112222-3333-4444-5566-778899AABBCC}\\NumMethods",
			      NULL, RRF_RT_REG_SZ, NULL, buf, &n), 0);
	CHECK_STR(buf, "7");
	n = sizeof(buf);
	CHECK_EQ(RegGetValueA(HKEY_CLASSES_ROOT,
			      "CLSID\\{11112222-3333-4444-5566-778899AABBCC}\\InProcServer32",
			      "ThreadingModel", RRF_RT_REG_SZ, NULL, buf, &n), 0);
	CHECK_STR(buf, "Both");
	CHECK_EQ(NdrDllUnregisterProxy((HMODULE)m->base, files, NULL), 0);
	n = sizeof(buf);
	CHECK(RegGetValueA(HKEY_CLASSES_ROOT,
			   "Interface\\{11112222-3333-4444-5566-778899AABBCC}",
			   NULL, RRF_RT_REG_SZ, NULL, buf, &n) != 0);
	mod_free(adv);
	mod_free(m);
}

/* ntdll's native events, on kernel32's (cygwin1.dll makes them in DllMain). */
typedef struct {
	USHORT Length, MaximumLength;
	WCHAR *Buffer;
} TEST_UNICODE_STRING;

typedef struct {
	ULONG Length;
	HANDLE RootDirectory;
	TEST_UNICODE_STRING *ObjectName;
	ULONG Attributes;
	void *SecurityDescriptor, *SecurityQualityOfService;
} TEST_OBJECT_ATTRIBUTES;

static void test_nt_events(void)
{
	struct module *nt = mod_load("ntdll.dll", NULL);
	struct module *k = mod_load("kernel32.dll", NULL);
	CHECK(nt && k);
	if (!nt || !k)
		return;
	FN(nt, LONG, NtCreateEvent, HANDLE *, DWORD, TEST_OBJECT_ATTRIBUTES *, int, BOOLEAN);
	FN(nt, LONG, NtOpenEvent, HANDLE *, DWORD, TEST_OBJECT_ATTRIBUTES *);
	FN(nt, LONG, NtSetEvent, HANDLE, LONG *);
	FN(nt, LONG, NtResetEvent, HANDLE, LONG *);
	FN(k, DWORD, WaitForSingleObject, HANDLE, DWORD);
	FN(k, BOOL, CloseHandle, HANDLE);
	WCHAR path[] = { '\\', 'B', 'a', 's', 'e', 'N', 'a', 'm', 'e', 'd', 'O',
			 'b', 'j', 'e', 'c', 't', 's', '\\', 'c', 'y', 'g', 0 };
	TEST_UNICODE_STRING us = { sizeof(path) - 2, sizeof(path), path };
	TEST_OBJECT_ATTRIBUTES oa = { sizeof(oa), NULL, &us, 0, NULL, NULL };
	HANDLE e = NULL, e2 = NULL, e3 = NULL;
	LONG prev = 7;

	CHECK_EQ(NtCreateEvent(&e, 0x1f0003, &oa, 0, 0), 0);
	CHECK(e != NULL);
	CHECK_EQ(WaitForSingleObject(e, 0), WAIT_TIMEOUT);
	CHECK_EQ(NtSetEvent(e, &prev), 0);
	CHECK_EQ(prev, 0);
	CHECK_EQ(NtSetEvent(e, &prev), 0);
	CHECK_EQ(prev, 1);			/* it was set already */
	CHECK_EQ(WaitForSingleObject(e, 0), WAIT_OBJECT_0);
	CHECK_EQ(WaitForSingleObject(e, 0), WAIT_OBJECT_0);	/* manual reset */
	CHECK_EQ(NtResetEvent(e, NULL), 0);
	CHECK_EQ(WaitForSingleObject(e, 0), WAIT_TIMEOUT);
	/*
	 * The same name again: with OBJ_OPENIF, the same event, and it says
	 * so; without, a collision.
	 */
	HANDLE clash = (HANDLE)1;
	CHECK_EQ(NtCreateEvent(&clash, 0x1f0003, &oa, 0, 0), (LONG)0xC0000035);
	CHECK(clash == NULL);
	oa.Attributes = 0x80;			/* OBJ_OPENIF */
	CHECK_EQ(NtCreateEvent(&e2, 0x1f0003, &oa, 0, 0), 0x40000000);
	oa.Attributes = 0;
	CHECK_EQ(NtOpenEvent(&e3, 0x1f0003, &oa), 0);
	/* By another case only with OBJ_CASE_INSENSITIVE. */
	path[18] = 'C'; path[19] = 'Y'; path[20] = 'G';
	HANDLE upper = NULL;
	CHECK_EQ(NtOpenEvent(&upper, 0x1f0003, &oa), (LONG)0xC0000034);
	oa.Attributes = 0x40;			/* OBJ_CASE_INSENSITIVE */
	CHECK_EQ(NtOpenEvent(&upper, 0x1f0003, &oa), 0);
	CHECK(upper != NULL);
	CloseHandle(upper);
	oa.Attributes = 0;
	path[18] = 'c'; path[19] = 'y'; path[20] = 'g';
	/* A name that is a mutex's: the wrong type, opened or created. */
	FN(k, HANDLE, CreateMutexW, void *, BOOL, const WCHAR *);
	static const WCHAR mname[] = { 'n', 't', 'm', 't', 'x', 0 };
	WCHAR mpath[] = { '\\', 'n', 't', 'm', 't', 'x', 0 };
	TEST_UNICODE_STRING mus = { sizeof(mpath) - 2, sizeof(mpath), mpath };
	TEST_OBJECT_ATTRIBUTES moa = { sizeof(moa), NULL, &mus, 0, NULL, NULL };
	HANDLE mtx = CreateMutexW(NULL, FALSE, mname), wrong = NULL;
	CHECK(mtx != NULL);
	CHECK_EQ(NtOpenEvent(&wrong, 0x1f0003, &moa), (LONG)0xC0000024);
	CHECK_EQ(NtCreateEvent(&wrong, 0x1f0003, &moa, 0, 0), (LONG)0xC0000024);
	CHECK(wrong == NULL);
	CloseHandle(mtx);
	CHECK_EQ(NtSetEvent(e3, NULL), 0);
	CHECK_EQ(WaitForSingleObject(e, 0), WAIT_OBJECT_0);
	path[18] = 'x';
	HANDLE none = NULL;
	CHECK_EQ(NtOpenEvent(&none, 0x1f0003, &oa), (LONG)0xC0000034);
	CHECK_EQ(NtSetEvent(NULL, NULL), (LONG)0xC0000008);
	/* An auto-reset event, unnamed. */
	HANDLE a = NULL;
	CHECK_EQ(NtCreateEvent(&a, 0x1f0003, NULL, 1, 1), 0);
	CHECK_EQ(WaitForSingleObject(a, 0), WAIT_OBJECT_0);
	CHECK_EQ(WaitForSingleObject(a, 0), WAIT_TIMEOUT);
	CloseHandle(a);
	CloseHandle(e3);
	CloseHandle(e2);
	CloseHandle(e);
	mod_free(k);
	mod_free(nt);
}

/* ws2_32: Winsock for a machine with no network. */

#define WSAEINVAL 10022
#define WSAENOTSOCK 10038
#define WSANOTINITIALISED 10093
#define WSAHOST_NOT_FOUND 11001

static void test_winsock(void)
{
	struct module *m = mod_load("ws2_32.dll", NULL);
	struct module *alias = mod_load("wsock32.dll", NULL);
	CHECK(m != NULL && alias != NULL);
	if (!m)
		return;
	FN(m, int, WSAStartup, WORD, void *);
	FN(m, int, WSACleanup, void);
	FN(m, int, WSAGetLastError, void);
	FN(m, UINT_PTR, socket, int, int, int);
	FN(m, int, closesocket, UINT_PTR);
	FN(m, int, connect, UINT_PTR, const void *, int);
	FN(m, int, select, int, void *, void *, void *, const void *);
	FN(m, int, __WSAFDIsSet, UINT_PTR, void *);
	FN(m, int, getaddrinfo, const char *, const char *, const void *, void **);
	FN(m, void, freeaddrinfo, void *);
	FN(m, int, getnameinfo, const void *, int, char *, DWORD, char *, DWORD, int);
	FN(m, int, gethostname, char *, int);
	FN(m, int, inet_pton, int, const char *, void *);
	FN(m, const char *, inet_ntop, int, const void *, char *, SIZE_T);
	FN(m, unsigned short, htons, unsigned short);
	FN(m, DWORD, ntohl, DWORD);
	FN(m, DWORD, htonl, DWORD);
	FN(m, DWORD, inet_addr, const char *);
	FN(m, char *, inet_ntoa, DWORD);
	FN(m, void *, gethostbyname, const char *);
	struct { WORD ver, high; char d[257], s[129]; unsigned short a, b; char *v; } data;

	/* Nothing works before it is started. */
	CHECK_EQ(socket(2, 1, 6), ~(UINT_PTR)0);
	CHECK_EQ(WSAGetLastError(), WSANOTINITIALISED);
	CHECK_EQ(WSACleanup(), -1);
	CHECK_EQ(WSAStartup(0x0003, &data), 10092);	/* WSAVERNOTSUPPORTED: 3.0 */
	CHECK_EQ(WSAStartup(0x0202, &data), 0);
	CHECK_EQ(data.ver, 0x0202);
	CHECK_EQ(data.high, 0x0202);

	/* An unknown family, and handles that aren't sockets. */
	CHECK_EQ(socket(99, 1, 0), ~(UINT_PTR)0);
	CHECK_EQ(WSAGetLastError(), 10047);	/* WSAEAFNOSUPPORT */
	CHECK_EQ(closesocket(5), -1);
	CHECK_EQ(WSAGetLastError(), WSAENOTSOCK);
	CHECK_EQ(connect(5, NULL, 0), -1);
	CHECK_EQ(WSAGetLastError(), WSAENOTSOCK);
	CHECK_EQ(select(0, NULL, NULL, NULL, NULL), -1);
	CHECK_EQ(WSAGetLastError(), WSAEINVAL);
	struct { UINT n; UINT_PTR s[64]; } set = { 2, { 7, 9 } };
	CHECK_EQ(__WSAFDIsSet(9, &set), 1);
	CHECK_EQ(__WSAFDIsSet(8, &set), 0);

	/* The pure functions work. */
	CHECK_EQ(htons(0x1234), 0x3412);
	CHECK_EQ(ntohl(0x01020304), 0x04030201);
	CHECK_EQ(htonl(0x01020304), 0x04030201);
	CHECK_EQ(inet_addr("10.1.2.3"), 0x0302010a);
	CHECK_EQ(inet_addr("10.1.2.300"), 0xffffffffu);	/* INADDR_NONE */
	CHECK_STR(inet_ntoa(0x0302010a), "10.1.2.3");
	struct { char *name; char **aliases; short type, len; char **addrs; } *h =
		gethostbyname("10.1.2.3");
	CHECK(h && h->type == 2 && h->len == 4 && h->addrs[0] &&
	      !memcmp(h->addrs[0], "\x0a\x01\x02\x03", 4) && !h->addrs[1] &&
	      !strcmp(h->name, "10.1.2.3"));
	CHECK(gethostbyname("example.invalid") == NULL);
	CHECK(WSAGetLastError() == WSAHOST_NOT_FOUND || WSAGetLastError() == 11002);

	/*
	 * Codecs import wsock32 by ordinal (wmsdmoe2.dll: 8, htonl); its
	 * ordinals part from ws2_32's at 10.
	 */
	if (alias) {
		CHECK(mod_get_ordinal(alias, 8) == (void *)htonl);
		CHECK(mod_get_ordinal(m, 8) == (void *)htonl);
		CHECK(mod_get_ordinal(alias, 10) == (void *)inet_addr);
		CHECK(mod_get_ordinal(m, 11) == (void *)inet_addr);
		CHECK(mod_get_ordinal(m, 10) == get(m, "ioctlsocket"));
		CHECK(mod_get_ordinal(alias, 12) == get(m, "ioctlsocket"));
		CHECK(mod_get_ordinal(alias, 115) == (void *)WSAStartup);
	}
	BYTE addr[16];
	char text[64];
	CHECK_EQ(inet_pton(2, "192.168.1.20", addr), 1);
	CHECK(addr[0] == 192 && addr[3] == 20);
	CHECK_EQ(inet_pton(2, "300.1.1.1", addr), 0);
	CHECK_EQ(inet_pton(23, "::1", addr), 1);	/* Windows' AF_INET6 is 23 */
	CHECK(inet_ntop(23, addr, text, sizeof(text)) == text);
	CHECK_STR(text, "::1");
	CHECK_EQ(inet_pton(99, "x", addr), -1);
	char host[32];
	CHECK_EQ(gethostname(host, sizeof(host)), 0);
	CHECK(host[0] != 0);

	/* Numeric addresses resolve. */
	struct { int flags, family, type, proto; SIZE_T len; char *canon; void *addr; void *next; } *ai = NULL;
	void *res = NULL;
	CHECK_EQ(getaddrinfo("10.1.2.3", "8080", NULL, &res), 0);
	ai = res;
	CHECK(ai != NULL);
	if (ai) {
		struct { short family; unsigned short port; BYTE addr[4]; } *sa = ai->addr;
		char name[64], serv[16];

		CHECK_EQ(ai->family, 2);
		CHECK_EQ(ai->len, 16);
		CHECK_EQ(sa->family, 2);
		CHECK_EQ(sa->port, htons(8080));
		CHECK(sa->addr[0] == 10 && sa->addr[3] == 3);
		CHECK_EQ(getnameinfo(ai->addr, (int)ai->len, name, sizeof(name), serv,
				     sizeof(serv), 3 | 8), 0);
		CHECK_STR(name, "10.1.2.3");
		CHECK_STR(serv, "8080");
		freeaddrinfo(res);
	}
	CHECK_EQ(getaddrinfo("10.1.2.3", "no-such-service", NULL, &res), 10109);
	CHECK(res == NULL);

	CHECK_EQ(WSACleanup(), 0);
	CHECK_EQ(WSACleanup(), -1);
	if (alias)
		mod_free(alias);
	mod_free(m);
}

/* Real sockets, over loopback. */

struct ws_addr4 {
	short family;
	unsigned short port;
	BYTE addr[4];
	BYTE zero[8];
};

struct ws_fdset {
	UINT n;
	UINT_PTR s[64];
};

static void test_winsock_sockets(void)
{
	struct module *m = mod_load("ws2_32.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, int, WSAStartup, WORD, void *);
	FN(m, int, WSACleanup, void);
	FN(m, int, WSAGetLastError, void);
	FN(m, UINT_PTR, socket, int, int, int);
	FN(m, int, closesocket, UINT_PTR);
	FN(m, int, bind, UINT_PTR, const void *, int);
	FN(m, int, listen, UINT_PTR, int);
	FN(m, UINT_PTR, accept, UINT_PTR, void *, int *);
	FN(m, int, connect, UINT_PTR, const void *, int);
	FN(m, int, send, UINT_PTR, const char *, int, int);
	FN(m, int, recv, UINT_PTR, char *, int, int);
	FN(m, int, sendto, UINT_PTR, const char *, int, int, const void *, int);
	FN(m, int, recvfrom, UINT_PTR, char *, int, int, void *, int *);
	FN(m, int, shutdown, UINT_PTR, int);
	FN(m, int, getsockname, UINT_PTR, void *, int *);
	FN(m, int, getpeername, UINT_PTR, void *, int *);
	FN(m, int, setsockopt, UINT_PTR, int, int, const void *, int);
	FN(m, int, getsockopt, UINT_PTR, int, int, void *, int *);
	FN(m, int, ioctlsocket, UINT_PTR, LONG, ULONG *);
	FN(m, int, select, int, void *, void *, void *, const void *);
	FN(m, int, WSAPoll, void *, ULONG, int);
	FN(m, int, WSASend, UINT_PTR, const void *, DWORD, DWORD *, DWORD, void *, void *);
	FN(m, int, WSARecv, UINT_PTR, void *, DWORD, DWORD *, DWORD *, void *, void *);
	FN(m, int, getaddrinfo, const char *, const char *, const void *, void **);
	FN(m, void, freeaddrinfo, void *);
	struct { WORD ver, high; char d[257], s[129]; unsigned short a, b; char *v; } data;
	const UINT_PTR bad = ~(UINT_PTR)0;
	const LONG FIONBIO = (LONG)0x8004667e, FIONREAD = (LONG)0x4004667f;
	const int SOL = 0xffff;
	struct { LONG sec, usec; } five = { 5, 0 }, zero = { 0, 0 };
	struct ws_addr4 lo = { 2, 0, { 127, 0, 0, 1 }, { 0 } }, a, b;
	struct ws_fdset rs, ws, es;
	ULONG arg;
	char buf[64];
	int len, v;

	CHECK_EQ(WSAStartup(0x0202, &data), 0);

	/* A TCP listener on a port of the host's choosing. */
	UINT_PTR srv = socket(2, 1, 6);
	CHECK(srv != bad);
	UINT_PTR u = socket(2, 1, 6);
	CHECK_EQ(listen(u, 5), -1);	/* not bound */
	CHECK_EQ(WSAGetLastError(), WSAEINVAL);
	len = sizeof(a);
	CHECK_EQ(getsockname(u, &a, &len), -1);
	CHECK_EQ(WSAGetLastError(), WSAEINVAL);
	CHECK_EQ(closesocket(u), 0);
	CHECK_EQ(bind(srv, &lo, 8), -1);
	CHECK_EQ(WSAGetLastError(), 10014);	/* WSAEFAULT: too short */
	CHECK_EQ(bind(srv, &lo, sizeof(lo)), 0);
	len = 8;
	CHECK_EQ(getsockname(srv, &a, &len), -1);
	CHECK_EQ(WSAGetLastError(), 10014);
	len = sizeof(a);
	CHECK_EQ(getsockname(srv, &a, &len), 0);
	CHECK(len == 16 && a.family == 2 && a.port != 0 && a.addr[0] == 127);
	CHECK_EQ(listen(srv, 5), 0);

	/* A non-blocking connect would block, then select finds it writable. */
	UINT_PTR cli = socket(2, 1, 6);
	arg = 1;
	CHECK_EQ(ioctlsocket(cli, FIONBIO, &arg), 0);
	v = connect(cli, &a, sizeof(a));
	/* WSAEWOULDBLOCK, or done at once */
	CHECK(v == 0 || (v == -1 && WSAGetLastError() == 10035));
	ws.n = 1;
	ws.s[0] = cli;
	CHECK_EQ(select(0, NULL, &ws, NULL, &five), 1);
	CHECK(ws.n == 1 && ws.s[0] == cli);
	len = sizeof(b);
	UINT_PTR acc = accept(srv, &b, &len);
	CHECK(acc != bad);
	CHECK(len == 16 && b.family == 2 && b.addr[0] == 127);
	len = sizeof(b);
	CHECK_EQ(getpeername(cli, &b, &len), 0);
	CHECK(b.port == a.port);

	/* Data both ways, peeked, counted and read. */
	CHECK_EQ(send(cli, "hello", 5, 0), 5);
	rs.n = 1;
	rs.s[0] = acc;
	CHECK_EQ(select(0, &rs, NULL, NULL, &five), 1);
	CHECK_EQ(ioctlsocket(acc, FIONREAD, &arg), 0);
	CHECK_EQ(arg, 5);
	CHECK_EQ(recv(acc, buf, 2, 2 /* MSG_PEEK */), 2);
	CHECK_EQ(recv(acc, buf, sizeof(buf), 0), 5);
	CHECK(!memcmp(buf, "hello", 5));
	CHECK_EQ(recv(acc, buf, 1, 0x40), -1);	/* no such flag on Windows */
	CHECK_EQ(WSAGetLastError(), 10045);	/* WSAEOPNOTSUPP */
	CHECK_EQ(recv(cli, buf, sizeof(buf), 0), -1);	/* nothing yet */
	CHECK_EQ(WSAGetLastError(), 10035);
	rs.n = 1;
	rs.s[0] = cli;
	CHECK_EQ(select(0, &rs, NULL, NULL, &zero), 0);
	CHECK_EQ(rs.n, 0);
	struct { LONG sec, usec; } negative = { -1, 0 };
	rs.n = 1;
	rs.s[0] = cli;
	CHECK_EQ(select(0, &rs, NULL, NULL, &negative), -1);
	CHECK_EQ(WSAGetLastError(), WSAEINVAL);

	/* Options, in Windows' numbering. */
	v = 1;
	CHECK_EQ(setsockopt(cli, 6, 1 /* TCP_NODELAY */, &v, 4), 0);
	v = 0;
	len = 4;
	CHECK_EQ(getsockopt(cli, 6, 1, &v, &len), 0);
	CHECK(v != 0 && len == 4);
	v = 65536;
	CHECK_EQ(setsockopt(cli, SOL, 0x1002 /* SO_RCVBUF */, &v, 4), 0);
	v = 0;
	CHECK_EQ(getsockopt(cli, SOL, 0x1002, &v, &len), 0);
	CHECK_EQ(v, 65536);
	CHECK_EQ(getsockopt(cli, SOL, 0x1008 /* SO_TYPE */, &v, &len), 0);
	CHECK_EQ(v, 1);
	struct { unsigned short onoff, secs; } lg = { 1, 3 };
	CHECK_EQ(setsockopt(cli, SOL, 0x80 /* SO_LINGER */, &lg, sizeof(lg)), 0);
	memset(&lg, 0, sizeof(lg));
	len = sizeof(lg);
	CHECK_EQ(getsockopt(cli, SOL, 0x80, &lg, &len), 0);
	CHECK(lg.onoff == 1 && lg.secs == 3 && len == 4);
	len = 4;
	CHECK_EQ(getsockopt(cli, SOL, ~0x80 /* SO_DONTLINGER */, &v, &len), 0);
	CHECK_EQ(v, 0);
	v = 1;
	CHECK_EQ(setsockopt(cli, SOL, ~0x80, &v, 4), 0);
	CHECK_EQ(getsockopt(cli, SOL, 0x80, &lg, &len), 0);
	CHECK_EQ(lg.onoff, 0);
	v = 1500;
	CHECK_EQ(setsockopt(cli, SOL, 0x1006 /* SO_RCVTIMEO */, &v, 4), 0);
	v = 0;
	CHECK_EQ(getsockopt(cli, SOL, 0x1006, &v, &len), 0);
	CHECK_EQ(v, 1500);
	CHECK_EQ(getsockopt(cli, 1234, 1, &v, &len), -1);
	CHECK_EQ(WSAGetLastError(), WSAEINVAL);
	CHECK_EQ(getsockopt(cli, SOL, 0x7777, &v, &len), -1);
	CHECK_EQ(WSAGetLastError(), 10042);	/* WSAENOPROTOOPT */
	len = 2;
	CHECK_EQ(getsockopt(cli, SOL, 0x1008, &v, &len), -1);
	CHECK_EQ(WSAGetLastError(), 10014);

	/* A blocking receive that runs out its SO_RCVTIMEO has timed out. */
	v = 200;
	CHECK_EQ(setsockopt(acc, SOL, 0x1006, &v, 4), 0);
	CHECK_EQ(recv(acc, buf, sizeof(buf), 0), -1);
	CHECK_EQ(WSAGetLastError(), 10060);	/* WSAETIMEDOUT */
	v = 0;
	CHECK_EQ(setsockopt(acc, SOL, 0x1006, &v, 4), 0);

	/* Urgent data is POLLRDBAND to WSAPoll. */
	CHECK_EQ(send(cli, "!", 1, 1 /* MSG_OOB */), 1);
	struct { UINT_PTR fd; short events, revents; } oob = { acc, 0x200, 0 };
	CHECK_EQ(WSAPoll(&oob, 1, 5000), 1);
	CHECK_EQ(oob.revents, 0x200);
	CHECK_EQ(recv(acc, buf, 1, 1), 1);
	CHECK_EQ(buf[0], '!');

	/* Scatter/gather, done at once. */
	struct { ULONG len; char *buf; } wb[2] = { { 2, "ab" }, { 2, "cd" } }, rb;
	DWORD n = 0, flags = 8;	/* MSG_WAITALL */
	CHECK_EQ(WSASend(cli, wb, 2, &n, 0, NULL, NULL), 0);
	CHECK_EQ(n, 4);
	rb.len = 4;
	rb.buf = buf;
	/* Only wait for all four if all four went. */
	if (n == 4) {
		CHECK_EQ(WSARecv(acc, &rb, 1, &n, &flags, NULL, NULL), 0);
		CHECK(n == 4 && !memcmp(buf, "abcd", 4));
	}
	CHECK_EQ(WSASend(cli, wb, 1, &n, 0, (void *)buf, NULL), -1);
	CHECK_EQ(WSAGetLastError(), 10045);

	/* After SD_SEND the peer reads the end, and sending is refused. */
	CHECK_EQ(shutdown(cli, 1), 0);
	CHECK_EQ(recv(acc, buf, sizeof(buf), 0), 0);
	CHECK_EQ(send(cli, "x", 1, 0), -1);
	CHECK_EQ(WSAGetLastError(), 10058);	/* WSAESHUTDOWN */
	CHECK_EQ(closesocket(acc), 0);
	CHECK_EQ(closesocket(acc), -1);
	CHECK_EQ(WSAGetLastError(), WSAENOTSOCK);
	CHECK_EQ(closesocket(cli), 0);

	/*
	 * A refused non-blocking connect is an exception, not writable, and
	 * SO_ERROR says why, once. A bound socket that isn't listening refuses.
	 */
	UINT_PTR quiet = socket(2, 1, 6);
	struct ws_addr4 q = lo;
	CHECK_EQ(bind(quiet, &q, sizeof(q)), 0);
	len = sizeof(q);
	CHECK_EQ(getsockname(quiet, &q, &len), 0);
	cli = socket(2, 1, 6);
	arg = 1;
	CHECK_EQ(ioctlsocket(cli, FIONBIO, &arg), 0);
	CHECK_EQ(connect(cli, &q, sizeof(q)), -1);
	v = WSAGetLastError();
	CHECK(v == 10035 || v == 10061);
	if (v == 10035) {
		ws.n = 1;
		ws.s[0] = cli;
		es = ws;
		CHECK_EQ(select(0, NULL, &ws, &es, &five), 1);
		CHECK(ws.n == 0 && es.n == 1 && es.s[0] == cli);
		len = 4;
		CHECK_EQ(getsockopt(cli, SOL, 0x1007 /* SO_ERROR */, &v, &len), 0);
		CHECK_EQ(v, 10061);	/* WSAECONNREFUSED */
		CHECK_EQ(getsockopt(cli, SOL, 0x1007, &v, &len), 0);
		CHECK_EQ(v, 0);
	}
	CHECK_EQ(closesocket(cli), 0);

	/*
	 * Waited on for writing alone, a refused connect never shows, and
	 * select sleeps out its timeout rather than returning at once
	 * (FFmpeg's connect loop waits this way).
	 */
	cli = socket(2, 1, 6);
	arg = 1;
	CHECK_EQ(ioctlsocket(cli, FIONBIO, &arg), 0);
	connect(cli, &q, sizeof(q));
	struct { LONG sec, usec; } quarter = { 0, 250000 };
	struct timespec t0, t1;
	ws.n = 1;
	ws.s[0] = cli;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	CHECK_EQ(select(0, NULL, &ws, NULL, &quarter), 0);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	CHECK((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 >= 200);
	CHECK_EQ(ws.n, 0);
	es.n = 1;
	es.s[0] = cli;
	CHECK_EQ(select(0, NULL, NULL, &es, &five), 1);
	CHECK_EQ(closesocket(cli), 0);
	cli = socket(2, 1, 6);	/* and a blocking one fails outright */
	CHECK_EQ(connect(cli, &q, sizeof(q)), -1);
	CHECK_EQ(WSAGetLastError(), 10061);
	CHECK_EQ(closesocket(cli), 0);
	CHECK_EQ(closesocket(quiet), 0);
	CHECK_EQ(closesocket(srv), 0);

	/* UDP: a datagram too big for the buffer fills it and is WSAEMSGSIZE. */
	UINT_PTR u1 = socket(2, 2, 17), u2 = socket(2, 2, 17);
	CHECK(u1 != bad && u2 != bad);
	/* Unbound, there is nothing to receive on: refused, not waited for. */
	CHECK_EQ(recv(u1, buf, sizeof(buf), 0), -1);
	CHECK_EQ(WSAGetLastError(), WSAEINVAL);
	a = lo;
	b = lo;
	CHECK_EQ(bind(u1, &a, sizeof(a)), 0);
	CHECK_EQ(bind(u2, &b, sizeof(b)), 0);
	len = sizeof(a);
	CHECK_EQ(getsockname(u1, &a, &len), 0);
	len = sizeof(b);
	CHECK_EQ(getsockname(u2, &b, &len), 0);
	len = 4;
	CHECK_EQ(getsockopt(u1, SOL, 0x2003 /* SO_MAX_MSG_SIZE */, &v, &len), 0);
	CHECK_EQ(v, 65507);
	CHECK_EQ(sendto(u2, "0123456789", 10, 0, &a, sizeof(a)), 10);
	struct { UINT_PTR fd; short events, revents; } pf[2] = {
		{ u1, 0x100 /* POLLRDNORM */, 0 }, { 12345, 0x100, 0 },
	};
	CHECK_EQ(WSAPoll(pf, 2, 5000), 2);
	CHECK(pf[0].revents & 0x100);
	CHECK_EQ(pf[1].revents, 4);	/* POLLNVAL */
	/* An array with no socket at all is refused, even with no timeout. */
	CHECK_EQ(WSAPoll(&pf[1], 1, -1), -1);
	CHECK_EQ(WSAGetLastError(), 10022);
	/* Beside a socket that isn't ready, it still returns at once. */
	struct { UINT_PTR fd; short events, revents; } pq[2] = {
		{ u1, 0x100, 0 }, { 12345, 0x100, 0 },
	};
	CHECK_EQ(recvfrom(u1, buf, sizeof(buf), 0, NULL, NULL), 10);
	CHECK_EQ(WSAPoll(pq, 2, -1), 1);
	CHECK_EQ(pq[0].revents, 0);
	CHECK_EQ(pq[1].revents, 4);
	CHECK_EQ(sendto(u2, "0123456789", 10, 0, &a, sizeof(a)), 10);
	struct ws_addr4 from;
	len = 8;
	CHECK_EQ(recvfrom(u1, buf, sizeof(buf), 0, &from, &len), -1);
	CHECK_EQ(WSAGetLastError(), 10014);
	memset(buf, 0, sizeof(buf));
	len = sizeof(from);
	CHECK_EQ(recvfrom(u1, buf, 4, 0, &from, &len), -1);
	CHECK_EQ(WSAGetLastError(), 10040);	/* WSAEMSGSIZE */
	CHECK(!memcmp(buf, "0123", 4));
	CHECK_EQ(sendto(u2, "abc", 3, 0, &a, sizeof(a)), 3);
	len = sizeof(from);
	memset(&from, 0, sizeof(from));
	CHECK_EQ(recvfrom(u1, buf, sizeof(buf), 0, &from, &len), 3);
	CHECK(len == 16 && from.family == 2 && from.port == b.port);
	arg = 1;
	CHECK_EQ(ioctlsocket(u1, FIONBIO, &arg), 0);
	CHECK_EQ(recv(u1, buf, sizeof(buf), 0), -1);
	CHECK_EQ(WSAGetLastError(), 10035);
	CHECK_EQ(ioctlsocket(u1, 0x1234, &arg), -1);
	CHECK_EQ(WSAGetLastError(), WSAEINVAL);
	CHECK_EQ(closesocket(u1), 0);
	CHECK_EQ(closesocket(u2), 0);

	/* IPv6 sockets are IPv6-only unless asked otherwise, as on Windows. */
	UINT_PTR s6 = socket(23, 1, 6);
	if (s6 != bad) {
		v = 0;
		len = 4;
		CHECK_EQ(getsockopt(s6, 41, 27 /* IPV6_V6ONLY */, &v, &len), 0);
		CHECK_EQ(v, 1);
		CHECK_EQ(closesocket(s6), 0);
	}

	/*
	 * localhost, asked for as IPv4 (a host may list ::1 first), but not
	 * as a numeric address.
	 */
	struct { int flags, family, type, proto; SIZE_T len; char *canon; void *addr; void *next; } *ai;
	struct { int flags, family, type, proto; SIZE_T len; char *canon; void *addr; void *next; } hints;
	void *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.family = 2;
	CHECK_EQ(getaddrinfo("localhost", "80", &hints, &res), 0);
	ai = res;
	CHECK(ai && ai->family == 2 && ((struct ws_addr4 *)ai->addr)->addr[0] == 127);
	freeaddrinfo(res);
	memset(&hints, 0, sizeof(hints));
	hints.flags = 4;	/* AI_NUMERICHOST */
	CHECK_EQ(getaddrinfo("localhost", "80", &hints, &res), WSAHOST_NOT_FOUND);

	/* Sockets want WSAStartup like everything else. */
	CHECK_EQ(WSACleanup(), 0);
	CHECK_EQ(socket(2, 1, 6), bad);
	CHECK_EQ(WSAGetLastError(), WSANOTINITIALISED);
	mod_free(m);
}

/*
 * Two selects waiting on the exceptions of one socket whose connect is still
 * pending: whichever settles the connect, both go on waiting for urgent data.
 * A listener with a full accept queue keeps the connect pending until the
 * queue is drained, so both are in their wait before it completes.
 */
static int (WINAPI *shared_select)(int, void *, void *, void *, const void *);
static UINT_PTR shared_sock;

static DWORD WINAPI shared_select_thread(LPVOID arg)
{
	struct ws_fdset es = { 1, { shared_sock } };
	struct { LONG sec, usec; } t = { 10, 0 };

	return (DWORD)shared_select(0, NULL, NULL, &es, &t);
}

static void test_winsock_select_shared(void)
{
	struct module *m = mod_load("ws2_32.dll", NULL);
	struct module *k = mod_load("kernel32.dll", NULL);
	CHECK(m != NULL && k != NULL);
	if (!m || !k)
		return;
	FN(m, int, WSAStartup, WORD, void *);
	FN(m, int, WSACleanup, void);
	FN(m, UINT_PTR, socket, int, int, int);
	FN(m, int, closesocket, UINT_PTR);
	FN(m, int, bind, UINT_PTR, const void *, int);
	FN(m, int, listen, UINT_PTR, int);
	FN(m, UINT_PTR, accept, UINT_PTR, void *, int *);
	FN(m, int, connect, UINT_PTR, const void *, int);
	FN(m, int, getsockname, UINT_PTR, void *, int *);
	FN(m, int, ioctlsocket, UINT_PTR, LONG, ULONG *);
	FN(m, int, send, UINT_PTR, const char *, int, int);
	FN(m, int, recv, UINT_PTR, char *, int, int);
	FN(k, HANDLE, CreateThread, LPSECURITY_ATTRIBUTES, SIZE_T,
	   LPTHREAD_START_ROUTINE, LPVOID, DWORD, LPDWORD);
	FN(k, DWORD, WaitForSingleObject, HANDLE, DWORD);
	FN(k, BOOL, GetExitCodeThread, HANDLE, LPDWORD);
	FN(k, BOOL, CloseHandle, HANDLE);
	struct { WORD ver, high; char d[257], s[129]; unsigned short a, b; char *v; } data;
	struct ws_addr4 lo = { 2, 0, { 127, 0, 0, 1 }, { 0 } }, a;
	ULONG arg = 1;
	char c = 0;
	int len = sizeof(a);

	CHECK_EQ(WSAStartup(0x0202, &data), 0);
	shared_select = (void *)get(m, "select");
	UINT_PTR srv = socket(2, 1, 6), fill = socket(2, 1, 6);
	CHECK_EQ(bind(srv, &lo, sizeof(lo)), 0);
	CHECK_EQ(listen(srv, 0), 0);
	CHECK_EQ(getsockname(srv, &a, &len), 0);
	/* One connection fills the queue; the next one waits behind it. */
	CHECK_EQ(connect(fill, &a, sizeof(a)), 0);
	shared_sock = socket(2, 1, 6);
	CHECK_EQ(ioctlsocket(shared_sock, 0x8004667e /* FIONBIO */, &arg), 0);
	CHECK_EQ(connect(shared_sock, &a, sizeof(a)), -1);
	HANDLE t[2];
	for (int i = 0; i < 2; i++)
		t[i] = CreateThread(NULL, 0, shared_select_thread, NULL, 0, NULL);
	usleep(300 * 1000);
	/* Draining the queue lets the pending connect through. */
	UINT_PTR a1 = accept(srv, NULL, NULL), a2 = accept(srv, NULL, NULL);
	CHECK(a1 != ~(UINT_PTR)0 && a2 != ~(UINT_PTR)0);
	usleep(300 * 1000);
	/* The connect is in; the selects are still waiting. */
	CHECK_EQ(WaitForSingleObject(t[0], 0), WAIT_TIMEOUT);
	CHECK_EQ(WaitForSingleObject(t[1], 0), WAIT_TIMEOUT);
	CHECK_EQ(send(a2, "!", 1, 1 /* MSG_OOB */), 1);
	for (int i = 0; i < 2; i++) {
		DWORD code = 0;
		CHECK_EQ(WaitForSingleObject(t[i], 15000), WAIT_OBJECT_0);
		CHECK(GetExitCodeThread(t[i], &code));
		CHECK_EQ(code, 1);
		CloseHandle(t[i]);
	}
	CHECK_EQ(recv(shared_sock, &c, 1, 1 /* MSG_OOB */), 1);
	CHECK_EQ(c, '!');
	closesocket(a1);
	closesocket(a2);
	closesocket(fill);
	closesocket(shared_sock);
	closesocket(srv);
	CHECK_EQ(WSACleanup(), 0);
	mod_free(m);
	mod_free(k);
}

/* What the host's own databases say, for the tests to compare against. */
static unsigned short host_http_port(void)
{
	struct servent *se = getservbyname("http", "tcp");

	return se ? (unsigned short)se->s_port : 0;
}

static int host_knows_udp(void)
{
	return getprotobyname("udp") != NULL;
}

/* Names, services and protocols, through the host's resolver. */
static void test_winsock_names(void)
{
	struct module *m = mod_load("ws2_32.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, int, WSAStartup, WORD, void *);
	FN(m, int, WSACleanup, void);
	FN(m, int, WSAGetLastError, void);
	FN(m, int, getaddrinfo, const char *, const char *, const void *, void **);
	FN(m, void, freeaddrinfo, void *);
	FN(m, int, GetAddrInfoW, const WCHAR *, const WCHAR *, const void *, void **);
	FN(m, void, FreeAddrInfoW, void *);
	FN(m, int, getnameinfo, const void *, int, char *, DWORD, char *, DWORD, int);
	FN(m, int, GetNameInfoW, const void *, int, WCHAR *, DWORD, WCHAR *, DWORD, int);
	FN(m, void *, gethostbyname, const char *);
	FN(m, void *, gethostbyaddr, const char *, int, int);
	FN(m, void *, getservbyname, const char *, const char *);
	FN(m, void *, getservbyport, int, const char *);
	FN(m, void *, getprotobyname, const char *);
	FN(m, void *, getprotobynumber, int);
	FN(m, unsigned short, htons, unsigned short);
	struct { WORD ver, high; char d[257], s[129]; unsigned short a, b; char *v; } data;
	struct wai { int flags, family, type, proto; SIZE_T len; char *canon; void *addr; struct wai *next; } hints, *ai;
	struct { char *name; char **aliases; short type, len; char **addrs; } *h;
	void *res = NULL;
	int err;

	CHECK_EQ(WSAStartup(0x0202, &data), 0);

	/* localhost comes from the host's hosts file, with its canonical name. */
	memset(&hints, 0, sizeof(hints));
	hints.flags = 2;	/* AI_CANONNAME */
	hints.family = 2;
	hints.type = 1;
	CHECK_EQ(getaddrinfo("localhost", "8080", &hints, &res), 0);
	ai = res;
	CHECK(ai && ai->family == 2 && ai->type == 1 && ai->len == 16 &&
	      ai->canon && ai->canon[0]);
	if (ai) {
		struct ws_addr4 *sa = ai->addr;

		CHECK(sa->family == 2 && sa->port == htons(8080) && sa->addr[0] == 127);
	}
	freeaddrinfo(res);

	/* Asked for no socket type, each address comes once, typeless. */
	CHECK_EQ(getaddrinfo("127.0.0.1", "80", NULL, &res), 0);
	ai = res;
	CHECK(ai && !ai->next && ai->type == 0 && ai->proto == 0);
	freeaddrinfo(res);

	/* Service names come from the host's services database. */
	unsigned short http_port = host_http_port();
	int hs = http_port != 0;
	struct { char *name; char **aliases;
#ifdef __x86_64__
		 char *proto; short port;
#else
		 short port; char *proto;
#endif
	} *se;
	if (hs) {
		CHECK_EQ(getaddrinfo("10.1.2.3", "http", NULL, &res), 0);
		ai = res;
		CHECK(ai && ((struct ws_addr4 *)ai->addr)->port == http_port);
		freeaddrinfo(res);
		se = getservbyname("http", "tcp");
		CHECK(se && !strcmp(se->name, "http") && !strcmp(se->proto, "tcp") &&
		      (unsigned short)se->port == http_port && se->aliases);
		se = getservbyport(http_port, "tcp");
		CHECK(se && !strcmp(se->name, "http"));
	}
	CHECK_EQ(getaddrinfo("10.1.2.3", "no-such-service", NULL, &res), 10109);
	CHECK(getservbyname("no-such-service", "tcp") == NULL);
	CHECK_EQ(WSAGetLastError(), 11004);	/* WSANO_DATA */

	struct { char *name; char **aliases; short proto; } *pe;
	if (host_knows_udp()) {
		pe = getprotobyname("udp");
		CHECK(pe && pe->proto == 17 && !strcmp(pe->name, "udp"));
		pe = getprotobynumber(17);
		CHECK(pe && !strcmp(pe->name, "udp"));
	}
	CHECK(getprotobyname("no-such-protocol") == NULL);

	/* Hosts: by name, by address, and the machine's own name. */
	h = gethostbyname("localhost");
	CHECK(h && h->type == 2 && h->len == 4 && h->addrs[0] &&
	      (BYTE)h->addrs[0][0] == 127 && h->aliases && h->name[0]);
	h = gethostbyname("seance");
	CHECK(h && h->type == 2 && h->addrs[0] != NULL);
	h = gethostbyaddr("\x7f\0\0\x01", 4, 2);
	CHECK(h && h->name && h->name[0]);
	CHECK(gethostbyaddr("\x7f\0\0\x01", 2, 2) == NULL);
	CHECK_EQ(WSAGetLastError(), 10014);
	CHECK_EQ(getaddrinfo("seance", NULL, NULL, &res), 0);
	freeaddrinfo(res);

	/* Addresses back to names, in Windows' NI_ numbering. */
	struct ws_addr4 lo = { 2, 0, { 127, 0, 0, 1 }, { 0 } };
	char host[1025], serv[32];
	lo.port = http_port ? http_port : htons(80);
	CHECK_EQ(getnameinfo(&lo, sizeof(lo), host, sizeof(host), serv, sizeof(serv),
			     4 /* NI_NAMEREQD */), 0);
	CHECK(host[0] && strcmp(host, "127.0.0.1") != 0);
	if (hs)
		CHECK_STR(serv, "http");
	CHECK_EQ(getnameinfo(&lo, sizeof(lo), host, sizeof(host), serv, sizeof(serv),
			     2 | 8 /* NI_NUMERICHOST | NI_NUMERICSERV */), 0);
	CHECK_STR(host, "127.0.0.1");
	CHECK_EQ(getnameinfo(&lo, sizeof(lo), host, 4, NULL, 0, 2), 10014);
	CHECK_EQ(getnameinfo(&lo, 8, host, sizeof(host), NULL, 0, 2), 10014);

	/* The wide forms. */
	WCHAR whost[64], wserv[16];
	memset(&hints, 0, sizeof(hints));
	hints.flags = 2;
	hints.family = 2;
	CHECK_EQ(GetAddrInfoW(u"localhost", u"80", &hints, &res), 0);
	ai = res;
	CHECK(ai && ai->canon && ((WCHAR *)ai->canon)[0] != 0 &&
	      ((struct ws_addr4 *)ai->addr)->port == htons(80));
	FreeAddrInfoW(res);
	CHECK_EQ(GetNameInfoW(&lo, sizeof(lo), whost, 64, wserv, 16, 2 | 8), 0);
	CHECK(!memcmp(whost, u"127.0.0.1", 20));
	CHECK_EQ(GetNameInfoW(&lo, sizeof(lo), whost, 4, NULL, 0, 2), 10014);

	/* An unknown name, as the resolver answers it. */
	err = getaddrinfo("example.invalid", "80", NULL, &res);
	CHECK(err == 11001 || err == 11002);	/* WSAHOST_NOT_FOUND, WSATRY_AGAIN */
	CHECK(res == NULL);
	CHECK_EQ(WSAGetLastError(), err);

	CHECK_EQ(WSACleanup(), 0);
	mod_free(m);
}

/* ncrypt, and the Direct3D family that isn't there. */

static void test_ncrypt_and_graphics(void)
{
	struct module *m = mod_load("ncrypt.dll", NULL);
	CHECK(m != NULL);
	if (m) {
		FN(m, LONG, BCryptGenRandom, void *, BYTE *, ULONG, ULONG);
		FN(m, LONG, NCryptOpenStorageProvider, void **, LPCWSTR, DWORD);
		FN(m, LONG, NCryptOpenKey, void *, void **, LPCWSTR, DWORD, DWORD);
		FN(m, LONG, NCryptFreeObject, void *);
		FN(m, LONG, NCryptSignHash, void *, void *, BYTE *, DWORD, BYTE *, DWORD,
		   DWORD *, DWORD);
		BYTE r[8];
		void *prov = (void *)1, *key = (void *)1;
		DWORD got = 5;

		/* It carries bcrypt's functions, and no key storage provider. */
		CHECK_EQ(BCryptGenRandom(NULL, r, sizeof(r), 2), 0);
		CHECK_EQ(NCryptOpenStorageProvider(&prov, NULL, 0), (LONG)0x80090029);
		CHECK(prov == NULL);
		CHECK_EQ(NCryptOpenKey(NULL, &key, NULL, 0, 0), (LONG)0x80090026);
		CHECK(key == NULL);
		CHECK_EQ(NCryptFreeObject(NULL), (LONG)0x80090026);
		CHECK_EQ(NCryptSignHash(NULL, NULL, r, 8, r, 8, &got, 0), (LONG)0x80090026);
		CHECK_EQ(got, 0);
		mod_free(m);
	}

	/* No adapter: every way in says so, with no object. */
	m = mod_load("dxva2.dll", NULL);
	CHECK(m != NULL);
	if (m) {
		FN(m, HRESULT, DXVA2CreateDirect3DDeviceManager9, UINT *, void **);
		UINT token = 7;
		void *mgr = (void *)1;

		CHECK_EQ(DXVA2CreateDirect3DDeviceManager9(&token, &mgr), (HRESULT)0x8876086A);
		CHECK(mgr == NULL);
		CHECK_EQ(token, 0);
		mod_free(m);
	}
	m = mod_load("d3d11.dll", NULL);
	CHECK(m != NULL);
	if (m) {
		FN(m, HRESULT, D3D11CreateDevice, void *, UINT, HMODULE, UINT, const UINT *,
		   UINT, UINT, void **, UINT *, void **);
		void *device = (void *)1, *context = (void *)1;
		UINT level = 9;

		CHECK_EQ(D3D11CreateDevice(NULL, 1, NULL, 0, NULL, 0, 7, &device, &level,
					   &context), (HRESULT)0x887A0004);
		CHECK(device == NULL && context == NULL);
		CHECK_EQ(level, 0);
		mod_free(m);
	}
	m = mod_load("dxgi.dll", NULL);
	CHECK(m != NULL);
	if (m) {
		FN(m, HRESULT, CreateDXGIFactory, const GUID *, void **);
		FN(m, HRESULT, CreateDXGIFactory1, const GUID *, void **);
		FN(m, HRESULT, CreateDXGIFactory2, UINT, const GUID *, void **);
		void *factory = (void *)1;

		CHECK_EQ(CreateDXGIFactory(NULL, &factory), (HRESULT)0x887A0004);
		CHECK(factory == NULL);
		CHECK_EQ(CreateDXGIFactory1(NULL, &factory), (HRESULT)0x887A0004);
		CHECK_EQ(CreateDXGIFactory2(0, NULL, &factory), (HRESULT)0x887A0004);
		mod_free(m);
	}
}

typedef void (CDECL *handler_fn)(int);

static int raised;

static void CDECL raise_handler(int sig)	/* called as a DLL's */
{
	raised = sig;
}

/* The CRT functions added with the rest of the real-world libraries. */
static void test_msvcrt_files(void)
{
	struct module *c = mod_load("msvcrt.dll", NULL);
	CHECK(c != NULL);
	if (!c)
		return;
	CFN(c, int, _mkdir, const char *);
	CFN(c, int, _rmdir, const char *);
	CFN(c, int, _unlink, const char *);
	CFN(c, int, _open, const char *, int, ...);
	CFN(c, int, _write, int, const void *, unsigned);
	CFN(c, int, _close, int);
	CFN(c, int, _stat, const char *, void *);
	CFN(c, int, _wstat, const WCHAR *, void *);
	CFN(c, int, _fstat, int, void *);
	CFN(c, intptr_t, _findfirst, const char *, void *);
	CFN(c, int, _findnext, intptr_t, void *);
	CFN(c, int, _findclose, intptr_t);
	CFN(c, intptr_t, _wfindfirst, const WCHAR *, void *);
	CFN(c, int, _wfindnext, intptr_t, void *);
	CFN(c, char *, _getcwd, char *, int);
	CFN(c, void, free, void *);
	CFN(c, void *, _wfopen, const WCHAR *, const WCHAR *);
	CFN(c, int, fclose, void *);
	CFN(c, WCHAR *, _wfullpath, WCHAR *, const WCHAR *, size_t);
	CFN(c, WCHAR *, _wgetenv, const WCHAR *);
	CFN(c, size_t, wcstombs, char *, const WCHAR *, size_t);
	CFN(c, size_t, mbstowcs, WCHAR *, const char *, size_t);
	CFN(c, handler_fn, signal, int, handler_fn);
	CFN(c, int, raise, int);
	CFN(c, int, _getmaxstdio, void);
	CFN(c, int, _setmaxstdio, int);
	CFN(c, int, _open_osfhandle, intptr_t, int);

	/* A file and a directory, to look at. */
	CHECK_EQ(_mkdir("C:\\WINDOWS\\TEMP\\crtfiles"), 0);
	int fd = _open("C:\\WINDOWS\\TEMP\\crtfiles\\a.txt", 0x0002 | 0x0100, 0640);
	CHECK(fd >= 3);
	CHECK_EQ(_write(fd, "twelve bytes", 12), 12);
	CHECK_EQ(_close(fd), 0);
	CHECK_EQ(_close(_open("C:\\WINDOWS\\TEMP\\crtfiles\\b.log", 0x0002 | 0x0100, 0600)), 0);

	/* struct _stat: dev, 16-bit ino, mode, nlink, uid, gid, rdev, size, times. */
	struct { uint32_t dev; uint16_t ino, mode; int16_t nlink, uid, gid; uint32_t rdev;
		 int32_t size, atime, mtime, ctime; } st;
	CHECK_EQ(sizeof(st), 36);
	CHECK_EQ(_stat("C:\\WINDOWS\\TEMP\\crtfiles\\a.txt", &st), 0);
	CHECK_EQ(st.size, 12);
	CHECK_EQ(st.mode & 0xf000, 0x8000);		/* _S_IFREG */
	CHECK_EQ(st.mode & 0x1c0, 0x180);		/* owner read and write */
	CHECK_EQ(st.nlink, 1);
	CHECK(st.mtime > 1600000000);
	CHECK_EQ(_stat("C:\\WINDOWS\\TEMP\\crtfiles", &st), 0);
	CHECK_EQ(st.mode & 0xf000, 0x4000);		/* _S_IFDIR */
	CHECK_EQ(_stat("C:\\WINDOWS\\TEMP\\crtfiles\\none", &st), -1);
	static const WCHAR wname[] = { 'C', ':', '\\', 'W', 'I', 'N', 'D', 'O', 'W', 'S',
		'\\', 'T', 'E', 'M', 'P', '\\', 'c', 'r', 't', 'f', 'i', 'l', 'e', 's', '\\',
		'a', '.', 't', 'x', 't', 0 };
	CHECK_EQ(_wstat(wname, &st), 0);
	CHECK_EQ(st.size, 12);
	fd = _open("C:\\WINDOWS\\TEMP\\crtfiles\\a.txt", 0);
	CHECK_EQ(_fstat(fd, &st), 0);
	CHECK_EQ(st.size, 12);
	CHECK_EQ(st.mode & 0xf000, 0x8000);
	CHECK_EQ(_close(fd), 0);

	/* _findfirst: names, sizes and attributes, ended by _findclose. */
	struct { unsigned attrib; int32_t tc, ta, tw; uint32_t size; char name[260]; } fd1;
	intptr_t h = _findfirst("C:\\WINDOWS\\TEMP\\crtfiles\\*.txt", &fd1);
	CHECK(h != -1);
	CHECK_STR(fd1.name, "a.txt");
	CHECK_EQ(fd1.size, 12);
	CHECK(!(fd1.attrib & 0x10));
	CHECK_EQ(_findnext(h, &fd1), -1);		/* only one .txt */
	CHECK_EQ(errno, ENOENT);
	CHECK_EQ(_findclose(h), 0);
	h = _findfirst("C:\\WINDOWS\\TEMP\\crtfiles\\*.*", &fd1);
	int names = 0;
	while (h != -1) {
		names++;
		if (_findnext(h, &fd1))
			break;
	}
	CHECK_EQ(names, 4);		/* ".", "..", a.txt, b.log */
	if (h != -1)
		_findclose(h);
	CHECK_EQ(_findfirst("C:\\WINDOWS\\TEMP\\crtfiles\\*.nothing", &fd1), -1);
	static const WCHAR wpat[] = { 'C', ':', '\\', 'W', 'I', 'N', 'D', 'O', 'W', 'S',
		'\\', 'T', 'E', 'M', 'P', '\\', 'c', 'r', 't', 'f', 'i', 'l', 'e', 's', '\\',
		'*', '.', 'l', 'o', 'g', 0 };
	struct { unsigned attrib; int32_t tc, ta, tw; uint32_t size; WCHAR name[260]; } wd;
	h = _wfindfirst(wpat, &wd);
	CHECK(h != -1);
	CHECK(wd.name[0] == 'b' && wd.name[1] == '.' && wd.name[3] == 'o');
	CHECK_EQ(_wfindnext(h, &wd), -1);
	if (h != -1)
		_findclose(h);

	/* _wfopen, and _wfullpath over the current directory. */
	static const WCHAR rb[] = { 'r', 'b', 0 };
	void *f = _wfopen(wname, rb);
	CHECK(f != NULL);
	if (f)
		fclose(f);
	WCHAR full[260];
	static const WCHAR rel[] = { 'x', '.', 'd', 'l', 'l', 0 };
	CHECK(_wfullpath(full, rel, 260) == full);
	CHECK(full[1] == ':' && full[2] == '\\');
	CHECK_EQ(full[wcslen16(full) - 1], 'l');
	CHECK(_wfullpath(full, rel, 3) == NULL);	/* too small */
	WCHAR *dyn = _wfullpath(NULL, rel, 0);
	CHECK(dyn != NULL);
	free(dyn);
	char cwd[260];
	CHECK(_getcwd(cwd, sizeof(cwd)) == cwd);
	CHECK(cwd[1] == ':' && cwd[2] == '\\');
	CHECK(_getcwd(cwd, 2) == NULL);
	char *allocated = _getcwd(NULL, 0);
	CHECK(allocated != NULL && !strcmp(allocated, cwd));
	free(allocated);

	/* The environment, as UTF-16; and the multibyte conversions. */
	setenv("SEANCE_WENV", "value", 1);
	static const WCHAR wvar[] = { 'S', 'E', 'A', 'N', 'C', 'E', '_', 'W', 'E', 'N', 'V', 0 };
	WCHAR *ev = _wgetenv(wvar);
	CHECK(ev != NULL && ev[0] == 'v' && ev[4] == 'e' && ev[5] == 0);
	static const WCHAR wnone[] = { 'N', 'O', 'P', 'E', 0 };
	CHECK(_wgetenv(wnone) == NULL);
	static const WCHAR hello[] = { 'h', 'e', 'l', 'l', 'o', 0 };
	char mb[16];
	CHECK_EQ(wcstombs(NULL, hello, 0), 5);
	CHECK_EQ(wcstombs(mb, hello, sizeof(mb)), 5);
	CHECK_STR(mb, "hello");
	CHECK_EQ(wcstombs(mb, hello, 3), 3);		/* what fits, unterminated */
	WCHAR wide[16];
	CHECK_EQ(mbstowcs(NULL, "hello", 0), 5);
	CHECK_EQ(mbstowcs(wide, "hello", 16), 5);
	CHECK(wide[0] == 'h' && wide[4] == 'o' && wide[5] == 0);

	/* signal and raise, in software. */
	CHECK(signal(2, raise_handler) == (handler_fn)0);	/* SIGINT: was SIG_DFL */
	CHECK_EQ(raise(2), 0);
	CHECK_EQ(raised, 2);
	raised = 0;
	CHECK(signal(2, (handler_fn)1) == (handler_fn)0);	/* the handler is used once */
	CHECK_EQ(raise(2), 0);					/* SIG_IGN */
	CHECK_EQ(raised, 0);
	CHECK(signal(77, raise_handler) == (handler_fn)-1);	/* not a signal */
	CHECK_EQ(raise(77), -1);

	/* The stdio limit is a number. */
	CHECK_EQ(_getmaxstdio(), 512);
	CHECK_EQ(_setmaxstdio(1024), 1024);
	CHECK_EQ(_getmaxstdio(), 1024);
	CHECK_EQ(_setmaxstdio(8), -1);
	CHECK_EQ(_open_osfhandle(0x1234, 0), -1);

	/* The descriptor takes the handle over: reading works through it, and
	 * the handle is closed, so only the descriptor is left to close. */
	{
		struct module *k = mod_load("kernel32.dll", NULL);
		FN(k, HANDLE, CreateFileA, LPCSTR, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
		FN(k, BOOL, CloseHandle, HANDLE);
		CFN(c, int, _read, int, void *, unsigned);
		char buf[16] = "";
		HANDLE h = CreateFileA("C:\\WINDOWS\\TEMP\\crtfiles\\a.txt", 0x80000000,
				       1, NULL, 3, 0x80, NULL);
		CHECK(h != INVALID_HANDLE_VALUE);
		int ofd = _open_osfhandle((intptr_t)h, 0);
		CHECK(ofd >= 3);
		CHECK_EQ(_read(ofd, buf, 12), 12);
		CHECK(!memcmp(buf, "twelve bytes", 12));
		CHECK(!CloseHandle(h));
		CHECK_EQ(_close(ofd), 0);
		mod_free(k);
	}

	CHECK_EQ(_unlink("C:\\WINDOWS\\TEMP\\crtfiles\\a.txt"), 0);
	CHECK_EQ(_unlink("C:\\WINDOWS\\TEMP\\crtfiles\\b.log"), 0);
	CHECK_EQ(_rmdir("C:\\WINDOWS\\TEMP\\crtfiles"), 0);
	mod_free(c);
}

/*
 * Memory comes back zeroed from malloc, operator new and HeapAlloc, as it
 * usually does from a fresh Windows heap: the Intel Quick Sync library, for
 * one, destroys a member it never initialised if its set-up fails.
 */
static void test_zeroed_allocation(void)
{
	struct module *c = mod_load("msvcrt.dll", NULL);
	struct module *k = mod_load("kernel32.dll", NULL);
	CHECK(c && k);
	if (!c || !k)
		return;
	CFN(c, void *, malloc, size_t);
	CFN(c, void, free, void *);
	void *(CDECL *operator_new)(size_t) = (void *(CDECL *)(size_t))get(c, OPERATOR_NEW);
	FN(k, HANDLE, GetProcessHeap, void);
	FN(k, LPVOID, HeapAlloc, HANDLE, DWORD, SIZE_T);
	FN(k, BOOL, HeapFree, HANDLE, DWORD, LPVOID);

	/* Dirty a block and give it back, so the next one is a reused one. */
	for (int round = 0; round < 3; round++) {
		BYTE *p = malloc(300);
		int clean = 1;

		memset(p, 0xaa, 300);
		free(p);
		p = malloc(300);
		for (int i = 0; i < 300; i++)
			clean &= p[i] == 0;
		CHECK(clean);
		free(p);

		p = operator_new(300);
		clean = 1;
		memset(p, 0xaa, 300);
		free(p);
		p = operator_new(300);
		for (int i = 0; i < 300; i++)
			clean &= p[i] == 0;
		CHECK(clean);
		free(p);

		p = HeapAlloc(GetProcessHeap(), 0, 300);
		clean = 1;
		memset(p, 0xaa, 300);
		HeapFree(GetProcessHeap(), 0, p);
		p = HeapAlloc(GetProcessHeap(), 0, 300);
		for (int i = 0; i < 300; i++)
			clean &= p[i] == 0;
		CHECK(clean);
		HeapFree(GetProcessHeap(), 0, p);
	}
	mod_free(k);
	mod_free(c);
}

/* crtdll.dll: msvcrt's functions, and its data under its own names. */
static void test_crtdll(void)
{
	struct module *c = mod_load("crtdll.dll", NULL);
	struct module *v = mod_load("msvcrt.dll", NULL);
	CHECK(c && v);
	if (!c || !v)
		return;
	CHECK(get(c, "memcpy") == get(v, "memcpy"));
	CHECK(get(c, "_stricmp") == get(v, "_stricmp"));
	CHECK(get(c, "_pctype_dll") == get(v, "_pctype"));
	CHECK(get(c, "__mb_cur_max_dll") == get(v, "__mb_cur_max"));
	CHECK_EQ(*(unsigned *)get(c, "_winver_dll"), 0x0501);
	CHECK_EQ(*(unsigned *)get(c, "_osver_dll"), 2600);
	CHECK(**(char ***)get(c, "_environ_dll") == NULL);
	mod_free(v);
	mod_free(c);
}

/* psapi.dll, and kernel32's K32 copies: the one process's modules. */
static void test_psapi(void)
{
	struct module *p = mod_load("psapi.dll", NULL);
	struct module *k = mod_load("kernel32.dll", NULL);
	CHECK(p && k);
	if (!p || !k)
		return;
	FN(p, BOOL, EnumProcessModules, HANDLE, HMODULE *, DWORD, DWORD *);
	FN(p, DWORD, GetModuleBaseNameA, HANDLE, HMODULE, LPSTR, DWORD);
	FN(p, DWORD, GetModuleBaseNameW, HANDLE, HMODULE, LPWSTR, DWORD);
	FN(p, DWORD, GetModuleFileNameExA, HANDLE, HMODULE, LPSTR, DWORD);
	FN(p, BOOL, GetModuleInformation, HANDLE, HMODULE, LPMODULEINFO, DWORD);
	FN(p, BOOL, GetProcessMemoryInfo, HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
	FN(p, BOOL, EnumProcesses, DWORD *, DWORD, DWORD *);
	FN(k, HANDLE, GetCurrentProcess, void);
	HANDLE self = GetCurrentProcess();
	HMODULE mods[256];
	DWORD needed = 0;

	CHECK(EnumProcessModules(self, mods, sizeof(mods), &needed));
	CHECK(needed >= 3 * sizeof(HMODULE) && needed <= sizeof(mods));
	int found = 0;
	for (DWORD i = 0; i < needed / sizeof(HMODULE); i++)
		found += mods[i] == (HMODULE)k->base;
	CHECK_EQ(found, 1);
	/* Asked with no room, it says how much. */
	DWORD again = 0;
	CHECK(EnumProcessModules(self, NULL, 0, &again) && again == needed);
	CHECK(!EnumProcessModules((HANDLE)0x1234, mods, sizeof(mods), &needed));

	char name[64];
	WCHAR wname[64];
	CHECK_EQ(GetModuleBaseNameA(self, (HMODULE)k->base, name, sizeof(name)), 12);
	CHECK_STR(name, "kernel32.dll");
	CHECK_EQ(GetModuleBaseNameW(self, (HMODULE)k->base, wname, 64), 12);
	CHECK(wname[0] == 'k' && wname[12] == 0);
	CHECK_EQ(GetModuleBaseNameA(self, (HMODULE)k->base, name, 5), 4);
	CHECK_STR(name, "kern");
	char path[300];
	CHECK(GetModuleFileNameExA(self, (HMODULE)k->base, path, sizeof(path)) > 12);
	CHECK(strstr(path, "kernel32.dll") != NULL);

	MODULEINFO mi;
	CHECK(GetModuleInformation(self, (HMODULE)k->base, &mi, sizeof(mi)));
	CHECK(mi.lpBaseOfDll == k->base && mi.SizeOfImage >= 0x1000);
	PROCESS_MEMORY_COUNTERS pmc;
	CHECK(GetProcessMemoryInfo(self, &pmc, sizeof(pmc)));
	CHECK(pmc.cb == sizeof(pmc) && pmc.WorkingSetSize > 0);
	DWORD pids[4];
	CHECK(EnumProcesses(pids, sizeof(pids), &needed) && needed == 4 &&
	      pids[0] == (DWORD)getpid());

	CHECK(get(k, "K32EnumProcessModules") == (void *)EnumProcessModules);
	CHECK(get(k, "K32GetModuleInformation") == (void *)GetModuleInformation);
	mod_free(k);
	mod_free(p);
}

/*
 * oledlg.dll's dialogs are cancelled, and found by Windows' ordinals
 * (vp7vfw.dll imports OleUIBusyA as #8); dbghelp.dll gives names back as
 * they are and has no symbols.
 */
static void test_oledlg_dbghelp(void)
{
	struct module *o = mod_load("oledlg.dll", NULL);
	struct module *d = mod_load("dbghelp.dll", NULL);
	CHECK(o && d);
	if (!o || !d)
		return;
	FN(o, UINT, OleUIBusyA, void *);
	FN(o, UINT, OleUIInsertObjectW, void *);
	FN(o, BOOL, OleUIAddVerbMenuA, void *, LPCSTR, HMENU, UINT, UINT, UINT,
	   BOOL, UINT, HMENU *);
	CHECK(mod_get_ordinal(o, 8) == (void *)OleUIBusyA);
	CHECK(mod_get_ordinal(o, 1) == (void *)OleUIAddVerbMenuA);
	CHECK(mod_get_ordinal(o, 12) == get(o, "OleUIChangeSourceA"));
	CHECK_EQ(OleUIBusyA(NULL), 2);			/* OLEUI_CANCEL */
	CHECK_EQ(OleUIInsertObjectW(NULL), 2);
	HMENU popup = (HMENU)1;
	CHECK(!OleUIAddVerbMenuA(NULL, NULL, NULL, 0, 0, 0, FALSE, 0, &popup));
	CHECK(popup == NULL);

	FN(d, DWORD, UnDecorateSymbolName, PCSTR, PSTR, DWORD, DWORD);
	FN(d, BOOL, SymInitialize, HANDLE, PCSTR, BOOL);
	FN(d, DWORD, SymSetOptions, DWORD);
	FN(d, DWORD, SymGetOptions, void);
	char out[8];
	CHECK_EQ(UnDecorateSymbolName("?f@@YAXXZ", out, sizeof(out), 0), 7);
	CHECK_STR(out, "?f@@YAX");
	CHECK_EQ(UnDecorateSymbolName("main", out, sizeof(out), 0), 4);
	CHECK_STR(out, "main");
	CHECK_EQ(UnDecorateSymbolName("main", out, 0, 0), 0);
	CHECK(!SymInitialize((HANDLE)-1, NULL, TRUE));
	CHECK_EQ(SymSetOptions(0x16), 0x16);
	CHECK_EQ(SymGetOptions(), 0x16);
}

/* netapi32.dll shares nothing (siaviref.dll lists the shares). */
static void test_netapi32(void)
{
	struct module *m = mod_load("netapi32.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, DWORD, NetShareEnum, LPWSTR, DWORD, BYTE **, DWORD, DWORD *,
	   DWORD *, DWORD *);
	FN(m, DWORD, NetApiBufferAllocate, DWORD, void **);
	FN(m, DWORD, NetApiBufferFree, void *);
	BYTE *buf = (BYTE *)1;
	DWORD read = 9, total = 9, resume = 9;
	CHECK_EQ(NetShareEnum(NULL, 2, &buf, (DWORD)-1, &read, &total, &resume), 0);
	CHECK(buf == NULL && !read && !total && !resume);
	CHECK_EQ(NetApiBufferFree(buf), 0);
	void *p = NULL;
	CHECK_EQ(NetApiBufferAllocate(16, &p), 0);
	CHECK(p != NULL);
	CHECK_EQ(NetApiBufferFree(p), 0);
}

/* _splitpath and _wsplitpath (siaviref.dll). */
static void test_splitpath(void)
{
	struct module *m = mod_load("msvcrt.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	CFN(m, void, _splitpath, const char *, char *, char *, char *, char *);
	CFN(m, void, _wsplitpath, const WCHAR *, WCHAR *, WCHAR *, WCHAR *,
	    WCHAR *);
	char drive[8], dir[64], name[64], ext[16];

	_splitpath("C:\\dir\\sub/file.tar.gz", drive, dir, name, ext);
	CHECK_STR(drive, "C:");
	CHECK_STR(dir, "\\dir\\sub/");
	CHECK_STR(name, "file.tar");
	CHECK_STR(ext, ".gz");
	_splitpath("dir.d\\noext", drive, dir, name, ext);
	CHECK_STR(drive, "");
	CHECK_STR(dir, "dir.d\\");
	CHECK_STR(name, "noext");
	CHECK_STR(ext, "");
	_splitpath("a.avi", NULL, NULL, name, NULL);
	CHECK_STR(name, "a");

	static const WCHAR wpath[] = { 'D', ':', 'x', '\\', 'y', '.', 'z', 0 };
	WCHAR wd[8], wdir[16], wn[16], we[16];
	_wsplitpath(wpath, wd, wdir, wn, we);
	CHECK(wd[0] == 'D' && wd[1] == ':' && !wd[2]);
	CHECK(wdir[0] == 'x' && wdir[1] == '\\' && !wdir[2]);
	CHECK(wn[0] == 'y' && !wn[1]);
	CHECK(we[0] == '.' && we[1] == 'z' && !we[2]);

	/* _makepath (ffdshow.ax, from msvcr71). */
	struct module *m71 = mod_load("msvcr71.dll", NULL);
	CHECK(m71 != NULL);
	if (!m71)
		return;
	CFN(m71, void, _makepath, char *, const char *, const char *, const char *,
	    const char *);
	char path[128];
	_makepath(path, "C", "\\dir", "file", "avi");
	CHECK_STR(path, "C:\\dir\\file.avi");
	_makepath(path, NULL, "d/", "f", ".x");
	CHECK_STR(path, "d/f.x");
	_makepath(path, "", "", "f", NULL);
	CHECK_STR(path, "f");
	mod_free(m71);
}

/*
 * The functions codecs in the catalogue zip trapped on: Tool Help
 * (DivXDecH264), Read/WriteProcessMemory (dsfs), completion ports
 * (capavi32), mmio (ravi32), SHGetValue (vgmv2k2dx), class longs (the LEAD
 * encoders) and UnrealizeObject (dsvc).
 */
static void test_toolhelp(void)
{
	struct module *k = mod_load("kernel32.dll", NULL);
	CHECK(k != NULL);
	if (!k)
		return;
	FN(k, HANDLE, CreateToolhelp32Snapshot, DWORD, DWORD);
	FN(k, BOOL, Process32First, HANDLE, LPPROCESSENTRY32);
	FN(k, BOOL, Process32Next, HANDLE, LPPROCESSENTRY32);
	FN(k, BOOL, Process32FirstW, HANDLE, LPPROCESSENTRY32W);
	FN(k, BOOL, Module32First, HANDLE, LPMODULEENTRY32);
	FN(k, BOOL, Module32Next, HANDLE, LPMODULEENTRY32);
	FN(k, BOOL, Module32FirstW, HANDLE, LPMODULEENTRY32W);
	FN(k, BOOL, Thread32First, HANDLE, LPTHREADENTRY32);
	FN(k, BOOL, Thread32Next, HANDLE, LPTHREADENTRY32);
	FN(k, BOOL, CloseHandle, HANDLE);
	FN(k, DWORD, GetLastError, void);
	FN(k, DWORD, GetCurrentThreadId, void);

	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPALL, 0);
	CHECK(s != INVALID_HANDLE_VALUE);
	PROCESSENTRY32 pe = { .dwSize = sizeof(pe) };
	CHECK(Process32First(s, &pe));
	CHECK_EQ(pe.th32ProcessID, (DWORD)getpid());
	CHECK_STR(pe.szExeFile, "seance.exe");
	CHECK(!Process32Next(s, &pe));
	CHECK_EQ(GetLastError(), ERROR_NO_MORE_FILES);
	PROCESSENTRY32W pw = { .dwSize = sizeof(pw) };
	CHECK(Process32FirstW(s, &pw) && pw.szExeFile[0] == 's');
	/* Too small a dwSize is refused. */
	pe.dwSize = 8;
	CHECK(!Process32First(s, &pe));
	CHECK_EQ(GetLastError(), ERROR_BAD_LENGTH);

	MODULEENTRY32 me = { .dwSize = sizeof(me) };
	int n = 0, k32 = 0;
	for (BOOL ok = Module32First(s, &me); ok; ok = Module32Next(s, &me)) {
		n++;
		if (me.hModule == (HMODULE)k->base) {
			k32++;
			CHECK_STR(me.szModule, "kernel32.dll");
			CHECK(strstr(me.szExePath, "kernel32.dll") != NULL);
			CHECK(me.modBaseAddr == k->base && me.modBaseSize >= 0x1000);
		}
	}
	CHECK(n >= 2);
	CHECK_EQ(k32, 1);
	MODULEENTRY32W mw = { .dwSize = sizeof(mw) };
	CHECK(Module32FirstW(s, &mw) && mw.szModule[0]);

	THREADENTRY32 te = { .dwSize = sizeof(te) };
	CHECK(Thread32First(s, &te));
	CHECK_EQ(te.th32ThreadID, GetCurrentThreadId());
	CHECK_EQ(te.th32OwnerProcessID, (DWORD)getpid());
	CHECK(!Thread32Next(s, &te));
	CHECK(CloseHandle(s));

	/* A process-only snapshot has no modules. */
	s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	CHECK(!Module32First(s, &me));
	CHECK(!Thread32First(s, &te));
	CloseHandle(s);
	mod_free(k);
}

static void test_process_memory(void)
{
	struct module *k = mod_load("kernel32.dll", NULL);
	if (!k)
		return;
	FN(k, BOOL, ReadProcessMemory, HANDLE, LPCVOID, LPVOID, SIZE_T, SIZE_T *);
	FN(k, BOOL, WriteProcessMemory, HANDLE, LPVOID, LPCVOID, SIZE_T, SIZE_T *);
	FN(k, LPVOID, VirtualAlloc, LPVOID, SIZE_T, DWORD, DWORD);
	FN(k, BOOL, VirtualFree, LPVOID, SIZE_T, DWORD);
	FN(k, SIZE_T, VirtualQuery, LPCVOID, PMEMORY_BASIC_INFORMATION, SIZE_T);
	FN(k, SIZE_T, VirtualQueryEx, HANDLE, LPCVOID, PMEMORY_BASIC_INFORMATION,
	   SIZE_T);
	FN(k, DWORD, GetLastError, void);
	HANDLE self = (HANDLE)(LONG_PTR)-1;
	char src[] = "seance", dst[8] = "";
	SIZE_T n = 0;

	CHECK(ReadProcessMemory(self, src, dst, sizeof(src), &n));
	CHECK_EQ(n, sizeof(src));
	CHECK_STR(dst, "seance");
	/* A read that runs off the end of a mapping copies what it can. */
	BYTE *p = VirtualAlloc(NULL, 0x3000, MEM_RESERVE, PAGE_NOACCESS);
	CHECK(p != NULL);
	VirtualAlloc(p, 0x1000, MEM_COMMIT, PAGE_READWRITE);
	memset(p + 0xff0, 'x', 16);
	char buf[32];
	CHECK(!ReadProcessMemory(self, p + 0xff0, buf, 32, &n));
	CHECK_EQ(GetLastError(), ERROR_PARTIAL_COPY);
	CHECK_EQ(n, 16);
	CHECK(!ReadProcessMemory(self, NULL, buf, 4, &n) && n == 0);
	/* Writes reach read-only pages, as on Windows. */
	VirtualAlloc(p + 0x1000, 0x1000, MEM_COMMIT, PAGE_READONLY);
	CHECK(WriteProcessMemory(self, p + 0x1000, "abc", 4, &n) && n == 4);
	CHECK_STR((const char *)p + 0x1000, "abc");
	/* Across a read-write and a read-only page, each keeps its own. */
	CHECK(WriteProcessMemory(self, p + 0xffe, "wxyz", 4, &n) && n == 4);
	CHECK(!memcmp(p + 0xffe, "wxyz", 4));
	MEMORY_BASIC_INFORMATION mbi;
	CHECK(VirtualQuery(p, &mbi, sizeof(mbi)) && mbi.Protect == PAGE_READWRITE);
	CHECK(VirtualQuery(p + 0x1000, &mbi, sizeof(mbi)) &&
	      mbi.Protect == PAGE_READONLY);
	/* VirtualQueryEx on this process answers as VirtualQuery does. */
	MEMORY_BASIC_INFORMATION ex;
	CHECK_EQ(VirtualQueryEx(self, p + 0x1000, &ex, sizeof(ex)), sizeof(ex));
	CHECK(!memcmp(&ex, &mbi, sizeof(ex)));
	CHECK_EQ(VirtualQueryEx(self, p, &ex, sizeof(ex) - 1), 0);
	CHECK_EQ(GetLastError(), ERROR_BAD_ARGUMENTS);
	CHECK_EQ(VirtualQueryEx((HANDLE)0x1234, p, &ex, sizeof(ex)), 0);
	CHECK_EQ(GetLastError(), ERROR_INVALID_HANDLE);
	/* A range that runs into reserved memory writes nothing. */
	CHECK(!WriteProcessMemory(self, p + 0x1ffe, "1234", 4, &n) && n == 0);
	CHECK_EQ(GetLastError(), ERROR_PARTIAL_COPY);
	CHECK(p[0x1ffe] != '1');
	/* So does one whose source is bad. */
	memcpy(p, "qqqq", 4);
	CHECK(!WriteProcessMemory(self, p, NULL, 4, &n) && n == 0);
	CHECK(!WriteProcessMemory(self, p, p + 0x2000, 4, &n) && n == 0);
	CHECK(!memcmp(p, "qqqq", 4));
	CHECK(!WriteProcessMemory((HANDLE)0x1234, p, "a", 1, &n));
	/* A page that can't be made writable (a read-only file mapped shared)
	 * after a writable one: nothing is written to either. */
	char tmpl[] = "/tmp/vfw-wpm-XXXXXX";
	int fd = mkstemp(tmpl);
	CHECK(fd >= 0 && ftruncate(fd, 0x1000) == 0);
	int ro = open(tmpl, O_RDONLY);
	unlink(tmpl);
	close(fd);
	CHECK(ro >= 0 && mmap(p + 0x1000, 0x1000, PROT_READ, MAP_SHARED | MAP_FIXED,
			      ro, 0) == p + 0x1000);
	close(ro);
	memcpy(p + 0xffc, "mmmm", 4);
	CHECK(!WriteProcessMemory(self, p + 0xffc, "12345678", 8, &n) && n == 0);
	CHECK_EQ(GetLastError(), ERROR_PARTIAL_COPY);
	CHECK(!memcmp(p + 0xffc, "mmmm", 4));
	CHECK(VirtualQuery(p, &mbi, sizeof(mbi)) && mbi.Protect == PAGE_READWRITE);
	VirtualFree(p, 0, MEM_RELEASE);
	mod_free(k);
}

static void test_iocp(void)
{
	struct module *k = mod_load("kernel32.dll", NULL);
	if (!k)
		return;
	FN(k, HANDLE, CreateIoCompletionPort, HANDLE, HANDLE, ULONG_PTR, DWORD);
	FN(k, BOOL, PostQueuedCompletionStatus, HANDLE, DWORD, ULONG_PTR, LPOVERLAPPED);
	FN(k, BOOL, GetQueuedCompletionStatus, HANDLE, DWORD *, ULONG_PTR *,
	   LPOVERLAPPED *, DWORD);
	FN(k, BOOL, GetQueuedCompletionStatusEx, HANDLE, LPOVERLAPPED_ENTRY,
	   ULONG, ULONG *, DWORD, BOOL);
	FN(k, DWORD, WaitForSingleObject, HANDLE, DWORD);
	FN(k, BOOL, CloseHandle, HANDLE);
	FN(k, DWORD, GetLastError, void);
	FN(k, HANDLE, CreateFileA, LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES,
	   DWORD, DWORD, HANDLE);
	FN(k, BOOL, ReadFile, HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
	FN(k, BOOL, WriteFile, HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
	FN(k, HANDLE, CreateEventA, LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCSTR);
	FN(k, BOOL, ResetEvent, HANDLE);

	HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
	CHECK(port != NULL);
	DWORD bytes = 0;
	ULONG_PTR key = 0;
	OVERLAPPED ov, *got = &ov;
	CHECK(!GetQueuedCompletionStatus(port, &bytes, &key, &got, 0));
	CHECK_EQ(GetLastError(), WAIT_TIMEOUT);
	CHECK(got == NULL);
	CHECK_EQ(WaitForSingleObject(port, 0), WAIT_TIMEOUT);
	CHECK(PostQueuedCompletionStatus(port, 10, 1, &ov));
	CHECK(PostQueuedCompletionStatus(port, 20, 2, NULL));
	CHECK(PostQueuedCompletionStatus(port, 30, 3, NULL));
	CHECK_EQ(WaitForSingleObject(port, 0), WAIT_OBJECT_0);
	CHECK(GetQueuedCompletionStatus(port, &bytes, &key, &got, INFINITE));
	CHECK(bytes == 10 && key == 1 && got == &ov);
	OVERLAPPED_ENTRY e[4];
	ULONG removed = 0;
	CHECK(GetQueuedCompletionStatusEx(port, e, 4, &removed, 0, FALSE));
	CHECK_EQ(removed, 2);
	CHECK(e[0].lpCompletionKey == 2 && e[1].dwNumberOfBytesTransferred == 30);
	/* Associating an overlapped file with the port gives the port back. */
	HANDLE f = CreateFileA("C:\\iocp.bin", GENERIC_READ | GENERIC_WRITE, 0,
			       NULL, CREATE_ALWAYS,
			       FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE,
			       NULL);
	CHECK(f != INVALID_HANDLE_VALUE);
	CHECK(CreateIoCompletionPort(f, port, 5, 0) == port);
	/* Once, only (capavi32 waits on the port for its reads). */
	CHECK(CreateIoCompletionPort(f, port, 6, 0) == NULL);
	CHECK_EQ(GetLastError(), ERROR_INVALID_PARAMETER);
	/* Its I/O queues a packet with the file's key, and sets the event. */
	HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
	OVERLAPPED wo = { .hEvent = ev };
	DWORD n = 0;
	CHECK(WriteFile(f, "abcdef", 6, &n, &wo));
	CHECK_EQ(WaitForSingleObject(ev, 0), WAIT_OBJECT_0);
	CHECK(wo.Internal == 0 && wo.InternalHigh == 6);
	got = NULL;
	CHECK(GetQueuedCompletionStatus(port, &bytes, &key, &got, 0));
	CHECK(bytes == 6 && key == 5 && got == &wo);
	char rb[4] = { 0 };
	OVERLAPPED ro = { .Offset = 2 };
	CHECK(ReadFile(f, rb, 3, &n, &ro));
	CHECK(GetQueuedCompletionStatus(port, &bytes, &key, &got, 0));
	CHECK(bytes == 3 && key == 5 && got == &ro && !memcmp(rb, "cde", 3));
	/* The event handle's low bit asks for no packet. */
	ResetEvent(ev);
	OVERLAPPED quiet = { .hEvent = (HANDLE)((UINT_PTR)ev | 1) };
	CHECK(ReadFile(f, rb, 1, &n, &quiet));
	CHECK_EQ(WaitForSingleObject(ev, 0), WAIT_OBJECT_0);
	CHECK(!GetQueuedCompletionStatus(port, &bytes, &key, &got, 0));
	/* A file that isn't overlapped queues nothing. */
	HANDLE sf = CreateFileA("C:\\iocp2.bin", GENERIC_READ | GENERIC_WRITE, 0,
				NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE,
				NULL);
	CHECK(CreateIoCompletionPort(sf, port, 7, 0) == port);
	OVERLAPPED so = { 0 };
	CHECK(WriteFile(sf, "x", 1, &n, &so));
	CHECK(!GetQueuedCompletionStatus(port, &bytes, &key, &got, 0));
	CHECK(CloseHandle(sf));
	/* A port made from the file directly; the file keeps it alive. */
	HANDLE port2 = CreateIoCompletionPort(f, NULL, 8, 0);
	CHECK(port2 == NULL);	/* f already has a port */
	HANDLE g = CreateFileA("C:\\iocp3.bin", GENERIC_READ | GENERIC_WRITE, 0,
			       NULL, CREATE_ALWAYS,
			       FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE,
			       NULL);
	port2 = CreateIoCompletionPort(g, NULL, 9, 0);
	CHECK(port2 != NULL);
	OVERLAPPED go = { 0 };
	CHECK(WriteFile(g, "y", 1, &n, &go));
	CHECK(GetQueuedCompletionStatus(port2, &bytes, &key, &got, 0));
	CHECK(key == 9 && got == &go);
	CHECK(CloseHandle(port2));
	CHECK(WriteFile(g, "z", 1, &n, &go));	/* no packet reader; no crash */
	CHECK(CloseHandle(g));
	CHECK(CloseHandle(ev));
	CHECK(CloseHandle(f));
	/* A handle that isn't a file is refused. */
	CHECK(CreateIoCompletionPort((HANDLE)0x1230, port, 5, 0) == NULL);
	CHECK_EQ(GetLastError(), ERROR_INVALID_HANDLE);
	CHECK(CreateIoCompletionPort(port, port, 5, 0) == NULL);
	CHECK(!PostQueuedCompletionStatus((HANDLE)0x1234, 0, 0, NULL));
	CHECK(CloseHandle(port));
	mod_free(k);
}

/* I/O procedures for the mmio tests: one that counts opens and reads
 * nothing, and one whose 4-byte writes fail. */
static int counted_opens;

static LRESULT WINAPI counting_proc(LPSTR p, UINT msg, LPARAM l1, LPARAM l2)
{
	if (msg == MMIOM_OPEN)
		counted_opens++;
	return 0;
}

static LRESULT WINAPI other_proc(LPSTR p, UINT msg, LPARAM l1, LPARAM l2)
{
	return 0;
}

static LRESULT WINAPI failing_proc(LPSTR p, UINT msg, LPARAM l1, LPARAM l2)
{
	MMIOINFO *mi = (MMIOINFO *)p;

	switch (msg) {
	case MMIOM_OPEN:
	case MMIOM_CLOSE:
		return 0;
	case MMIOM_WRITE:
	case MMIOM_WRITEFLUSH:
		if (l2 == 4)
			return -1;
		mi->lDiskOffset += (LONG)l2;
		return l2;
	case MMIOM_SEEK:
		mi->lDiskOffset = l2 == SEEK_SET ? (LONG)l1 :
				  mi->lDiskOffset + (LONG)l1;
		return mi->lDiskOffset;
	}
	return -1;
}

static void test_mmio_more(struct module *m, const char *root)
{
	FN(m, HMMIO, mmioOpenA, LPSTR, LPMMIOINFO, DWORD);
	FN(m, HMMIO, mmioOpenW, LPWSTR, LPMMIOINFO, DWORD);
	FN(m, MMRESULT, mmioClose, HMMIO, UINT);
	FN(m, LONG, mmioRead, HMMIO, HPSTR, LONG);
	FN(m, LONG, mmioWrite, HMMIO, const char *, LONG);
	FN(m, LONG, mmioSeek, HMMIO, LONG, int);
	FN(m, MMRESULT, mmioAscend, HMMIO, LPMMCKINFO, UINT);
	FN(m, MMRESULT, mmioDescend, HMMIO, LPMMCKINFO, const MMCKINFO *, UINT);
	FN(m, MMRESULT, mmioCreateChunk, HMMIO, LPMMCKINFO, UINT);
	FN(m, MMRESULT, mmioGetInfo, HMMIO, LPMMIOINFO, UINT);
	FN(m, MMRESULT, mmioSetInfo, HMMIO, const MMIOINFO *, UINT);
	FN(m, MMRESULT, mmioAdvance, HMMIO, LPMMIOINFO, UINT);
	FN(m, LPMMIOPROC, mmioInstallIOProcA, FOURCC, LPMMIOPROC, DWORD);
	struct module *k = mod_load("kernel32.dll", NULL);
	FN(k, HANDLE, CreateFileA, LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES,
	   DWORD, DWORD, HANDLE);
	FN(k, DWORD, SetFilePointer, HANDLE, LONG, PLONG, DWORD);
	FN(k, BOOL, CloseHandle, HANDLE);
	FN(k, BOOL, ReadFile, HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
	char path[512], got[64];
	BYTE disk[128];
	MMIOINFO info;
	FILE *f;
	size_t len;

	/* Through a 16-byte buffer: chunks and data across its edges. */
	char bname[128] = "C:\\mmio-buf.riff";
	memset(&info, 0, sizeof(info));
	info.cchBuffer = 16;
	HMMIO h = mmioOpenA(bname, &info, MMIO_CREATE | MMIO_READWRITE |
						MMIO_ALLOCBUF);
	CHECK(h != NULL);
	if (h) {
		MMCKINFO riff = { .fccType = mmioFOURCC('B', 'U', 'F', 'F') };
		MMCKINFO ck = { .ckid = mmioFOURCC('d', 'a', 't', 'a') };
		CHECK_EQ(mmioCreateChunk(h, &riff, MMIO_CREATERIFF), 0);
		CHECK_EQ(mmioCreateChunk(h, &ck, 0), 0);
		CHECK_EQ(mmioWrite(h, "abcdefghijklmnopqrstuvwxyz0123456789ABCD", 40), 40);
		CHECK_EQ(mmioAscend(h, &ck, 0), 0);
		CHECK_EQ(ck.cksize, 40);
		CHECK_EQ(mmioAscend(h, &riff, 0), 0);
		CHECK_EQ(riff.cksize, 52);
		CHECK_EQ(mmioSeek(h, 0, SEEK_SET), 0);
		MMCKINFO r2 = { .fccType = mmioFOURCC('B', 'U', 'F', 'F') };
		MMCKINFO c2 = { .ckid = mmioFOURCC('d', 'a', 't', 'a') };
		CHECK_EQ(mmioDescend(h, &r2, NULL, MMIO_FINDRIFF), 0);
		CHECK_EQ(mmioDescend(h, &c2, &r2, MMIO_FINDCHUNK), 0);
		CHECK_EQ(mmioRead(h, got, 40), 40);
		CHECK(!memcmp(got, "abcdefghijklmnopqrstuvwxyz0123456789ABCD", 40));
		CHECK_EQ(mmioSeek(h, 0, SEEK_END), 60);
		CHECK_EQ(mmioClose(h, 0), 0);
	}
	snprintf(path, sizeof(path), "%s/drive_c/mmio-buf.riff", root);
	len = (f = fopen(path, "rb")) ? fread(disk, 1, sizeof(disk), f) : 0;
	if (f)
		fclose(f);
	CHECK_EQ(len, 60);
	CHECK(!memcmp(disk, "RIFF\x34\0\0\0BUFFdata\x28\0\0\0abcd", 24));

	/* Filling the buffer directly: mmioGetInfo, mmioAdvance, mmioSetInfo. */
	char dname[128] = "C:\\mmio-direct.bin";
	memset(&info, 0, sizeof(info));
	info.cchBuffer = 8;
	h = mmioOpenA(dname, &info, MMIO_CREATE | MMIO_WRITE | MMIO_ALLOCBUF);
	CHECK(h != NULL);
	if (h) {
		MMIOINFO mi;
		CHECK_EQ(mmioGetInfo(h, &mi, 0), 0);
		CHECK(mi.pchBuffer && mi.cchBuffer == 8 &&
		      mi.pchEndWrite == mi.pchBuffer + 8);
		for (char c = 'a'; c < 'a' + 11; c++) {
			if (mi.pchNext == mi.pchEndWrite) {
				mi.dwFlags |= MMIO_DIRTY;
				CHECK_EQ(mmioAdvance(h, &mi, MMIO_WRITE), 0);
			}
			*mi.pchNext++ = c;
		}
		mi.dwFlags |= MMIO_DIRTY;
		CHECK_EQ(mmioSetInfo(h, &mi, 0), 0);
		CHECK_EQ(mmioClose(h, 0), 0);
	}
	snprintf(path, sizeof(path), "%s/drive_c/mmio-direct.bin", root);
	len = (f = fopen(path, "rb")) ? fread(disk, 1, sizeof(disk), f) : 0;
	if (f)
		fclose(f);
	CHECK_EQ(len, 11);
	CHECK(!memcmp(disk, "abcdefghijk", 11));
	/* And draining it, four bytes at a time. */
	memset(&info, 0, sizeof(info));
	info.cchBuffer = 4;
	h = mmioOpenA(dname, &info, MMIO_READ | MMIO_ALLOCBUF);
	CHECK(h != NULL);
	if (h) {
		MMIOINFO mi;
		size_t n = 0;
		CHECK_EQ(mmioGetInfo(h, &mi, 0), 0);
		while (n < sizeof(got)) {
			if (mi.pchNext == mi.pchEndRead) {
				CHECK_EQ(mmioAdvance(h, &mi, MMIO_READ), 0);
				if (mi.pchNext == mi.pchEndRead)
					break;
			}
			got[n++] = *mi.pchNext++;
		}
		CHECK_EQ(n, 11);
		CHECK(!memcmp(got, "abcdefghijk", 11));
		CHECK_EQ(mmioSetInfo(h, &mi, 0), 0);
		CHECK_EQ(mmioSeek(h, 0, SEEK_CUR), 11);
		mmioClose(h, 0);
	}
	/* Unbuffered, there is no buffer to advance. */
	h = mmioOpenA(dname, NULL, MMIO_READ);
	CHECK(h != NULL);
	if (h) {
		CHECK_EQ(mmioAdvance(h, NULL, MMIO_READ), MMIOERR_UNBUFFERED);
		mmioClose(h, 0);
	}

	/* No name: the file handle in adwInfo[0], from where it is, kept
	 * open with MMIO_FHOPEN. */
	HANDLE fh = CreateFileA("C:\\mmio-direct.bin", GENERIC_READ, 0, NULL,
				OPEN_EXISTING, 0, NULL);
	CHECK(fh != INVALID_HANDLE_VALUE);
	CHECK_EQ(SetFilePointer(fh, 4, NULL, FILE_BEGIN), 4);
	memset(&info, 0, sizeof(info));
	info.fccIOProc = FOURCC_DOS;
	info.adwInfo[0] = (DWORD)(ULONG_PTR)fh;
	h = mmioOpenA(NULL, &info, MMIO_READ);
	CHECK(h != NULL);
	if (h) {
		CHECK_EQ(mmioSeek(h, 0, SEEK_CUR), 4);
		CHECK_EQ(mmioRead(h, got, 3), 3);
		CHECK(!memcmp(got, "efg", 3));
		CHECK_EQ(mmioClose(h, MMIO_FHOPEN), 0);
	}
	DWORD rd = 0;
	CHECK(ReadFile(fh, got, 2, &rd, NULL) && rd == 2 && !memcmp(got, "hi", 2));
	CHECK(CloseHandle(fh));

	/* An installed procedure comes first, DOS's too. */
	counted_opens = 0;
	CHECK(mmioInstallIOProcA(FOURCC_DOS, counting_proc, MMIO_INSTALLPROC) ==
	      counting_proc);
	char nowhere[128] = "C:\\not-there.bin";
	h = mmioOpenA(nowhere, NULL, MMIO_READ);
	CHECK(h != NULL && counted_opens == 1);
	if (h)
		mmioClose(h, 0);
	CHECK(mmioInstallIOProcA(FOURCC_DOS, NULL, MMIO_REMOVEPROC) ==
	      counting_proc);
	CHECK(mmioOpenA(nowhere, NULL, MMIO_READ) == NULL);
	/* The latest installed is found, and removed, first. */
	FOURCC t1 = mmioFOURCC('T', 'S', 'T', '1');
	mmioInstallIOProcA(t1, counting_proc, MMIO_INSTALLPROC);
	mmioInstallIOProcA(t1, other_proc, MMIO_INSTALLPROC);
	CHECK(mmioInstallIOProcA(t1, NULL, MMIO_FINDPROC) == other_proc);
	CHECK(mmioInstallIOProcA(t1, NULL, MMIO_REMOVEPROC) == other_proc);
	CHECK(mmioInstallIOProcA(t1, NULL, MMIO_FINDPROC) == counting_proc);
	CHECK(mmioInstallIOProcA(t1, NULL, MMIO_REMOVEPROC) == counting_proc);
	CHECK(mmioInstallIOProcA(t1, NULL, MMIO_FINDPROC) == NULL);

	/* A failed size write leaves the chunk and the position as they were. */
	memset(&info, 0, sizeof(info));
	info.pIOProc = failing_proc;
	h = mmioOpenA(NULL, &info, MMIO_WRITE);
	CHECK(h != NULL);
	if (h) {
		MMCKINFO ck = { .ckid = mmioFOURCC('f', 'a', 'i', 'l') };
		CHECK_EQ(mmioCreateChunk(h, &ck, 0), 0);
		CHECK_EQ(mmioWrite(h, "abc", 3), 3);
		CHECK_EQ(mmioAscend(h, &ck, 0), MMIOERR_CANNOTWRITE);
		CHECK_EQ(ck.cksize, 0);
		CHECK(ck.dwFlags & MMIO_DIRTY);
		CHECK_EQ(mmioSeek(h, 0, SEEK_CUR), 11);
		mmioClose(h, 0);
	}

	/* MMIO_GETTEMP makes a name, and opens nothing. */
	char tmp[128] = "";
	memset(&info, 0, sizeof(info));
	CHECK(mmioOpenA(tmp, &info, MMIO_GETTEMP) == (HMMIO)MMSYSERR_NOERROR);
	CHECK_EQ(info.wErrorRet, 0);
	CHECK(tmp[0] && tmp[1] == ':' && strstr(tmp, "MMI"));
	char drive_tmp[128] = "C:F";
	CHECK(mmioOpenA(drive_tmp, NULL, MMIO_GETTEMP) == (HMMIO)MMSYSERR_NOERROR);
	CHECK(!strncmp(drive_tmp, "C:\\F", 4));

	/* MMIO_EXIST gives back the full name, A and W. */
	char rel[128] = "mmio-direct.bin";
	CHECK(mmioOpenA(rel, NULL, MMIO_EXIST) != NULL);
	CHECK_STR(rel, "C:\\mmio-direct.bin");
	WCHAR wrel[128] = { 'm', 'm', 'i', 'o', '-', 'd', 'i', 'r', 'e', 'c', 't',
			    '.', 'b', 'i', 'n', 0 };
	CHECK(mmioOpenW(wrel, NULL, MMIO_EXIST) != NULL);
	CHECK(wrel[0] == 'C' && wrel[1] == ':' && wrel[2] == '\\' && wrel[3] == 'm');

	/* A memory file is its own buffer: mmioGetInfo shows the block, and
	 * a caller writing straight into it is taken back. */
	FN(m, MMRESULT, mmioSetBuffer, HMMIO, LPSTR, LONG, UINT);
	char block[8] = "abcdefgh";
	memset(&info, 0, sizeof(info));
	info.fccIOProc = FOURCC_MEM;
	info.pchBuffer = block;
	info.cchBuffer = 8;
	h = mmioOpenA(NULL, &info, MMIO_READWRITE);
	CHECK(h != NULL);
	CHECK_EQ(mmioSeek(h, 2, SEEK_SET), 2);
	CHECK_EQ(mmioGetInfo(h, &info, 0), 0);
	CHECK(info.pchBuffer == block && info.cchBuffer == 8);
	CHECK(info.pchNext == block + 2 && info.pchEndRead == block + 8 &&
	      info.pchEndWrite == block + 8);
	*info.pchNext++ = 'X';
	info.dwFlags |= MMIO_DIRTY;
	CHECK_EQ(mmioSetInfo(h, &info, 0), 0);
	CHECK_EQ(mmioSeek(h, 0, SEEK_CUR), 3);
	CHECK(!memcmp(block, "abXdefgh", 8));
	/* A caller's block cannot grow. */
	CHECK_EQ(mmioAdvance(h, &info, MMIO_WRITE), MMIOERR_CANNOTEXPAND);
	/* mmioSetBuffer puts a new block in: reads come from it. */
	char block2[4] = "wxyz";
	CHECK_EQ(mmioSetBuffer(h, block2, 4, 0), 0);
	CHECK_EQ(mmioSeek(h, 0, SEEK_CUR), 3);
	CHECK_EQ(mmioRead(h, got, 4), 1);
	CHECK(got[0] == 'z');
	CHECK_EQ(mmioSeek(h, 0, SEEK_END), 4);
	/* With no buffer given, the data moves to one of our own. */
	CHECK_EQ(mmioSetBuffer(h, NULL, 6, 0), 0);
	CHECK_EQ(mmioSeek(h, 0, SEEK_SET), 0);
	CHECK_EQ(mmioRead(h, got, 8), 4);
	CHECK(!memcmp(got, "wxyz", 4));
	CHECK_EQ(mmioSetBuffer(h, NULL, 0, 0), MMSYSERR_INVALPARAM);
	mmioClose(h, 0);

	/* A block of our own grows by adwInfo[0] when mmioAdvance asks. */
	memset(&info, 0, sizeof(info));
	info.fccIOProc = FOURCC_MEM;
	info.cchBuffer = 4;
	info.adwInfo[0] = 4;
	h = mmioOpenA(NULL, &info, MMIO_CREATE | MMIO_READWRITE);
	CHECK(h != NULL);
	CHECK_EQ(mmioGetInfo(h, &info, 0), 0);
	CHECK_EQ(info.cchBuffer, 4);
	memcpy(info.pchNext, "1234", 4);
	info.pchNext += 4;
	info.dwFlags |= MMIO_DIRTY;
	CHECK_EQ(mmioAdvance(h, &info, MMIO_WRITE), 0);
	CHECK_EQ(info.cchBuffer, 8);
	CHECK(info.pchNext == info.pchBuffer + 4 &&
	      info.pchEndWrite == info.pchBuffer + 8);
	memcpy(info.pchNext, "56", 2);
	info.pchNext += 2;
	info.dwFlags |= MMIO_DIRTY;
	CHECK_EQ(mmioSetInfo(h, &info, 0), 0);
	CHECK_EQ(mmioSeek(h, 0, SEEK_SET), 0);
	CHECK_EQ(mmioRead(h, got, 16), 6);
	CHECK(!memcmp(got, "123456", 6));
	mmioClose(h, 0);
	mod_free(k);
}

static void test_mmio(const char *root)
{
	struct module *m = mod_load("winmm.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, HMMIO, mmioOpenA, LPSTR, LPMMIOINFO, DWORD);
	FN(m, MMRESULT, mmioClose, HMMIO, UINT);
	FN(m, LONG, mmioRead, HMMIO, HPSTR, LONG);
	FN(m, LONG, mmioWrite, HMMIO, const char *, LONG);
	FN(m, LONG, mmioSeek, HMMIO, LONG, int);
	FN(m, MMRESULT, mmioFlush, HMMIO, UINT);
	FN(m, MMRESULT, mmioDescend, HMMIO, LPMMCKINFO, const MMCKINFO *, UINT);
	FN(m, MMRESULT, mmioAscend, HMMIO, LPMMCKINFO, UINT);
	FN(m, MMRESULT, mmioCreateChunk, HMMIO, LPMMCKINFO, UINT);
	FN(m, FOURCC, mmioStringToFOURCCA, LPCSTR, UINT);
	FN(m, HMMIO, mmioOpenW, LPWSTR, LPMMIOINFO, DWORD);

	CHECK_EQ(mmioStringToFOURCCA("wav", MMIO_TOUPPER), mmioFOURCC('W', 'A', 'V', ' '));
	CHECK_EQ(mmioStringToFOURCCA("RIFFX", 0), FOURCC_RIFF);

	/* Writes a RIFF 'TEST' file with a 3-byte 'abcd' chunk in a LIST. */
	char name[128] = "C:\\mmio.riff";
	MMIOINFO info;
	memset(&info, 0, sizeof(info));
	HMMIO h = mmioOpenA(name, &info, MMIO_CREATE | MMIO_WRITE);
	CHECK(h != NULL);
	if (!h)
		goto out;
	MMCKINFO riff = { .fccType = mmioFOURCC('T', 'E', 'S', 'T') };
	MMCKINFO list = { .fccType = mmioFOURCC('l', 'i', 's', 't') };
	MMCKINFO ck = { .ckid = mmioFOURCC('a', 'b', 'c', 'd') };
	CHECK_EQ(mmioCreateChunk(h, &riff, MMIO_CREATERIFF), 0);
	CHECK_EQ(mmioCreateChunk(h, &list, MMIO_CREATELIST), 0);
	CHECK_EQ(mmioCreateChunk(h, &ck, 0), 0);
	CHECK_EQ(mmioWrite(h, "xyz", 3), 3);
	CHECK_EQ(mmioAscend(h, &ck, 0), 0);
	CHECK_EQ(ck.cksize, 3);
	CHECK_EQ(mmioAscend(h, &list, 0), 0);
	CHECK_EQ(mmioAscend(h, &riff, 0), 0);
	CHECK_EQ(riff.cksize, 4 + 12 + 8 + 4);
	CHECK_EQ(mmioFlush(h, 0), 0);
	CHECK_EQ(mmioClose(h, 0), 0);

	/* The bytes on disk. */
	char path[512];
	snprintf(path, sizeof(path), "%s/drive_c/mmio.riff", root);
	FILE *f = fopen(path, "rb");
	BYTE disk[64];
	size_t len = f ? fread(disk, 1, sizeof(disk), f) : 0;
	if (f)
		fclose(f);
	CHECK_EQ(len, 36);
	CHECK(!memcmp(disk, "RIFF\x1c\0\0\0TESTLIST\x10\0\0\0listabcd\x03\0\0\0xyz\0", 36));

	/* Reads it back, finding the chunks. */
	h = mmioOpenA(name, NULL, MMIO_READ);
	CHECK(h != NULL);
	MMCKINFO r2 = { .fccType = mmioFOURCC('T', 'E', 'S', 'T') }, l2, c2;
	CHECK_EQ(mmioDescend(h, &r2, NULL, MMIO_FINDRIFF), 0);
	CHECK_EQ(r2.dwDataOffset, 8);
	l2.fccType = mmioFOURCC('l', 'i', 's', 't');
	CHECK_EQ(mmioDescend(h, &l2, &r2, MMIO_FINDLIST), 0);
	c2.ckid = mmioFOURCC('n', 'o', 'n', 'e');
	CHECK_EQ(mmioDescend(h, &c2, &l2, MMIO_FINDCHUNK), MMIOERR_CHUNKNOTFOUND);
	CHECK_EQ(mmioSeek(h, l2.dwDataOffset + 4, SEEK_SET), (LONG)l2.dwDataOffset + 4);
	c2.ckid = mmioFOURCC('a', 'b', 'c', 'd');
	CHECK_EQ(mmioDescend(h, &c2, &l2, MMIO_FINDCHUNK), 0);
	char got[4] = "";
	CHECK_EQ(mmioRead(h, got, 3), 3);
	CHECK(!memcmp(got, "xyz", 3));
	CHECK_EQ(mmioAscend(h, &c2, 0), 0);
	CHECK_EQ(mmioSeek(h, 0, SEEK_CUR), 36);
	CHECK_EQ(mmioRead(h, got, 3), 0);
	mmioClose(h, 0);

	/* A memory file. */
	char mem[16] = "0123456789";
	memset(&info, 0, sizeof(info));
	info.fccIOProc = FOURCC_MEM;
	info.pchBuffer = mem;
	info.cchBuffer = 10;
	h = mmioOpenA(NULL, &info, MMIO_READWRITE);
	CHECK(h != NULL);
	CHECK_EQ(mmioSeek(h, 4, SEEK_SET), 4);
	CHECK_EQ(mmioRead(h, got, 3), 3);
	CHECK(!memcmp(got, "456", 3));
	CHECK_EQ(mmioWrite(h, "AB", 2), 2);
	CHECK(!memcmp(mem, "0123456AB9", 10));
	CHECK_EQ(mmioSeek(h, 0, SEEK_END), 10);
	CHECK_EQ(mmioRead(h, got, 3), 0);
	mmioClose(h, 0);

	/* A missing file. */
	memset(&info, 0, sizeof(info));
	char missing[] = "C:\\no-such.riff";
	CHECK(mmioOpenA(missing, &info, MMIO_READ) == NULL);
	CHECK_EQ(info.wErrorRet, MMIOERR_FILENOTFOUND);
	CHECK(mmioOpenA(name, NULL, MMIO_EXIST) != NULL);
	WCHAR wname[] = { 'C', ':', '\\', 'm', 'm', 'i', 'o', '.', 'r', 'i', 'f', 'f', 0 };
	h = mmioOpenW(wname, NULL, MMIO_READ);
	CHECK(h != NULL);
	if (h)
		mmioClose(h, 0);
	test_mmio_more(m, root);
out:
	mod_free(m);
}

static void test_sh_value(void)
{
	struct module *m = mod_load("shlwapi.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	FN(m, DWORD, SHSetValueA, HKEY, LPCSTR, LPCSTR, DWORD, LPCVOID, DWORD);
	FN(m, DWORD, SHGetValueA, HKEY, LPCSTR, LPCSTR, DWORD *, void *, DWORD *);
	FN(m, DWORD, SHGetValueW, HKEY, LPCWSTR, LPCWSTR, DWORD *, void *, DWORD *);
	FN(m, DWORD, SHDeleteValueA, HKEY, LPCSTR, LPCSTR);
	FN(m, DWORD, SHDeleteKeyA, HKEY, LPCSTR);
	const char *sub = "Software\\seance-test\\sh";
	DWORD v = 1234, type = 0, out = 0, cb = sizeof(out);

	CHECK_EQ(SHSetValueA(HKEY_CURRENT_USER, sub, "n", REG_DWORD, &v, 4), 0);
	CHECK_EQ(SHGetValueA(HKEY_CURRENT_USER, sub, "n", &type, &out, &cb), 0);
	CHECK(type == REG_DWORD && out == 1234 && cb == 4);
	CHECK_EQ(SHSetValueA(HKEY_CURRENT_USER, sub, "s", REG_SZ, "hello", 6), 0);
	char s[16];
	cb = sizeof(s);
	CHECK_EQ(SHGetValueA(HKEY_CURRENT_USER, sub, "s", &type, s, &cb), 0);
	CHECK_STR(s, "hello");
	WCHAR wsub[64], ws[16];
	size_t i = 0;
	for (; sub[i]; i++)
		wsub[i] = sub[i];
	wsub[i] = 0;
	WCHAR wn[] = { 's', 0 };
	cb = sizeof(ws);
	CHECK_EQ(SHGetValueW(HKEY_CURRENT_USER, wsub, wn, &type, ws, &cb), 0);
	CHECK(ws[0] == 'h' && ws[5] == 0);
	CHECK_EQ(SHDeleteValueA(HKEY_CURRENT_USER, sub, "n"), 0);
	cb = sizeof(out);
	CHECK_EQ(SHGetValueA(HKEY_CURRENT_USER, sub, "n", &type, &out, &cb),
		 ERROR_FILE_NOT_FOUND);
	CHECK_EQ(SHDeleteValueA(HKEY_CURRENT_USER, "Software\\no-such", "n"),
		 ERROR_FILE_NOT_FOUND);
	SHDeleteKeyA(HKEY_CURRENT_USER, "Software\\seance-test");
	mod_free(m);
}

static LRESULT WINAPI test_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
	return msg == 0x0081;	/* WM_NCCREATE goes on */
}

static void test_class_long(void)
{
	struct module *u = mod_load("user32.dll", NULL);
	struct module *g = mod_load("gdi32.dll", NULL);
	CHECK(u && g);
	if (!u || !g)
		return;
	FN(u, ATOM, RegisterClassA, const WNDCLASSA *);
	FN(u, BOOL, UnregisterClassA, LPCSTR, HINSTANCE);
	FN(u, HWND, CreateWindowExA, DWORD, LPCSTR, LPCSTR, DWORD, int, int, int,
	   int, HWND, HMENU, HINSTANCE, LPVOID);
	FN(u, BOOL, DestroyWindow, HWND);
	FN(u, DWORD, GetClassLongA, HWND, int);
	FN(u, DWORD, SetClassLongA, HWND, int, LONG);
	FN(u, WORD, GetClassWord, HWND, int);
	FN(g, BOOL, UnrealizeObject, HGDIOBJ);
	FN(g, HGDIOBJ, GetStockObject, int);

	WNDCLASSA wc;
	memset(&wc, 0, sizeof(wc));
	wc.style = 0x0002;
	wc.lpfnWndProc = test_wndproc;
	wc.cbClsExtra = 8;
	wc.cbWndExtra = 4;
	wc.lpszClassName = "SeanceClassLong";
	ATOM atom = RegisterClassA(&wc);
	CHECK(atom != 0);
	HWND w = CreateWindowExA(0, "SeanceClassLong", "", 0, 0, 0, 10, 10, NULL,
				 NULL, NULL, NULL);
	CHECK(w != NULL);
	CHECK_EQ(GetClassLongA(w, GCL_STYLE), 0x0002);
	CHECK_EQ(GetClassLongA(w, GCL_CBCLSEXTRA), 8);
	CHECK_EQ(GetClassLongA(w, GCL_CBWNDEXTRA), 4);
	CHECK_EQ(GetClassWord(w, GCW_ATOM), atom);
	CHECK_EQ(GetClassLongA(w, 4), 0);
	CHECK_EQ(SetClassLongA(w, 4, 0x1234), 0);
	CHECK_EQ(GetClassLongA(w, 4), 0x1234);
	CHECK_EQ(SetClassLongA(w, GCL_STYLE, 0x0001), 0x0002);
	CHECK_EQ(GetClassLongA(w, GCL_STYLE), 0x0001);
	/* Out of the extra bytes. */
	CHECK_EQ(GetClassLongA(w, 6), 0);
	DestroyWindow(w);
	UnregisterClassA("SeanceClassLong", NULL);

	CHECK(UnrealizeObject(GetStockObject(BLACK_BRUSH)));
	CHECK(!UnrealizeObject(NULL));
	mod_free(g);
	mod_free(u);
}

/* The _mbs* family and the rest of what mfc42.dll imports from msvcrt
 * (WaveT2.dll), and SearchPath (ffdshow.ax). */
static void test_mbcs_searchpath(const char *root)
{
	struct module *m = mod_load("msvcrt.dll", NULL);
	struct module *k = mod_load("kernel32.dll", NULL);
	CHECK(m && k);
	if (!m || !k)
		return;
	CFN(m, BYTE *, _mbsrchr, const BYTE *, unsigned);
	CFN(m, BYTE *, _mbsstr, const BYTE *, const BYTE *);
	CFN(m, int, _mbsnbicmp, const BYTE *, const BYTE *, size_t);
	CFN(m, BYTE *, _mbsupr, BYTE *);
	CFN(m, BYTE *, _mbsrev, BYTE *);
	CFN(m, BYTE *, _mbsinc, const BYTE *);
	CFN(m, BYTE *, _mbsdec, const BYTE *, const BYTE *);
	CFN(m, size_t, _mbclen, const BYTE *);
	CFN(m, int, _ismbcspace, unsigned);
	CFN(m, int, isleadbyte, int);
	CFN(m, int *, __p___argc, void);
	CFN(m, char ***, __p___argv, void);
	CFN(m, char *, _fullpath, char *, const char *, size_t);
	CFN(m, LONG, mktime, int *);
	CFN(m, void *, _expand, void *, size_t);
	CFN(m, void *, malloc, size_t);
	CFN(m, void, free, void *);
	const BYTE *mbctype = get(m, "_mbctype");
	const BYTE *s = (const BYTE *)"a\\b\\c.avi";

	CHECK(_mbsrchr(s, '\\') == s + 3);
	CHECK(_mbsstr(s, (const BYTE *)"c.") == s + 4);
	CHECK_EQ(_mbsnbicmp((const BYTE *)"ABCx", (const BYTE *)"abcy", 3), 0);
	CHECK(_mbsnbicmp((const BYTE *)"ABCx", (const BYTE *)"abcy", 4) < 0);
	BYTE buf[16] = "abC";
	CHECK_STR((char *)_mbsupr(buf), "ABC");
	CHECK_STR((char *)_mbsrev(buf), "CBA");
	CHECK(_mbsinc(s) == s + 1 && _mbsdec(s, s + 2) == s + 1 && !_mbsdec(s, s));
	CHECK_EQ(_mbclen(s), 1);
	CHECK(_ismbcspace(' ') && !_ismbcspace('x'));
	CHECK(!isleadbyte(0x81) && !isleadbyte('a'));
	CHECK(mbctype['A' + 1] == 0x10 && mbctype['a' + 1] == 0x20 && !mbctype[0x81 + 1]);
	CHECK(*__p___argc() == 1 && !strcmp((*__p___argv())[0], "seance.exe"));
	char full[300];
	CHECK(_fullpath(full, "C:\\x\\..\\y.txt", sizeof(full)) == full);
	CHECK_STR(full, "C:\\y.txt");
	CHECK(_fullpath(full, "C:\\x", 3) == NULL);
	int tm[9] = { 0, 0, 0, 32, 0, 100, 0, 0, 0 };	/* 2000-01-32 */
	CHECK_EQ(mktime(tm), 949363200);
	CHECK(tm[3] == 1 && tm[4] == 1 && tm[6] == 2);	/* 1 Feb, a Tuesday */
	void *p = malloc(16);
	CHECK(_expand(p, 8) == p && _expand(p, 1 << 20) == NULL);
	free(p);

	FN(k, DWORD, SearchPathA, LPCSTR, LPCSTR, LPCSTR, DWORD, LPSTR, LPSTR *);
	char path[512], found[300], *part = NULL;
	snprintf(path, sizeof(path), "%s/drive_c/sp", root);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/drive_c/sp/codec.ini", root);
	FILE *f = fopen(path, "w");
	if (f)
		fclose(f);
	DWORD n = SearchPathA("C:\\nowhere;C:\\sp", "codec", ".ini", sizeof(found),
			      found, &part);
	CHECK_EQ(n, strlen("C:\\sp\\codec.ini"));
	CHECK_STR(found, "C:\\sp\\codec.ini");
	CHECK(part && !strcmp(part, "codec.ini"));
	CHECK_EQ(SearchPathA("C:\\sp", "missing.ini", NULL, sizeof(found), found, NULL), 0);
	CHECK_EQ(SearchPathA(NULL, "C:\\sp\\codec.ini", NULL, sizeof(found), found, NULL),
		 strlen("C:\\sp\\codec.ini"));
	CHECK_EQ(SearchPathA("C:\\sp", "codec.ini", NULL, 4, found, NULL),
		 strlen("C:\\sp\\codec.ini") + 1);
	/* A dot in a directory name isn't the name's extension, after either
	 * separator. */
	snprintf(path, sizeof(path), "%s/drive_c/sp/v1.d", root);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/drive_c/sp/v1.d/codec.ini", root);
	if ((f = fopen(path, "w")))
		fclose(f);
	CHECK(SearchPathA("C:\\sp", "v1.d\\codec", ".ini", sizeof(found), found,
			  NULL) > 0);
	CHECK(strstr(found, "codec.ini") != NULL);
	CHECK(SearchPathA("C:\\sp", "v1.d/codec", ".ini", sizeof(found), found,
			  NULL) > 0);
	CHECK(strstr(found, "codec.ini") != NULL);
	mod_free(k);
	mod_free(m);
}

/* An IUnknown that counts its references, for PropVariantCopy. */
static LONG unk_refs;

static HRESULT STUB_WINAPI unk_qi(IUnknown *u, REFIID iid, void **out)
{
	*out = NULL;
	return E_NOINTERFACE;
}

static ULONG STUB_WINAPI unk_addref(IUnknown *u) { return ++unk_refs; }
static ULONG STUB_WINAPI unk_release(IUnknown *u) { return --unk_refs; }

static IUnknownVtbl counted_vtbl = { unk_qi, unk_addref, unk_release };
static IUnknown counted_unk = { &counted_vtbl };

static volatile int beginthread_ran;

static void CDECL beginthread_routine(void *arg)
{
	beginthread_ran = (int)(intptr_t)arg;
}

/* The second round of imports from the zip's codecs: msvcrt's wide-string
 * and misc functions (ffdshow, WaveT2), ETW and PropVariant (wmdrmsdk),
 * change notifications and DelayLoadFailureHook. */
static void test_more_imports(const char *root)
{
	struct module *m = mod_load("msvcrt.dll", NULL);
	struct module *k = mod_load("kernel32.dll", NULL);
	struct module *a = mod_load("advapi32.dll", NULL);
	struct module *o = mod_load("ole32.dll", NULL);
	CHECK(m && k && a && o);
	if (!m || !k || !a || !o)
		return;
	CFN(m, LONG, wcstol, const WCHAR *, WCHAR **, int);
	CFN(m, ULONG, wcstoul, const WCHAR *, WCHAR **, int);
	CFN(m, double, wcstod, const WCHAR *, WCHAR **);
	CFN(m, int, _wtoi, const WCHAR *);
	CFN(m, WCHAR *, _itow, int, WCHAR *, int);
	CFN(m, WCHAR *, wcstok, WCHAR *, const WCHAR *);
	CFN(m, int, iswspace, unsigned short);
	CFN(m, int, iswupper, unsigned short);
	CFN(m, void, _swab, const char *, char *, int);
	CFN(m, char *, _strtime, char *);
	CFN(m, double, difftime, time_t, time_t);
	CFN(m, double, _difftime64, int64_t, int64_t);
	CFN(m, int, __CppXcptFilter, unsigned, void *);
	CFN(m, BYTE *, _mbsnbcpy, BYTE *, const BYTE *, size_t);
	CFN(m, BYTE *, _mbsspnp, const BYTE *, const BYTE *);
	CFN(m, size_t, _mbsnbcnt, const BYTE *, size_t);
	CFN(m, void, _ftime32, void *);
	CFN(m, uintptr_t, _beginthread, void (CDECL *)(void *), unsigned, void *);
	const double *huge = get(m, "_HUGE");
	WCHAR num[] = { ' ', '-', '4', '2', 'x', 0 }, *end = NULL;

	CHECK_EQ(wcstol(num, &end, 10), -42);
	CHECK(end == num + 4);
	WCHAR big[] = { '9', '9', '9', '9', '9', '9', '9', '9', '9', '9', '9', 0 };
	CHECK_EQ(wcstol(big, NULL, 10), 0x7fffffff);
	WCHAR hex[] = { '0', 'x', 'f', 'f', 0 };
	CHECK_EQ(wcstoul(hex, NULL, 0), 255);
	/* A negative value wraps; one whose magnitude doesn't fit saturates. */
	WCHAR m1[] = { '-', '1', 0 };
	CHECK_EQ(wcstoul(m1, NULL, 10), 0xffffffffu);
	WCHAR mbig[] = { '-', '9', '9', '9', '9', '9', '9', '9', '9', '9', '9', 0 };
	errno = 0;
	CHECK_EQ(wcstoul(mbig, NULL, 10), 0xffffffffu);
	CHECK_EQ(errno, ERANGE);
	errno = 0;
	CHECK_EQ(wcstoul(big, NULL, 10), 0xffffffffu);
	CHECK_EQ(errno, ERANGE);
	/* Any number of leading zeros, past the old 512-character limit. */
	WCHAR zeros[700];
	for (int i = 0; i < 698; i++)
		zeros[i] = '0';
	zeros[698] = '7';
	zeros[699] = 0;
	end = NULL;
	CHECK_EQ(wcstol(zeros, &end, 10), 7);
	CHECK(end == zeros + 699);
	CHECK_EQ(wcstoul(zeros, NULL, 10), 7);
	WCHAR flt[] = { '2', '.', '5', 'e', '1', 0 };
	CHECK(wcstod(flt, NULL) == 25.0);
	CHECK_EQ(_wtoi(num), -42);
	WCHAR out[16];
	_itow(-255, out, 10);
	CHECK(out[0] == '-' && out[1] == '2' && out[3] == '5' && !out[4]);
	_itow(255, out, 16);
	CHECK(out[0] == 'f' && out[1] == 'f' && !out[2]);
	WCHAR toks[] = { 'a', ',', ',', 'b', 'c', 0 }, delim[] = { ',', 0 };
	WCHAR *t1 = wcstok(toks, delim), *t2 = wcstok(NULL, delim);
	CHECK(t1 == toks && !toks[1] && t2 == toks + 3 && !wcstok(NULL, delim));
	CHECK(iswspace(' ') && iswspace(0x09) && !iswspace('x'));
	CHECK(iswupper('A') && !iswupper('a'));
	char sw[4];
	_swab("abcd", sw, 4);
	CHECK(!memcmp(sw, "badc", 4));
	char tbuf[9];
	CHECK(_strtime(tbuf) == tbuf && strlen(tbuf) == 8 && tbuf[2] == ':');
	CHECK(difftime(100, 40) == 60.0 && difftime(40, 100) == -60.0);
	CHECK(_difftime64(INT64_C(5000000000), 0) == 5e9);
	CHECK_EQ(__CppXcptFilter(0xE06D7363, NULL), 1);
	CHECK_EQ(__CppXcptFilter(0xC0000005, NULL), 0);
	CHECK(*huge > 1e308);
	BYTE nb[8];
	memset(nb, 'z', sizeof(nb));
	_mbsnbcpy(nb, (const BYTE *)"ab", 4);
	CHECK(!memcmp(nb, "ab\0\0zz", 6));
	/* Counts stop at n even when the string isn't terminated within it. */
	BYTE unterminated[4] = { 'a', 'b', 'c', 'd' };
	CHECK_EQ(_mbsnbcnt(unterminated, 3), 3);
	CHECK_EQ(_mbsnbcnt((const BYTE *)"ab", 5), 2);
	/* _ftime32 fills a 32-bit time, and nothing past the struct. */
	struct { int32_t time; unsigned short ms; short tz, dst; BYTE after[8]; }
		tb32;
	memset(&tb32, 0xa5, sizeof(tb32));
	_ftime32(&tb32);
	CHECK(tb32.time > 1600000000 && tb32.ms < 1000);
	CHECK(tb32.after[0] == 0xa5 && tb32.after[7] == 0xa5);
	const BYTE *sp = (const BYTE *)"  x";
	CHECK(_mbsspnp(sp, (const BYTE *)" ") == sp + 2);
	CHECK(_mbsspnp(sp, (const BYTE *)" x") == NULL);

	FN(k, DWORD, WaitForSingleObject, HANDLE, DWORD);
	FN(k, BOOL, CloseHandle, HANDLE);
	beginthread_ran = 0;
	uintptr_t th = _beginthread(beginthread_routine, 0, (void *)7);
	CHECK(th && th != (uintptr_t)-1);
	/* Its handle closes itself when it ends, so it is never waited on. */
	for (int i = 0; i < 500 && th && th != (uintptr_t)-1; i++) {
		if (beginthread_ran &&
		    WaitForSingleObject((HANDLE)th, 0) == WAIT_FAILED)
			break;
		usleep(10000);
	}
	CHECK_EQ(beginthread_ran, 7);
	CHECK_EQ(WaitForSingleObject((HANDLE)th, 0), WAIT_FAILED);
	CHECK(!CloseHandle((HANDLE)th));

	FN(k, HANDLE, FindFirstChangeNotificationA, LPCSTR, BOOL, DWORD);
	FN(k, BOOL, FindNextChangeNotification, HANDLE);
	FN(k, BOOL, FindCloseChangeNotification, HANDLE);
	FN(k, FARPROC, DelayLoadFailureHook, LPCSTR, LPCSTR);
	HANDLE ch = FindFirstChangeNotificationA("C:\\", FALSE, 1);
	CHECK(ch != INVALID_HANDLE_VALUE);
	CHECK_EQ(WaitForSingleObject(ch, 0), WAIT_TIMEOUT);
	CHECK(FindNextChangeNotification(ch));
	CHECK(FindCloseChangeNotification(ch));
	CHECK(FindFirstChangeNotificationA("C:\\no\\such", FALSE, 1) == INVALID_HANDLE_VALUE);
	CHECK(DelayLoadFailureHook("x.dll", "f") == NULL);
	(void)root;

	FN(a, ULONG, RegisterTraceGuidsW, void *, void *, const GUID *, ULONG, void *,
	   LPCWSTR, LPCWSTR, uint64_t *);
	FN(a, ULONG, UnregisterTraceGuids, uint64_t);
	FN(a, ULONG, GetTraceEnableFlags, uint64_t);
	uint64_t th64 = 0;
	CHECK_EQ(RegisterTraceGuidsW((void *)1, NULL, &IID_IUnknown, 0, NULL, NULL,
				     NULL, &th64), 0);
	CHECK(th64 != 0);
	CHECK_EQ(GetTraceEnableFlags(th64), 0);
	CHECK_EQ(UnregisterTraceGuids(th64), 0);

	FN(o, HRESULT, PropVariantCopy, VARIANT *, const VARIANT *);
	FN(o, HRESULT, PropVariantClear, VARIANT *);
	FN(o, void *, CoTaskMemAlloc, SIZE_T);
	VARIANT src, dst;
	memset(&src, 0, sizeof(src));
	src.vt = VT_LPSTR;
	char *str = CoTaskMemAlloc(6);
	memcpy(str, "hello", 6);
	*(char **)((BYTE *)&src + 8) = str;
	CHECK_EQ(PropVariantCopy(&dst, &src), S_OK);
	char *copy = *(char **)((BYTE *)&dst + 8);
	CHECK(copy && copy != str && !strcmp(copy, "hello"));
	CHECK_EQ(PropVariantClear(&dst), S_OK);
	CHECK_EQ(dst.vt, VT_EMPTY);
	CHECK_EQ(PropVariantClear(&src), S_OK);
	memset(&src, 0, sizeof(src));
	src.vt = VT_I4;
	src.lVal = 5;
	CHECK(PropVariantCopy(&dst, &src) == S_OK && dst.vt == VT_I4 && dst.lVal == 5);
	/* A FILETIME is a value; a stream is a reference, counted. */
	memset(&src, 0, sizeof(src));
	src.vt = 64;	/* VT_FILETIME */
	*(ULONGLONG *)((BYTE *)&src + 8) = 0x01d0123456789abcULL;
	memset(&dst, 0xee, sizeof(dst));
	CHECK_EQ(PropVariantCopy(&dst, &src), S_OK);
	CHECK(dst.vt == 64 &&
	      *(ULONGLONG *)((BYTE *)&dst + 8) == 0x01d0123456789abcULL);
	CHECK_EQ(PropVariantClear(&dst), S_OK);
	IUnknown *stream = &counted_unk;
	unk_refs = 1;
	memset(&src, 0, sizeof(src));
	src.vt = 66;	/* VT_STREAM */
	*(IUnknown **)((BYTE *)&src + 8) = stream;
	CHECK_EQ(PropVariantCopy(&dst, &src), S_OK);
	CHECK(dst.vt == 66 && *(IUnknown **)((BYTE *)&dst + 8) == stream);
	CHECK_EQ(unk_refs, 2);
	CHECK_EQ(PropVariantClear(&dst), S_OK);
	CHECK_EQ(unk_refs, 1);
	/* A type it can't copy leaves dst as it was. */
	memset(&src, 0, sizeof(src));
	src.vt = 0x7ff;
	memset(&dst, 0x5a, sizeof(dst));
	CHECK(FAILED(PropVariantCopy(&dst, &src)));
	CHECK(((BYTE *)&dst)[8] == 0x5a);
	mod_free(o);
	mod_free(a);
	mod_free(k);
	mod_free(m);
}

static int dllexit_calls;
static void CDECL dllexit_fn(void) { dllexit_calls++; }

/* __dllonexit appends to the DLL's own table, as MinGW's DLL startup
 * expects, and free ignores a pointer that can't start a block (vfwbw.dll
 * frees one a byte into its block), or one just freed, as a Windows heap
 * does. */
static void test_dllonexit_and_bad_free(void)
{
	struct module *m = mod_load("msvcrt.dll", NULL);
	CHECK(m != NULL);
	if (!m)
		return;
	typedef void (CDECL *pfv)(void);
	CFN(m, void *, __dllonexit, void *, pfv **, pfv **);
	CFN(m, void *, malloc, size_t);
	CFN(m, void, free, void *);
	CFN(m, size_t, _msize, void *);

	pfv *begin = malloc(32 * sizeof(pfv)), *end = begin;
	CHECK(begin != NULL);
	if (!begin)
		return;
	for (int i = 0; i < 100; i++)
		CHECK(__dllonexit((void *)dllexit_fn, &begin, &end) == (void *)dllexit_fn);
	CHECK(end - begin == 100);
	CHECK(_msize(begin) >= 100 * sizeof(pfv));
	dllexit_calls = 0;
	for (pfv *f = end - 1; f >= begin; f--)
		(*f)();
	CHECK_EQ(dllexit_calls, 100);
	free(begin);

	/* With no table yet, one is made. */
	begin = end = NULL;
	CHECK(__dllonexit((void *)dllexit_fn, &begin, &end) == (void *)dllexit_fn);
	CHECK(begin && end == begin + 1 && begin[0] == dllexit_fn);
	free(begin);
	CHECK(__dllonexit(NULL, &begin, &end) == NULL);

	char *block = malloc(64);
	CHECK(block != NULL);
	free(block + 1);	/* ignored, with a warning */
	free(block + 13);
	if (block)
		block[63] = 1;	/* still the caller's */
	free(block);

	/* A block freed twice (mhuffyuv.dll's ICM_DECOMPRESS_END): the
	 * second is ignored. One handed out again at the same address is
	 * the caller's, and freed for real. */
	char *twice = malloc(48);
	CHECK(twice != NULL);
	free(twice);
	free(twice);
	char *again = malloc(48);
	CHECK(again != NULL);
	if (again)
		memset(again, 1, 48);
	free(again);
	free(again);

	/* _strdup's block is the heap's: one at an address just freed is
	 * freed for real, and handed out again next. */
	CFN(m, char *, _strdup, const char *);
	char *d1 = _strdup("seance");
	free(d1);
	char *d2 = _strdup("seance");
	CHECK(d2 != NULL);
	free(d2);
	char *d3 = malloc(7);
	if (d2 == d1)	/* (not under a sanitizer, which holds freed blocks) */
		CHECK(d3 == d2);
	free(d3);

	/* The CRT heap's own names: the same heap, either free for either. */
	CFN(m, void *, _malloc_crt, size_t);
	CFN(m, void *, _calloc_crt, size_t, size_t);
	CFN(m, void *, _realloc_crt, void *, size_t);
	CFN(m, void, _free_crt, void *);
	char *c1 = _malloc_crt(40), *c2 = _calloc_crt(4, 10);
	CHECK(c1 && c2 && !c2[39]);
	c1 = _realloc_crt(c1, 4000);
	CHECK(c1 != NULL);
	if (c1)
		c1[3999] = 1;
	_free_crt(c1);
	free(c2);
	c2 = malloc(24);
	_free_crt(c2);
	mod_free(m);
}

int main(void)
{
	char root[256];
	const char *tmpdir = getenv("TMPDIR");

	snprintf(root, sizeof(root), "%s/vfw-extras-XXXXXX",
		 tmpdir && *tmpdir ? tmpdir : "/tmp");
	if (!mkdtemp(root)) {
		perror("mkdtemp");
		return 1;
	}
	setenv("VFW_ROOT", root, 1);
	CHECK_EQ(runtime_enter(), 0);

	test_bcrypt();
	test_rpcrt4();
	test_nt_events();
	test_ndr_register_proxy();
	test_topology();
	test_crypt32();
	test_d3d9();
	test_msvcrt();
	test_msvcrt_files();
	test_winsock();
	test_winsock_sockets();
	test_winsock_select_shared();
	test_winsock_names();
	test_zeroed_allocation();
	test_ncrypt_and_graphics();
	test_crtdll();
	test_psapi();
	test_oledlg_dbghelp();
	test_netapi32();
	test_splitpath();
	test_mbcs_searchpath(root);
	test_more_imports(root);
	test_dllonexit_and_bad_free();
	test_toolhelp();
	test_process_memory();
	test_iocp();
	test_mmio(root);
	test_sh_value();
	test_class_long();

	char cmd[512];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
	if (system(cmd))
		fprintf(stderr, "could not remove %s\n", root);
	return test_summary("test_win32_extras");
}
