/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The runtime core: TEBs behind %fs, TLS slots, built-in modules and trap
 * thunks for unimplemented imports.
 */
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common/error.h"
#include "common/sanitizer.h"
#include "loader/modules.h"
#include "runtime/builtin.h"
#include "runtime/crash.h"
#include "runtime/gate.h"
#include "runtime/runtime.h"
#include "runtime/seh.h"
#include "runtime/teb.h"
#include "test.h"

/*
 * A TEB field the way Win32 code reads it: fs:[offset] on i386, and on
 * x86-64 gs:[offset] at the Win64 offset (which these i386 ones map to).
 */
#if defined(__x86_64__)
static ULONG_PTR fs_read(DWORD offset)
{
	ULONG_PTR v;
	DWORD off64 = offset == 0x18 ? 0x30 : offset == 0x30 ? 0x60 :
		      offset == 0x20 ? 0x40 : offset == 0x24 ? 0x48 : offset;
	__asm__ volatile("movq %%gs:(%1), %0" : "=r"(v) : "r"((ULONG_PTR)off64));
	return v;
}
#else
static DWORD fs_read(DWORD offset)
{
	DWORD v;
	__asm__ volatile("movl %%fs:(%1), %0" : "=r"(v) : "r"(offset));
	return v;
}
#endif

static void test_teb(void)
{
	CHECK_EQ(runtime_enter(), 0);
	struct win_teb *teb = teb_current();
	CHECK(teb != NULL);
	if (!teb)
		return;

	CHECK(teb_init_thread() == teb);	/* idempotent */
	CHECK(fs_read(0x18) == (uintptr_t)teb);
#if !defined(__x86_64__)
	CHECK_EQ(fs_read(0x00), 0xffffffff);	/* empty SEH chain */
#endif
	CHECK(fs_read(0x30) == (uintptr_t)peb_get());
	CHECK_EQ(fs_read(0x20), (DWORD)getpid());
	/* The frame address, not a local: ASan may move locals off the stack. */
	BYTE *frame = __builtin_frame_address(0);
	CHECK((BYTE *)teb->StackLimit < frame && frame < (BYTE *)teb->StackBase);

	struct win_peb *peb = peb_get();
	CHECK_EQ(peb->OSMajorVersion, 5);
	CHECK_EQ(peb->OSMinorVersion, 1);
	CHECK(peb->NumberOfProcessors >= 1);
	/* There before anything asks: DLLs read it there themselves. */
	CHECK(peb->ProcessHeap != NULL);

	WORD cw;
	__asm__ volatile("fnstcw %0" : "=m"(cw));
	CHECK_EQ(cw, 0x27f);
}

struct thread_result {
	struct win_teb *teb;
	ULONG_PTR fs_self;
	void *slot_value;
	DWORD tid;
};

static DWORD shared_slot;

static void *thread_main(void *arg)
{
	struct thread_result *r = arg;

	if (runtime_enter())
		return NULL;
	r->teb = teb_current();
	r->fs_self = fs_read(0x18);
	r->slot_value = teb_tls_get(shared_slot);	/* not the main thread's */
	teb_tls_set(shared_slot, (void *)0x5678);
	r->tid = fs_read(0x24);
	teb_exit_thread();
	return NULL;
}

static void test_threads_and_tls(void)
{
	shared_slot = teb_tls_alloc();
	CHECK(shared_slot != 0xffffffff);
	CHECK(teb_tls_valid(shared_slot));
	CHECK(teb_tls_get(shared_slot) == NULL);
	CHECK(teb_tls_set(shared_slot, (void *)0x1234));
	CHECK(teb_tls_get(shared_slot) == (void *)0x1234);
	CHECK(teb_current()->TlsSlots[shared_slot] == (void *)0x1234);

	struct thread_result r = { 0 };
	pthread_t t;
	CHECK_EQ(pthread_create(&t, NULL, thread_main, &r), 0);
	pthread_join(t, NULL);
	CHECK(r.teb != NULL && r.teb != teb_current());
	CHECK(r.fs_self == (uintptr_t)r.teb);
	CHECK(r.slot_value == NULL);
	CHECK(r.tid != 0 && r.tid != fs_read(0x24));
	/* The other thread's write didn't touch ours. */
	CHECK(teb_tls_get(shared_slot) == (void *)0x1234);

	/* Slots past the 64 in the TEB go to the expansion array. */
	DWORD slots[70];
	int n = 0;
	for (; n < 70; n++)
		if ((slots[n] = teb_tls_alloc()) == 0xffffffff)
			break;
	CHECK_EQ(n, 70);
	DWORD high = slots[69];
	CHECK(high >= TEB_TLS_SLOTS);
	CHECK(teb_tls_set(high, (void *)0x9abc));
	CHECK(teb_tls_get(high) == (void *)0x9abc);
	CHECK(teb_current()->TlsExpansionSlots != NULL);

	/* Freeing clears the slot, and it can be handed out again. */
	for (int i = 0; i < n; i++)
		CHECK(teb_tls_free(slots[i]));
	CHECK(!teb_tls_free(slots[0]));
	CHECK(teb_tls_free(shared_slot));
	DWORD again = teb_tls_alloc();
	CHECK_EQ(again, shared_slot);
	CHECK(teb_tls_get(again) == NULL);
	teb_tls_free(again);
	CHECK(!teb_tls_valid(TEB_TLS_MAX));
}

static void test_builtin_tables(void)
{
	/* Names must be unique within each DLL, and all findable. */
	for (const struct builtin_dll *const *d = builtin_dlls; *d; d++) {
		const struct builtin_dll *dll = *d;
		size_t n = builtin_count(dll);
		int unique = 1;

		/*
		 * Every DLL has exports. fallback (the C runtimes', msvcrt.dll
		 * and crtdll.dll) governs precedence (a real DLL of that name
		 * on the search path still wins), not whether there's anything
		 * behind it.
		 */
		CHECK(n > 0);
		CHECK(!dll->fallback || !strcmp(dll->name, "msvcrt.dll") ||
		      !strcmp(dll->name, "crtdll.dll"));
		for (size_t i = 0; i < n; i++) {
			const struct builtin_export *e = builtin_entry(dll, i);
			const struct builtin_export *prev =
				i ? builtin_entry(dll, i - 1) : NULL;
			if (prev && !strcmp(prev->name, e->name)) {
				fprintf(stderr, "%s exports %s twice\n",
					dll->name, e->name);
				unique = 0;
			}
			CHECK(e->addr != NULL);
		}
		CHECK(unique);
		for (size_t i = 0; i < n && unique; i++) {
			const struct builtin_export *e = builtin_entry(dll, i);
			CHECK(builtin_export(dll, e->name) == e->addr);
		}
	}
	CHECK(builtin_entry(builtin_dlls[0], builtin_count(builtin_dlls[0])) == NULL);

	CHECK(builtin_find("KERNEL32.DLL") != NULL);
	CHECK(builtin_find("kernel32.dll") == builtin_find("Kernel32.Dll"));
	CHECK(builtin_find("kernel33.dll") == NULL);
	CHECK(builtin_find("pe_basic.dll") == NULL);

	/* The system DLLs a codec may import, and their aliases. */
	static const char *const names[] = {
		"winmm.dll", "msvfw32.dll", "user32.dll", "gdi32.dll",
		"advapi32.dll", "version.dll", "ole32.dll", "msvcrt.dll",
		"MSVCR71.DLL", "msvcrt20.dll", "ucrtbase.dll",
		"api-ms-win-crt-runtime-l1-1-0.dll",
	};
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (!builtin_find(names[i])) {
			fprintf(stderr, "no built-in for %s\n", names[i]);
			CHECK(0);
		}
	CHECK(!builtin_find("winmm.dll")->fallback);
	CHECK(!builtin_find("msvfw32.dll")->fallback);
	CHECK(!builtin_find("version.dll")->fallback);
	CHECK(!builtin_find("ole32.dll")->fallback);
	CHECK(!builtin_find("shell32.dll")->fallback);
	CHECK(!builtin_find("oleaut32.dll")->fallback);
	CHECK(!builtin_find("comdlg32.dll")->fallback);
	CHECK(!builtin_find("comctl32.dll")->fallback);
	CHECK(builtin_find("msvcr90.dll") == builtin_find("msvcrt.dll"));
	CHECK(builtin_find("msvcrt.dll")->fallback);
	CHECK(builtin_find("msvcr.dll") == NULL);
}

/*
 * A fallback built-in is used only when no DLL of that name is found; a
 * native copy on the search path wins.
 */
static void test_fallback_builtins(void)
{
	struct module *m = mod_load("MSVCR71", NULL);
	CHECK(m && m->builtin && m->builtin->fallback && !m->img);
	if (m)
		CHECK(mod_get_proc(m, "printf") != NULL);
	mod_free(m);

	char dir[4096], dst[4200];
	const char *t = getenv("TMPDIR");
	snprintf(dir, sizeof(dir), "%s/vfw-rt-XXXXXX", t && *t ? t : "/tmp");
	if (!mkdtemp(dir)) {
		CHECK(0);
		return;
	}
	snprintf(dst, sizeof(dst), "%s/msvcr71.dll", dir);
	void *data;
	size_t len;
	CHECK_EQ(vfw_read_file(fixture("pe_basic.dll"), &data, &len), 0);
	FILE *f = fopen(dst, "wb");
	CHECK(f && fwrite(data, 1, len, f) == len);
	if (f)
		fclose(f);
	free(data);

	setenv("VFW_PATH", dir, 1);
	m = mod_load("msvcr71.dll", NULL);
	CHECK(m && !m->builtin && m->img);
	mod_free(m);
	unsetenv("VFW_PATH");
	unlink(dst);
	rmdir(dir);

	/* kernel32 is always the built-in one. */
	m = mod_load("kernel32.dll", NULL);
	CHECK(m && m->builtin && !m->builtin->fallback);
	mod_free(m);

	/*
	 * msvcrt.dll is a KnownDLL: an older copy beside a codec doesn't
	 * shadow the built-in one, though a versioned CRT's copy does.
	 */
	const struct builtin_dll *crt = builtin_find("msvcrt.dll");
	CHECK(crt && !builtin_shadowable(crt, "msvcrt.dll"));
	CHECK(crt && builtin_shadowable(crt, "msvcr90.dll"));
	CHECK(!builtin_shadowable(builtin_find("kernel32.dll"), "kernel32.dll"));
}

typedef DWORD (CDECL *dword_arg_fn)(DWORD);
typedef DWORD (CDECL *dword_fn)(void);
typedef WORD (CDECL *word_fn)(void);

/* Copies a file; 0 on success. */
static int copy_file(const char *from, const char *to)
{
	void *data;
	size_t len;
	if (vfw_read_file(from, &data, &len))
		return -1;
	FILE *f = fopen(to, "wb");
	int ok = f && fwrite(data, 1, len, f) == len;
	if (f)
		fclose(f);
	free(data);
	return ok ? 0 : -1;
}

/*
 * A DLL of the other architecture on the search path is passed over, as
 * Windows' loader does, for one further along, or the built-in one.
 */
static void test_wrong_arch_skipped(void)
{
#if defined(__x86_64__)
	const char *var = "VFW_FIXTURES32";
#else
	const char *var = "VFW_FIXTURES64";
#endif
	const char *other = getenv(var);
	char src[4200], dir[2048], first[4200], second[4200];
	const char *t = getenv("TMPDIR");

	snprintf(src, sizeof(src), "%s/pe_basic.dll", other ? other : "");
	if (!other || access(src, R_OK)) {
		printf("  (no other-architecture fixtures: skipping)\n");
		return;
	}
	snprintf(dir, sizeof(dir), "%s/vfw-arch-XXXXXX", t && *t ? t : "/tmp");
	if (!mkdtemp(dir)) {
		CHECK(0);
		return;
	}
	char sub[2100];
	snprintf(sub, sizeof(sub), "%s/b", dir);
	mkdir(sub, 0700);
	snprintf(first, sizeof(first), "%s/zz_arch.dll", dir);
	snprintf(second, sizeof(second), "%s/zz_arch.dll", sub);
	CHECK_EQ(copy_file(src, first), 0);
	CHECK_EQ(copy_file(fixture("pe_basic.dll"), second), 0);

	char path[8600];
	snprintf(path, sizeof(path), "%s:%s", dir, sub);
	setenv("VFW_PATH", path, 1);
	struct module *m = mod_load("zz_arch.dll", NULL);
	CHECK(m && m->path && !strcmp(m->path, second));
	mod_free(m);

	/* The 32-bit msvcr90.dll beside a 64-bit DLL, or the reverse. */
	snprintf(first, sizeof(first), "%s/msvcr90.dll", dir);
	CHECK_EQ(copy_file(src, first), 0);
	setenv("VFW_PATH", dir, 1);
	m = mod_load("msvcr90.dll", NULL);
	CHECK(m && m->builtin);
	mod_free(m);
	unsetenv("VFW_PATH");

	unlink(first);
	snprintf(first, sizeof(first), "%s/zz_arch.dll", dir);
	unlink(first);
	unlink(second);
	rmdir(sub);
	rmdir(dir);
}

/* Which instructions count as privileged (#GP in user mode). */
static void test_privileged_instr(void)
{
	static const BYTE hlt[] = { 0xf4 }, mov_cr0[] = { 0x0f, 0x20, 0xc0 },
		seg_cli[] = { 0x2e, 0xfa }, nop[] = { 0x90 },
		rex_cr8[] = { 0x44, 0x0f, 0x20, 0xc0 };

	CHECK(seh_privileged_instr(hlt));
	CHECK(seh_privileged_instr(mov_cr0));
	CHECK(seh_privileged_instr(seg_cli));
	CHECK(!seh_privileged_instr(nop));
#ifdef __x86_64__
	/* mov rax, cr8: a REX prefix before the opcode. */
	CHECK(seh_privileged_instr(rex_cr8));
#else
	/* On i386 0x44 is inc esp, an instruction of its own. */
	CHECK(!seh_privileged_instr(rex_cr8));
#endif
}

/*
 * An unpacking stub that binds a missing import through GetProcAddress gets
 * a trap, as the loader binds it; ordinary code probing for it gets NULL.
 */
static void unpacker_fixture(const char *name)
{
	struct module *m = mod_load(fixture(name), NULL);
	CHECK(m != NULL);
	if (!m) {
		fprintf(stderr, "  %s: %s\n", name, vfw_error());
		return;
	}
	int (CDECL *bound)(void) = mod_get_proc(m, "up_bound");
	int (CDECL *probe)(void) = mod_get_proc(m, "up_probe");
	CHECK(bound && probe);
	if (bound && probe) {
		CHECK_EQ(bound(), 1);
		CHECK_EQ(probe(), 1);
	}
	mod_free(m);
}

/*
 * The stub is either in a writable code section (UPX) or in a second,
 * read-execute code section holding the entry point (Armadillo).
 */
static void test_unpacker_fixture(void)
{
	unpacker_fixture("pe_unpacker.dll");
	unpacker_fixture("pe_unpacker2.dll");
}

/*
 * Code in allocated memory probing for a missing function, outside any
 * DllMain, gets NULL: only an unpacker run by DllMain is given a trap.
 */
static void test_allocated_probe(void)
{
	struct module *k32 = mod_find("kernel32.dll");
	void *gpa = k32 ? mod_get_proc(k32, "GetProcAddress") : NULL;
	static const char name[] = "SeanceNoSuchFunction";
	unsigned char *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(gpa != NULL && code != MAP_FAILED);
	if (!gpa || code == MAP_FAILED)
		return;
	unsigned char *p = code;
	uintptr_t h = (uintptr_t)k32->base, n = (uintptr_t)name,
		  f = (uintptr_t)gpa;
#ifdef __x86_64__
	/* sub rsp,40; mov rcx,h; mov rdx,n; mov rax,f; call rax; add rsp,40; ret */
	*p++ = 0x48; *p++ = 0x83; *p++ = 0xec; *p++ = 40;
	*p++ = 0x48; *p++ = 0xb9; memcpy(p, &h, 8); p += 8;
	*p++ = 0x48; *p++ = 0xba; memcpy(p, &n, 8); p += 8;
	*p++ = 0x48; *p++ = 0xb8; memcpy(p, &f, 8); p += 8;
	*p++ = 0xff; *p++ = 0xd0;
	*p++ = 0x48; *p++ = 0x83; *p++ = 0xc4; *p++ = 40;
#else
	/* push n; push h; mov eax,f; call eax (stdcall pops both) */
	*p++ = 0x68; memcpy(p, &n, 4); p += 4;
	*p++ = 0x68; memcpy(p, &h, 4); p += 4;
	*p++ = 0xb8; memcpy(p, &f, 4); p += 4;
	*p++ = 0xff; *p++ = 0xd0;
#endif
	*p++ = 0xc3;
	void *(*probe)(void) = (void *(*)(void))(uintptr_t)code;
	CHECK(probe() == NULL);
	munmap(code, 4096);
}

/*
 * A packer's DllMain finds kernel32 from its return address and resolves
 * functions by walking kernel32's exports; a cdecl routine runs as a thread.
 */
static void test_packer_fixture(void)
{
	struct module *m = mod_load(fixture("pe_packer.dll"), NULL);
	CHECK(m != NULL);
	if (!m) {
		fprintf(stderr, "  %s\n", vfw_error());
		return;
	}
	dword_fn found = mod_get_proc(m, "pk_found");
	DWORD (CDECL *len)(const char *) = mod_get_proc(m, "pk_strlen");
	void *(CDECL *k32)(void) = mod_get_proc(m, "pk_kernel32");
	dword_arg_fn thread = mod_get_proc(m, "pk_cdecl_thread");
	CHECK(found && len && k32 && thread);
	if (!found || !len || !k32 || !thread)
		return;
	CHECK_EQ(found(), 1);
	CHECK_EQ(len("seance"), 6);
	struct module *kernel32 = mod_find("kernel32.dll");
	CHECK(kernel32 && k32() == (void *)kernel32->base);
	CHECK_EQ(thread(21), 42);
	CHECK_EQ(thread(1000), 2000);
	/* int3 and DebugBreak reach the DLL's own handler, at the int3. */
	dword_fn breakpoints = mod_get_proc(m, "pk_breakpoints");
	CHECK_EQ(crash_install(), 0);
	/* Sanitizer builds leave the fault signals to the sanitizer. */
	if (!VFW_SANITIZER_BUILD)
		CHECK(breakpoints && breakpoints() == 2);
	/* The trap flag: one single step, and no more once it's handled. */
	dword_fn step = mod_get_proc(m, "pk_single_step");
	if (!VFW_SANITIZER_BUILD)
		CHECK(step && step() == 1);
	/* A handler that sets the trap flag: the step is the guest's. */
	dword_fn break_step = mod_get_proc(m, "pk_break_step");
	if (!VFW_SANITIZER_BUILD)
		CHECK(break_step && break_step() == 1);
	/* "int 1", icebp and hlt raise what Windows raises for them. */
	dword_fn hw = mod_get_proc(m, "pk_hw_faults");
	if (!VFW_SANITIZER_BUILD)
		CHECK(hw && hw() == 7);
	/* PEB->Ldr lists the modules, as code that walks it expects. */
	dword_fn ldr = mod_get_proc(m, "pk_peb_ldr");
	CHECK(ldr && ldr() == 15);
	mod_free(m);
}

static void test_builtin_modules(void)
{
	struct module *k32 = mod_load("KERNEL32", NULL);
	CHECK(k32 != NULL);
	if (!k32)
		return;
	CHECK(k32->builtin != NULL && k32->img == NULL);
	/* The whole generated image is kernel32's, the gate and DebugBreak's
	 * int3 included (they lie past its first page). */
	CHECK(gate_copy() && mod_from_address(gate_copy()) == k32);
	CHECK(gate_break() && mod_from_address(gate_break()) == k32);
	CHECK(((const BYTE *)gate_break())[0] == 0xcc &&
	      ((const BYTE *)gate_break())[1] == 0xc3);
	/* Listed in PEB->Ldr from the start, so it may be loaded already. */
	int refs = k32->refcount;
	CHECK(mod_load("kernel32.dll", NULL) == k32);
	CHECK_EQ(k32->refcount, refs + 1);
	mod_free(k32);

	CHECK(mod_get_proc(k32, "GetTickCount") != NULL);
	CHECK(mod_get_proc(k32, "SeanceTestMissing") == NULL);
	CHECK(strstr(vfw_error(), "not implemented") != NULL);
	CHECK(mod_from_base(k32->base) == k32);
	CHECK(mod_from_address(k32->base + 0x10) == k32);

	/* The HMODULE points at a valid (empty) PE header. */
	struct pe_image *hdr = pe_parse(k32->base, 0x1000);
	CHECK(hdr != NULL);
	if (hdr) {
		CHECK(hdr->nt.FileHeader.Characteristics & IMAGE_FILE_DLL);
		pe_free(hdr);
	}
	mod_free(k32);
	/* Never unloaded, as on Windows: its image holds the call gate. */
	CHECK(mod_find("kernel32.dll") == k32);

	struct module *exe = mod_main();
	CHECK(exe != NULL && mod_main() == exe);
	CHECK(peb_get()->ImageBaseAddress == exe->base);
	mod_free(exe);			/* never unloaded */
	CHECK(mod_from_base(exe->base) == exe);
}


static void test_fixture(void)
{
	struct module *m = mod_load(fixture("pe_runtime.dll"), NULL);
	CHECK(m != NULL);
	if (!m) {
		fprintf(stderr, "  %s\n", vfw_error());
		return;
	}

	/* kernel32 is imported under two spellings but loaded once. */
	struct module *k32 = mod_find("kernel32.dll");
	CHECK(k32 && k32->builtin);
	CHECK_EQ(m->ndeps, 1);

	dword_arg_fn fs = mod_get_proc(m, "rt_fs");
	dword_arg_fn last_error = mod_get_proc(m, "rt_last_error");
	dword_fn tid = mod_get_proc(m, "rt_thread_id");
	word_fn fpu = mod_get_proc(m, "rt_fpu_control");
	CHECK(fs && last_error && tid && fpu);
	if (!fs || !last_error || !tid || !fpu)
		return;

	CHECK_EQ(fs(0x18), (DWORD)(uintptr_t)teb_current());
	CHECK_EQ(fs(0x24), tid());
	CHECK_EQ(last_error(1234), 1234);
	CHECK_EQ(teb_current()->LastErrorValue, 1234);
	CHECK_EQ(fpu(), 0x27f);

	/* Calling the unimplemented import stops the process with a report. */
	dword_fn missing = mod_get_proc(m, "rt_call_missing");
	int pipefd[2];
	CHECK(missing != NULL && pipe(pipefd) == 0);
	pid_t pid = fork();
	if (pid == 0) {
		dup2(pipefd[1], 2);
		missing();
		_exit(0);
	}
	close(pipefd[1]);
	char msg[512] = "";
	ssize_t len = read(pipefd[0], msg, sizeof(msg) - 1);
	msg[len > 0 ? len : 0] = '\0';
	close(pipefd[0]);
	int status;
	waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGABRT);
	CHECK(strstr(msg, "unimplemented function kernel32.dll!SeanceTestMissing") ||
	      strstr(msg, "unimplemented function KERNEL32.dll!SeanceTestMissing"));
	CHECK(strstr(msg, "called from pe_runtime.dll+0x") != NULL);
	if (!strstr(msg, "called from pe_runtime.dll+0x"))
		fprintf(stderr, "  child said: %s", msg);

	mod_free(m);
	CHECK(mod_find("kernel32.dll") != NULL);	/* pinned */
}

/*
 * In a fresh process, the main image asked for before any DLL is loaded
 * still heads PEB->Ldr's load order, ahead of ntdll and kernel32.
 */
static void test_main_first_in_ldr(void)
{
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		struct module *main = mod_main();
		struct module *m = main ? mod_load(fixture("pe_packer.dll"), NULL) :
				   NULL;
		dword_fn ldr = m ? mod_get_proc(m, "pk_peb_ldr") : NULL;
		_exit(ldr && (ldr() & 1) ? 0 : 1);
	}
	int status = -1;
	CHECK_EQ(waitpid(child, &status, 0), child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void)
{
	/* Crashes and traps exit 128 + the signal, whatever we inherit. */
	unsetenv("VFW_CORE");
	test_main_first_in_ldr();
	test_teb();
	test_threads_and_tls();
	test_builtin_tables();
	test_builtin_modules();
	test_fixture();
	test_fallback_builtins();
	test_wrong_arch_skipped();
	test_packer_fixture();
	test_unpacker_fixture();
	test_allocated_probe();
	test_privileged_instr();
	return test_summary("test_runtime");
}
