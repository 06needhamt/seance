/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Module table: search, load with dependencies, resolve exports, unload.
 */
#include <dirent.h>
#include <stddef.h>
#include <limits.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "common/error.h"
#include "common/log.h"
#include "common/noted.h"
#include "loader/modules.h"
#include "runtime/crash.h"
#include "runtime/gate.h"
#include "runtime/runtime.h"
#include "runtime/seh.h"
#include "runtime/teb.h"
#include "runtime/trap.h"
#include "win32/codepage.h"
#include "win32/path.h"

#define MAX_FORWARD_DEPTH 16

static struct module *modules;
static struct module *main_module;
static pthread_mutex_t loader_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

#define LOCK()   pthread_mutex_lock(&loader_lock)
#define UNLOCK() pthread_mutex_unlock(&loader_lock)

/*
 * The PEB's loader data (PEB->Ldr), which code that finds modules without
 * calling the loader walks: shellcode-style API lookup in packers and
 * protectors (diavc.ax), for one. Laid out as Windows' PEB_LDR_DATA and
 * LDR_DATA_TABLE_ENTRY, whose natural alignment gives both the 32-bit and
 * the 64-bit offsets. Changed only under the loader lock, as on Windows.
 */
struct win_list {
	struct win_list *Flink, *Blink;
};

struct win_ustring {
	USHORT Length, MaximumLength;
	WCHAR *Buffer;
};

struct ldr_entry {
	struct win_list InLoadOrderLinks;		/* 0x00  0x00 */
	struct win_list InMemoryOrderLinks;		/* 0x08  0x10 */
	struct win_list InInitializationOrderLinks;	/* 0x10  0x20 */
	void *DllBase;					/* 0x18  0x30 */
	void *EntryPoint;				/* 0x1c  0x38 */
	ULONG SizeOfImage;				/* 0x20  0x40 */
	struct win_ustring FullDllName;			/* 0x24  0x48 */
	struct win_ustring BaseDllName;			/* 0x2c  0x58 */
	ULONG Flags;					/* 0x34  0x68 */
	USHORT LoadCount;				/* 0x38  0x6c */
	USHORT TlsIndex;				/* 0x3a  0x6e */
	struct win_list HashLinks;			/* 0x3c  0x70 */
	ULONG TimeDateStamp;				/* 0x44  0x80 */
	int in_init;		/* on InInitializationOrder */
};

struct ldr_data {
	ULONG Length;					/* 0x00  0x00 */
	BYTE Initialized;				/* 0x04  0x04 */
	void *SsHandle;					/* 0x08  0x08 */
	struct win_list InLoadOrderModuleList;		/* 0x0c  0x10 */
	struct win_list InMemoryOrderModuleList;	/* 0x14  0x20 */
	struct win_list InInitializationOrderModuleList; /* 0x1c  0x30 */
	void *EntryInProgress;				/* 0x24  0x40 */
};

_Static_assert(offsetof(struct ldr_entry, DllBase) == TEB_OFF(0x18, 0x30),
	       "LDR_DATA_TABLE_ENTRY layout");
_Static_assert(offsetof(struct ldr_entry, BaseDllName) == TEB_OFF(0x2c, 0x58),
	       "LDR_DATA_TABLE_ENTRY layout");
_Static_assert(offsetof(struct ldr_entry, TimeDateStamp) == TEB_OFF(0x44, 0x80),
	       "LDR_DATA_TABLE_ENTRY layout");
_Static_assert(offsetof(struct ldr_data, InInitializationOrderModuleList) ==
	       TEB_OFF(0x1c, 0x30), "PEB_LDR_DATA layout");

#define LDRP_IMAGE_DLL       0x00000004
#define LDRP_ENTRY_PROCESSED 0x00004000

static struct ldr_data ldr;

static void list_init(struct win_list *head)
{
	head->Flink = head->Blink = head;
}

static void list_append(struct win_list *head, struct win_list *e)
{
	e->Flink = head;
	e->Blink = head->Blink;
	head->Blink->Flink = e;
	head->Blink = e;
}

static void list_remove(struct win_list *e)
{
	e->Blink->Flink = e->Flink;
	e->Flink->Blink = e->Blink;
	e->Flink = e->Blink = e;
}

static int set_ustring(struct win_ustring *u, const char *s)
{
	WCHAR *w = utf8_to_utf16_dup(s);
	size_t n = 0;

	if (!w)
		return -1;
	while (w[n])
		n++;
	u->Buffer = w;
	u->Length = (USHORT)(n * sizeof(WCHAR));
	u->MaximumLength = (USHORT)((n + 1) * sizeof(WCHAR));
	return 0;
}

static size_t module_size(const struct module *m);
static void ldr_seed(void);

/* Puts m on the load- and memory-order lists, and init with init. */
static void ldr_add(struct module *m, int init)
{
	struct ldr_entry *e;

	ldr_seed();	/* which may list m itself, if it is the main image */
	if (m->ldr || !(e = calloc(1, sizeof(*e))))
		return;
	char *full = m->path ? path_to_windows(m->path) : NULL;
	if (!full && m != main_module) {
		size_t n = strlen(m->name) + 32;
		if ((full = malloc(n)))
			snprintf(full, n, "C:\\WINDOWS\\system32\\%s", m->name);
	} else if (!full && (full = malloc(32))) {
		snprintf(full, 32, "C:\\seance.exe");
	}
	if (!full || set_ustring(&e->FullDllName, full) ||
	    set_ustring(&e->BaseDllName, m->name)) {
		free(full);
		free(e->FullDllName.Buffer);
		free(e);
		return;
	}
	free(full);
	e->DllBase = m->base;
	e->SizeOfImage = (ULONG)module_size(m);
	if (m->img) {
		const struct pe_optional *o = &m->img->nt.OptionalHeader;
		if (o->AddressOfEntryPoint)
			e->EntryPoint = m->base + o->AddressOfEntryPoint;
		e->TimeDateStamp = m->img->nt.FileHeader.TimeDateStamp;
	}
	e->Flags = m != main_module ? LDRP_IMAGE_DLL : 0;
	e->LoadCount = m->pinned || m == main_module ? 0xffff : 1;
	list_init(&e->HashLinks);
	list_init(&e->InInitializationOrderLinks);
	list_append(&ldr.InLoadOrderModuleList, &e->InLoadOrderLinks);
	list_append(&ldr.InMemoryOrderModuleList, &e->InMemoryOrderLinks);
	m->ldr = e;
	if (init && m != main_module) {
		/* Windows leaves the main image off this one. */
		list_append(&ldr.InInitializationOrderModuleList,
			    &e->InInitializationOrderLinks);
		e->Flags |= LDRP_ENTRY_PROCESSED;
	}
}

/* After m's DllMain: it goes on the initialisation-order list. */
static void ldr_initialized(struct module *m)
{
	struct ldr_entry *e = m->ldr;

	if (e && !(e->Flags & LDRP_ENTRY_PROCESSED)) {
		list_append(&ldr.InInitializationOrderModuleList,
			    &e->InInitializationOrderLinks);
		e->Flags |= LDRP_ENTRY_PROCESSED;
	}
}

static void ldr_remove(struct module *m)
{
	struct ldr_entry *e = m->ldr;

	if (!e)
		return;
	list_remove(&e->InLoadOrderLinks);
	list_remove(&e->InMemoryOrderLinks);
	list_remove(&e->InInitializationOrderLinks);
	free(e->FullDllName.Buffer);
	free(e->BaseDllName.Buffer);
	free(e);
	m->ldr = NULL;
}

static const char *base_name(const char *path)
{
	const char *s = strrchr(path, '/');
	return s ? s + 1 : path;
}

/* Like Windows, a module name without an extension means NAME.dll. */
static void module_name(const char *name, char *out, size_t outsz)
{
	name = base_name(name);
	snprintf(out, outsz, "%s%s", name, strchr(name, '.') ? "" : ".dll");
}

/* Prefixes the current error message with "<prefix>: ". */
static void error_prefix(const char *prefix)
{
	char msg[512];

	snprintf(msg, sizeof(msg), "%s", vfw_error());
	vfw_set_error("%s: %s", prefix, msg);
}

/* DllMain (or TLS callbacks) of DLLs being attached on this thread. */
static __thread int attaching_here;

int mod_attaching_here(void)
{
	return attaching_here > 0;
}

struct module *mod_find(const char *name)
{
	char want[256];
	struct module *found = NULL;

	module_name(name, want, sizeof(want));
	LOCK();
	for (struct module *m = modules; m && !found; m = m->next)
		if (!strcasecmp(m->name, want))
			found = m;
	UNLOCK();
	return found;
}

struct module *mod_from_base(const void *base)
{
	struct module *found = NULL;

	LOCK();
	for (struct module *m = modules; m && !found; m = m->next)
		if (m->base == base)
			found = m;
	if (!found && main_module && main_module->base == base)
		found = main_module;
	UNLOCK();
	return found;
}

/* The whole image: a PE's mapping, or a built-in's generated image (its
 * export stubs and kernel32's call gate lie past the first page). */
static size_t module_size(const struct module *m)
{
	if (m->img)
		return m->img->map_len;
	const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)m->base;
	if (!m->base || dos->e_magic != IMAGE_DOS_SIGNATURE)
		return 0x1000;
	DWORD size;
	/* At the same offset in both optional header layouts. */
	memcpy(&size, m->base + dos->e_lfanew + 4 + sizeof(IMAGE_FILE_HEADER) +
		      offsetof(IMAGE_OPTIONAL_HEADER32, SizeOfImage),
	       sizeof(size));
	return size;
}

struct module *mod_from_address(const void *addr)
{
	struct module *found = NULL;
	const BYTE *a = addr;

	LOCK();
	for (struct module *m = modules; m && !found; m = m->next)
		if (a >= m->base && a < m->base + module_size(m))
			found = m;
	UNLOCK();
	return found;
}

void mod_describe_address(const void *addr, char *out, size_t outsz)
{
	struct module *m = mod_from_address(addr);

	if (m)
		snprintf(out, outsz, "%s+0x%x", m->name,
			 (unsigned)((const BYTE *)addr - m->base));
	else
		snprintf(out, outsz, "%p", addr);
}

int mod_describe_address_try(const void *addr, char *out, size_t outsz)
{
	const BYTE *a = addr;
	int found = 0;

	if (pthread_mutex_trylock(&loader_lock))
		return 0;
	for (struct module *m = modules; m && !found; m = m->next)
		if (a >= m->base && a < m->base + module_size(m)) {
			snprintf(out, outsz, "%s+0x%x", m->name,
				 (unsigned)(a - m->base));
			found = 1;
		}
	UNLOCK();
	return found;
}

/* Looks for name in dir, ignoring case. Returns 0 and the path, or -1. */
static int find_in_dir(const char *dir, const char *name, char *out,
		       size_t outsz)
{
	snprintf(out, outsz, "%s/%s", dir, name);
	if (!access(out, R_OK))
		return 0;

	DIR *d = opendir(dir);
	if (!d)
		return -1;
	struct dirent *e;
	int found = -1;
	while ((e = readdir(d))) {
		if (!strcasecmp(e->d_name, name)) {
			snprintf(out, outsz, "%s/%s", dir, e->d_name);
			found = 0;
			break;
		}
	}
	closedir(d);
	return found;
}

#if defined(__x86_64__)
#define NATIVE_MACHINE IMAGE_FILE_MACHINE_AMD64
#else
#define NATIVE_MACHINE IMAGE_FILE_MACHINE_I386
#endif

/*
 * find_in_dir, passing over a DLL built for the other architecture when
 * same_arch is set: Windows' loader skips a 32-bit msvcr90.dll on a 64-bit
 * process's path (or the reverse) and keeps looking, falling back to the
 * system's own. A file that isn't a PE at all is still found, so its
 * error is the one reported.
 */
static int find_arch(const char *dir, const char *name, char *out,
		     size_t outsz, int same_arch)
{
	if (find_in_dir(dir, name, out, outsz))
		return -1;
	if (!same_arch)
		return 0;
	WORD m = pe_peek_machine(out);
	if (m && m != NATIVE_MACHINE) {
		TRACE("%s: skipping it, built for another architecture", out);
		return -1;
	}
	return 0;
}

static int search_arch(const char *name, const struct module *importer,
		       char *out, size_t outsz, int same_arch)
{
	if (importer && importer->path) {
		char dir[PATH_MAX];
		const char *slash = strrchr(importer->path, '/');
		if (slash)
			snprintf(dir, sizeof(dir), "%.*s",
				 (int)(slash - importer->path), importer->path);
		else
			snprintf(dir, sizeof(dir), ".");
		if (!find_arch(dir, name, out, outsz, same_arch))
			return 0;
	}

	const char *env = getenv("VFW_PATH");
	if (env) {
		char *copy = strdup(env), *save = NULL;
		for (char *dir = strtok_r(copy, ":", &save); dir;
		     dir = strtok_r(NULL, ":", &save)) {
			if (!find_arch(dir, name, out, outsz, same_arch)) {
				free(copy);
				return 0;
			}
		}
		free(copy);
	}

	return find_arch(".", name, out, outsz, same_arch);
}

/* Where a DLL this process can load is: of its own architecture. */
static int search(const char *name, const struct module *importer,
		  char *out, size_t outsz)
{
	return search_arch(name, importer, out, outsz, 1);
}

int mod_search(const char *name, const struct module *importer,
	       char *out, size_t outsz)
{
	return search_arch(name, importer, out, outsz, 0);
}

static int force_reloc(void)
{
	const char *v = getenv("VFW_FORCE_RELOC");
	return v && *v && strcmp(v, "0");
}

/* The dependency of m called name, loading it (and holding a ref) if new. */
static struct module *dep_get(struct module *m, const char *name)
{
	char want[256];

	module_name(name, want, sizeof(want));
	if (!strcasecmp(m->name, want))
		return m;
	for (size_t i = 0; i < m->ndeps; i++)
		if (!strcasecmp(m->deps[i]->name, want))
			return m->deps[i];

	struct module **deps = realloc(m->deps, (m->ndeps + 1) * sizeof(*deps));
	if (!deps) {
		vfw_set_error("out of memory");
		return NULL;
	}
	m->deps = deps;
	struct module *dep = mod_load(name, m);
	if (dep)
		m->deps[m->ndeps++] = dep;
	return dep;
}

static void *lookup_name(struct module *m, const char *name, WORD hint,
			 int depth);
static void *lookup_ordinal(struct module *m, WORD ordinal, int depth);

static void *export_address(struct module *m, const struct pe_export *e,
			    int depth)
{
	if (!e->forwarder)
		return m->base + e->rva;

	const char *fwd = e->forwarder;
	const char *dot = strrchr(fwd, '.');
	if (!dot || dot == fwd || !dot[1]) {
		vfw_set_error("%s: bad forwarder '%s'", m->name, fwd);
		return NULL;
	}
	if (depth >= MAX_FORWARD_DEPTH) {
		vfw_set_error("%s: forwarder chain too deep at '%s'", m->name, fwd);
		return NULL;
	}

	char dll[256];
	snprintf(dll, sizeof(dll), "%.*s", (int)(dot - fwd), fwd);
	struct module *target = dep_get(m, dll);
	if (!target)
		return NULL;
	if (dot[1] == '#')
		return lookup_ordinal(target, (WORD)strtoul(dot + 2, NULL, 10),
				      depth + 1);
	return lookup_name(target, dot + 1, 0, depth + 1);
}

static void *lookup_name(struct module *m, const char *name, WORD hint,
			 int depth)
{
	struct pe_export e;

	if (m->builtin) {
		void *p = builtin_export(m->builtin, name);
		if (!p)
			vfw_set_error("%s: %s is not implemented", m->name, name);
		return p;
	}
	if (!m->img) {
		vfw_set_error("%s: no export named %s", m->name, name);
		return NULL;
	}
	if (pe_find_export(m->img, name, hint, &e)) {
		error_prefix(m->name);
		return NULL;
	}
	return export_address(m, &e, depth);
}

static void *lookup_ordinal(struct module *m, WORD ordinal, int depth)
{
	struct pe_export e;

	if (m->builtin) {
		void *p = builtin_export_ordinal(m->builtin, ordinal);
		if (!p)
			vfw_set_error("%s: ordinal %u is not implemented",
				      m->name, ordinal);
		return p;
	}
	if (!m->img) {
		vfw_set_error("%s: no export with ordinal %u", m->name, ordinal);
		return NULL;
	}
	if (pe_find_export_ordinal(m->img, ordinal, &e)) {
		error_prefix(m->name);
		return NULL;
	}
	return export_address(m, &e, depth);
}

void *mod_get_proc(struct module *mod, const char *name)
{
	LOCK();
	void *p = lookup_name(mod, name, 0, 0);
	UNLOCK();
	return p;
}

void *mod_get_ordinal(struct module *mod, WORD ordinal)
{
	LOCK();
	void *p = lookup_ordinal(mod, ordinal, 0);
	UNLOCK();
	return p;
}

static void *resolve_import(void *ctx, const struct pe_import *imp)
{
	struct module *m = ctx;
	struct module *dep = dep_get(m, imp->dll);

	if (!dep)
		return NULL;
	void *p = imp->name ? lookup_name(dep, imp->name, imp->ordinal, 0) :
			      lookup_ordinal(dep, imp->ordinal, 0);

	/*
	 * An unimplemented built-in function does not stop the load: the
	 * import is bound to a trap that reports it if it is ever called.
	 */
	if (!p && dep->builtin) {
		if (imp->name)
			TRACE("%s: %s!%s is not implemented; bound to a trap",
			      m->name, dep->name, imp->name);
		else
			TRACE("%s: %s!#%u is not implemented; bound to a trap",
			      m->name, dep->name, imp->ordinal);
		p = trap_thunk(dep->name, imp->name, imp->ordinal);
		if (!p)
			vfw_set_error("out of memory");
	}
	return p;
}

/*
 * Delay-load imports, bound at load time. Unlike a normal import, one that
 * can't be had doesn't stop the load: the DLL would only have failed when
 * it first called it, so it is bound to a trap saying why.
 */
struct delay_ctx {
	struct module *m;
	char failed[256];	/* the last DLL that couldn't be loaded */
	char why[160];
};

static void *resolve_delayed(void *ctx, const struct pe_import *imp)
{
	struct delay_ctx *d = ctx;
	struct module *dep = NULL;
	char why[160];

	if (strcasecmp(d->failed, imp->dll)) {
		dep = dep_get(d->m, imp->dll);
		if (!dep) {
			snprintf(d->failed, sizeof(d->failed), "%s", imp->dll);
			snprintf(d->why, sizeof(d->why),
				 "that delay-loaded DLL could not be loaded (%s)",
				 vfw_error());
			TRACE("%s: delay-loaded %s: %s", d->m->name, imp->dll,
			      vfw_error());
		}
	}
	if (!dep)
		return trap_thunk_why(imp->dll, imp->name, imp->ordinal, d->why);

	void *p = imp->name ? lookup_name(dep, imp->name, imp->ordinal, 0) :
			      lookup_ordinal(dep, imp->ordinal, 0);
	if (p)
		return p;
	if (dep->builtin)
		return trap_thunk(dep->name, imp->name, imp->ordinal);
	snprintf(why, sizeof(why), "%s doesn't export it", dep->name);
	TRACE("%s: delay-loaded %s!%s: not exported", d->m->name, imp->dll,
	      imp->name ? imp->name : "#");
	return trap_thunk_why(dep->name, imp->name, imp->ordinal, why);
}

static void *delay_handle(void *ctx, const char *dll)
{
	struct delay_ctx *d = ctx;
	char want[256];

	module_name(dll, want, sizeof(want));
	for (size_t i = 0; i < d->m->ndeps; i++)
		if (!strcasecmp(d->m->deps[i]->name, want))
			return d->m->deps[i]->base;
	return NULL;
}

static void unlink_module(struct module *m)
{
	for (struct module **p = &modules; *p; p = &(*p)->next) {
		if (*p == m) {
			*p = m->next;
			return;
		}
	}
}

/*
 * Drops m from every other module's dependency list. Normally nothing still
 * lists a module being unloaded, but a failed load can leave one in a cycle
 * (A imports B imports A, then A fails).
 */
static void forget(struct module *m)
{
	for (struct module *x = modules; x; x = x->next) {
		size_t j = 0;
		for (size_t i = 0; i < x->ndeps; i++)
			if (x->deps[i] != m)
				x->deps[j++] = x->deps[i];
		x->ndeps = j;
	}
}

/* Frees m, then releases what it depended on. */
static void unload(struct module *m)
{
	struct module **deps = m->deps;
	size_t ndeps = m->ndeps;

	unlink_module(m);
	forget(m);
	ldr_remove(m);
#if defined(__x86_64__)
	if (m->img && m->base)
		cxx_forget_image(m->base, m->img->map_len);
#endif
	if (m->img)
		pe_free(m->img);
	else
		builtin_free_image(m->base);
	free(m->name);
	free(m->path);
	free(m);
	for (size_t i = 0; i < ndeps; i++)
		mod_free(deps[i]);
	free(deps);
}

/* TLS callbacks run before DllMain, for detach as well as attach. */
static void detach_calls(void *arg)
{
	struct module *m = arg;

	pe_tls_notify(m->img, DLL_PROCESS_DETACH);
	pe_call_entry(m->img, DLL_PROCESS_DETACH);
}

/*
 * A DLL that crashes as it is unloaded (packed.dll, whose unpacker jumps
 * into memory gone by then) has done its work: the crash is reported,
 * then let go.
 */
static void detach(struct module *m)
{
	if (!m->img)
		return;
	if (crash_try(detach_calls, m))
		vfw_warn("%s crashed while being unloaded; carrying on",
			 m->name);
}

void mod_thread_notify(DWORD reason)
{
	LOCK();
	size_t n = 0;
	for (struct module *m = modules; m; m = m->next)
		n++;
	struct module **list = n ? malloc(n * sizeof(*list)) : NULL;
	if (list) {
		/* modules is newest first. */
		size_t i = n;
		for (struct module *m = modules; m; m = m->next)
			list[--i] = m;
		for (size_t k = 0; k < n; k++) {
			struct module *m = list[reason == DLL_THREAD_DETACH ? n - 1 - k : k];
			if (!m->img || !m->attached)
				continue;
			pe_tls_notify(m->img, reason);
			if (!m->no_thread_calls)
				pe_call_entry(m->img, reason);
		}
		free(list);
	}
	UNLOCK();
}

static struct module *new_module(const char *name, const char *path)
{
	struct module *m = calloc(1, sizeof(*m));

	if (!m || !(m->name = strdup(name)) ||
	    (path && !(m->path = strdup(path)))) {
		vfw_set_error("out of memory");
		if (m)
			free(m->name);
		free(m);
		return NULL;
	}
	m->refcount = 1;
	return m;
}

static struct module *load_builtin(const char *name,
				   const struct builtin_dll *b)
{
	struct module *m = new_module(name, NULL);

	if (!m)
		return NULL;
	m->builtin = b;
	m->base = builtin_fake_image(b);
	if (!m->base) {
		vfw_set_error("%s: cannot map a module header", name);
		free(m->name);
		free(m);
		return NULL;
	}
	m->attached = 1;
	/*
	 * Never unloaded, as on Windows: kernel32's image holds the call
	 * gate, and code that found it by its header keeps using it.
	 */
	if (!strcasecmp(b->name, "kernel32.dll") || !strcasecmp(b->name, "ntdll.dll"))
		m->pinned = 1;
	m->next = modules;
	modules = m;
	ldr_add(m, 1);
	TRACE("loaded built-in %s", name);
	return m;
}

static struct module *load_pe(const char *path)
{
	struct pe_image *img = pe_open(path);
	if (!img)
		return NULL;
	if (!(img->nt.FileHeader.Characteristics & IMAGE_FILE_DLL)) {
		vfw_set_error("%s: not a DLL", path);
		pe_free(img);
		return NULL;
	}

	/*
	 * Its work is done by a 16-bit DLL it thunks to (Mvicod32.dll, to
	 * MVICOD16.DLL), which can't run here; DllMain would only fail, or
	 * say "Wrong OS" first.
	 */
	const char *thunk = pe_win9x_thunk(img);
	if (thunk) {
		vfw_set_error("%s: a Windows 9x DLL that runs through a 16-bit "
			      "one (it imports %s, for thunks); only 32-bit code "
			      "runs here", base_name(path), thunk);
		pe_free(img);
		return NULL;
	}

	struct module *m = new_module(base_name(path), path);
	if (!m) {
		pe_free(img);
		return NULL;
	}
	m->img = img;
	/* In the table before its imports, so circular imports find it. */
	m->next = modules;
	modules = m;

	if (pe_map(img, force_reloc() ? PE_MAP_FORCE_RELOC : 0)) {
		error_prefix(m->name);
		goto fail;
	}
	m->base = img->base;
	ldr_add(m, 0);
	struct delay_ctx delay = { .m = m };
	if (pe_bind_imports(img, resolve_import, m) ||
	    pe_bind_delay_imports(img, resolve_delayed, delay_handle, &delay) ||
	    pe_tls_init(img) ||
	    pe_protect(img)) {
		error_prefix(m->name);
		goto fail;
	}
	TRACE("loaded %s at %p%s", path, (void *)m->base,
	      img->relocated ? " (relocated)" : "");
	/*
	 * kernel32's image holds the call gate DllMain returns into, which a
	 * packed DLL's DllMain scans down from to find kernel32.
	 */
	if (!gate_copy()) {
		const struct builtin_dll *k32 = builtin_find("kernel32.dll");
		if (k32 && !mod_find("kernel32.dll"))
			load_builtin("kernel32.dll", k32);
	}
	/* From before its TLS callbacks, which may load DLLs too. */
	unsigned mark = mod_missing_mark();
	attaching_here++;
	pe_tls_notify(img, DLL_PROCESS_ATTACH);
	int attached = pe_call_entry(img, DLL_PROCESS_ATTACH);
	attaching_here--;
	if (!attached) {
		char looked[512];
		mod_missing_since(mark, looked, sizeof(looked));
		int one = !strchr(looked, ',');
		vfw_set_error("%s: DllMain(DLL_PROCESS_ATTACH) failed%s%s%s%s%s",
			      m->name, looked[0] ? "; it looked for " : "", looked,
			      !looked[0] ? "" : one ? ", which isn't here (add its" :
			      ", which aren't here (add their",
			      looked[0] ? " directory to VFW_PATH)" : "", "");
		/* Windows tells a DLL that refused to attach that it is detaching. */
		detach(m);
		goto fail;
	}
	m->attached = 1;
	ldr_initialized(m);
	return m;

fail:
	unload(m);
	return NULL;
}

/*
 * Per thread, so a message names only what that thread's open looked for
 * (a DllMain or DRV_LOAD runs on the thread that opens the driver).
 */
static __thread struct noted missing;

void mod_note_missing(const char *name)
{
	noted_add(&missing, name);
}

unsigned mod_missing_mark(void)
{
	return noted_mark(&missing);
}

void mod_missing_since(unsigned mark, char *buf, size_t size)
{
	noted_since(&missing, mark, buf, size);
}

/*
 * Sets up PEB->Ldr the first time a module is listed, as Windows XP has
 * it: the main image, then ntdll and kernel32 (both pinned).
 */
static void ldr_seed(void)
{
	static int seeded;

	if (seeded)
		return;
	seeded = 1;
	ldr.Length = sizeof(ldr);
	ldr.Initialized = 1;
	list_init(&ldr.InLoadOrderModuleList);
	list_init(&ldr.InMemoryOrderModuleList);
	list_init(&ldr.InInitializationOrderModuleList);
	peb_get()->Ldr = &ldr;
	/*
	 * The main image heads the load order, even when mod_main() made it
	 * first: its ldr_add() is what brought us here, with seeded set.
	 */
	struct module *m = mod_main();
	if (m && !m->ldr)
		ldr_add(m, 0);
	static const char *const first[] = { "ntdll.dll", "kernel32.dll" };
	for (size_t i = 0; i < sizeof(first) / sizeof(first[0]); i++) {
		const struct builtin_dll *b = builtin_find(first[i]);
		if (b && !mod_find(first[i]))
			load_builtin(first[i], b);
	}
}

struct module *mod_load(const char *name, struct module *importer)
{
	char want[256], path[PATH_MAX];
	struct module *m = NULL;

	if (runtime_enter())
		return NULL;
	module_name(name, want, sizeof(want));

	LOCK();
	ldr_seed();
	if ((m = mod_find(want))) {
		m->refcount++;
		goto out;
	}

	if (strchr(name, '/')) {
		snprintf(path, sizeof(path), "%s", name);
	} else {
		const struct builtin_dll *b = builtin_find(want);
		if (b && !builtin_shadowable(b, want)) {
			m = load_builtin(want, b);
			goto out;
		}
		if (search(want, importer, path, sizeof(path))) {
			if (b) {
				m = load_builtin(want, b);
				goto out;
			}
			vfw_set_error("%s: not found (searched %s$VFW_PATH and the current directory)",
				      want, importer ? "the importer's directory, " : "");
			/* The DLL missing, not one that imports it. */
			mod_note_missing(want);
			goto out;
		}
	}
	m = load_pe(path);
	/* A path to no file is a DLL missing too; one that won't load isn't. */
	if (!m && access(path, F_OK) && (errno == ENOENT || errno == ENOTDIR))
		mod_note_missing(base_name(path));
out:
	UNLOCK();
	return m;
}

struct module *mod_main(void)
{
	LOCK();
	if (!main_module) {
		struct module *m = new_module("seance.exe", NULL);
		if (m && (m->base = builtin_fake_image(NULL))) {
			m->attached = 1;
			main_module = m;
			peb_get()->ImageBaseAddress = m->base;
			ldr_add(m, 0);
		} else if (m) {
			free(m->name);
			free(m);
		}
	}
	UNLOCK();
	return main_module;
}

size_t mod_list(HMODULE *out, size_t max)
{
	struct module *main = mod_main();
	size_t n = 0;

	LOCK();
	if (main && n++ < max)
		out[0] = (HMODULE)main->base;
	for (struct module *m = modules; m; m = m->next)
		if (m != main && n++ < max)
			out[n - 1] = (HMODULE)m->base;
	UNLOCK();
	return n;
}

void mod_lock(void)
{
	LOCK();
}

void mod_unlock(void)
{
	UNLOCK();
}

void mod_addref(struct module *mod)
{
	if (!mod || mod == main_module)
		return;
	LOCK();
	mod->refcount++;
	UNLOCK();
}

void mod_pin(struct module *mod)
{
	if (!mod || mod == main_module)
		return;
	LOCK();
	mod->pinned = 1;
	UNLOCK();
}

void mod_free(struct module *mod)
{
	if (!mod || mod == main_module || mod->pinned)
		return;
	LOCK();
	if (--mod->refcount <= 0) {
		if (mod->attached)
			detach(mod);
		unload(mod);
	}
	UNLOCK();
}
