/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * kernel32: LoadLibrary and friends, module handles and names, resources.
 */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "common/error.h"
#include "loader/modules.h"
#include "runtime/builtin.h"
#include "runtime/trap.h"
#include "win32/codepage.h"
#include "win32/internal.h"
#include "win32/k32.h"
#include "win32/path.h"

#define SYSTEM_DIR "C:\\WINDOWS\\system32\\"

/*
 * Loads name (UTF-8) for a caller at ret. A Windows path is mapped to Unix,
 * except that system DLLs named by path still come from the built-ins. A
 * bare name is searched for first next to the calling module, where codecs
 * expect their helper DLLs to be.
 */
static HMODULE load(const char *name, const void *ret)
{
	struct module *m = NULL;

	if (!name || !*name) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return NULL;
	}
	const char *base = name;
	for (const char *p = name; *p; p++)
		if (*p == '\\' || *p == '/')
			base = p + 1;

	char want[256];
	snprintf(want, sizeof(want), "%s%s", base, strchr(base, '.') ? "" : ".dll");
	if (base != name && !builtin_find(want)) {
		char *u = path_to_unix(name);
		if (u)
			m = mod_load(u, NULL);
		free(u);
	} else {
		m = mod_load(want, win_caller_module(ret));
	}

	if (!m) {
		TRACE("LoadLibrary(%s) failed: %s", name, vfw_error());
		win_set_error(ERROR_MOD_NOT_FOUND);
		return NULL;
	}
	TRACE("LoadLibrary(%s) = %p", name, (void *)m->base);
	return (HMODULE)m->base;
}

HMODULE k32_load_library(const char *name, const void *caller)
{
	return load(name, caller);
}

WINFN(HMODULE) k32_LoadLibraryA(LPCSTR name)
{
	char *u = acp_to_utf8(name);
	HMODULE h = load(u, __builtin_return_address(0));
	free(u);
	return h;
}

WINFN(HMODULE) k32_LoadLibraryW(LPCWSTR name)
{
	char *u = utf16_to_utf8_dup(name);
	HMODULE h = load(u, __builtin_return_address(0));
	free(u);
	return h;
}

/* LOAD_LIBRARY_AS_DATAFILE and DONT_RESOLVE_DLL_REFERENCES load normally. */
WINFN(HMODULE) k32_LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags)
{
	char *u = acp_to_utf8(name);
	HMODULE h = load(u, __builtin_return_address(0));
	free(u);
	return h;
}

WINFN(HMODULE) k32_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
{
	char *u = utf16_to_utf8_dup(name);
	HMODULE h = load(u, __builtin_return_address(0));
	free(u);
	return h;
}

static struct module *module_of(HMODULE h)
{
	struct module *m = h ? mod_from_base(h) : mod_main();

	if (!m)
		win_set_error(ERROR_MOD_NOT_FOUND);
	return m;
}

WINFN(BOOL) k32_FreeLibrary(HMODULE h)
{
	struct module *m = h ? mod_from_base(h) : NULL;

	if (!m) {
		win_set_error(ERROR_MOD_NOT_FOUND);
		return FALSE;
	}
	mod_free(m);
	return TRUE;
}

WINFN(void) k32_FreeLibraryAndExitThread(HMODULE h, DWORD code)
{
	struct module *m = h ? mod_from_base(h) : NULL;

	if (m)
		mod_free(m);
	thread_exit(code);
}

/*
 * Whether ret is in a packer's unpacking stub (UPX's, in scmpack.dll and
 * DivX520.dll), before its DLL's DllMain has returned: in a section both
 * writable and executable that holds the entry point. Such a stub binds the
 * DLL's real import table through GetProcAddress, and gives up on a NULL.
 */
static int in_unpacker(const void *ret)
{
	struct module *c = win_caller_module(ret);

	if (!c)
		/* Packer code in allocated memory, run by a DllMain. */
		return mod_attaching_here();
	if (!c->img || c->attached)
		return 0;
	uintptr_t rva = (uintptr_t)((const BYTE *)ret - c->base);
	DWORD ep = c->img->nt.OptionalHeader.AddressOfEntryPoint;
	for (unsigned i = 0; i < c->img->nsections; i++) {
		const IMAGE_SECTION_HEADER *s = &c->img->sections[i];
		DWORD size = s->Misc.VirtualSize > s->SizeOfRawData ?
			     s->Misc.VirtualSize : s->SizeOfRawData;
		const DWORD rwx = IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE;
		if (rva >= s->VirtualAddress && rva - s->VirtualAddress < size) {
			int has_ep = ep >= s->VirtualAddress &&
				     ep - s->VirtualAddress < size;
			int first_code = 1;
			for (unsigned j = 0; j < i; j++)
				if (c->img->sections[j].Characteristics &
				    IMAGE_SCN_MEM_EXECUTE)
					first_code = 0;
			return has_ep && ((s->Characteristics & rwx) == rwx ||
					  !first_code);
		}
	}
	return 0;
}

WINFN(FARPROC) k32_GetProcAddress(HMODULE h, LPCSTR name)
{
	struct module *m = module_of(h);
	void *p;

	if (!m)
		return NULL;
	if ((uintptr_t)name <= 0xffff)
		p = mod_get_ordinal(m, (WORD)(uintptr_t)name);
	else
		p = mod_get_proc(m, name);
	/*
	 * A packed DLL's imports are static imports bound late: an
	 * unimplemented built-in one is bound to a trap, as the loader binds
	 * it, rather than stopping the DLL loading.
	 */
	if (!p && m->builtin && in_unpacker(__builtin_return_address(0))) {
		WORD ord = (uintptr_t)name <= 0xffff ? (WORD)(uintptr_t)name : 0;
		const char *n = ord ? NULL : name;
		if (n)
			TRACE("GetProcAddress(%s, %s) from an unpacker: not "
			      "implemented; bound to a trap", m->name, n);
		else
			TRACE("GetProcAddress(%s, #%u) from an unpacker: not "
			      "implemented; bound to a trap", m->name, ord);
		p = trap_thunk(m->name, n, ord);
		if (p)
			return (FARPROC)p;
	}
	if (!p) {
		if ((uintptr_t)name <= 0xffff)
			TRACE("GetProcAddress(%s, #%u) = NULL", m->name,
			      (unsigned)(uintptr_t)name);
		else
			TRACE("GetProcAddress(%s, %s) = NULL", m->name, name);
		win_set_error(ERROR_PROC_NOT_FOUND);
	}
	return (FARPROC)p;
}

/* The loaded module a GetModuleHandle name refers to (a path works too). */
static struct module *find_by_name(const char *name)
{
	const char *base = name;

	for (const char *p = name; *p; p++)
		if (*p == '\\' || *p == '/')
			base = p + 1;
	if (!strcasecmp(base, "seance.exe") || !strcasecmp(base, "seance"))
		return mod_main();
	char want[256];
	snprintf(want, sizeof(want), "%s%s", base, strchr(base, '.') ? "" : ".dll");
	struct module *m = mod_find(want);
	/*
	 * ntdll and kernel32 are in every Windows process from its start, so
	 * their handles are there to get even if nothing imported them yet.
	 */
	if (!m && (!strcasecmp(want, "ntdll.dll") ||
		   !strcasecmp(want, "kernel32.dll"))) {
		m = mod_load(want, NULL);
		mod_pin(m);
	}
	return m;
}

static HMODULE module_handle(const char *name)
{
	struct module *m = name ? find_by_name(name) : mod_main();

	if (!m) {
		win_set_error(ERROR_MOD_NOT_FOUND);
		return NULL;
	}
	return (HMODULE)m->base;
}

WINFN(HMODULE) k32_GetModuleHandleA(LPCSTR name)
{
	char *u = acp_to_utf8(name);
	HMODULE h = (name && !u) ? NULL : module_handle(u);
	free(u);
	return h;
}

WINFN(HMODULE) k32_GetModuleHandleW(LPCWSTR name)
{
	char *u = utf16_to_utf8_dup(name);
	HMODULE h = (name && !u) ? NULL : module_handle(u);
	free(u);
	return h;
}

static BOOL module_handle_ex(DWORD flags, const void *name_or_addr, int wide,
			     HMODULE *out)
{
	struct module *m;

	if (!out) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	*out = NULL;
	if (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
		m = mod_from_address(name_or_addr);
	} else if (!name_or_addr) {
		m = mod_main();
	} else {
		char *u = wide ? utf16_to_utf8_dup(name_or_addr) :
			  acp_to_utf8(name_or_addr);
		m = u ? find_by_name(u) : NULL;
		free(u);
	}
	if (!m) {
		win_set_error(ERROR_MOD_NOT_FOUND);
		return FALSE;
	}
	if (flags & GET_MODULE_HANDLE_EX_FLAG_PIN)
		mod_pin(m);
	else if (!(flags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT))
		mod_addref(m);
	*out = (HMODULE)m->base;
	return TRUE;
}

WINFN(BOOL) k32_GetModuleHandleExA(DWORD flags, LPCSTR name, HMODULE *out)
{
	return module_handle_ex(flags, name, 0, out);
}

WINFN(BOOL) k32_GetModuleHandleExW(DWORD flags, LPCWSTR name, HMODULE *out)
{
	return module_handle_ex(flags, name, 1, out);
}

/* The Windows path of a module (malloc()ed, UTF-8). */
static char *module_path(struct module *m)
{
	if (!m->path) {
		char *p = malloc(sizeof(SYSTEM_DIR) + strlen(m->name));
		if (p)
			sprintf(p, "%s%s", SYSTEM_DIR, m->name);
		return p;
	}
	char abs[PATH_MAX];
	if (!realpath(m->path, abs))
		snprintf(abs, sizeof(abs), "%s", m->path);
	return path_to_windows(abs);
}

/* GetModuleFileName: a too-small buffer gets a truncated, terminated copy. */
static DWORD module_file_name(HMODULE h, void *buf, DWORD size, int wide)
{
	struct module *m = module_of(h);
	char *path;
	DWORD r;

	if (!m || !(path = module_path(m)))
		return 0;
	r = wide ? copy_out_w(path, buf, size) : copy_out_a(path, buf, size);
	if (r >= size) {
		if (size) {
			WCHAR *w = utf8_to_utf16_dup(path);
			if (wide && w) {
				memcpy(buf, w, (size - 1) * sizeof(WCHAR));
				((WCHAR *)buf)[size - 1] = 0;
			} else if (!wide) {
				char *a = utf8_to_acp_dup(path);
				if (a) {
					memcpy(buf, a, size - 1);
					((char *)buf)[size - 1] = '\0';
				}
				free(a);
			}
			free(w);
		}
		win_set_error(ERROR_INSUFFICIENT_BUFFER);
		r = size;
	}
	free(path);
	return r;
}

WINFN(DWORD) k32_GetModuleFileNameA(HMODULE h, LPSTR buf, DWORD size)
{
	return module_file_name(h, buf, size, 0);
}

WINFN(DWORD) k32_GetModuleFileNameW(HMODULE h, LPWSTR buf, DWORD size)
{
	return module_file_name(h, buf, size, 1);
}

WINFN(BOOL) k32_DisableThreadLibraryCalls(HMODULE h)
{
	struct module *m = h ? mod_from_base(h) : NULL;

	if (!m) {
		win_set_error(ERROR_INVALID_HANDLE);
		return FALSE;
	}
	m->no_thread_calls = 1;
	return TRUE;
}

/* Resources. HRSRC is the IMAGE_RESOURCE_DATA_ENTRY, as on Windows. */

/*
 * A resource name or type argument as pe_find_resource wants it: ids pass
 * through, "#123" means id 123, other strings are copied (ASCII) into buf.
 */
static pe_resid res_arg(const void *arg, int wide, char *buf, size_t size)
{
	if ((uintptr_t)arg <= 0xffff)
		return (pe_resid)arg;
	char *u = wide ? utf16_to_utf8_dup(arg) : acp_to_utf8(arg);
	if (!u)
		return 0;
	snprintf(buf, size, "%s", u);
	free(u);
	if (buf[0] == '#')
		return strtoul(buf + 1, NULL, 10);
	return (pe_resid)buf;
}

static HRSRC find_resource(HMODULE h, const void *type, const void *name,
			   WORD lang, int wide, int any_lang)
{
	struct module *m = module_of(h);
	char tbuf[256], nbuf[256];
	struct pe_resource res;

	if (!m)
		return NULL;
	pe_resid t = res_arg(type, wide, tbuf, sizeof(tbuf));
	pe_resid n = res_arg(name, wide, nbuf, sizeof(nbuf));
	if (!m->img || !t || !n ||
	    pe_find_resource(m->img, t, n, any_lang ? PE_RES_ANY_LANG : lang, &res)) {
		win_set_error(ERROR_RESOURCE_NAME_NOT_FOUND);
		return NULL;
	}
	return (HRSRC)(m->base + res.entry_rva);
}

WINFN(HRSRC) k32_FindResourceA(HMODULE h, LPCSTR name, LPCSTR type)
{
	return find_resource(h, type, name, 0, 0, 1);
}

WINFN(HRSRC) k32_FindResourceW(HMODULE h, LPCWSTR name, LPCWSTR type)
{
	return find_resource(h, type, name, 0, 1, 1);
}

WINFN(HRSRC) k32_FindResourceExA(HMODULE h, LPCSTR type, LPCSTR name, WORD lang)
{
	return find_resource(h, type, name, lang, 0, 0);
}

WINFN(HRSRC) k32_FindResourceExW(HMODULE h, LPCWSTR type, LPCWSTR name, WORD lang)
{
	return find_resource(h, type, name, lang, 1, 0);
}

typedef BOOL (CALLBACK *ENUMRESLANGPROCA)(HMODULE, LPCSTR, LPCSTR, WORD,
					  LONG_PTR);

struct enum_resource_languages {
	HMODULE module;
	const void *type_arg, *name_arg;
	pe_resid type, name;
	ENUMRESLANGPROCA callback;
	LONG_PTR param;
	int found, stopped;
};

static int resource_id_equal(const struct pe_resource *res, pe_resid id,
			     int type)
{
	DWORD numeric = type ? res->type_id : res->name_id;
	const char *named = type ? res->type_name : res->name_name;

	if (id <= 0xffff)
		return numeric == id;
	return named && !strcasecmp(named, (const char *)id);
}

static int enum_resource_language(void *arg, const struct pe_resource *res)
{
	struct enum_resource_languages *ctx = arg;

	if (!resource_id_equal(res, ctx->type, 1) ||
	    !resource_id_equal(res, ctx->name, 0))
		return 0;
	ctx->found = 1;
	if (!ctx->callback(ctx->module, ctx->type_arg, ctx->name_arg,
			   res->lang, ctx->param)) {
		ctx->stopped = 1;
		return 1;
	}
	return 0;
}

/* The callback gets type and name as given: strings in the call's form. */
static BOOL enum_languages(HMODULE h, const void *type, const void *name,
			   ENUMRESLANGPROCA callback, LONG_PTR param, int wide)
{
	struct module *m = module_of(h);
	char tbuf[256], nbuf[256];
	struct enum_resource_languages ctx;

	if (!m || !m->img || !type || !name || !callback) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	ctx = (struct enum_resource_languages){
		.module = h ? h : (HMODULE)m->base,
		.type_arg = type,
		.name_arg = name,
		.type = res_arg(type, wide, tbuf, sizeof(tbuf)),
		.name = res_arg(name, wide, nbuf, sizeof(nbuf)),
		.callback = callback,
		.param = param,
	};
	if (!ctx.type || !ctx.name ||
	    pe_foreach_resource(m->img, enum_resource_language, &ctx) < 0) {
		if (ctx.stopped)
			return FALSE;
		win_set_error(ERROR_RESOURCE_NAME_NOT_FOUND);
		return FALSE;
	}
	if (!ctx.found) {
		win_set_error(ERROR_RESOURCE_NAME_NOT_FOUND);
		return FALSE;
	}
	return TRUE;
}

WINFN(BOOL) k32_EnumResourceLanguagesA(HMODULE h, LPCSTR type, LPCSTR name,
					ENUMRESLANGPROCA callback, LONG_PTR param)
{
	return enum_languages(h, type, name, callback, param, 0);
}

WINFN(BOOL) k32_EnumResourceLanguagesW(HMODULE h, LPCWSTR type, LPCWSTR name,
					ENUMRESLANGPROCA callback, LONG_PTR param)
{
	return enum_languages(h, type, name, callback, param, 1);
}

/* The data entry behind hrsrc, if it lies inside module h's image. */
static const IMAGE_RESOURCE_DATA_ENTRY *resource_entry(HMODULE h, HRSRC hrsrc,
						       struct module **mod)
{
	struct module *m = module_of(h);

	if (!m || !m->img || !hrsrc ||
	    (BYTE *)hrsrc < m->base ||
	    (BYTE *)hrsrc + sizeof(IMAGE_RESOURCE_DATA_ENTRY) > m->base + m->img->map_len) {
		win_set_error(ERROR_RESOURCE_DATA_NOT_FOUND);
		return NULL;
	}
	*mod = m;
	return (const IMAGE_RESOURCE_DATA_ENTRY *)hrsrc;
}

WINFN(HGLOBAL) k32_LoadResource(HMODULE h, HRSRC hrsrc)
{
	struct module *m;
	const IMAGE_RESOURCE_DATA_ENTRY *e = resource_entry(h, hrsrc, &m);

	if (!e)
		return NULL;
	const void *data = pe_ptr(m->img, e->OffsetToData, e->Size);
	if (!data)
		win_set_error(ERROR_RESOURCE_DATA_NOT_FOUND);
	return (HGLOBAL)data;
}

WINFN(LPVOID) k32_LockResource(HGLOBAL h) { return h; }
WINFN(BOOL) k32_FreeResource(HGLOBAL h) { return FALSE; }

WINFN(DWORD) k32_SizeofResource(HMODULE h, HRSRC hrsrc)
{
	struct module *m;
	const IMAGE_RESOURCE_DATA_ENTRY *e = resource_entry(h, hrsrc, &m);
	return e ? e->Size : 0;
}

/*
 * The Tool Help snapshot (DivXDecH264 walks it): the one process there is,
 * its modules as they were when the snapshot was taken, and the calling
 * thread. Nothing else in the host is a Win32 process or thread.
 */
#include "handle.h"

struct snap_module {
	BYTE *base;
	DWORD size;
	char *name;		/* ASCII */
	char *path;		/* Windows path, UTF-8 */
};

struct snapshot {
	struct kobject obj;
	DWORD flags;
	struct snap_module *mods;
	size_t nmods;
	DWORD tid;
	size_t next_proc, next_mod, next_thread;
};

static void snapshot_destroy(struct kobject *obj)
{
	struct snapshot *s = (struct snapshot *)obj;

	for (size_t i = 0; i < s->nmods; i++) {
		free(s->mods[i].name);
		free(s->mods[i].path);
	}
	free(s->mods);
	free(s);
}

static int snapshot_modules(struct snapshot *s)
{
	HMODULE *hs = NULL;
	size_t n, cap = 0;
	int ok = 0;

	/* The modules are read under the loader lock, so none goes away. */
	mod_lock();
	while ((n = mod_list(hs, cap)) > cap) {
		HMODULE *more = realloc(hs, n * sizeof(*hs));
		if (!more)
			goto out;
		hs = more;
		cap = n;
	}
	s->mods = calloc(n ? n : 1, sizeof(*s->mods));
	if (!s->mods)
		goto out;
	for (size_t i = 0; i < n; i++) {
		struct module *m = module_of(hs[i]);
		if (!m)
			continue;
		struct snap_module *sm = &s->mods[s->nmods];
		const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)m->base;
		const IMAGE_NT_HEADERS32 *nt =
			(const IMAGE_NT_HEADERS32 *)(m->base + dos->e_lfanew);
		sm->base = m->base;
		/* at the same offset in the 32- and 64-bit optional headers */
		sm->size = nt->OptionalHeader.SizeOfImage;
		sm->name = strdup(m->name);
		sm->path = module_path(m);
		if (!sm->name || !sm->path) {
			free(sm->name);
			free(sm->path);
			continue;
		}
		s->nmods++;
	}
	ok = 1;
out:
	mod_unlock();
	free(hs);
	return ok;
}

WINFN(HANDLE) k32_CreateToolhelp32Snapshot(DWORD flags, DWORD pid)
{
	struct snapshot *s;

	if (pid && pid != (DWORD)getpid() &&
	    (flags & (TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32))) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return INVALID_HANDLE_VALUE;
	}
	if (!(s = calloc(1, sizeof(*s)))) {
		win_set_error(ERROR_NOT_ENOUGH_MEMORY);
		return INVALID_HANDLE_VALUE;
	}
	kobj_init(&s->obj, KOBJ_SNAPSHOT, snapshot_destroy);
	s->flags = flags;
	s->tid = thread_current_id();
	if ((flags & (TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32)) &&
	    !snapshot_modules(s)) {
		kobj_unref(&s->obj);
		win_set_error(ERROR_NOT_ENOUGH_MEMORY);
		return INVALID_HANDLE_VALUE;
	}
	HANDLE h = handle_new(&s->obj);
	return h ? h : INVALID_HANDLE_VALUE;	/* handle_new freed it */
}

/* The snapshot behind h, referenced, if the caller's dwSize is at least min. */
static struct snapshot *snapshot_get(HANDLE h, const DWORD *size, DWORD min)
{
	if (!size || *size < min) {
		win_set_error(ERROR_BAD_LENGTH);
		return NULL;
	}
	return (struct snapshot *)handle_ref(h, KOBJ_SNAPSHOT);
}

static BOOL snap_done(struct snapshot *s)
{
	kobj_unref(&s->obj);
	win_set_error(ERROR_NO_MORE_FILES);
	return FALSE;
}

/* Copies an ASCII or UTF-8 name, truncated, into an A or W field. */
static void put_name(const char *src, void *dst, size_t count, int wide)
{
	if (wide) {
		WCHAR *w = utf8_to_utf16_dup(src);
		size_t i = 0;
		for (; w && w[i] && i < count - 1; i++)
			((WCHAR *)dst)[i] = w[i];
		((WCHAR *)dst)[i] = 0;
		free(w);
	} else {
		char *a = utf8_to_acp_dup(src);
		snprintf(dst, count, "%s", a ? a : src);
		free(a);
	}
}

static BOOL process_entry(HANDLE h, void *pe, int wide, int first)
{
	DWORD min = wide ? sizeof(PROCESSENTRY32W) : sizeof(PROCESSENTRY32);
	struct snapshot *s = snapshot_get(h, pe, min);

	if (!s)
		return FALSE;
	if (first)
		s->next_proc = 0;
	if (!(s->flags & TH32CS_SNAPPROCESS) || s->next_proc++ > 0)
		return snap_done(s);
	/* The two layouts agree up to szExeFile. */
	PROCESSENTRY32W *p = pe;
	p->cntUsage = 0;
	p->th32ProcessID = (DWORD)getpid();
	p->th32DefaultHeapID = 0;
	p->th32ModuleID = 0;
	p->cntThreads = 1;
	p->th32ParentProcessID = (DWORD)getppid();
	p->pcPriClassBase = 8;
	p->dwFlags = 0;
	put_name("seance.exe", p->szExeFile, MAX_PATH, wide);
	kobj_unref(&s->obj);
	return TRUE;
}

WINFN(BOOL) k32_Process32First(HANDLE h, LPPROCESSENTRY32 pe)
{
	return process_entry(h, pe, 0, 1);
}

WINFN(BOOL) k32_Process32Next(HANDLE h, LPPROCESSENTRY32 pe)
{
	return process_entry(h, pe, 0, 0);
}

WINFN(BOOL) k32_Process32FirstW(HANDLE h, LPPROCESSENTRY32W pe)
{
	return process_entry(h, pe, 1, 1);
}

WINFN(BOOL) k32_Process32NextW(HANDLE h, LPPROCESSENTRY32W pe)
{
	return process_entry(h, pe, 1, 0);
}

static BOOL module_entry(HANDLE h, void *me, int wide, int first)
{
	DWORD min = wide ? sizeof(MODULEENTRY32W) : sizeof(MODULEENTRY32);
	struct snapshot *s = snapshot_get(h, me, min);

	if (!s)
		return FALSE;
	if (first)
		s->next_mod = 0;
	if (s->next_mod >= s->nmods)
		return snap_done(s);
	const struct snap_module *sm = &s->mods[s->next_mod++];
	/* The two layouts agree up to szModule. */
	MODULEENTRY32 *m = me;
	m->th32ModuleID = 1;
	m->th32ProcessID = (DWORD)getpid();
	m->GlblcntUsage = 0xffff;
	m->ProccntUsage = 0xffff;
	m->modBaseAddr = sm->base;
	m->modBaseSize = sm->size;
	m->hModule = (HMODULE)sm->base;
	if (wide) {
		MODULEENTRY32W *w = me;
		put_name(sm->name, w->szModule, MAX_MODULE_NAME32 + 1, 1);
		put_name(sm->path, w->szExePath, MAX_PATH, 1);
	} else {
		put_name(sm->name, m->szModule, MAX_MODULE_NAME32 + 1, 0);
		put_name(sm->path, m->szExePath, MAX_PATH, 0);
	}
	kobj_unref(&s->obj);
	return TRUE;
}

WINFN(BOOL) k32_Module32First(HANDLE h, LPMODULEENTRY32 me)
{
	return module_entry(h, me, 0, 1);
}

WINFN(BOOL) k32_Module32Next(HANDLE h, LPMODULEENTRY32 me)
{
	return module_entry(h, me, 0, 0);
}

WINFN(BOOL) k32_Module32FirstW(HANDLE h, LPMODULEENTRY32W me)
{
	return module_entry(h, me, 1, 1);
}

WINFN(BOOL) k32_Module32NextW(HANDLE h, LPMODULEENTRY32W me)
{
	return module_entry(h, me, 1, 0);
}

static BOOL thread_entry(HANDLE h, LPTHREADENTRY32 te, int first)
{
	struct snapshot *s = snapshot_get(h, te ? &te->dwSize : NULL,
					  sizeof(*te));

	if (!s)
		return FALSE;
	if (first)
		s->next_thread = 0;
	if (!(s->flags & TH32CS_SNAPTHREAD) || s->next_thread++ > 0)
		return snap_done(s);
	te->cntUsage = 0;
	te->th32ThreadID = s->tid;
	te->th32OwnerProcessID = (DWORD)getpid();
	te->tpBasePri = 8;
	te->tpDeltaPri = 0;
	te->dwFlags = 0;
	kobj_unref(&s->obj);
	return TRUE;
}

WINFN(BOOL) k32_Thread32First(HANDLE h, LPTHREADENTRY32 te)
{
	return thread_entry(h, te, 1);
}

WINFN(BOOL) k32_Thread32Next(HANDLE h, LPTHREADENTRY32 te)
{
	return thread_entry(h, te, 0);
}

/* The delay-load helper's last resort: no replacement for what failed. */
WINFN(FARPROC) k32_DelayLoadFailureHook(LPCSTR dll, LPCSTR proc)
{
	win_set_error(ERROR_MOD_NOT_FOUND);
	return NULL;
}

#define E(name) { #name, 0, (void *)k32_##name }

/*
 * psapi.dll, and kernel32's K32* copies of it: modules and memory of the
 * one process there is (cinevfw3.dll imports psapi). A process handle is
 * the pseudo-handle GetCurrentProcess and OpenProcess give.
 */
#define THIS_PROCESS ((HANDLE)(LONG_PTR)-1)

static int this_process(HANDLE h)
{
	if (h == THIS_PROCESS)
		return 1;
	win_set_error(ERROR_INVALID_HANDLE);
	return 0;
}

WINFN(BOOL) ps_EnumProcesses(DWORD *ids, DWORD cb, DWORD *needed)
{
	if (!needed || (cb && !ids)) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	*needed = cb >= sizeof(DWORD) ? sizeof(DWORD) : 0;
	if (cb >= sizeof(DWORD))
		ids[0] = (DWORD)getpid();
	return TRUE;
}

WINFN(BOOL) ps_EnumProcessModules(HANDLE process, HMODULE *mods, DWORD cb,
				  DWORD *needed)
{
	if (!this_process(process))
		return FALSE;
	if (!needed || (cb && !mods)) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	size_t n = mod_list(mods, cb / sizeof(HMODULE));
	*needed = (DWORD)(n * sizeof(HMODULE));
	return TRUE;
}

WINFN(BOOL) ps_EnumProcessModulesEx(HANDLE process, HMODULE *mods, DWORD cb,
				    DWORD *needed, DWORD filter)
{
	return ps_EnumProcessModules(process, mods, cb, needed);
}

WINFN(DWORD) ps_GetModuleFileNameExA(HANDLE process, HMODULE h, LPSTR buf,
				     DWORD size)
{
	return this_process(process) ? module_file_name(h, buf, size, 0) : 0;
}

WINFN(DWORD) ps_GetModuleFileNameExW(HANDLE process, HMODULE h, LPWSTR buf,
				     DWORD size)
{
	return this_process(process) ? module_file_name(h, buf, size, 1) : 0;
}

/* The file name alone, cut short to fit. */
static DWORD module_base_name(HANDLE process, HMODULE h, void *buf,
			      DWORD size, int wide)
{
	struct module *m;

	if (!this_process(process) || !(m = module_of(h)) || !buf || !size)
		return 0;
	/* Names are ASCII; the count copied, without the terminator. */
	size_t len = strlen(m->name), n = len < size - 1 ? len : size - 1;
	for (size_t i = 0; i <= n; i++) {
		char c = i < n ? m->name[i] : 0;
		if (wide)
			((WCHAR *)buf)[i] = (BYTE)c;
		else
			((char *)buf)[i] = c;
	}
	return (DWORD)n;
}

WINFN(DWORD) ps_GetModuleBaseNameA(HANDLE process, HMODULE h, LPSTR buf,
				   DWORD size)
{
	return module_base_name(process, h, buf, size, 0);
}

WINFN(DWORD) ps_GetModuleBaseNameW(HANDLE process, HMODULE h, LPWSTR buf,
				   DWORD size)
{
	return module_base_name(process, h, buf, size, 1);
}

/* From the headers at the module's base, built-in modules' included. */
WINFN(BOOL) ps_GetModuleInformation(HANDLE process, HMODULE h,
				    LPMODULEINFO info, DWORD cb)
{
	struct module *m;

	if (!this_process(process) || !(m = module_of(h)))
		return FALSE;
	if (!info || cb < sizeof(*info)) {
		win_set_error(ERROR_INSUFFICIENT_BUFFER);
		return FALSE;
	}
	const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)m->base;
	const IMAGE_NT_HEADERS32 *nt =
		(const IMAGE_NT_HEADERS32 *)(m->base + dos->e_lfanew);
	info->lpBaseOfDll = m->base;
	info->SizeOfImage = nt->OptionalHeader.SizeOfImage;
	info->EntryPoint = nt->OptionalHeader.AddressOfEntryPoint ?
			   m->base + nt->OptionalHeader.AddressOfEntryPoint :
			   NULL;
	return TRUE;
}

/* The host's resident and peak sizes, as the working set. */
WINFN(BOOL) ps_GetProcessMemoryInfo(HANDLE process,
				    PPROCESS_MEMORY_COUNTERS pmc, DWORD cb)
{
	if (!this_process(process))
		return FALSE;
	if (!pmc || cb < sizeof(*pmc)) {
		win_set_error(ERROR_INSUFFICIENT_BUFFER);
		return FALSE;
	}
	memset(pmc, 0, sizeof(*pmc));
	pmc->cb = sizeof(*pmc);
	FILE *f = fopen("/proc/self/status", "r");
	char line[128];
	while (f && fgets(line, sizeof(line), f)) {
		unsigned long kb;
		if (sscanf(line, "VmRSS: %lu", &kb) == 1)
			pmc->WorkingSetSize = (SIZE_T)kb * 1024;
		else if (sscanf(line, "VmHWM: %lu", &kb) == 1)
			pmc->PeakWorkingSetSize = (SIZE_T)kb * 1024;
		else if (sscanf(line, "VmSize: %lu", &kb) == 1)
			pmc->PagefileUsage = (SIZE_T)kb * 1024;
		else if (sscanf(line, "VmPeak: %lu", &kb) == 1)
			pmc->PeakPagefileUsage = (SIZE_T)kb * 1024;
	}
	if (f)
		fclose(f);
	return TRUE;
}

/* The main module's path, as GetModuleFileNameEx gives it. */
WINFN(DWORD) ps_GetProcessImageFileNameA(HANDLE process, LPSTR buf, DWORD size)
{
	return this_process(process) ? module_file_name(NULL, buf, size, 0) : 0;
}

WINFN(DWORD) ps_GetProcessImageFileNameW(HANDLE process, LPWSTR buf, DWORD size)
{
	return this_process(process) ? module_file_name(NULL, buf, size, 1) : 0;
}

#define PS(name) { #name, 0, (void *)ps_##name }
#define K32(name) { "K32" #name, 0, (void *)ps_##name }

const struct builtin_export psapi_exports[] = {
	PS(EnumProcessModules),
	PS(EnumProcessModulesEx),
	PS(EnumProcesses),
	PS(GetModuleBaseNameA),
	PS(GetModuleBaseNameW),
	PS(GetModuleFileNameExA),
	PS(GetModuleFileNameExW),
	PS(GetModuleInformation),
	PS(GetProcessImageFileNameA),
	PS(GetProcessImageFileNameW),
	PS(GetProcessMemoryInfo),
	BUILTIN_END
};

static const struct builtin_export *const psapi_tables[] = { psapi_exports, NULL };

const struct builtin_dll builtin_psapi = { "psapi.dll", NULL, psapi_tables, 0 };

const struct builtin_export k32_module_exports[] = {
	K32(EnumProcessModules),
	K32(EnumProcessModulesEx),
	K32(EnumProcesses),
	K32(GetModuleBaseNameA),
	K32(GetModuleBaseNameW),
	K32(GetModuleFileNameExA),
	K32(GetModuleFileNameExW),
	K32(GetModuleInformation),
	K32(GetProcessImageFileNameA),
	K32(GetProcessImageFileNameW),
	K32(GetProcessMemoryInfo),
	E(CreateToolhelp32Snapshot),
	E(DelayLoadFailureHook),
	E(DisableThreadLibraryCalls),
	E(EnumResourceLanguagesA),
	E(EnumResourceLanguagesW),
	E(FindResourceA),
	E(FindResourceExA),
	E(FindResourceExW),
	E(FindResourceW),
	E(FreeLibrary),
	E(FreeLibraryAndExitThread),
	E(FreeResource),
	E(GetModuleFileNameA),
	E(GetModuleFileNameW),
	E(GetModuleHandleA),
	E(GetModuleHandleExA),
	E(GetModuleHandleExW),
	E(GetModuleHandleW),
	E(GetProcAddress),
	E(LoadLibraryA),
	E(LoadLibraryExA),
	E(LoadLibraryExW),
	E(LoadLibraryW),
	E(LoadResource),
	E(LockResource),
	E(Module32First),
	E(Module32FirstW),
	E(Module32Next),
	E(Module32NextW),
	E(Process32First),
	E(Process32FirstW),
	E(Process32Next),
	E(Process32NextW),
	E(SizeofResource),
	E(Thread32First),
	E(Thread32Next),
	BUILTIN_END
};
