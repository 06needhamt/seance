/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * user32: window classes, windows, message queues and timers - headless.
 *
 * Windows exist as objects with a class, a window procedure, a rectangle,
 * text, extra bytes and properties, and get the messages Windows would
 * send them as they are created, shown, moved and destroyed; nothing is
 * ever drawn, and no input arrives. Codecs that create a hidden window to
 * post themselves messages or run timers work.
 *
 * Each thread has a message queue, created on first use. PostMessage
 * queues to the window's thread; SendMessage calls the procedure directly
 * on the calling thread, even for another thread's window (Windows would
 * switch threads). Messages carrying text are converted between ANSI and
 * UTF-16 when the sender and the procedure disagree, as on Windows.
 *
 * Each thread has a focus window: SetFocus sends WM_KILLFOCUS and
 * WM_SETFOCUS as on Windows. Dialogs and the standard controls are in
 * u32_dialog.c.
 *
 * One lock guards everything here; it is never held while a window, timer
 * or enumeration procedure runs, so those may call back in freely.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "common/log.h"
#include "runtime/builtin.h"
#include "win32/codepage.h"
#include "win32/internal.h"
#include "win32/k32.h"
#include "win32/user.h"

#define IS_INTRESOURCE(p) (((ULONG_PTR)(p) >> 16) == 0)
#define DESKTOP_HANDLE ((HWND)0x00010010)
#define MESSAGE_ONLY 1

extern const struct builtin_dll builtin_kernel32;

struct wclass {
	struct wclass *next;
	ATOM atom;
	WCHAR *name;		/* NULL if registered by atom */
	char *name_a;
	HINSTANCE inst;
	UINT style;
	WNDPROC proc;
	int unicode;
	int cls_extra, wnd_extra;
	HICON icon, icon_sm;
	HCURSOR cursor;
	HBRUSH background;
	int nwindows;
	BYTE extra[];		/* cls_extra bytes (Get/SetClassLong) */
};

struct prop {
	struct prop *next;
	WCHAR *name;		/* NULL for an atom */
	ATOM atom;
	HANDLE data;
};

struct window {
	HWND handle;
	struct wclass *cls;
	WNDPROC proc;
	int unicode;
	HWND parent, owner;
	int flags;
	DWORD style, exstyle;
	UINT_PTR id;
	HINSTANCE inst;
	RECT rect;		/* in the parent's client coordinates */
	WCHAR *text;
	LONG_PTR userdata;
	BYTE *extra;
	int nextra;
	DWORD tid;
	int destroying;
	struct prop *props;
	struct sbar {		/* SB_HORZ, SB_VERT, SB_CTL */
		int min, max, pos, track;
		UINT page;
		UINT disabled;	/* ESB_DISABLE_* */
	} sb[3];
};

struct msg_node {
	struct msg_node *next;
	MSG msg;
};

/*
 * A message sent to a window of another thread. Its procedure runs on that
 * thread, when it next looks at its queue, while the sender waits. It is
 * shared by the two (refs), as either may give up on it first.
 */
struct sent {
	struct sent *next;
	HWND hwnd;
	UINT msg;
	WPARAM wp;
	LPARAM lp;
	int unicode;
	int refs;
	int done;		/* replied, or given up */
	LRESULT result;
	struct sent *outer;	/* the one its handler was handling */
	struct sent *wait_outer;	/* the one its sender was waiting on */
};

struct queue {
	struct queue *next;
	DWORD tid;
	int alive;		/* its thread has used it and not ended */
	struct sent *sent, **sent_tail;
	struct msg_node *head, *tail;
	int quit, quit_code;
	DWORD last_time;
	DWORD last_pos;
};

struct timer {
	struct timer *next;
	HWND hwnd;
	UINT_PTR id;
	UINT elapse;
	TIMERPROC proc;
	DWORD tid;
	uint64_t due;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static struct wclass *classes;
static ATOM next_atom = 0xc000;
static struct window **wins;
static size_t nwins;
static ULONG_PTR next_handle = 0x00010020;
static struct queue *queues;
static struct timer *timers;
static UINT_PTR next_timer_id = 1;
static pthread_key_t queue_key;
static __thread struct sent *in_send;	/* being handled on this thread */
static __thread struct sent *waiting;	/* sent by this thread, awaited */
static __thread HWND focus;		/* this thread's focus window */

static void queue_thread_end(void *arg);
static struct queue *queue_self(void);
static void queue_self_end(void);
static void wake_all(void);

static void init(void)
{
	pthread_condattr_t attr;

	pthread_key_create(&queue_key, queue_thread_end);
	__atomic_store_n(&thread_end_hook, queue_self_end, __ATOMIC_RELEASE);
	__atomic_store_n(&thread_wake_hook, wake_all, __ATOMIC_RELEASE);

	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&cond, &attr);
	pthread_condattr_destroy(&attr);
}

static void enter(void)
{
	pthread_once(&once, init);
	pthread_mutex_lock(&lock);
}

static void leave(void)
{
	pthread_mutex_unlock(&lock);
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

DWORD user_ticks(void)
{
	return (DWORD)now_ms();
}

/* Strings. */

/* An ANSI argument as UTF-16 (malloc()ed); resource ids pass through. */
static const WCHAR *wide_arg(const char *s, WCHAR **to_free)
{
	*to_free = NULL;
	if (IS_INTRESOURCE(s))
		return (const WCHAR *)s;
	int n = cp_to_utf16(CP_ACP, s, -1, NULL, 0, 0);
	WCHAR *w = malloc((n > 0 ? n : 1) * sizeof(WCHAR));
	if (w) {
		cp_to_utf16(CP_ACP, s, -1, w, n, 0);
		*to_free = w;
	}
	return w;
}

static WCHAR *wdup(const WCHAR *s)
{
	size_t n = wstrlen(s) + 1;
	WCHAR *d = malloc(n * sizeof(WCHAR));

	if (d)
		memcpy(d, s, n * sizeof(WCHAR));
	return d;
}

/* Case-insensitive, ASCII only, as class names in practice are. */
static int wcasecmp_ascii(const WCHAR *a, const WCHAR *b)
{
	for (;; a++, b++) {
		WCHAR x = *a >= 'a' && *a <= 'z' ? *a - 32 : *a;
		WCHAR y = *b >= 'a' && *b <= 'z' ? *b - 32 : *b;
		if (x != y || !x)
			return x - y;
	}
}

/* Copies UTF-16 text out as the caller's charset; returns chars copied. */
static int copy_text(const WCHAR *text, void *buf, int size, int unicode)
{
	if (!buf || size <= 0)
		return 0;
	static const WCHAR empty[1];

	if (!text)
		text = empty;
	if (unicode) {
		int n = wstrlen(text);
		if (n > size - 1)
			n = size - 1;
		memcpy(buf, text, n * sizeof(WCHAR));
		((WCHAR *)buf)[n] = 0;
		return n;
	}
	int n = cp_from_utf16(CP_ACP, text, -1, NULL, 0, '?', NULL);
	char *a = malloc(n > 0 ? n : 1);
	if (!a) {
		*(char *)buf = '\0';
		return 0;
	}
	cp_from_utf16(CP_ACP, text, -1, a, n, '?', NULL);
	n = strlen(a);
	if (n > size - 1)
		n = size - 1;
	memcpy(buf, a, n);
	((char *)buf)[n] = '\0';
	free(a);
	return n;
}

/* Classes. */

static int class_matches(const struct wclass *c, const WCHAR *name)
{
	if (IS_INTRESOURCE(name))
		return c->atom == (ATOM)(ULONG_PTR)name;
	return c->name && !wcasecmp_ascii(c->name, name);
}

/* A class by name or atom: the instance's own first, then any. */
static struct wclass *class_find(const WCHAR *name, HINSTANCE inst)
{
	struct wclass *any = NULL;

	for (struct wclass *c = classes; c; c = c->next) {
		if (!class_matches(c, name))
			continue;
		if (c->inst == inst)
			return c;
		if (!any)
			any = c;
	}
	return any;
}

LRESULT WINAPI user_DefWindowProcW(HWND, UINT, WPARAM, LPARAM);
LRESULT WINAPI user_DefWindowProcA(HWND, UINT, WPARAM, LPARAM);
BOOL WINAPI user_DestroyWindow(HWND);

static ATOM register_class(const WNDCLASSEXW *wc, int unicode)
{
	struct wclass *c;
	ATOM atom = 0;

	if (!wc || !wc->lpszClassName) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return 0;
	}
	enter();
	for (c = classes; c; c = c->next)
		if (c->inst == wc->hInstance && class_matches(c, wc->lpszClassName))
			break;
	if (c) {
		win_set_error(ERROR_CLASS_ALREADY_EXISTS);
		goto out;
	}
	if (!(c = calloc(1, sizeof(*c) + (wc->cbClsExtra > 0 ? wc->cbClsExtra : 0))))
		goto nomem;
	if (IS_INTRESOURCE(wc->lpszClassName)) {
		c->atom = (ATOM)(ULONG_PTR)wc->lpszClassName;
	} else {
		c->atom = next_atom++;
		c->name = wdup(wc->lpszClassName);
		c->name_a = utf16_to_utf8_dup(c->name);
		char *a = c->name_a ? utf8_to_acp_dup(c->name_a) : NULL;
		free(c->name_a);
		c->name_a = a;
		if (!c->name || !c->name_a) {
			free(c->name);
			free(c->name_a);
			free(c);
			goto nomem;
		}
	}
	c->inst = wc->hInstance;
	c->style = wc->style;
	c->proc = wc->lpfnWndProc;
	c->unicode = unicode;
	c->cls_extra = wc->cbClsExtra > 0 ? wc->cbClsExtra : 0;
	c->wnd_extra = wc->cbWndExtra > 0 ? wc->cbWndExtra : 0;
	c->icon = wc->hIcon;
	c->icon_sm = wc->cbSize >= sizeof(WNDCLASSEXW) ? wc->hIconSm : NULL;
	c->cursor = wc->hCursor;
	c->background = wc->hbrBackground;
	c->next = classes;
	classes = c;
	atom = c->atom;
	goto out;
nomem:
	win_set_error(ERROR_NOT_ENOUGH_MEMORY);
out:
	leave();
	return atom;
}

/* The system classes: the dialog class and the standard controls. */
static void register_system_classes_once(void)
{
	static const struct {
		const char *name;
		WNDPROC proc;
		int extra;
	} classes_[] = {
		{ "STATIC", user_static_proc, USER_CONTROL_EXTRA },
		{ "BUTTON", user_button_proc, USER_CONTROL_EXTRA },
		{ "EDIT", user_edit_proc, USER_CONTROL_EXTRA },
		{ "LISTBOX", user_listbox_proc, USER_CONTROL_EXTRA },
		{ "COMBOBOX", user_combobox_proc, USER_CONTROL_EXTRA },
		{ "COMBOLBOX", user_listbox_proc, USER_CONTROL_EXTRA },
		{ "SCROLLBAR", user_DefWindowProcW, 0 },
		{ "#32770", user_DefDlgProcW, DLGWINDOWEXTRA },
		{ "#32769", user_DefWindowProcW, 0 },
		{ "Message", user_DefWindowProcW, 0 },
	};
	for (size_t i = 0; i < sizeof(classes_) / sizeof(classes_[0]); i++) {
		WCHAR w[16];
		WNDCLASSEXW wc;
		size_t j = 0;
		for (; classes_[i].name[j]; j++)
			w[j] = classes_[i].name[j];
		w[j] = 0;
		memset(&wc, 0, sizeof(wc));
		wc.cbSize = sizeof(wc);
		wc.style = CS_GLOBALCLASS;
		wc.lpfnWndProc = classes_[i].proc;
		wc.lpszClassName = w;
		wc.cbWndExtra = classes_[i].extra;
		register_class(&wc, 1);
	}
}

/* Every caller returns only once all of them are registered. */
static void register_system_classes(void)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, register_system_classes_once);
}

static void class_from_a(const WNDCLASSEXA *a, WNDCLASSEXW *w, WCHAR **f1,
			 WCHAR **f2)
{
	memcpy(w, a, sizeof(*w));
	w->lpszClassName = wide_arg(a->lpszClassName, f1);
	w->lpszMenuName = a->lpszMenuName ? wide_arg(a->lpszMenuName, f2) : NULL;
}

/*
 * A WNDCLASSEX from a WNDCLASS: the same fields after cbSize, but not at
 * the same offsets on x86-64, where the pointers are 8-aligned.
 */
#define EX_FROM_PLAIN(e, p) do { \
	memset((e), 0, sizeof(*(e))); \
	(e)->cbSize = sizeof(*(e)); \
	(e)->style = (p)->style; \
	(e)->lpfnWndProc = (p)->lpfnWndProc; \
	(e)->cbClsExtra = (p)->cbClsExtra; \
	(e)->cbWndExtra = (p)->cbWndExtra; \
	(e)->hInstance = (p)->hInstance; \
	(e)->hIcon = (p)->hIcon; \
	(e)->hCursor = (p)->hCursor; \
	(e)->hbrBackground = (p)->hbrBackground; \
	(e)->lpszMenuName = (p)->lpszMenuName; \
	(e)->lpszClassName = (p)->lpszClassName; \
} while (0)

static void ex_from_plain(const WNDCLASSW *p, WNDCLASSEXW *e)
{
	EX_FROM_PLAIN(e, p);
}

WINFN(ATOM) user_RegisterClassExW(const WNDCLASSEXW *wc)
{
	register_system_classes();
	return register_class(wc, 1);
}

WINFN(ATOM) user_RegisterClassW(const WNDCLASSW *wc)
{
	WNDCLASSEXW e;

	if (!wc)
		return 0;
	ex_from_plain(wc, &e);
	return user_RegisterClassExW(&e);
}

WINFN(ATOM) user_RegisterClassExA(const WNDCLASSEXA *wc)
{
	WNDCLASSEXW w;
	WCHAR *f1, *f2 = NULL;

	if (!wc)
		return 0;
	register_system_classes();
	class_from_a(wc, &w, &f1, &f2);
	ATOM r = register_class(&w, 0);
	free(f1);
	free(f2);
	return r;
}

WINFN(ATOM) user_RegisterClassA(const WNDCLASSA *wc)
{
	WNDCLASSEXA e;

	if (!wc)
		return 0;
	EX_FROM_PLAIN(&e, wc);
	return user_RegisterClassExA(&e);
}

static BOOL unregister_class(const WCHAR *name, HINSTANCE inst)
{
	BOOL ok = FALSE;

	enter();
	for (struct wclass **p = &classes; *p; p = &(*p)->next) {
		struct wclass *c = *p;
		if ((c->inst != inst && inst) || !class_matches(c, name))
			continue;
		if (c->nwindows) {
			win_set_error(ERROR_CLASS_HAS_WINDOWS);
		} else {
			*p = c->next;
			free(c->name);
			free(c->name_a);
			free(c);
			ok = TRUE;
		}
		break;
	}
	if (!ok && win_get_error() != ERROR_CLASS_HAS_WINDOWS)
		win_set_error(ERROR_CLASS_DOES_NOT_EXIST);
	leave();
	return ok;
}

WINFN(BOOL) user_UnregisterClassW(LPCWSTR name, HINSTANCE inst)
{
	return name ? unregister_class(name, inst) : FALSE;
}

WINFN(BOOL) user_UnregisterClassA(LPCSTR name, HINSTANCE inst)
{
	WCHAR *f = NULL;
	const WCHAR *w = name ? wide_arg(name, &f) : NULL;
	BOOL r = w ? unregister_class(w, inst) : FALSE;

	free(f);
	return r;
}

static BOOL class_info(HINSTANCE inst, const WCHAR *name, void *out, int ex,
		       int unicode)
{
	WNDCLASSEXW w;

	register_system_classes();
	enter();
	struct wclass *c = name ? class_find(name, inst) : NULL;
	if (c) {
		memset(&w, 0, sizeof(w));
		w.cbSize = sizeof(w);
		w.style = c->style;
		w.lpfnWndProc = c->proc;
		w.cbClsExtra = c->cls_extra;
		w.cbWndExtra = c->wnd_extra;
		w.hInstance = c->inst;
		w.hIcon = c->icon;
		w.hCursor = c->cursor;
		w.hbrBackground = c->background;
		w.lpszClassName = c->name ? c->name :
				  (LPCWSTR)(ULONG_PTR)c->atom;
		if (!unicode && c->name)
			w.lpszClassName = (LPCWSTR)c->name_a;
		w.hIconSm = c->icon_sm;
	} else {
		win_set_error(ERROR_CLASS_DOES_NOT_EXIST);
	}
	ATOM atom = c ? c->atom : 0;
	leave();
	if (!c || !out)
		return FALSE;
	/* The A and W structures share a layout; the caller's cbSize stays. */
	if (ex) {
		memcpy((BYTE *)out + sizeof(UINT), &w.style,
		       sizeof(w) - sizeof(UINT));
	} else {
		WNDCLASSW *p = out;
		p->style = w.style;
		p->lpfnWndProc = w.lpfnWndProc;
		p->cbClsExtra = w.cbClsExtra;
		p->cbWndExtra = w.cbWndExtra;
		p->hInstance = w.hInstance;
		p->hIcon = w.hIcon;
		p->hCursor = w.hCursor;
		p->hbrBackground = w.hbrBackground;
		p->lpszMenuName = w.lpszMenuName;
		p->lpszClassName = w.lpszClassName;
	}
	return ex ? atom : TRUE;
}

WINFN(BOOL) user_GetClassInfoW(HINSTANCE inst, LPCWSTR name, WNDCLASSW *wc)
{
	return class_info(inst, name, wc, 0, 1);
}

WINFN(BOOL) user_GetClassInfoExW(HINSTANCE inst, LPCWSTR name, WNDCLASSEXW *wc)
{
	return class_info(inst, name, wc, 1, 1);
}

WINFN(BOOL) user_GetClassInfoA(HINSTANCE inst, LPCSTR name, WNDCLASSA *wc)
{
	WCHAR *f;
	BOOL r = class_info(inst, wide_arg(name, &f), wc, 0, 0);
	free(f);
	return r;
}

WINFN(BOOL) user_GetClassInfoExA(HINSTANCE inst, LPCSTR name, WNDCLASSEXA *wc)
{
	WCHAR *f;
	BOOL r = class_info(inst, wide_arg(name, &f), wc, 1, 0);
	free(f);
	return r;
}

/* Windows. */

static struct window *find(HWND h)
{
	for (size_t i = 0; i < nwins; i++)
		if (wins[i]->handle == h)
			return wins[i];
	return NULL;
}

/* The window behind h, or NULL with ERROR_INVALID_WINDOW_HANDLE. */
static struct window *get(HWND h)
{
	struct window *w = find(h);

	if (!w)
		win_set_error(ERROR_INVALID_WINDOW_HANDLE);
	return w;
}

static void make_desktop(void)
{
	static const WCHAR name[] = { '#', '3', '2', '7', '6', '9', 0 };
	struct window *w;

	if (find(DESKTOP_HANDLE) || !(w = calloc(1, sizeof(*w))))
		return;
	struct window **grown = realloc(wins, (nwins + 1) * sizeof(*wins));
	if (!grown) {
		free(w);
		return;
	}
	wins = grown;
	wins[nwins++] = w;
	w->handle = DESKTOP_HANDLE;
	w->cls = class_find(name, NULL);
	if (w->cls)
		w->cls->nwindows++;
	w->proc = user_DefWindowProcW;
	w->unicode = 1;
	w->style = WS_POPUP | WS_VISIBLE;
	w->rect.right = USER_SCREEN_WIDTH;
	w->rect.bottom = USER_SCREEN_HEIGHT;
}

HWND user_desktop(void)
{
	register_system_classes();
	enter();
	make_desktop();
	leave();
	return DESKTOP_HANDLE;
}

int user_is_window(HWND hwnd)
{
	if (hwnd == DESKTOP_HANDLE)
		return user_desktop() != NULL;
	enter();
	int r = find(hwnd) != NULL;
	leave();
	return r;
}

int user_client_rect(HWND hwnd, RECT *rc)
{
	if (hwnd == DESKTOP_HANDLE)
		user_desktop();
	enter();
	struct window *w = get(hwnd);
	if (w) {
		rc->left = rc->top = 0;
		rc->right = w->rect.right - w->rect.left;
		rc->bottom = w->rect.bottom - w->rect.top;
	}
	leave();
	return w != NULL;
}

static LRESULT send(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, int unicode);

/* A CREATESTRUCT's strings in the other charset. */
struct cs_conv {
	union {
		CREATESTRUCTA a;
		CREATESTRUCTW w;
	} cs;
	void *name, *cls;
};

static void convert_cs(const void *in, int to_unicode, struct cs_conv *out)
{
	memcpy(&out->cs, in, sizeof(CREATESTRUCTW));
	out->name = out->cls = NULL;
	if (to_unicode) {
		const CREATESTRUCTA *a = in;
		WCHAR *f;
		if (a->lpszName && !IS_INTRESOURCE(a->lpszName)) {
			out->cs.w.lpszName = wide_arg(a->lpszName, &f);
			out->name = f;
		}
		if (!IS_INTRESOURCE(a->lpszClass)) {
			out->cs.w.lpszClass = wide_arg(a->lpszClass, &f);
			out->cls = f;
		}
	} else {
		const CREATESTRUCTW *w = in;
		if (w->lpszName && !IS_INTRESOURCE(w->lpszName)) {
			char *u = utf16_to_utf8_dup(w->lpszName);
			out->name = u ? utf8_to_acp_dup(u) : NULL;
			out->cs.a.lpszName = out->name;
			free(u);
		}
		if (!IS_INTRESOURCE(w->lpszClass)) {
			char *u = utf16_to_utf8_dup(w->lpszClass);
			out->cls = u ? utf8_to_acp_dup(u) : NULL;
			out->cs.a.lpszClass = out->cls;
			free(u);
		}
	}
}

/*
 * Whether a list or combo box message's lParam is an owner-drawn item's
 * data, not a string: an owner-drawn box without LBS_/CBS_HASSTRINGS.
 */
static int item_data(HWND hwnd, UINT msg)
{
	enter();
	struct window *w = get(hwnd);
	DWORD style = w ? w->style : 0;
	leave();
	if (msg >= LB_ADDSTRING && msg <= LB_FINDSTRINGEXACT)
		return (style & (LBS_OWNERDRAWFIXED | LBS_OWNERDRAWVARIABLE)) &&
		       !(style & LBS_HASSTRINGS);
	if (msg >= CB_GETEDITSEL && msg <= CB_FINDSTRINGEXACT)
		return (style & (CBS_OWNERDRAWFIXED | CBS_OWNERDRAWVARIABLE)) &&
		       !(style & CBS_HASSTRINGS);
	return 0;
}

/*
 * Calls a window procedure expecting proc_unicode messages with a message
 * from a unicode (or ANSI) sender, converting text where they differ.
 */
static LRESULT call_proc(WNDPROC proc, int proc_unicode, HWND hwnd, UINT msg,
			 WPARAM wp, LPARAM lp, int unicode)
{
	if (!proc)
		return 0;
	if (proc_unicode == unicode)
		return proc(hwnd, msg, wp, lp);

	LRESULT r;
	switch (msg) {
	case WM_SETTEXT: {
		if (!lp)
			return proc(hwnd, msg, wp, lp);
		void *s;
		if (proc_unicode) {
			WCHAR *f;
			wide_arg((const char *)lp, &f);
			s = f;
		} else {
			char *u = utf16_to_utf8_dup((const WCHAR *)lp);
			s = u ? utf8_to_acp_dup(u) : NULL;
			free(u);
		}
		r = proc(hwnd, msg, wp, (LPARAM)s);
		free(s);
		return r;
	}
	case WM_GETTEXT: {
		int size = (int)wp;
		WCHAR *w = malloc((size > 0 ? size : 1) * 2 * sizeof(WCHAR));
		if (!w || !lp)
			return free(w), 0;
		memset(w, 0, sizeof(WCHAR));
		r = proc(hwnd, msg, size * (proc_unicode ? 1 : 2), (LPARAM)w);
		WCHAR *text = w;
		WCHAR *f = NULL;
		if (size > 0 && proc_unicode) {
			w[size - 1] = 0;
		} else if (size > 0) {
			((char *)w)[size * 2 - 1] = '\0';
			wide_arg((const char *)w, &f);
			text = f;
		}
		r = copy_text(text, (void *)lp, size, unicode);
		free(f);
		free(w);
		return r;
	}
	case LB_GETTEXT:
	case LB_GETTEXTLEN:
	case CB_GETLBTEXT:
	case CB_GETLBTEXTLEN: {
		/* Owner-drawn items without strings are their data. */
		if (item_data(hwnd, msg))
			return proc(hwnd, msg, wp, lp);
		/* A list item's text, in the procedure's charset, then in
		 * the sender's, with the length in the sender's units. A
		 * built-in control hands over one snapshot of the text
		 * (WIN_LBTEXT_SNAPSHOT); for any other procedure the buffer
		 * is as long as CB_GETLBTEXTLEN said, as for any sender. */
		struct win_lbtext q = { 0, 0, NULL };
		void *buf = NULL;
		WCHAR *f = NULL;
		const WCHAR *text;
		proc(hwnd, WIN_LBTEXT_SNAPSHOT, wp, (LPARAM)&q);
		if (q.done) {
			if (q.result < 0)
				return free(q.text), q.result;
			buf = q.text;	/* always wide */
			text = buf;
		} else {
			int lb = msg == LB_GETTEXT || msg == LB_GETTEXTLEN;
			LRESULT n = proc(hwnd, lb ? LB_GETTEXTLEN : CB_GETLBTEXTLEN,
					 wp, 0);
			if (n < 0)
				return n;
			buf = calloc((size_t)n + 1, sizeof(WCHAR));
			if (!buf)
				return CB_ERR;
			r = proc(hwnd, lb ? LB_GETTEXT : CB_GETLBTEXT, wp,
				 (LPARAM)buf);
			if (r < 0)
				return free(buf), r;
			text = buf;
			if (!proc_unicode)
				text = wide_arg((const char *)buf, &f);
		}
		if (!text)
			text = u"";
		int len;
		if (unicode) {
			len = (int)wstrlen(text);
		} else {
			int k = cp_from_utf16(CP_ACP, text, -1, NULL, 0, '?',
					      NULL);
			len = k > 0 ? k - 1 : 0;
		}
		if ((msg == CB_GETLBTEXT || msg == LB_GETTEXT) && lp)
			len = copy_text(text, (void *)lp, len + 1, unicode);
		free(f);
		free(buf);
		return len;
	}
	case CB_FINDSTRING:
	case CB_FINDSTRINGEXACT:
	case CB_ADDSTRING:
	case CB_INSERTSTRING:
	case CB_SELECTSTRING:
	case LB_ADDSTRING:
	case LB_INSERTSTRING:
	case LB_FINDSTRING:
	case LB_FINDSTRINGEXACT:
	case LB_SELECTSTRING:
	case EM_REPLACESEL: {
		if (!lp || IS_INTRESOURCE(lp) || item_data(hwnd, msg))
			return proc(hwnd, msg, wp, lp);
		void *s;
		if (proc_unicode) {
			WCHAR *f;
			const WCHAR *w = wide_arg((const char *)lp, &f);
			s = f ? (void *)f : (void *)w;
			r = proc(hwnd, msg, wp, (LPARAM)s);
			free(f);
			return r;
		}
		char *u = utf16_to_utf8_dup((const WCHAR *)lp);
		s = u ? utf8_to_acp_dup(u) : NULL;
		free(u);
		r = proc(hwnd, msg, wp, (LPARAM)s);
		free(s);
		return r;
	}
	case WM_NCCREATE:
	case WM_CREATE: {
		struct cs_conv c;
		if (!lp)
			return proc(hwnd, msg, wp, lp);
		convert_cs((const void *)lp, proc_unicode, &c);
		r = proc(hwnd, msg, wp, (LPARAM)&c.cs);
		free(c.name);
		free(c.cls);
		return r;
	}
	default:
		return proc(hwnd, msg, wp, lp);
	}
}

static LRESULT send(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, int unicode)
{
	if (hwnd == DESKTOP_HANDLE)
		user_desktop();
	enter();
	struct window *w = get(hwnd);
	WNDPROC proc = w ? w->proc : NULL;
	int proc_unicode = w ? w->unicode : 1;
	leave();
	if (!w)
		return 0;
	return call_proc(proc, proc_unicode, hwnd, msg, wp, lp, unicode);
}

/* Handles of the windows matching pred, for iterating without the lock. */
static HWND *snapshot(int (*pred)(const struct window *, const void *),
		      const void *arg, size_t *n)
{
	HWND *out = malloc((nwins + 1) * sizeof(*out));

	*n = 0;
	for (size_t i = 0; out && i < nwins; i++)
		if (pred(wins[i], arg))
			out[(*n)++] = wins[i]->handle;
	return out;
}

static int is_top_level(const struct window *w, const void *arg)
{
	return !w->parent && w->handle != DESKTOP_HANDLE &&
	       !(w->flags & MESSAGE_ONLY);
}

static int is_top_level_of(const struct window *w, const void *arg)
{
	return is_top_level(w, NULL) && w->tid == *(const DWORD *)arg;
}

static int is_child_of(const struct window *w, const void *arg)
{
	return w->parent == *(const HWND *)arg;
}

static int is_owned_or_child(const struct window *w, const void *arg)
{
	HWND h = *(const HWND *)arg;
	return w->parent == h || w->owner == h;
}

static HWND create_window(DWORD exstyle, const WCHAR *cls_name,
			  const void *orig_class, const void *orig_title,
			  DWORD style, int x, int y, int cx, int cy,
			  HWND parent, HMENU menu, HINSTANCE inst,
			  LPVOID param, int unicode)
{
	struct window *w = NULL;
	HWND h = NULL;

	register_system_classes();
	enter();
	make_desktop();
	struct wclass *c = cls_name ? class_find(cls_name, inst) : NULL;
	int message_only = parent == HWND_MESSAGE;
	if (message_only)
		parent = NULL;
	if (!c) {
		win_set_error(ERROR_CANNOT_FIND_WND_CLASS);
	} else if ((style & WS_CHILD) && !parent) {
		win_set_error(ERROR_TLW_WITH_WSCHILD);
	} else if (parent && !find(parent)) {
		win_set_error(ERROR_INVALID_WINDOW_HANDLE);
	} else if (!(w = calloc(1, sizeof(*w))) ||
		   !(w->extra = calloc(1, c->wnd_extra ? c->wnd_extra : 1))) {
		if (w)
			free(w);
		w = NULL;
		win_set_error(ERROR_NOT_ENOUGH_MEMORY);
	} else {
		struct window **grown = realloc(wins, (nwins + 1) * sizeof(*wins));
		if (!grown) {
			free(w->extra);
			free(w);
			w = NULL;
			win_set_error(ERROR_NOT_ENOUGH_MEMORY);
		} else {
			wins = grown;
			wins[nwins++] = w;
			h = w->handle = (HWND)next_handle;
			next_handle += 2;
			w->cls = c;
			c->nwindows++;
			w->proc = c->proc;
			w->unicode = c->unicode;
			w->nextra = c->wnd_extra;
			w->style = style;
			w->sb[SB_HORZ].max = w->sb[SB_VERT].max = 100;
			w->exstyle = exstyle;
			w->inst = inst;
			w->tid = thread_current_id();
			queue_self();
			w->flags = message_only ? MESSAGE_ONLY : 0;
			if (style & WS_CHILD) {
				w->parent = parent;
				w->id = (UINT_PTR)menu;
			} else {
				w->owner = parent;
			}
			if (x == CW_USEDEFAULT)
				x = y = 0;
			if (cx == CW_USEDEFAULT) {
				cx = USER_SCREEN_WIDTH * 3 / 4;
				cy = USER_SCREEN_HEIGHT * 3 / 4;
			}
			w->rect.left = x;
			w->rect.top = y;
			w->rect.right = x + (cx > 0 ? cx : 0);
			w->rect.bottom = y + (cy > 0 ? cy : 0);
		}
	}
	leave();
	if (!w)
		return NULL;

	/* The CREATESTRUCT in the caller's charset, with its own strings. */
	CREATESTRUCTW cs = {
		param, inst, menu, message_only ? HWND_MESSAGE : parent, cy, cx,
		y, x, (LONG)style, orig_title, orig_class, exstyle,
	};
	if (!send(h, WM_NCCREATE, 0, (LPARAM)&cs, unicode)) {
		TRACE("CreateWindowEx: WM_NCCREATE refused");
		user_DestroyWindow(h);
		return NULL;
	}
	if (send(h, WM_CREATE, 0, (LPARAM)&cs, unicode) == -1) {
		TRACE("CreateWindowEx: WM_CREATE refused");
		user_DestroyWindow(h);
		return NULL;
	}
	if (style & WS_VISIBLE)
		send(h, WM_SHOWWINDOW, TRUE, 0, unicode);
	TRACE("CreateWindowEx = %p", (void *)h);
	return h;
}

WINFN(HWND) user_CreateWindowExW(DWORD exstyle, LPCWSTR cls, LPCWSTR title,
				 DWORD style, int x, int y, int cx, int cy,
				 HWND parent, HMENU menu, HINSTANCE inst,
				 LPVOID param)
{
	return create_window(exstyle, cls, cls, title, style, x, y, cx, cy,
			     parent, menu, inst, param, 1);
}

WINFN(HWND) user_CreateWindowExA(DWORD exstyle, LPCSTR cls, LPCSTR title,
				 DWORD style, int x, int y, int cx, int cy,
				 HWND parent, HMENU menu, HINSTANCE inst,
				 LPVOID param)
{
	WCHAR *f = NULL;
	const WCHAR *w = cls ? wide_arg(cls, &f) : NULL;
	HWND h = create_window(exstyle, w, cls, title, style, x, y, cx, cy,
			       parent, menu, inst, param, 0);
	free(f);
	return h;
}

static void free_window(struct window *w)
{
	for (struct prop *p = w->props, *next; p; p = next) {
		next = p->next;
		free(p->name);
		free(p);
	}
	free(w->text);
	free(w->extra);
	free(w);
}

__attribute__((force_align_arg_pointer))
BOOL WINAPI user_DestroyWindow(HWND hwnd)
{
	size_t n = 0;
	HWND *kids = NULL;

	enter();
	struct window *w = get(hwnd);
	int ok = w && hwnd != DESKTOP_HANDLE;
	int again = w && w->destroying;
	if (ok && !again) {
		w->destroying = 1;
		kids = snapshot(is_owned_or_child, &hwnd, &n);
	}
	leave();
	if (!ok || again)
		return ok;

	user_clipboard_owner_destroyed(hwnd);
	if (focus == hwnd)
		focus = NULL;
	send(hwnd, WM_DESTROY, 0, 0, 1);
	for (size_t i = 0; i < n; i++)
		user_DestroyWindow(kids[i]);
	free(kids);
	send(hwnd, WM_NCDESTROY, 0, 0, 1);

	enter();
	for (struct timer **t = &timers; *t;) {
		if ((*t)->hwnd == hwnd) {
			struct timer *dead = *t;
			*t = dead->next;
			free(dead);
		} else {
			t = &(*t)->next;
		}
	}
	for (struct queue *q = queues; q; q = q->next) {
		struct msg_node **p = &q->head, *prev = NULL;
		while (*p) {
			if ((*p)->msg.hwnd == hwnd) {
				struct msg_node *dead = *p;
				*p = dead->next;
				free(dead);
			} else {
				prev = *p;
				p = &(*p)->next;
			}
		}
		q->tail = prev;
	}
	for (size_t i = 0; i < nwins; i++) {
		if (wins[i] == w) {
			memmove(&wins[i], &wins[i + 1], (nwins - i - 1) * sizeof(*wins));
			nwins--;
			break;
		}
	}
	w->cls->nwindows--;
	free_window(w);
	leave();
	TRACE("DestroyWindow(%p)", (void *)hwnd);
	return TRUE;
}

/* DefWindowProc: text, WM_CLOSE, and nothing else to do headless. */
static LRESULT def_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, int unicode);
WINFN(BOOL) user_IsWindowUnicode(HWND hwnd);

static LRESULT def_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, int unicode)
{
	switch (msg) {
	case WM_NCCREATE: {
		const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp;
		if (cs && cs->lpszName && !IS_INTRESOURCE(cs->lpszName))
			def_proc(hwnd, WM_SETTEXT, 0, (LPARAM)cs->lpszName, unicode);
		return TRUE;
	}
	case WM_SETTEXT: {
		WCHAR *f = NULL, *text;
		if (!lp)
			text = NULL;
		else if (unicode)
			text = wdup((const WCHAR *)lp);
		else
			text = (wide_arg((const char *)lp, &f), f);
		enter();
		struct window *w = get(hwnd);
		if (w) {
			free(w->text);
			w->text = text;
			text = NULL;
		}
		leave();
		free(text);
		return w != NULL;
	}
	case WM_GETTEXT: {
		enter();
		struct window *w = get(hwnd);
		WCHAR *text = w && w->text ? wdup(w->text) : NULL;
		leave();
		int n = copy_text(text, (void *)lp, (int)wp, unicode);
		free(text);
		return n;
	}
	case WM_GETTEXTLENGTH: {
		enter();
		struct window *w = get(hwnd);
		LRESULT n = w && w->text ? wstrlen(w->text) : 0;
		leave();
		return n;
	}
	case WM_CLOSE:
		user_DestroyWindow(hwnd);
		return 0;
	case WM_ERASEBKGND:
		return 1;
	case WM_NOTIFYFORMAT:
		/* How the controls should notify this window. */
		if (lp == NF_QUERY)
			return user_IsWindowUnicode(hwnd) ? NFR_UNICODE :
							    NFR_ANSI;
		return 0;
	default:
		return 0;
	}
}

__attribute__((force_align_arg_pointer))
LRESULT WINAPI user_DefWindowProcW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	return def_proc(hwnd, msg, wp, lp, 1);
}

__attribute__((force_align_arg_pointer))
LRESULT WINAPI user_DefWindowProcA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	return def_proc(hwnd, msg, wp, lp, 0);
}

/*
 * A window procedure read with the other encoding's Get*LongPtr (A on a
 * Unicode window, or W on an ANSI one) comes back as a handle, as on
 * Windows, which CallWindowProc recognises and calls with the messages
 * converted. Setting a handle back sets the procedure it stands for.
 */
#define PROC_HANDLES 0x10000	/* all of 0xffff0000-0xffffffff */
#define PROC_HANDLE_BASE ((uintptr_t)0xffff0000u)
static struct proc_handle { WNDPROC proc; int unicode; } *proc_handles;
static int nproc_handles, proc_handles_cap;
static pthread_mutex_t proc_lock = PTHREAD_MUTEX_INITIALIZER;

static int proc_handle_index(WNDPROC p)
{
	uintptr_t v = (uintptr_t)p;

	if (v < PROC_HANDLE_BASE || v - PROC_HANDLE_BASE >= PROC_HANDLES)
		return -1;
	return (int)(v - PROC_HANDLE_BASE);
}

/* What a caller of the given encoding is told the procedure is. */
static WNDPROC proc_for_caller(WNDPROC proc, int proc_unicode, int unicode)
{
	WNDPROC r = proc;

	if (!proc || proc_unicode == unicode || proc_handle_index(proc) >= 0)
		return proc;
	pthread_mutex_lock(&proc_lock);
	int i;
	for (i = 0; i < nproc_handles; i++)
		if (proc_handles[i].proc == proc &&
		    proc_handles[i].unicode == proc_unicode)
			break;
	if (i == nproc_handles && i == proc_handles_cap && i < PROC_HANDLES) {
		int cap = i ? i * 2 : 64;
		struct proc_handle *grown =
			realloc(proc_handles, cap * sizeof(*grown));
		if (grown) {
			proc_handles = grown;
			proc_handles_cap = cap;
		}
	}
	if (i == nproc_handles && i < proc_handles_cap) {
		proc_handles[i].proc = proc;
		proc_handles[i].unicode = proc_unicode;
		nproc_handles++;
	}
	if (i < nproc_handles)
		r = (WNDPROC)(PROC_HANDLE_BASE + (uintptr_t)i);
	pthread_mutex_unlock(&proc_lock);
	return r;
}

/* The procedure, and its encoding, that value (a handle or not) names. */
static WNDPROC proc_from_caller(WNDPROC value, int unicode, int *proc_unicode)
{
	int i = proc_handle_index(value);

	*proc_unicode = unicode;
	if (i < 0)
		return value;
	pthread_mutex_lock(&proc_lock);
	WNDPROC p = i < nproc_handles ? proc_handles[i].proc : NULL;
	if (p)
		*proc_unicode = proc_handles[i].unicode;
	pthread_mutex_unlock(&proc_lock);
	return p;
}

static LRESULT call_window_proc(WNDPROC proc, HWND hwnd, UINT msg, WPARAM wp,
				LPARAM lp, int unicode)
{
	int proc_unicode;
	WNDPROC p = proc_from_caller(proc, unicode, &proc_unicode);

	if (!p)
		return 0;
	return call_proc(p, proc_unicode, hwnd, msg, wp, lp, unicode);
}

WINFN(LRESULT) user_CallWindowProcA(WNDPROC proc, HWND hwnd, UINT msg,
				    WPARAM wp, LPARAM lp)
{
	return call_window_proc(proc, hwnd, msg, wp, lp, 0);
}

WINFN(LRESULT) user_CallWindowProcW(WNDPROC proc, HWND hwnd, UINT msg,
				    WPARAM wp, LPARAM lp)
{
	return call_window_proc(proc, hwnd, msg, wp, lp, 1);
}

WINFN(BOOL) user_IsWindow(HWND hwnd)
{
	return hwnd && user_is_window(hwnd);
}

WINFN(BOOL) user_IsWindowUnicode(HWND hwnd)
{
	enter();
	struct window *w = find(hwnd);
	BOOL r = w && w->unicode;
	leave();
	return r;
}

/* Visible only if its ancestors are too. */
WINFN(BOOL) user_IsWindowVisible(HWND hwnd)
{
	BOOL r = FALSE;

	enter();
	for (struct window *w = find(hwnd); w; w = w->parent ? find(w->parent) : NULL) {
		r = (w->style & WS_VISIBLE) != 0;
		if (!r)
			break;
	}
	leave();
	return r;
}

WINFN(BOOL) user_IsWindowEnabled(HWND hwnd)
{
	enter();
	struct window *w = find(hwnd);
	BOOL r = w && !(w->style & WS_DISABLED);
	leave();
	return r;
}

WINFN(BOOL) user_IsChild(HWND parent, HWND hwnd)
{
	BOOL r = FALSE;

	enter();
	for (struct window *w = find(hwnd); w && w->parent && !r;
	     w = find(w->parent))
		r = w->parent == parent;
	leave();
	return r;
}

WINFN(BOOL) user_IsIconic(HWND hwnd) { return FALSE; }
WINFN(BOOL) user_IsZoomed(HWND hwnd) { return FALSE; }

WINFN(BOOL) user_EnableWindow(HWND hwnd, BOOL enable)
{
	enter();
	struct window *w = get(hwnd);
	BOOL was_disabled = w && (w->style & WS_DISABLED);
	int changed = w && (!enable) != was_disabled;
	if (w && enable)
		w->style &= ~WS_DISABLED;
	else if (w)
		w->style |= WS_DISABLED;
	leave();
	if (changed)
		send(hwnd, WM_ENABLE, enable, 0, 1);
	return was_disabled;
}

WINFN(BOOL) user_ShowWindow(HWND hwnd, int cmd)
{
	enter();
	struct window *w = get(hwnd);
	BOOL was = w && (w->style & WS_VISIBLE);
	BOOL show = cmd != SW_HIDE;
	if (w && show)
		w->style |= WS_VISIBLE;
	else if (w)
		w->style &= ~WS_VISIBLE;
	leave();
	if (w && show != was)
		send(hwnd, WM_SHOWWINDOW, show, 0, 1);
	return was;
}

WINFN(BOOL) user_UpdateWindow(HWND hwnd)
{
	return user_is_window(hwnd);
}

WINFN(BOOL) user_InvalidateRect(HWND hwnd, const RECT *rc, BOOL erase)
{
	return !hwnd || user_is_window(hwnd);
}

WINFN(BOOL) user_ValidateRect(HWND hwnd, const RECT *rc)
{
	return !hwnd || user_is_window(hwnd);
}

/* A child's parent, or a top-level window's owner. */
WINFN(HWND) user_GetParent(HWND hwnd)
{
	enter();
	struct window *w = get(hwnd);
	HWND p = w ? (w->parent ? w->parent : w->owner) : NULL;
	leave();
	return p;
}

WINFN(HWND) user_SetParent(HWND hwnd, HWND parent)
{
	HWND old = NULL;

	enter();
	struct window *w = get(hwnd);
	if (w && (!parent || find(parent))) {
		old = w->parent ? w->parent : DESKTOP_HANDLE;
		w->parent = parent == DESKTOP_HANDLE ? NULL : parent;
	}
	leave();
	return old;
}

WINFN(DWORD) user_GetWindowThreadProcessId(HWND hwnd, LPDWORD pid)
{
	if (hwnd == DESKTOP_HANDLE)
		user_desktop();
	enter();
	struct window *w = get(hwnd);
	DWORD tid = w ? w->tid : 0;
	leave();
	if (w && pid)
		*pid = getpid();
	return tid;
}

/* The screen position of a window's client origin. */
static POINT origin(struct window *w)
{
	POINT p = { 0, 0 };

	for (; w; w = w->parent ? find(w->parent) : NULL) {
		p.x += w->rect.left;
		p.y += w->rect.top;
	}
	return p;
}

WINFN(BOOL) user_GetWindowRect(HWND hwnd, LPRECT rc)
{
	if (hwnd == DESKTOP_HANDLE)
		user_desktop();
	enter();
	struct window *w = get(hwnd);
	if (w && rc) {
		POINT o = origin(w);
		rc->left = o.x;
		rc->top = o.y;
		rc->right = o.x + w->rect.right - w->rect.left;
		rc->bottom = o.y + w->rect.bottom - w->rect.top;
	}
	leave();
	return w && rc;
}

WINFN(BOOL) user_GetClientRect(HWND hwnd, LPRECT rc)
{
	return rc && user_client_rect(hwnd, rc);
}

static BOOL map_point(HWND hwnd, LPPOINT pt, int sign)
{
	if (hwnd == DESKTOP_HANDLE)
		user_desktop();
	enter();
	struct window *w = get(hwnd);
	if (w && pt) {
		POINT o = origin(w);
		pt->x += sign * o.x;
		pt->y += sign * o.y;
	}
	leave();
	return w && pt;
}

WINFN(BOOL) user_ClientToScreen(HWND hwnd, LPPOINT pt)
{
	return map_point(hwnd, pt, 1);
}

WINFN(BOOL) user_ScreenToClient(HWND hwnd, LPPOINT pt)
{
	return map_point(hwnd, pt, -1);
}

/* Moves and/or sizes a window, sending WM_MOVE and WM_SIZE on change. */
static BOOL set_pos(HWND hwnd, int x, int y, int cx, int cy, UINT flags)
{
	enter();
	struct window *w = get(hwnd);
	int moved = 0, sized = 0, shown = -1;
	if (w) {
		if (!(flags & SWP_NOMOVE) &&
		    (x != w->rect.left || y != w->rect.top)) {
			w->rect.right += x - w->rect.left;
			w->rect.bottom += y - w->rect.top;
			w->rect.left = x;
			w->rect.top = y;
			moved = 1;
		}
		if (!(flags & SWP_NOSIZE) &&
		    (cx != w->rect.right - w->rect.left ||
		     cy != w->rect.bottom - w->rect.top)) {
			w->rect.right = w->rect.left + (cx > 0 ? cx : 0);
			w->rect.bottom = w->rect.top + (cy > 0 ? cy : 0);
			sized = 1;
		}
		if ((flags & SWP_SHOWWINDOW) && !(w->style & WS_VISIBLE)) {
			w->style |= WS_VISIBLE;
			shown = 1;
		} else if ((flags & SWP_HIDEWINDOW) && (w->style & WS_VISIBLE)) {
			w->style &= ~WS_VISIBLE;
			shown = 0;
		}
	}
	RECT r = w ? w->rect : (RECT){ 0, 0, 0, 0 };
	leave();
	if (shown >= 0)
		send(hwnd, WM_SHOWWINDOW, shown, 0, 1);
	if (moved)
		send(hwnd, WM_MOVE, 0, MAKELONG(r.left, r.top), 1);
	if (sized)
		send(hwnd, WM_SIZE, 0, MAKELONG(r.right - r.left, r.bottom - r.top), 1);
	return w != NULL;
}

WINFN(BOOL) user_MoveWindow(HWND hwnd, int x, int y, int cx, int cy, BOOL repaint)
{
	return set_pos(hwnd, x, y, cx, cy, 0);
}

WINFN(BOOL) user_SetWindowPos(HWND hwnd, HWND after, int x, int y, int cx,
			      int cy, UINT flags)
{
	return set_pos(hwnd, x, y, cx, cy, flags);
}

/*
 * Get/SetWindowLong, and with wide the Ptr forms, whose values (and extra
 * bytes) are pointer-sized; on i386 the two are the same.
 */
static LONG_PTR window_long(HWND hwnd, int index, int set, LONG_PTR value,
			    int unicode, int wide)
{
	LONG_PTR old = 0;

	enter();
	struct window *w = get(hwnd);
	if (!w)
		goto out;
#if defined(__x86_64__)
	/* A LONG can't hold these on Win64: only the Ptr forms have them. */
	if (!wide && (index == GWLP_WNDPROC || index == GWLP_HINSTANCE ||
		      index == GWLP_HWNDPARENT)) {
		win_set_error(ERROR_INVALID_INDEX);
		goto out;
	}
#endif
	switch (index) {
	case GWLP_WNDPROC:
		old = (LONG_PTR)proc_for_caller(w->proc, w->unicode, unicode);
		if (set)
			w->proc = proc_from_caller((WNDPROC)value, unicode,
						   &w->unicode);
		break;
	case GWLP_HINSTANCE:
		old = (LONG_PTR)w->inst;
		if (set)
			w->inst = (HINSTANCE)value;
		break;
	case GWLP_HWNDPARENT: {
		HWND *f = w->parent ? &w->parent : &w->owner;
		old = (LONG_PTR)*f;
		if (set)
			*f = (HWND)value;
		break;
	}
	case GWLP_ID:
		old = (LONG_PTR)w->id;
		if (set)
			w->id = (UINT_PTR)value;
		break;
	case GWL_STYLE:
		old = (LONG)w->style;
		if (set)
			w->style = (DWORD)value;
		break;
	case GWL_EXSTYLE:
		old = (LONG)w->exstyle;
		if (set)
			w->exstyle = (DWORD)value;
		break;
	case GWLP_USERDATA:
		old = w->userdata;
		if (set)
			w->userdata = value;
		break;
	default: {
		size_t n = wide ? sizeof(LONG_PTR) : sizeof(LONG);
		if (index < 0 || (size_t)index + n > (size_t)w->nextra) {
			win_set_error(ERROR_INVALID_INDEX);
			break;
		}
		if (wide) {
			memcpy(&old, w->extra + index, n);
			if (set)
				memcpy(w->extra + index, &value, n);
		} else {
			LONG v, nv = (LONG)value;
			memcpy(&v, w->extra + index, n);
			old = v;
			if (set)
				memcpy(w->extra + index, &nv, n);
		}
		break;
	}
	}
out:
	leave();
	return old;
}

/*
 * Get/SetClassLong, and with wide the Ptr forms: the window's class's
 * fields, or its extra bytes. The menu name isn't kept, so it reads 0.
 */
static LONG_PTR class_long(HWND hwnd, int index, int set, LONG_PTR value,
			   int unicode, int wide)
{
	LONG_PTR old = 0;

	enter();
	struct window *w = get(hwnd);
	struct wclass *c = w ? w->cls : NULL;
	if (!c) {
		if (w)
			win_set_error(ERROR_INVALID_INDEX);
		goto out;
	}
#if defined(__x86_64__)
	if (!wide && (index == GCLP_WNDPROC || index == GCLP_HMODULE ||
		      index == GCLP_HICON || index == GCLP_HICONSM ||
		      index == GCLP_HCURSOR || index == GCLP_HBRBACKGROUND ||
		      index == GCLP_MENUNAME)) {
		win_set_error(ERROR_INVALID_INDEX);
		goto out;
	}
#endif
	switch (index) {
	case GCLP_WNDPROC:
		old = (LONG_PTR)proc_for_caller(c->proc, c->unicode, unicode);
		if (set)
			c->proc = proc_from_caller((WNDPROC)value, unicode,
						   &c->unicode);
		break;
	case GCLP_HMODULE:
		old = (LONG_PTR)c->inst;
		if (set)
			c->inst = (HINSTANCE)value;
		break;
	case GCLP_HICON:
		old = (LONG_PTR)c->icon;
		if (set)
			c->icon = (HICON)value;
		break;
	case GCLP_HICONSM:
		old = (LONG_PTR)c->icon_sm;
		if (set)
			c->icon_sm = (HICON)value;
		break;
	case GCLP_HCURSOR:
		old = (LONG_PTR)c->cursor;
		if (set)
			c->cursor = (HCURSOR)value;
		break;
	case GCLP_HBRBACKGROUND:
		old = (LONG_PTR)c->background;
		if (set)
			c->background = (HBRUSH)value;
		break;
	case GCLP_MENUNAME:
		break;
	case GCL_STYLE:
		old = (LONG)c->style;
		if (set)
			c->style = (UINT)value;
		break;
	case GCL_CBWNDEXTRA:
		old = c->wnd_extra;
		if (set)
			c->wnd_extra = value > 0 ? (int)value : 0;
		break;
	case GCL_CBCLSEXTRA:
		/* Fixed at registration: the bytes are allocated then. */
		old = c->cls_extra;
		break;
	case GCW_ATOM:
		old = c->atom;
		break;
	default: {
		size_t n = wide ? sizeof(LONG_PTR) : sizeof(LONG);
		if (index < 0 || (size_t)index + n > (size_t)c->cls_extra) {
			win_set_error(ERROR_INVALID_INDEX);
			break;
		}
		if (wide) {
			memcpy(&old, c->extra + index, n);
			if (set)
				memcpy(c->extra + index, &value, n);
		} else {
			LONG v, nv = (LONG)value;
			memcpy(&v, c->extra + index, n);
			old = v;
			if (set)
				memcpy(c->extra + index, &nv, n);
		}
		break;
	}
	}
out:
	leave();
	return old;
}

WINFN(DWORD) user_GetClassLongA(HWND h, int i) { return (DWORD)class_long(h, i, 0, 0, 0, 0); }
WINFN(DWORD) user_GetClassLongW(HWND h, int i) { return (DWORD)class_long(h, i, 0, 0, 1, 0); }
WINFN(DWORD) user_SetClassLongA(HWND h, int i, LONG v) { return (DWORD)class_long(h, i, 1, v, 0, 0); }
WINFN(DWORD) user_SetClassLongW(HWND h, int i, LONG v) { return (DWORD)class_long(h, i, 1, v, 1, 0); }
#if defined(__x86_64__)
WINFN(ULONG_PTR) user_GetClassLongPtrA(HWND h, int i) { return (ULONG_PTR)class_long(h, i, 0, 0, 0, 1); }
WINFN(ULONG_PTR) user_GetClassLongPtrW(HWND h, int i) { return (ULONG_PTR)class_long(h, i, 0, 0, 1, 1); }
WINFN(ULONG_PTR) user_SetClassLongPtrA(HWND h, int i, LONG_PTR v) { return (ULONG_PTR)class_long(h, i, 1, v, 0, 1); }
WINFN(ULONG_PTR) user_SetClassLongPtrW(HWND h, int i, LONG_PTR v) { return (ULONG_PTR)class_long(h, i, 1, v, 1, 1); }
#endif
WINFN(WORD) user_GetClassWord(HWND h, int i)
{
	if (i == GCW_ATOM)
		return (WORD)class_long(h, i, 0, 0, 0, 0);
	WORD v = 0;
	enter();
	struct window *w = get(h);
	if (w && w->cls && i >= 0 && (size_t)i + 2 <= (size_t)w->cls->cls_extra)
		memcpy(&v, w->cls->extra + i, 2);
	else if (w)
		win_set_error(ERROR_INVALID_INDEX);
	leave();
	return v;
}

WINFN(LONG) user_GetWindowLongA(HWND h, int i) { return (LONG)window_long(h, i, 0, 0, 0, 0); }
WINFN(LONG) user_GetWindowLongW(HWND h, int i) { return (LONG)window_long(h, i, 0, 0, 1, 0); }
WINFN(LONG) user_SetWindowLongA(HWND h, int i, LONG v) { return (LONG)window_long(h, i, 1, v, 0, 0); }
WINFN(LONG) user_SetWindowLongW(HWND h, int i, LONG v) { return (LONG)window_long(h, i, 1, v, 1, 0); }

#if defined(__x86_64__)
/* Exported on Win64 only: 32-bit Windows #defines them to the above. */
WINFN(LONG_PTR) user_GetWindowLongPtrA(HWND h, int i) { return window_long(h, i, 0, 0, 0, 1); }
WINFN(LONG_PTR) user_GetWindowLongPtrW(HWND h, int i) { return window_long(h, i, 0, 0, 1, 1); }
WINFN(LONG_PTR) user_SetWindowLongPtrA(HWND h, int i, LONG_PTR v) { return window_long(h, i, 1, v, 0, 1); }
WINFN(LONG_PTR) user_SetWindowLongPtrW(HWND h, int i, LONG_PTR v) { return window_long(h, i, 1, v, 1, 1); }
#endif

WINFN(BOOL) user_SetWindowTextA(HWND hwnd, LPCSTR text)
{
	return send(hwnd, WM_SETTEXT, 0, (LPARAM)text, 0);
}

WINFN(BOOL) user_SetWindowTextW(HWND hwnd, LPCWSTR text)
{
	return send(hwnd, WM_SETTEXT, 0, (LPARAM)text, 1);
}

WINFN(int) user_GetWindowTextA(HWND hwnd, LPSTR buf, int size)
{
	if (buf && size > 0)
		*buf = '\0';
	return send(hwnd, WM_GETTEXT, size, (LPARAM)buf, 0);
}

WINFN(int) user_GetWindowTextW(HWND hwnd, LPWSTR buf, int size)
{
	if (buf && size > 0)
		*buf = 0;
	return send(hwnd, WM_GETTEXT, size, (LPARAM)buf, 1);
}

WINFN(int) user_GetWindowTextLengthA(HWND hwnd)
{
	return send(hwnd, WM_GETTEXTLENGTH, 0, 0, 0);
}

WINFN(int) user_GetWindowTextLengthW(HWND hwnd)
{
	return send(hwnd, WM_GETTEXTLENGTH, 0, 0, 1);
}

static int class_name(HWND hwnd, void *buf, int size, int unicode)
{
	WCHAR name[16];

	if (hwnd == DESKTOP_HANDLE)
		user_desktop();
	enter();
	struct window *w = get(hwnd);
	WCHAR *copy = NULL;
	if (w && w->cls->name) {
		copy = wdup(w->cls->name);
	} else if (w) {
		/* An atom-only class reads as "#<atom>". */
		char tmp[16];
		int n = snprintf(tmp, sizeof(tmp), "#%u", w->cls->atom);
		for (int i = 0; i <= n; i++)
			name[i] = tmp[i];
		copy = wdup(name);
	}
	leave();
	int r = w ? copy_text(copy, buf, size, unicode) : 0;
	free(copy);
	return r;
}

WINFN(int) user_GetClassNameA(HWND hwnd, LPSTR buf, int size)
{
	return class_name(hwnd, buf, size, 0);
}

WINFN(int) user_GetClassNameW(HWND hwnd, LPWSTR buf, int size)
{
	return class_name(hwnd, buf, size, 1);
}

/* Enumeration and searching. */

typedef BOOL (CALLBACK *WNDENUMPROC)(HWND, LPARAM);

static BOOL enumerate(HWND *list, size_t n, WNDENUMPROC proc, LPARAM lp)
{
	for (size_t i = 0; list && i < n; i++)
		if (user_is_window(list[i]) && !proc(list[i], lp))
			break;
	free(list);
	return list != NULL;
}

WINFN(BOOL) user_EnumWindows(WNDENUMPROC proc, LPARAM lp)
{
	size_t n;

	enter();
	HWND *list = snapshot(is_top_level, NULL, &n);
	leave();
	return enumerate(list, n, proc, lp);
}

WINFN(BOOL) user_EnumThreadWindows(DWORD tid, WNDENUMPROC proc, LPARAM lp)
{
	size_t n;

	enter();
	HWND *list = snapshot(is_top_level_of, &tid, &n);
	leave();
	return enumerate(list, n, proc, lp) && n;
}

/* Every descendant, depth first. */
WINFN(BOOL) user_EnumChildWindows(HWND parent, WNDENUMPROC proc, LPARAM lp)
{
	size_t n;

	enter();
	HWND *list = snapshot(is_child_of, &parent, &n);
	leave();
	for (size_t i = 0; list && i < n; i++) {
		if (!user_is_window(list[i]))
			continue;
		if (!proc(list[i], lp)) {
			free(list);
			return FALSE;
		}
		user_EnumChildWindows(list[i], proc, lp);
	}
	free(list);
	return TRUE;
}

/*
 * The window tree in z-order. Siblings are kept in creation order, the
 * first created on top: where Windows puts children (so tab order is
 * creation order), and with nothing drawn, near enough for top-level
 * windows too.
 */
static int is_sibling_of(const struct window *w, const void *arg)
{
	const struct window *of = arg;
	return w->parent == of->parent && w->handle != DESKTOP_HANDLE &&
	       !(w->flags & MESSAGE_ONLY);
}

static HWND first_child(HWND parent)
{
	HWND want = parent == DESKTOP_HANDLE ? NULL : parent;
	for (size_t i = 0; i < nwins; i++)
		if (wins[i]->parent == want &&
		    wins[i]->handle != DESKTOP_HANDLE &&
		    !(wins[i]->flags & MESSAGE_ONLY))
			return wins[i]->handle;
	return NULL;
}

WINFN(HWND) user_GetWindow(HWND hwnd, UINT command)
{
	HWND r = NULL;

	enter();
	struct window *w = get(hwnd);
	if (!w) {
		leave();
		return NULL;
	}
	switch (command) {
	case 0:		/* GW_HWNDFIRST */
	case 1:		/* GW_HWNDLAST */
	case 2:		/* GW_HWNDNEXT */
	case 3: {	/* GW_HWNDPREV */
		int at = -1, n = 0;
		HWND *sib = malloc((nwins + 1) * sizeof(*sib));
		for (size_t i = 0; sib && i < nwins; i++) {
			if (!is_sibling_of(wins[i], w))
				continue;
			if (wins[i] == w)
				at = n;
			sib[n++] = wins[i]->handle;
		}
		if (sib && n && at >= 0) {
			if (command == 0)
				r = sib[0];
			else if (command == 1)
				r = sib[n - 1];
			else if (command == 2)
				r = at + 1 < n ? sib[at + 1] : NULL;
			else
				r = at > 0 ? sib[at - 1] : NULL;
		}
		free(sib);
		break;
	}
	case 4:		/* GW_OWNER */
		r = w->owner;
		break;
	case 5:		/* GW_CHILD */
		r = first_child(hwnd);
		break;
	case 6:		/* GW_ENABLEDPOPUP */
		for (size_t i = 0; i < nwins && !r; i++)
			if (wins[i]->owner == hwnd &&
			    (wins[i]->style & WS_POPUP) &&
			    (wins[i]->style & WS_VISIBLE) &&
			    !(wins[i]->style & WS_DISABLED))
				r = wins[i]->handle;
		if (!r)
			r = hwnd;	/* none: the window itself */
		break;
	default:
		win_set_error(ERROR_INVALID_PARAMETER);
		break;
	}
	leave();
	return r;
}

/* The visible window at a screen point: the topmost of parent's
 * children holding it, then the deepest of its own. */
static struct window *hit(HWND parent, POINT pt)
{
	for (size_t i = 0; i < nwins; i++) {
		struct window *w = wins[i];
		if (w->parent != parent || w->handle == DESKTOP_HANDLE ||
		    (w->flags & MESSAGE_ONLY) || !(w->style & WS_VISIBLE) ||
		    (w->style & WS_DISABLED))
			continue;
		POINT o = origin(w);
		if (pt.x < o.x || pt.y < o.y ||
		    pt.x >= o.x + w->rect.right - w->rect.left ||
		    pt.y >= o.y + w->rect.bottom - w->rect.top)
			continue;
		struct window *in = hit(w->handle, pt);
		return in ? in : w;
	}
	return NULL;
}

WINFN(HWND) user_WindowFromPoint(POINT pt)
{
	enter();
	struct window *w = hit(NULL, pt);
	HWND r = w ? w->handle : NULL;
	leave();
	return r;
}

/* The child on top, of hwnd or (NULL) of the desktop. */
WINFN(HWND) user_GetTopWindow(HWND hwnd)
{
	HWND r;

	enter();
	if (hwnd && !get(hwnd)) {
		leave();
		return NULL;
	}
	r = first_child(hwnd ? hwnd : DESKTOP_HANDLE);
	leave();
	return r;
}

static HWND find_window(const WCHAR *cls, const WCHAR *title)
{
	HWND h = NULL;

	enter();
	for (size_t i = 0; i < nwins && !h; i++) {
		struct window *w = wins[i];
		if (!is_top_level(w, NULL))
			continue;
		if (cls && !class_matches(w->cls, cls))
			continue;
		if (title && (!w->text || wcasecmp_ascii(w->text, title)))
			continue;
		h = w->handle;
	}
	leave();
	return h;
}

WINFN(HWND) user_FindWindowW(LPCWSTR cls, LPCWSTR title)
{
	return find_window(cls, title);
}

WINFN(HWND) user_FindWindowA(LPCSTR cls, LPCSTR title)
{
	WCHAR *f1 = NULL, *f2 = NULL;
	const WCHAR *c = cls ? wide_arg(cls, &f1) : NULL;
	const WCHAR *t = title ? wide_arg(title, &f2) : NULL;
	HWND h = find_window(c, t);

	free(f1);
	free(f2);
	return h;
}

/* Focus and activation: there is no user, so nothing is ever active. */

WINFN(HWND) user_GetDesktopWindow(void) { return user_desktop(); }
WINFN(HWND) user_GetActiveWindow(void) { return NULL; }
WINFN(HWND) user_GetForegroundWindow(void) { return NULL; }
WINFN(HWND) user_GetFocus(void)
{
	if (focus && !user_is_window(focus))
		focus = NULL;
	return focus;
}
WINFN(HWND) user_GetCapture(void) { return NULL; }
WINFN(HWND) user_SetFocus(HWND hwnd)
{
	HWND old = user_GetFocus();

	if (hwnd && !user_is_window(hwnd)) {
		win_set_error(ERROR_INVALID_WINDOW_HANDLE);
		return NULL;
	}
	/* Focus is per thread: another thread's window, or a disabled
	 * one, can't take this thread's. */
	if (hwnd) {
		enter();
		struct window *w = get(hwnd);
		int other = w && w->tid != thread_current_id();
		int disabled = w && (w->style & WS_DISABLED);
		leave();
		if (other || disabled) {
			win_set_error(ERROR_INVALID_PARAMETER);
			return NULL;
		}
	}
	if (hwnd == old)
		return old;
	focus = hwnd;
	if (old)
		send(old, WM_KILLFOCUS, (WPARAM)hwnd, 0, 1);
	if (hwnd && focus == hwnd)
		send(hwnd, WM_SETFOCUS, (WPARAM)old, 0, 1);
	return old;
}
WINFN(HWND) user_SetActiveWindow(HWND hwnd) { return NULL; }
WINFN(HWND) user_SetCapture(HWND hwnd) { return NULL; }
WINFN(BOOL) user_ReleaseCapture(void) { return TRUE; }
WINFN(BOOL) user_SetForegroundWindow(HWND hwnd) { return user_is_window(hwnd); }
WINFN(BOOL) user_BringWindowToTop(HWND hwnd) { return user_is_window(hwnd); }
WINFN(HWND) user_GetLastActivePopup(HWND hwnd) { return hwnd; }

/* Properties. */

static BOOL prop(HWND hwnd, const WCHAR *name, HANDLE *data, int op)
{
	BOOL found = FALSE;

	enter();
	struct window *w = get(hwnd);
	struct prop **p = w ? &w->props : NULL;
	for (; p && *p; p = &(*p)->next) {
		if (IS_INTRESOURCE(name) ? (*p)->atom == (ATOM)(ULONG_PTR)name :
		    ((*p)->name && !wcasecmp_ascii((*p)->name, name)))
			break;
	}
	if (p && *p) {
		found = TRUE;
		if (op == 0) {		/* get */
			*data = (*p)->data;
		} else if (op == 1) {	/* set */
			(*p)->data = *data;
		} else {		/* remove */
			struct prop *dead = *p;
			*data = dead->data;
			*p = dead->next;
			free(dead->name);
			free(dead);
		}
	} else if (p && op == 1) {
		struct prop *n = calloc(1, sizeof(*n));
		if (n && (IS_INTRESOURCE(name) || (n->name = wdup(name)))) {
			n->atom = IS_INTRESOURCE(name) ? (ATOM)(ULONG_PTR)name : 0;
			n->data = *data;
			n->next = w->props;
			w->props = n;
			found = TRUE;
		} else {
			free(n);
		}
	}
	leave();
	return found;
}

static HANDLE prop_w(HWND hwnd, const WCHAR *name, HANDLE data, int op)
{
	return name && prop(hwnd, name, &data, op) ? data : NULL;
}

static HANDLE prop_a(HWND hwnd, const char *name, HANDLE data, int op)
{
	WCHAR *f;
	const WCHAR *w = name ? wide_arg(name, &f) : NULL;
	HANDLE r = prop_w(hwnd, w, data, op);

	if (name)
		free(f);
	return r;
}

WINFN(BOOL) user_SetPropA(HWND h, LPCSTR n, HANDLE d) { return prop_a(h, n, d, 1) != NULL || !d; }
/*
 * Scroll bars: their state per window (horizontal, vertical, and the
 * window's own as a scroll bar control). Nothing is drawn; the range
 * of a window's bars starts as 0-100, a control's as empty.
 */

#define ERROR_INVALID_SCROLLBAR_RANGE 1448

static struct sbar *sbar_of(HWND h, int bar, struct window **out)
{
	struct window *w = get(h);
	*out = w;
	if (!w)
		return NULL;
	if (bar < SB_HORZ || bar > SB_CTL) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return NULL;
	}
	return &w->sb[bar];
}

/* The page fits the range, and the position the page. */
static void sbar_clamp(struct sbar *b)
{
	unsigned long long span = (long long)b->max - b->min + 1;
	if (b->page > span)
		b->page = (UINT)span;
	long long top = (long long)b->max - (b->page ? b->page - 1 : 0);
	if (top < b->min)
		top = b->min;
	if (b->pos < b->min)
		b->pos = b->min;
	else if (b->pos > top)
		b->pos = (int)top;
}

WINFN(int) user_SetScrollInfo(HWND h, int bar, LPCSCROLLINFO si,
			      BOOL redraw)
{
	struct window *w;
	int r = 0;

	if (!si || (si->cbSize != sizeof(SCROLLINFO) &&
		    si->cbSize != sizeof(SCROLLINFO) - sizeof(int))) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return 0;
	}
	enter();
	struct sbar *b = sbar_of(h, bar, &w);
	if (b) {
		if (si->fMask & SIF_RANGE) {
			b->min = si->nMin;
			b->max = si->nMax < si->nMin ? si->nMin : si->nMax;
		}
		if (si->fMask & SIF_PAGE)
			b->page = si->nPage;
		if (si->fMask & SIF_POS)
			b->pos = si->nPos;
		sbar_clamp(b);
		r = b->pos;
	}
	leave();
	return r;
}

WINFN(BOOL) user_GetScrollInfo(HWND h, int bar, LPSCROLLINFO si)
{
	struct window *w;

	if (!si || (si->cbSize != sizeof(SCROLLINFO) &&
		    si->cbSize != sizeof(SCROLLINFO) - sizeof(int)) ||
	    !(si->fMask & SIF_ALL)) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	enter();
	struct sbar *b = sbar_of(h, bar, &w);
	if (b) {
		if (si->fMask & SIF_RANGE) {
			si->nMin = b->min;
			si->nMax = b->max;
		}
		if (si->fMask & SIF_PAGE)
			si->nPage = b->page;
		if (si->fMask & SIF_POS)
			si->nPos = b->pos;
		if ((si->fMask & SIF_TRACKPOS) &&
		    si->cbSize == sizeof(SCROLLINFO))
			si->nTrackPos = b->track ? b->track : b->pos;
	}
	leave();
	return b != NULL;
}

WINFN(int) user_SetScrollPos(HWND h, int bar, int pos, BOOL redraw)
{
	struct window *w;
	int old = 0;

	enter();
	struct sbar *b = sbar_of(h, bar, &w);
	if (b) {
		old = b->pos;
		b->pos = pos;
		sbar_clamp(b);
	}
	leave();
	return old;
}

WINFN(int) user_GetScrollPos(HWND h, int bar)
{
	struct window *w;
	int r = 0;

	enter();
	struct sbar *b = sbar_of(h, bar, &w);
	if (b)
		r = b->pos;
	leave();
	return r;
}

WINFN(BOOL) user_SetScrollRange(HWND h, int bar, int min, int max,
				BOOL redraw)
{
	struct window *w;

	if ((long long)max - min > 0x7fffffff) {
		win_set_error(ERROR_INVALID_SCROLLBAR_RANGE);
		return FALSE;
	}
	enter();
	struct sbar *b = sbar_of(h, bar, &w);
	if (b) {
		b->min = min;
		b->max = max < min ? min : max;
		sbar_clamp(b);
	}
	leave();
	return b != NULL;
}

WINFN(BOOL) user_GetScrollRange(HWND h, int bar, int *min, int *max)
{
	struct window *w;

	enter();
	struct sbar *b = sbar_of(h, bar, &w);
	if (b) {
		if (min)
			*min = b->min;
		if (max)
			*max = b->max;
	}
	leave();
	return b != NULL;
}

/* A window's bars show through WS_HSCROLL and WS_VSCROLL. */
WINFN(BOOL) user_ShowScrollBar(HWND h, int bar, BOOL show)
{
	DWORD bits = bar == SB_HORZ ? WS_HSCROLL : bar == SB_VERT ? WS_VSCROLL :
		     bar == SB_BOTH ? WS_HSCROLL | WS_VSCROLL : 0;
	BOOL r = FALSE;

	enter();
	struct window *w = get(h);
	if (w && bar == SB_CTL) {
		w->style = show ? w->style | WS_VISIBLE : w->style & ~WS_VISIBLE;
		r = TRUE;
	} else if (w && bits) {
		w->style = show ? w->style | bits : w->style & ~bits;
		r = TRUE;
	} else if (w) {
		win_set_error(ERROR_INVALID_PARAMETER);
	}
	leave();
	return r;
}

/* FALSE when nothing changes. */
WINFN(BOOL) user_EnableScrollBar(HWND h, UINT bar, UINT arrows)
{
	BOOL r = FALSE;

	if (arrows > ESB_DISABLE_BOTH) {
		win_set_error(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	enter();
	struct window *w = get(h);
	if (w && bar <= SB_BOTH) {
		for (int i = SB_HORZ; i <= SB_CTL; i++) {
			if (bar == SB_BOTH ? i == SB_CTL : (UINT)i != bar)
				continue;
			if (w->sb[i].disabled != arrows)
				r = TRUE;
			w->sb[i].disabled = arrows;
		}
	} else if (w) {
		win_set_error(ERROR_INVALID_PARAMETER);
	}
	leave();
	return r;
}

WINFN(BOOL) user_SetPropW(HWND h, LPCWSTR n, HANDLE d) { return prop_w(h, n, d, 1) != NULL || !d; }
WINFN(HANDLE) user_GetPropA(HWND h, LPCSTR n) { return prop_a(h, n, NULL, 0); }
WINFN(HANDLE) user_GetPropW(HWND h, LPCWSTR n) { return prop_w(h, n, NULL, 0); }
WINFN(HANDLE) user_RemovePropA(HWND h, LPCSTR n) { return prop_a(h, n, NULL, 2); }
WINFN(HANDLE) user_RemovePropW(HWND h, LPCWSTR n) { return prop_w(h, n, NULL, 2); }

/* Message queues. */

static struct queue *queue_for(DWORD tid)
{
	struct queue *q;

	for (q = queues; q; q = q->next)
		if (q->tid == tid)
			return q;
	if ((q = calloc(1, sizeof(*q)))) {
		q->tid = tid;
		q->sent_tail = &q->sent;
		q->next = queues;
		queues = q;
	}
	return q;
}

/* The calling thread's queue, which is then live until the thread ends. */
static struct queue *queue_self(void)
{
	struct queue *q = queue_for(thread_current_id());

	if (q && !q->alive) {
		q->alive = 1;
		pthread_setspecific(queue_key, q);
	}
	return q;
}

static void sent_drop(struct sent *s)
{
	if (!--s->refs)
		free(s);
}

/* Takes the oldest message sent to q, or NULL. Called with the lock. */
static struct sent *sent_take(struct queue *q)
{
	struct sent *s = q->sent;

	if (s && !(q->sent = s->next))
		q->sent_tail = &q->sent;
	return s;
}

static void sent_finish(struct sent *s, LRESULT r)
{
	if (!s->done) {
		s->result = r;
		s->done = 1;
		pthread_cond_broadcast(&cond);
	}
	sent_drop(s);
}

/*
 * The calling thread is ending, maybe from inside a procedure handling a
 * sent message or a wait for one it sent: what it was handling, nested
 * ones too, is answered with 0, and what it waited on is let go of.
 * Called with the lock.
 */
static void sends_self_end(void)
{
	struct sent *s;

	while ((s = in_send)) {
		in_send = s->outer;
		sent_finish(s, 0);
	}
	while ((s = waiting)) {
		waiting = s->wait_outer;
		sent_drop(s);
	}
}

/* A thread that ends answers what was sent to it with 0. Called on the
 * ending thread. */
static void queue_thread_end(void *arg)
{
	struct queue *q = arg;
	struct sent *s;

	enter();
	q->alive = 0;
	sends_self_end();
	while ((s = sent_take(q)))
		sent_finish(s, 0);
	leave();
}

/* The exiting thread's queue ends now, not when its pthread goes. */
static void queue_self_end(void)
{
	struct queue *q = pthread_getspecific(queue_key);

	if (q) {
		pthread_setspecific(queue_key, NULL);
		queue_thread_end(q);
	} else if (in_send || waiting) {
		enter();
		sends_self_end();
		leave();
	}
}

/*
 * Runs one message sent to q's thread, if there is one: 1 if it ran.
 * Called with the lock, which is dropped while the procedure runs.
 */
static int run_sent(struct queue *q)
{
	struct sent *s = sent_take(q);

	if (!s)
		return 0;
	s->outer = in_send;
	in_send = s;
	leave();
	LRESULT r = send(s->hwnd, s->msg, s->wp, s->lp, s->unicode);
	enter();
	in_send = s->outer;
	sent_finish(s, r);
	return 1;
}

static BOOL post(DWORD tid, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	struct queue *q = queue_for(tid);
	struct msg_node *n = q ? calloc(1, sizeof(*n)) : NULL;

	if (!n) {
		win_set_error(ERROR_NOT_ENOUGH_MEMORY);
		return FALSE;
	}
	n->msg.hwnd = hwnd;
	n->msg.message = msg;
	n->msg.wParam = wp;
	n->msg.lParam = lp;
	n->msg.time = user_ticks();
	n->msg.pt.x = USER_SCREEN_WIDTH / 2;
	n->msg.pt.y = USER_SCREEN_HEIGHT / 2;
	if (q->tail)
		q->tail->next = n;
	else
		q->head = n;
	q->tail = n;
	pthread_cond_broadcast(&cond);
	return TRUE;
}

static BOOL post_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	BOOL ok = TRUE;

	enter();
	if (!hwnd) {
		ok = post(thread_current_id(), NULL, msg, wp, lp);
	} else if (hwnd == HWND_BROADCAST) {
		for (size_t i = 0; i < nwins; i++)
			if (is_top_level(wins[i], NULL))
				post(wins[i]->tid, wins[i]->handle, msg, wp, lp);
	} else {
		struct window *w = get(hwnd);
		ok = w && post(w->tid, hwnd, msg, wp, lp);
	}
	leave();
	return ok;
}

WINFN(BOOL) user_PostMessageA(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	return post_message(h, m, wp, lp);
}

WINFN(BOOL) user_PostMessageW(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	return post_message(h, m, wp, lp);
}

WINFN(BOOL) user_PostThreadMessageA(DWORD tid, UINT m, WPARAM wp, LPARAM lp)
{
	enter();
	BOOL ok = post(tid, NULL, m, wp, lp);
	leave();
	return ok;
}

WINFN(BOOL) user_PostThreadMessageW(DWORD tid, UINT m, WPARAM wp, LPARAM lp)
{
	return user_PostThreadMessageA(tid, m, wp, lp);
}

WINFN(void) user_PostQuitMessage(int code)
{
	enter();
	struct queue *q = queue_for(thread_current_id());
	if (q) {
		q->quit = 1;
		q->quit_code = code;
		pthread_cond_broadcast(&cond);
	}
	leave();
}

static int in_filter(const MSG *m, HWND hwnd, UINT min, UINT max)
{
	if (hwnd == (HWND)-1 ? m->hwnd != NULL : (hwnd && m->hwnd != hwnd))
		return 0;
	return (!min && !max) || (m->message >= min && m->message <= max);
}

/*
 * The next message for q's thread matching the filter, in Windows' order:
 * posted messages, then WM_QUIT, then due timers. Called with the lock.
 */
static int take(struct queue *q, HWND hwnd, UINT min, UINT max, int remove,
		MSG *out)
{
	uint64_t now = now_ms();

	for (struct msg_node **p = &q->head, *prev = NULL; *p;
	     prev = *p, p = &(*p)->next) {
		if (!in_filter(&(*p)->msg, hwnd, min, max))
			continue;
		*out = (*p)->msg;
		if (remove) {
			struct msg_node *n = *p;
			user_key_message(out);
			*p = n->next;
			if (q->tail == n)
				q->tail = prev;
			free(n);
		}
		return 1;
	}
	MSG m;
	memset(&m, 0, sizeof(m));
	m.time = (DWORD)now;
	m.pt.x = USER_SCREEN_WIDTH / 2;
	m.pt.y = USER_SCREEN_HEIGHT / 2;
	/* WM_QUIT comes whatever the filter, as on Windows. */
	if (q->quit) {
		m.message = WM_QUIT;
		m.wParam = q->quit_code;
		if (remove)
			q->quit = 0;
		*out = m;
		return 1;
	}
	for (struct timer *t = timers; t; t = t->next) {
		if (t->tid != q->tid || t->due > now)
			continue;
		m.hwnd = t->hwnd;
		m.message = WM_TIMER;
		m.wParam = t->id;
		m.lParam = (LPARAM)t->proc;
		if (!in_filter(&m, hwnd, min, max))
			continue;
		if (remove)
			t->due = now + t->elapse;
		*out = m;
		return 1;
	}
	return 0;
}

/* The time until q's thread's next timer is due, or -1 if it has none. */
static long next_timer(DWORD tid)
{
	uint64_t now = now_ms();
	long best = -1;

	for (struct timer *t = timers; t; t = t->next) {
		if (t->tid != tid)
			continue;
		long d = t->due > now ? (long)(t->due - now) : 0;
		if (best < 0 || d < best)
			best = d;
	}
	return best;
}

/* Wakes every thread asleep on the queue condition (TerminateThread). */
static void wake_all(void)
{
	enter();
	pthread_cond_broadcast(&cond);
	leave();
}

/*
 * Sleeps on the queue condition for at most ms (-1: until woken). A thread
 * TerminateThread asked to end lets go of the lock and ends here; what it
 * was sending or handling is let go of by queue_self_end.
 */
static void wait_ms(long ms)
{
	/* Checked under the lock first: a request made after this is
	 * followed by a broadcast under the lock, which the wait sees. */
	if (thread_terminate_pending()) {
		leave();
		thread_terminated_check();
		enter();
		return;
	}
	if (ms < 0) {
		pthread_cond_wait(&cond, &lock);
	} else {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		ts.tv_sec += ms / 1000;
		ts.tv_nsec += (ms % 1000) * 1000000L;
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		pthread_cond_timedwait(&cond, &lock, &ts);
	}
	leave();
	thread_terminated_check();
	enter();
}

static BOOL get_message(MSG *msg, HWND hwnd, UINT min, UINT max)
{
	MSG m;

	enter();
	struct queue *q = queue_self();
	/* Messages sent to the thread run first, as they come. */
	while (q) {
		if (run_sent(q))
			continue;
		if (take(q, hwnd, min, max, 1, &m))
			break;
		wait_ms(next_timer(q->tid));
	}
	if (q) {
		q->last_time = m.time;
		q->last_pos = MAKELONG(m.pt.x, m.pt.y);
	}
	leave();
	if (!q)
		return -1;
	if (msg)
		*msg = m;
	return m.message != WM_QUIT;
}

WINFN(BOOL) user_GetMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max)
{
	return get_message(msg, hwnd, min, max);
}

WINFN(BOOL) user_GetMessageW(LPMSG msg, HWND hwnd, UINT min, UINT max)
{
	return get_message(msg, hwnd, min, max);
}

static BOOL peek_message(MSG *msg, HWND hwnd, UINT min, UINT max, UINT flags)
{
	MSG m;

	enter();
	struct queue *q = queue_self();
	while (q && run_sent(q))
		;
	int got = q && take(q, hwnd, min, max, flags & PM_REMOVE, &m);
	if (got) {
		q->last_time = m.time;
		q->last_pos = MAKELONG(m.pt.x, m.pt.y);
	}
	leave();
	if (got && msg)
		*msg = m;
	return got;
}

WINFN(BOOL) user_PeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT flags)
{
	return peek_message(msg, hwnd, min, max, flags);
}

WINFN(BOOL) user_PeekMessageW(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT flags)
{
	return peek_message(msg, hwnd, min, max, flags);
}

WINFN(BOOL) user_WaitMessage(void)
{
	MSG m;

	enter();
	struct queue *q = queue_self();
	while (q) {
		if (run_sent(q))
			continue;
		if (take(q, NULL, 0, 0, 0, &m))
			break;
		wait_ms(next_timer(q->tid));
	}
	leave();
	return q != NULL;
}

static LRESULT dispatch(const MSG *msg, int unicode)
{
	if (!msg)
		return 0;
	if (msg->message == WM_TIMER && msg->lParam) {
		((TIMERPROC)msg->lParam)(msg->hwnd, WM_TIMER, msg->wParam, user_ticks());
		return 0;
	}
	if (!msg->hwnd)
		return 0;
	return send(msg->hwnd, msg->message, msg->wParam, msg->lParam, unicode);
}

WINFN(LRESULT) user_DispatchMessageA(const MSG *msg) { return dispatch(msg, 0); }
WINFN(LRESULT) user_DispatchMessageW(const MSG *msg) { return dispatch(msg, 1); }
WINFN(BOOL) user_TranslateMessage(const MSG *msg) { return FALSE; }
WINFN(BOOL) user_InSendMessage(void) { return in_send != NULL; }

WINFN(BOOL) user_ReplyMessage(LRESULT r)
{
	BOOL ok = FALSE;

	enter();
	if (in_send && !in_send->done) {
		in_send->result = r;
		in_send->done = 1;
		pthread_cond_broadcast(&cond);
		ok = TRUE;
	}
	leave();
	return ok;
}

WINFN(LONG) user_GetMessageTime(void)
{
	enter();
	struct queue *q = queue_for(thread_current_id());
	LONG t = q ? (LONG)q->last_time : 0;
	leave();
	return t;
}

WINFN(DWORD) user_GetMessagePos(void)
{
	enter();
	struct queue *q = queue_for(thread_current_id());
	DWORD p = q ? q->last_pos : 0;
	leave();
	return p;
}

/* How send_to waits for a message it sends to another thread. */
#define SEND_WAIT    (-1L)	/* until the reply */
#define SEND_NOTIFY  (-2L)	/* not at all */

/*
 * Whether msg's parameters carry pointers, which can't be sent without
 * waiting (SendNotifyMessage), as Windows says with ERROR_MESSAGE_SYNC_ONLY.
 */
static int pointer_message(UINT msg)
{
	switch (msg) {
	case WM_CREATE: case WM_SETTEXT: case WM_GETTEXT:
	case 0x001a:	/* WM_WININICHANGE */
	case 0x001b:	/* WM_DEVMODECHANGE */
	case WM_GETMINMAXINFO:
	case 0x002b:	/* WM_DRAWITEM */
	case 0x002c:	/* WM_MEASUREITEM */
	case 0x002d:	/* WM_DELETEITEM */
	case 0x0039:	/* WM_COMPAREITEM */
	case WM_WINDOWPOSCHANGING: case WM_WINDOWPOSCHANGED:
	case 0x004a:	/* WM_COPYDATA */
	case WM_NOTIFY:
	case 0x0053:	/* WM_HELP */
	case 0x007c:	/* WM_STYLECHANGING */
	case 0x007d:	/* WM_STYLECHANGED */
	case WM_NCCREATE: case WM_NCCALCSIZE:
	case 0x0087:	/* WM_GETDLGCODE */
	case 0x0213:	/* WM_NEXTMENU */
	case 0x0214:	/* WM_SIZING */
	case 0x0216:	/* WM_MOVING */
	case 0x0220:	/* WM_MDICREATE */
	case 0x0309:	/* WM_PAINTCLIPBOARD */
	case 0x030b:	/* WM_SIZECLIPBOARD */
	case 0x030c:	/* WM_ASKCBFORMATNAME */
		return 1;
	}
	return 0;
}

/*
 * Sends a message as SendMessage does: a window of the calling thread, or
 * of a thread that has ended, gets it at once; one of another live thread
 * gets it on that thread, and the caller waits up to wait ms (SEND_WAIT:
 * until the reply; SEND_NOTIFY: not at all), handling what is sent to it
 * meanwhile unless flags has SMTO_BLOCK. 0 if it timed out or failed, with
 * the last error set.
 */
static int send_to(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, int unicode,
		   long wait, UINT flags, LRESULT *result)
{
	LRESULT dummy;
	if (!result)
		result = &dummy;
	*result = 0;
	if (hwnd == DESKTOP_HANDLE)
		user_desktop();
	enter();
	struct window *w = get(hwnd);
	struct queue *to = NULL;
	if (w && w->tid != thread_current_id()) {
		for (to = queues; to && to->tid != w->tid; to = to->next)
			;
		if (to && !to->alive)
			to = NULL;
	}
	if (!to) {
		leave();
		if (w)
			*result = send(hwnd, msg, wp, lp, unicode);
		return 1;
	}
	struct sent *s = calloc(1, sizeof(*s));
	if (!s) {
		/* Not run here instead: the procedure belongs to its thread. */
		leave();
		win_set_error(ERROR_NOT_ENOUGH_MEMORY);
		return 0;
	}
	s->hwnd = hwnd;
	s->msg = msg;
	s->wp = wp;
	s->lp = lp;
	s->unicode = unicode;
	s->refs = wait == SEND_NOTIFY ? 1 : 2;
	*to->sent_tail = s;
	to->sent_tail = &s->next;
	pthread_cond_broadcast(&cond);
	if (wait == SEND_NOTIFY) {
		leave();
		return 1;
	}
	s->wait_outer = waiting;
	waiting = s;
	struct queue *me = (flags & SMTO_BLOCK) ? NULL : queue_self();
	uint64_t end = now_ms() + (wait > 0 ? (uint64_t)wait : 0);
	while (!s->done) {
		if (me && run_sent(me))
			continue;
		if (wait >= 0) {
			uint64_t now = now_ms();
			if (now >= end)
				break;
			wait_ms((long)(end - now));
		} else {
			wait_ms(-1);
		}
	}
	waiting = s->wait_outer;
	int done = s->done;
	*result = s->result;
	sent_drop(s);
	leave();
	if (!done)
		win_set_error(ERROR_TIMEOUT);
	return done;
}

/* Each top-level window, sent the message in turn with wait and flags. */
static void send_broadcast(UINT msg, WPARAM wp, LPARAM lp, int unicode,
			   long wait, UINT flags)
{
	size_t n;

	enter();
	HWND *list = snapshot(is_top_level, NULL, &n);
	leave();
	for (size_t i = 0; list && i < n; i++)
		send_to(list[i], msg, wp, lp, unicode, wait, flags, NULL);
	free(list);
}

static LRESULT send_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
			    int unicode)
{
	LRESULT r = 0;

	if (hwnd == HWND_BROADCAST) {
		send_broadcast(msg, wp, lp, unicode, SEND_WAIT, 0);
		return 0;
	}
	send_to(hwnd, msg, wp, lp, unicode, SEND_WAIT, 0, &r);
	return r;
}

static LRESULT send_timeout(HWND h, UINT m, WPARAM wp, LPARAM lp, int unicode,
			    UINT flags, UINT timeout, PDWORD_PTR result)
{
	LRESULT r = 0;
	/* Without hang detection every thread counts as answering, so
	 * SMTO_ABORTIFHUNG never aborts and NOTIMEOUTIFNOTHUNG never times
	 * out. */
	long wait = (flags & SMTO_NOTIMEOUTIFNOTHUNG) ? SEND_WAIT :
		    (long)(timeout > 0x7fffffffu ? 0x7fffffffu : timeout);

	if (h == HWND_BROADCAST) {
		/* The timeout is for each window, as Windows has it. */
		send_broadcast(m, wp, lp, unicode, wait, flags);
	} else if (!user_is_window(h)) {
		win_set_error(ERROR_INVALID_WINDOW_HANDLE);
		return 0;
	} else if (!send_to(h, m, wp, lp, unicode, wait, flags, &r)) {
		return 0;
	}
	if (result)
		*result = (DWORD_PTR)r;
	return 1;
}

static BOOL send_notify(HWND h, UINT m, WPARAM wp, LPARAM lp, int unicode)
{
	if (pointer_message(m)) {
		win_set_error(ERROR_MESSAGE_SYNC_ONLY);
		return FALSE;
	}
	if (h == HWND_BROADCAST) {
		send_broadcast(m, wp, lp, unicode, SEND_NOTIFY, 0);
		return TRUE;
	}
	if (!user_is_window(h))
		return FALSE;
	return send_to(h, m, wp, lp, unicode, SEND_NOTIFY, 0, NULL);
}

WINFN(LRESULT) user_SendMessageA(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	return send_message(h, m, wp, lp, 0);
}

WINFN(LRESULT) user_SendMessageW(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	return send_message(h, m, wp, lp, 1);
}

WINFN(LRESULT) user_SendMessageTimeoutA(HWND h, UINT m, WPARAM wp, LPARAM lp,
					UINT flags, UINT timeout, PDWORD_PTR result)
{
	return send_timeout(h, m, wp, lp, 0, flags, timeout, result);
}

WINFN(LRESULT) user_SendMessageTimeoutW(HWND h, UINT m, WPARAM wp, LPARAM lp,
					UINT flags, UINT timeout, PDWORD_PTR result)
{
	return send_timeout(h, m, wp, lp, 1, flags, timeout, result);
}

WINFN(BOOL) user_SendNotifyMessageA(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	return send_notify(h, m, wp, lp, 0);
}

WINFN(BOOL) user_SendNotifyMessageW(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	return send_notify(h, m, wp, lp, 1);
}

/*
 * Waits for the handles or for a message in the queue; the handles are
 * polled, since kernel32's waits know nothing of message queues.
 */
WINFN(DWORD) user_MsgWaitForMultipleObjectsEx(DWORD n, const HANDLE *handles,
					      DWORD timeout, DWORD mask,
					      DWORD flags)
{
	DWORD (WINAPI *wait)(DWORD, const HANDLE *, BOOL, DWORD) =
		builtin_export(&builtin_kernel32, "WaitForMultipleObjects");
	uint64_t end = now_ms() + timeout;
	MSG m;

	for (;;) {
		enter();
		struct queue *q = queue_self();
		while (q && run_sent(q))
			;
		int ready = mask && q && take(q, NULL, 0, 0, 0, &m);
		long slice = 10;
		if (!ready && !n && q) {
			/* Nothing else to watch: sleep on the queue. */
			long t = next_timer(q->tid);
			long left = timeout == INFINITE ? -1 :
				    (long)(end > now_ms() ? end - now_ms() : 0);
			slice = t < 0 ? left : (left < 0 || t < left ? t : left);
			if (slice)
				wait_ms(slice);
			ready = mask && take(q, NULL, 0, 0, 0, &m);
		}
		leave();
		if (ready)
			return WAIT_OBJECT_0 + n;
		if (n) {
			uint64_t now = now_ms();
			if (timeout != INFINITE)
				slice = now >= end ? 0 : (end - now < 10 ? (long)(end - now) : 10);
			DWORD r = wait(n, handles, flags & 1, slice);
			if (r != WAIT_TIMEOUT)
				return r;
		}
		if (timeout != INFINITE && now_ms() >= end)
			return WAIT_TIMEOUT;
	}
}

WINFN(DWORD) user_MsgWaitForMultipleObjects(DWORD n, const HANDLE *handles,
					    BOOL all, DWORD timeout, DWORD mask)
{
	return user_MsgWaitForMultipleObjectsEx(n, handles, timeout, mask,
						all ? 1 : 0);
}

/* Timers. */

WINFN(UINT_PTR) user_SetTimer(HWND hwnd, UINT_PTR id, UINT elapse, TIMERPROC proc)
{
	UINT_PTR r = 0;

	enter();
	if (hwnd && !get(hwnd))
		goto out;
	struct timer *t = NULL;
	if (hwnd)
		for (t = timers; t && !(t->hwnd == hwnd && t->id == id); t = t->next)
			;
	if (!t) {
		if (!(t = calloc(1, sizeof(*t)))) {
			win_set_error(ERROR_NOT_ENOUGH_MEMORY);
			goto out;
		}
		t->hwnd = hwnd;
		t->id = hwnd ? id : next_timer_id++;
		t->next = timers;
		timers = t;
	}
	t->elapse = elapse ? elapse : 1;
	t->proc = proc;
	t->tid = hwnd ? find(hwnd)->tid : thread_current_id();
	t->due = now_ms() + t->elapse;
	r = hwnd ? 1 : t->id;
	if (hwnd && id)
		r = id;
	pthread_cond_broadcast(&cond);
out:
	leave();
	return r;
}

WINFN(BOOL) user_KillTimer(HWND hwnd, UINT_PTR id)
{
	BOOL ok = FALSE;

	enter();
	for (struct timer **t = &timers; *t; t = &(*t)->next) {
		if ((*t)->hwnd == hwnd && (*t)->id == id) {
			struct timer *dead = *t;
			*t = dead->next;
			free(dead);
			ok = TRUE;
			break;
		}
	}
	leave();
	return ok;
}

/* Dialog items: the child windows with a given id. */

WINFN(HWND) user_GetDlgItem(HWND hwnd, int id)
{
	HWND h = NULL;

	enter();
	for (size_t i = 0; i < nwins && !h; i++)
		if (wins[i]->parent == hwnd && wins[i]->id == (UINT_PTR)id)
			h = wins[i]->handle;
	if (!h)
		win_set_error(ERROR_CONTROL_ID_NOT_FOUND);
	leave();
	return h;
}

WINFN(int) user_GetDlgCtrlID(HWND hwnd)
{
	enter();
	struct window *w = get(hwnd);
	int id = w && w->parent ? (int)w->id : 0;
	leave();
	return id;
}

WINFN(LRESULT) user_SendDlgItemMessageA(HWND hwnd, int id, UINT m, WPARAM wp,
					LPARAM lp)
{
	HWND item = user_GetDlgItem(hwnd, id);
	return item ? send(item, m, wp, lp, 0) : 0;
}

WINFN(LRESULT) user_SendDlgItemMessageW(HWND hwnd, int id, UINT m, WPARAM wp,
					LPARAM lp)
{
	HWND item = user_GetDlgItem(hwnd, id);
	return item ? send(item, m, wp, lp, 1) : 0;
}

WINFN(BOOL) user_SetDlgItemTextA(HWND hwnd, int id, LPCSTR text)
{
	HWND item = user_GetDlgItem(hwnd, id);
	return item && send(item, WM_SETTEXT, 0, (LPARAM)text, 0);
}

WINFN(BOOL) user_SetDlgItemTextW(HWND hwnd, int id, LPCWSTR text)
{
	HWND item = user_GetDlgItem(hwnd, id);
	return item && send(item, WM_SETTEXT, 0, (LPARAM)text, 1);
}

WINFN(UINT) user_GetDlgItemTextA(HWND hwnd, int id, LPSTR buf, int size)
{
	HWND item = user_GetDlgItem(hwnd, id);
	if (buf && size > 0)
		*buf = '\0';
	return item ? send(item, WM_GETTEXT, size, (LPARAM)buf, 0) : 0;
}

WINFN(UINT) user_GetDlgItemTextW(HWND hwnd, int id, LPWSTR buf, int size)
{
	HWND item = user_GetDlgItem(hwnd, id);
	if (buf && size > 0)
		*buf = 0;
	return item ? send(item, WM_GETTEXT, size, (LPARAM)buf, 1) : 0;
}

WINFN(BOOL) user_SetDlgItemInt(HWND hwnd, int id, UINT value, BOOL is_signed)
{
	char buf[16];

	snprintf(buf, sizeof(buf), is_signed ? "%d" : "%u", value);
	return user_SetDlgItemTextA(hwnd, id, buf);
}

WINFN(UINT) user_GetDlgItemInt(HWND hwnd, int id, BOOL *ok, BOOL is_signed)
{
	char buf[32], *end;

	if (ok)
		*ok = FALSE;
	if (!user_GetDlgItemTextA(hwnd, id, buf, sizeof(buf)))
		return 0;
	long v = strtol(buf, &end, 10);
	if (end == buf || *end || (!is_signed && v < 0))
		return 0;
	if (ok)
		*ok = TRUE;
	return (UINT)v;
}

WINFN(BOOL) user_CheckDlgButton(HWND hwnd, int id, UINT check)
{
	HWND item = user_GetDlgItem(hwnd, id);
	if (item)
		send(item, BM_SETCHECK, check, 0, 1);
	return item != NULL;
}

WINFN(UINT) user_IsDlgButtonChecked(HWND hwnd, int id)
{
	HWND item = user_GetDlgItem(hwnd, id);
	return item ? send(item, BM_GETCHECK, 0, 0, 1) : 0;
}

#define E(name) { #name, 0, (void *)user_##name }

const struct builtin_export u32_window_exports[] = {
	E(CallWindowProcA),
	E(CallWindowProcW),
	E(CheckDlgButton),
	E(ClientToScreen),
	E(CreateWindowExA),
	E(CreateWindowExW),
	E(DefWindowProcA),
	E(DefWindowProcW),
	E(DestroyWindow),
	E(DispatchMessageA),
	E(DispatchMessageW),
	E(EnableScrollBar),
	E(EnableWindow),
	E(EnumChildWindows),
	E(EnumThreadWindows),
	E(EnumWindows),
	E(FindWindowA),
	E(FindWindowW),
	E(GetActiveWindow),
	E(GetTopWindow),
	E(GetWindow),
	E(GetCapture),
	E(GetClassInfoA),
	E(GetClassInfoExA),
	E(GetClassInfoExW),
	E(GetClassInfoW),
	E(GetClassLongA),
#if defined(__x86_64__)
	E(GetClassLongPtrA),
	E(GetClassLongPtrW),
#endif
	E(GetClassLongW),
	E(GetClassNameA),
	E(GetClassNameW),
	E(GetClassWord),
	E(GetClientRect),
	E(GetDesktopWindow),
	E(GetDlgCtrlID),
	E(GetDlgItem),
	E(GetDlgItemInt),
	E(GetDlgItemTextA),
	E(GetDlgItemTextW),
	E(GetFocus),
	E(GetForegroundWindow),
	E(GetLastActivePopup),
	E(GetMessageA),
	E(GetMessagePos),
	E(GetMessageTime),
	E(GetMessageW),
	E(GetParent),
	E(GetPropA),
	E(GetPropW),
	E(GetScrollInfo),
	E(GetScrollPos),
	E(GetScrollRange),
	E(GetWindowLongA),
	E(GetWindowLongW),
#if defined(__x86_64__)
	E(GetWindowLongPtrA),
	E(GetWindowLongPtrW),
#endif
	E(GetWindowRect),
	E(GetWindowTextA),
	E(GetWindowTextLengthA),
	E(GetWindowTextLengthW),
	E(GetWindowTextW),
	E(GetWindowThreadProcessId),
	E(InSendMessage),
	E(InvalidateRect),
	E(IsChild),
	E(IsDlgButtonChecked),
	E(IsIconic),
	E(IsWindow),
	E(IsWindowEnabled),
	E(IsWindowUnicode),
	E(IsWindowVisible),
	E(IsZoomed),
	E(KillTimer),
	E(MoveWindow),
	E(MsgWaitForMultipleObjects),
	E(MsgWaitForMultipleObjectsEx),
	E(PeekMessageA),
	E(PeekMessageW),
	E(PostMessageA),
	E(PostMessageW),
	E(PostQuitMessage),
	E(PostThreadMessageA),
	E(PostThreadMessageW),
	E(RegisterClassA),
	E(RegisterClassExA),
	E(RegisterClassExW),
	E(RegisterClassW),
	E(ReleaseCapture),
	E(RemovePropA),
	E(RemovePropW),
	E(ReplyMessage),
	E(ScreenToClient),
	E(WindowFromPoint),
	E(SendDlgItemMessageA),
	E(SendDlgItemMessageW),
	E(SendMessageA),
	E(SendMessageTimeoutA),
	E(SendMessageTimeoutW),
	E(SendMessageW),
	E(SendNotifyMessageA),
	E(SendNotifyMessageW),
	E(SetActiveWindow),
	E(SetCapture),
	E(SetClassLongA),
#if defined(__x86_64__)
	E(SetClassLongPtrA),
	E(SetClassLongPtrW),
#endif
	E(SetClassLongW),
	E(SetDlgItemInt),
	E(SetDlgItemTextA),
	E(SetDlgItemTextW),
	E(SetFocus),
	E(SetForegroundWindow),
	E(BringWindowToTop),
	E(SetParent),
	E(SetPropA),
	E(SetPropW),
	E(SetScrollInfo),
	E(SetScrollPos),
	E(SetScrollRange),
	E(SetTimer),
	E(SetWindowLongA),
	E(SetWindowLongW),
#if defined(__x86_64__)
	E(SetWindowLongPtrA),
	E(SetWindowLongPtrW),
#endif
	E(SetWindowPos),
	E(SetWindowTextA),
	E(SetWindowTextW),
	E(ShowScrollBar),
	E(ShowWindow),
	E(TranslateMessage),
	E(UnregisterClassA),
	E(UnregisterClassW),
	E(UpdateWindow),
	E(ValidateRect),
	E(WaitMessage),
	BUILTIN_END
};
