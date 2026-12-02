/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ws2_32.dll and wsock32.dll: Winsock over the host's sockets.
 *
 * Sockets are real: TCP, UDP and raw sockets over IPv4 and IPv6, blocking
 * or not, with select, WSAPoll and the synchronous scatter/gather calls.
 * Overlapped I/O, completion routines and WSAEventSelect/WSAAsyncSelect are
 * not there. Names, services and protocols are looked up by the host's
 * resolver, so libraries with a network stack (FFmpeg's protocols) can
 * reach what they are pointed at.
 * The two DLLs share their functions but not all ordinals (wsock32's 10
 * is inet_addr, ws2_32's ioctlsocket), and codecs import wsock32's by
 * ordinal, so each has its own table.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "win32/codepage.h"
#include "win32/handle.h"
#include "win32/internal.h"

typedef UINT_PTR SOCKET;
#define INVALID_SOCKET (~(SOCKET)0)
#define SOCKET_ERROR   (-1)

#define WSAEINTR            10004
#define WSAEBADF            10009
#define WSAEACCES           10013
#define WSAEFAULT           10014
#define WSAEINVAL           10022
#define WSAEMFILE           10024
#define WSAEWOULDBLOCK      10035
#define WSAEINPROGRESS      10036
#define WSAEALREADY         10037
#define WSAENOTSOCK         10038
#define WSAEDESTADDRREQ     10039
#define WSAEMSGSIZE         10040
#define WSAEPROTOTYPE       10041
#define WSAENOPROTOOPT      10042
#define WSAEPROTONOSUPPORT  10043
#define WSAESOCKTNOSUPPORT  10044
#define WSAEOPNOTSUPP       10045
#define WSAEPFNOSUPPORT     10046
#define WSAEAFNOSUPPORT     10047
#define WSAEADDRINUSE       10048
#define WSAEADDRNOTAVAIL    10049
#define WSAENETDOWN         10050
#define WSAENETUNREACH      10051
#define WSAENETRESET        10052
#define WSAECONNABORTED     10053
#define WSAECONNRESET       10054
#define WSAENOBUFS          10055
#define WSAEISCONN          10056
#define WSAENOTCONN         10057
#define WSAESHUTDOWN        10058
#define WSAETOOMANYREFS     10059
#define WSAETIMEDOUT        10060
#define WSAECONNREFUSED     10061
#define WSAELOOP            10062
#define WSAENAMETOOLONG     10063
#define WSAEHOSTDOWN        10064
#define WSAEHOSTUNREACH     10065
#define WSAVERNOTSUPPORTED  10092
#define WSANOTINITIALISED   10093
#define WSATYPE_NOT_FOUND   10109
#define WSAHOST_NOT_FOUND   11001

#define WIN_AF_INET   2
#define WIN_AF_INET6  23

typedef struct {
	WORD wVersion, wHighVersion;
	char szDescription[257];
	char szSystemStatus[129];
	unsigned short iMaxSockets, iMaxUdpDg;
	char *lpVendorInfo;
} WSADATA;

typedef struct {
	UINT fd_count;
	SOCKET fd_array[64];
} win_fd_set;

/* struct addrinfo, struct sockaddr_in and sockaddr_in6 as Windows lays them out. */
struct win_addrinfo {
	int ai_flags, ai_family, ai_socktype, ai_protocol;
	SIZE_T ai_addrlen;
	char *ai_canonname;
	void *ai_addr;
	struct win_addrinfo *ai_next;
};

struct win_sockaddr_in {
	short family;
	unsigned short port;
	BYTE addr[4];
	BYTE zero[8];
};

struct win_sockaddr_in6 {
	short family;
	unsigned short port;
	DWORD flowinfo;
	BYTE addr[16];
	DWORD scope_id;
};

static int started;	/* WSAStartup calls not yet matched by WSACleanup */

static int fail(int err)
{
	win_set_error(err);
	return SOCKET_ERROR;
}

WINFN(int) ws_WSAStartup(WORD version, WSADATA *data)
{
	if ((version & 0xff) == 0 || (version & 0xff) > 2)
		return WSAVERNOTSUPPORTED;
	if (!data)
		return WSAEINVAL;
	memset(data, 0, sizeof(*data));
	/* The version asked for, down to the highest there is: 2.2. */
	data->wVersion = (version & 0xff) == 2 && (version >> 8) > 2 ? 0x0202 : version;
	data->wHighVersion = 0x0202;
	strcpy(data->szDescription, "WinSock 2.0");
	strcpy(data->szSystemStatus, "Running");
	/* Winsock 2 leaves these 0; version 1 callers read them. */
	if ((data->wVersion & 0xff) < 2) {
		data->iMaxSockets = 32767;
		data->iMaxUdpDg = 65467;
	}
	__atomic_add_fetch(&started, 1, __ATOMIC_SEQ_CST);
	return 0;
}

WINFN(int) ws_WSACleanup(void)
{
	int n = __atomic_load_n(&started, __ATOMIC_SEQ_CST);

	do {
		if (!n)
			return fail(WSANOTINITIALISED);
	} while (!__atomic_compare_exchange_n(&started, &n, n - 1, 0,
					      __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
	return 0;
}

WINFN(int) ws_WSAGetLastError(void)
{
	return (int)win_get_error();
}

WINFN(void) ws_WSASetLastError(int err)
{
	win_set_error((DWORD)err);
}

/* Byte order: the host is little-endian, the network big. */
WINFN(unsigned short) ws_htons(unsigned short v) { return htons(v); }
WINFN(unsigned short) ws_ntohs(unsigned short v) { return ntohs(v); }
WINFN(DWORD) ws_ntohl(DWORD v) { return ntohl(v); }
WINFN(DWORD) ws_htonl(DWORD v) { return htonl(v); }

#define INADDR_NONE_WIN 0xffffffffu

/* A dotted IPv4 address, in network order; INADDR_NONE if it isn't one. */
WINFN(DWORD) ws_inet_addr(const char *s)
{
	struct in_addr a;

	if (!s || !inet_aton(s, &a))
		return INADDR_NONE_WIN;
	return a.s_addr;
}

/* Into a buffer of the thread's, as Windows gives it. */
WINFN(char *) ws_inet_ntoa(DWORD addr)
{
	static __thread char text[16];
	const BYTE *b = (const BYTE *)&addr;

	snprintf(text, sizeof(text), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
	return text;
}

/* Address text. */

static int host_family(int af)
{
	return af == WIN_AF_INET ? AF_INET : af == WIN_AF_INET6 ? AF_INET6 : -1;
}

WINFN(int) ws_inet_pton(int af, const char *src, void *dst)
{
	int family = host_family(af);

	if (family < 0) {
		win_set_error(WSAEAFNOSUPPORT);
		return -1;
	}
	if (!src || !dst) {
		win_set_error(WSAEINVAL);
		return -1;
	}
	return inet_pton(family, src, dst);
}

WINFN(const char *) ws_inet_ntop(int af, const void *src, char *dst, SIZE_T size)
{
	int family = host_family(af);

	if (family < 0) {
		win_set_error(WSAEAFNOSUPPORT);
		return NULL;
	}
	if (!src || !dst) {
		win_set_error(WSAEINVAL);
		return NULL;
	}
	if (!inet_ntop(family, src, dst, (socklen_t)size)) {
		win_set_error(WSAEINVAL);
		return NULL;
	}
	return dst;
}

/*
 * Sockets: each SOCKET is a kernel-object handle over a host socket. The
 * calls translate what differs between Winsock and the host: address
 * family numbers, option levels and names, message flags, error codes, the
 * fd_set and timeval layouts, and the few places where Windows reports a
 * condition differently (a refused non-blocking connect is an exception in
 * select, not a writable socket; a datagram too big for the buffer is
 * WSAEMSGSIZE). Blocking calls block in the host; closesocket shuts the
 * socket down first so that another thread blocked on it wakes.
 */

struct sock {
	struct kobject obj;
	int fd;
	int family, type;
	int nonblock;
	pthread_mutex_t lock;	/* over connecting and conn_err */
	int connecting;		/* a non-blocking connect is under way */
	int conn_err;		/* how it failed, once select has seen it */
	int shut_send;		/* shutdown(SD_SEND or SD_BOTH) was called */
};

static void sock_destroy(struct kobject *obj)
{
	struct sock *s = (struct sock *)obj;

	close(s->fd);
	pthread_mutex_destroy(&s->lock);
	free(s);
}

static int wsa_from_errno(int e)
{
	switch (e) {
	case EINTR: return WSAEINTR;
	case EBADF: return WSAEBADF;
	case EACCES: case EPERM: return WSAEACCES;
	case EFAULT: return WSAEFAULT;
	case EINVAL: return WSAEINVAL;
	case EMFILE: case ENFILE: return WSAEMFILE;
#if EWOULDBLOCK != EAGAIN
	case EWOULDBLOCK:
#endif
	case EAGAIN: return WSAEWOULDBLOCK;
	case EINPROGRESS: return WSAEINPROGRESS;
	case EALREADY: return WSAEALREADY;
	case ENOTSOCK: return WSAENOTSOCK;
	case EDESTADDRREQ: return WSAEDESTADDRREQ;
	case EMSGSIZE: return WSAEMSGSIZE;
	case EPROTOTYPE: return WSAEPROTOTYPE;
	case ENOPROTOOPT: return WSAENOPROTOOPT;
	case EPROTONOSUPPORT: return WSAEPROTONOSUPPORT;
	case ESOCKTNOSUPPORT: return WSAESOCKTNOSUPPORT;
	case EOPNOTSUPP: return WSAEOPNOTSUPP;
	case EPFNOSUPPORT: return WSAEPFNOSUPPORT;
	case EAFNOSUPPORT: return WSAEAFNOSUPPORT;
	case EADDRINUSE: return WSAEADDRINUSE;
	case EADDRNOTAVAIL: return WSAEADDRNOTAVAIL;
	case ENETDOWN: return WSAENETDOWN;
	case ENETUNREACH: return WSAENETUNREACH;
	case ENETRESET: return WSAENETRESET;
	case ECONNABORTED: return WSAECONNABORTED;
	case ECONNRESET: case EPIPE: return WSAECONNRESET;
	case ENOBUFS: case ENOMEM: return WSAENOBUFS;
	case EISCONN: return WSAEISCONN;
	case ENOTCONN: return WSAENOTCONN;
	case ESHUTDOWN: return WSAESHUTDOWN;
	case ETOOMANYREFS: return WSAETOOMANYREFS;
	case ETIMEDOUT: return WSAETIMEDOUT;
	case ECONNREFUSED: return WSAECONNREFUSED;
	case ELOOP: return WSAELOOP;
	case ENAMETOOLONG: return WSAENAMETOOLONG;
	case EHOSTDOWN: return WSAEHOSTDOWN;
	case EHOSTUNREACH: return WSAEHOSTUNREACH;
	default: return WSAEINVAL;
	}
}

/* The socket behind s with a reference held, or NULL with the error set. */
static struct sock *sock_get(SOCKET s)
{
	struct kobject *obj = NULL;

	if (!__atomic_load_n(&started, __ATOMIC_SEQ_CST)) {
		win_set_error(WSANOTINITIALISED);
		return NULL;
	}
	if (s && s != INVALID_SOCKET && (UINT_PTR)(DWORD)s == s)
		obj = handle_ref((HANDLE)s, KOBJ_SOCKET);
	if (!obj)
		win_set_error(WSAENOTSOCK);
	return (struct sock *)obj;
}

/* Drops s and fails with the WSA code for host error e. */
static int sock_fail(struct sock *s, int e)
{
	kobj_unref(&s->obj);
	return fail(wsa_from_errno(e));
}

static int sock_fail_wsa(struct sock *s, int err)
{
	kobj_unref(&s->obj);
	return fail(err);
}

static int sock_done(struct sock *s, int ret)
{
	kobj_unref(&s->obj);
	return ret;
}

/* A new SOCKET for host socket fd, closing fd if there is no handle for it. */
static SOCKET sock_new(int fd, int family, int type, int nonblock)
{
	struct sock *s = calloc(1, sizeof(*s));
	HANDLE h;

	if (!s) {
		close(fd);
		win_set_error(WSAENOBUFS);
		return INVALID_SOCKET;
	}
	pthread_mutex_init(&s->lock, NULL);
	kobj_init(&s->obj, KOBJ_SOCKET, sock_destroy);
	s->fd = fd;
	s->family = family;
	s->type = type;
	s->nonblock = nonblock;
	h = handle_new(&s->obj);
	if (!h) {
		win_set_error(WSAEMFILE);
		return INVALID_SOCKET;
	}
	return (SOCKET)h;
}

/* Windows' sockaddr_in/in6 into the host's: the layouts match, the family numbers don't. */
static int addr_in(const void *addr, int len, struct sockaddr_storage *ss,
		   socklen_t *sslen)
{
	unsigned short family;

	if (!addr || len < (int)sizeof(short))
		return WSAEFAULT;
	memcpy(&family, addr, sizeof(family));
	memset(ss, 0, sizeof(*ss));
	switch (family) {
	case WIN_AF_INET:
		if (len < (int)sizeof(struct win_sockaddr_in))
			return WSAEFAULT;
		memcpy(ss, addr, sizeof(struct sockaddr_in));
		ss->ss_family = AF_INET;
		*sslen = sizeof(struct sockaddr_in);
		return 0;
	case WIN_AF_INET6:
		/* The scope id came later; 24-byte addresses have none. */
		if (len < 24)
			return WSAEFAULT;
		memcpy(ss, addr, len < (int)sizeof(struct sockaddr_in6) ?
		       24 : sizeof(struct sockaddr_in6));
		ss->ss_family = AF_INET6;
		*sslen = sizeof(struct sockaddr_in6);
		return 0;
	case 0:		/* AF_UNSPEC: dissolves a datagram socket's association */
		*sslen = sizeof(struct sockaddr);
		return 0;
	default:
		return WSAEAFNOSUPPORT;
	}
}

/* The size a host address takes in Windows' layout; 0 if it has none. */
static int addr_size(int family)
{
	return family == AF_INET ? (int)sizeof(struct win_sockaddr_in) :
	       family == AF_INET6 ? (int)sizeof(struct win_sockaddr_in6) : 0;
}

/* The host's address into Windows' layout at addr (*len bytes there). */
static int addr_out(const struct sockaddr_storage *ss, void *addr, int *len)
{
	int size = addr_size(ss->ss_family);
	unsigned short family = ss->ss_family == AF_INET ? WIN_AF_INET : WIN_AF_INET6;

	if (!size)
		return WSAEAFNOSUPPORT;
	if (!addr || !len || *len < size)
		return WSAEFAULT;
	memcpy(addr, ss, size);
	memcpy(addr, &family, sizeof(family));
	*len = size;
	return 0;
}

/* Whether the socket has a local address (port 0 means not yet bound). */
static int sock_bound(struct sock *s)
{
	struct sockaddr_storage ss;
	socklen_t sl = sizeof(ss);

	if (getsockname(s->fd, (struct sockaddr *)&ss, &sl))
		return 0;
	if (ss.ss_family == AF_INET)
		return ((struct sockaddr_in *)&ss)->sin_port != 0;
	if (ss.ss_family == AF_INET6)
		return ((struct sockaddr_in6 *)&ss)->sin6_port != 0;
	return 1;
}

WINFN(SOCKET) ws_socket(int af, int type, int proto)
{
	int family = host_family(af), fd;

	if (!__atomic_load_n(&started, __ATOMIC_SEQ_CST)) {
		win_set_error(WSANOTINITIALISED);
		return INVALID_SOCKET;
	}
	if (family < 0) {
		win_set_error(WSAEAFNOSUPPORT);
		return INVALID_SOCKET;
	}
	if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_RAW) {
		win_set_error(WSAESOCKTNOSUPPORT);
		return INVALID_SOCKET;
	}
	fd = socket(family, type | SOCK_CLOEXEC, proto);
	if (fd < 0) {
		win_set_error(wsa_from_errno(errno));
		return INVALID_SOCKET;
	}
	/* IPv6 sockets take no IPv4 traffic on Windows unless asked to. */
	if (family == AF_INET6) {
		int on = 1;

		setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
	}
	return sock_new(fd, family, type, 0);
}

WINFN(SOCKET) ws_WSASocketA(int af, int type, int proto, void *info,
			    UINT group, DWORD flags)
{
	return ws_socket(af, type, proto);
}

WINFN(SOCKET) ws_WSASocketW(int af, int type, int proto, void *info,
			    UINT group, DWORD flags)
{
	return ws_socket(af, type, proto);
}

WINFN(int) ws_closesocket(SOCKET h)
{
	struct sock *s = sock_get(h);

	if (!s)
		return SOCKET_ERROR;
	/* Wake any thread blocked on it; closing the fd alone wouldn't. */
	shutdown(s->fd, SHUT_RDWR);
	kobj_unref(&s->obj);
	if (!handle_close((HANDLE)h))
		return fail(WSAENOTSOCK);
	return 0;
}

WINFN(int) ws_shutdown(SOCKET h, int how)
{
	struct sock *s = sock_get(h);

	if (!s)
		return SOCKET_ERROR;
	if (how < 0 || how > 2)
		return sock_fail_wsa(s, WSAEINVAL);
	if (shutdown(s->fd, how) < 0)
		return sock_fail(s, errno);
	if (how != 0)
		s->shut_send = 1;
	return sock_done(s, 0);
}

WINFN(int) ws_bind(SOCKET h, const void *addr, int len)
{
	struct sock *s = sock_get(h);
	struct sockaddr_storage ss;
	socklen_t sl;
	int err;

	if (!s)
		return SOCKET_ERROR;
	if ((err = addr_in(addr, len, &ss, &sl)))
		return sock_fail_wsa(s, err);
	if (bind(s->fd, (struct sockaddr *)&ss, sl) < 0)
		return sock_fail(s, errno);
	return sock_done(s, 0);
}

/* Starts (1) or ends (0) a connect, forgetting any earlier one's failure. */
static void sock_connect_state(struct sock *s, int connecting)
{
	pthread_mutex_lock(&s->lock);
	s->connecting = connecting;
	s->conn_err = 0;
	pthread_mutex_unlock(&s->lock);
}

/* Waits for a blocking connect that a signal interrupted to finish. */
static int connect_finish(int fd)
{
	struct pollfd p = { fd, POLLOUT, 0 };
	int err = 0;
	socklen_t el = sizeof(err);

	while (poll(&p, 1, -1) < 0)
		if (errno != EINTR)
			return errno;
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) < 0)
		return errno;
	return err;
}

WINFN(int) ws_connect(SOCKET h, const void *addr, int len)
{
	struct sock *s = sock_get(h);
	struct sockaddr_storage ss;
	socklen_t sl;
	int err;

	if (!s)
		return SOCKET_ERROR;
	if ((err = addr_in(addr, len, &ss, &sl)))
		return sock_fail_wsa(s, err);
	if (connect(s->fd, (struct sockaddr *)&ss, sl) == 0) {
		sock_connect_state(s, 0);
		return sock_done(s, 0);
	}
	err = errno;
	if (err == EINPROGRESS && s->nonblock) {
		/* Windows says "would block" where the host says "in progress". */
		sock_connect_state(s, 1);
		return sock_fail_wsa(s, WSAEWOULDBLOCK);
	}
	if (err == EINTR || err == EINPROGRESS) {
		err = connect_finish(s->fd);
		if (!err)
			return sock_done(s, 0);
	}
	return sock_fail(s, err);
}

WINFN(int) ws_listen(SOCKET h, int backlog)
{
	struct sock *s = sock_get(h);

	if (!s)
		return SOCKET_ERROR;
	if (s->type != SOCK_STREAM)
		return sock_fail_wsa(s, WSAEOPNOTSUPP);
	/* The host would bind an unbound socket; Windows refuses. */
	if (!sock_bound(s))
		return sock_fail_wsa(s, WSAEINVAL);
	if (listen(s->fd, backlog) < 0)
		return sock_fail(s, errno);
	return sock_done(s, 0);
}

WINFN(SOCKET) ws_accept(SOCKET h, void *addr, int *len)
{
	struct sock *s = sock_get(h);
	struct sockaddr_storage ss;
	socklen_t sl = sizeof(ss);
	SOCKET ns;
	int fd, err;

	if (!s)
		return INVALID_SOCKET;
	if (addr && (!len || *len < addr_size(s->family))) {
		sock_fail_wsa(s, WSAEFAULT);
		return INVALID_SOCKET;
	}
	/* The new socket takes the listener's blocking mode, as on Windows. */
	while ((fd = accept4(s->fd, (struct sockaddr *)&ss, &sl,
			     SOCK_CLOEXEC | (s->nonblock ? SOCK_NONBLOCK : 0))) < 0 &&
	       errno == EINTR && !s->nonblock)
		sl = sizeof(ss);
	if (fd < 0) {
		err = errno;
		sock_fail(s, err);
		return INVALID_SOCKET;
	}
	if (addr && addr_out(&ss, addr, len)) {
		close(fd);
		sock_fail_wsa(s, WSAEFAULT);
		return INVALID_SOCKET;
	}
	ns = sock_new(fd, s->family, s->type, s->nonblock);
	kobj_unref(&s->obj);
	return ns;
}

/* Windows' message flags into the host's; -1 for one there's no match for. */
static int msg_flags(int flags, int sending)
{
	int out = sending ? MSG_NOSIGNAL : 0;

	if (flags & ~0xf)
		return -1;
	if (flags & 1)
		out |= MSG_OOB;
	if (flags & 2)
		out |= MSG_PEEK;
	if (flags & 4)
		out |= MSG_DONTROUTE;
	if (flags & 8) {
		if (sending)
			return -1;
		out |= MSG_WAITALL;
	}
	return out;
}

/* A send that failed with e, as Windows reports it. */
static int send_error(struct sock *s, int e)
{
	if (e == EPIPE)
		return sock_fail_wsa(s, s->shut_send ? WSAESHUTDOWN : WSAECONNRESET);
	/* A blocking call that ran out its SO_SNDTIMEO/SO_RCVTIMEO timed out. */
	if (e == EAGAIN && !s->nonblock)
		return sock_fail_wsa(s, WSAETIMEDOUT);
	return sock_fail(s, e);
}

static int recv_error(struct sock *s, int e)
{
	if (e == EAGAIN && !s->nonblock)
		return sock_fail_wsa(s, WSAETIMEDOUT);
	return sock_fail(s, e);
}

/* A datagram socket must have an address to receive on (Windows refuses, the host waits). */
static int recv_unbound(struct sock *s)
{
	return s->type == SOCK_DGRAM && !sock_bound(s);
}

static int do_sendmsg(struct sock *s, struct msghdr *m, int flags)
{
	ssize_t r;

	while ((r = sendmsg(s->fd, m, flags)) < 0 && errno == EINTR && !s->nonblock)
		;
	return r < 0 ? -errno : (int)r;
}

/*
 * Receives into m. A datagram longer than the buffer fills it and fails
 * with WSAEMSGSIZE, as on Windows, where the host just truncates.
 */
static int do_recvmsg(struct sock *s, struct msghdr *m, int flags)
{
	ssize_t r;

	while ((r = recvmsg(s->fd, m, flags)) < 0 && errno == EINTR && !s->nonblock)
		;
	if (r < 0)
		return -errno;
	if (s->type != SOCK_STREAM && (m->msg_flags & MSG_TRUNC))
		return -EMSGSIZE;
	return (int)r;
}

static int sock_send(SOCKET h, const char *buf, int len, int flags,
		     const void *to, int tolen)
{
	struct sock *s = sock_get(h);
	struct sockaddr_storage ss;
	struct iovec iov = { (void *)buf, len > 0 ? (size_t)len : 0 };
	struct msghdr m = { 0 };
	int fl, r, err;

	if (!s)
		return SOCKET_ERROR;
	if (len < 0 || (!buf && len))
		return sock_fail_wsa(s, WSAEFAULT);
	if ((fl = msg_flags(flags, 1)) < 0)
		return sock_fail_wsa(s, WSAEOPNOTSUPP);
	if (to && s->type != SOCK_STREAM) {
		socklen_t sl;

		if ((err = addr_in(to, tolen, &ss, &sl)))
			return sock_fail_wsa(s, err);
		m.msg_name = &ss;
		m.msg_namelen = sl;
	}
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	r = do_sendmsg(s, &m, fl);
	if (r < 0)
		return send_error(s, -r);
	return sock_done(s, r);
}

static int sock_recv(SOCKET h, char *buf, int len, int flags, void *from,
		     int *fromlen)
{
	struct sock *s = sock_get(h);
	struct sockaddr_storage ss;
	struct iovec iov = { buf, len > 0 ? (size_t)len : 0 };
	struct msghdr m = { 0 };
	int fl, r;

	if (!s)
		return SOCKET_ERROR;
	if (len < 0 || (!buf && len))
		return sock_fail_wsa(s, WSAEFAULT);
	if ((fl = msg_flags(flags, 0)) < 0)
		return sock_fail_wsa(s, WSAEOPNOTSUPP);
	if (from && (!fromlen || *fromlen < addr_size(s->family)))
		return sock_fail_wsa(s, WSAEFAULT);
	m.msg_name = &ss;
	m.msg_namelen = sizeof(ss);
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	if (recv_unbound(s))
		return sock_fail_wsa(s, WSAEINVAL);
	r = do_recvmsg(s, &m, fl);
	if (r < 0)
		return recv_error(s, -r);
	/* Connected stream sockets have no sender to report. */
	if (from && m.msg_namelen && s->type != SOCK_STREAM)
		addr_out(&ss, from, fromlen);
	return sock_done(s, r);
}

WINFN(int) ws_send(SOCKET s, const char *buf, int len, int flags)
{
	return sock_send(s, buf, len, flags, NULL, 0);
}

WINFN(int) ws_sendto(SOCKET s, const char *buf, int len, int flags,
		     const void *to, int tolen)
{
	return sock_send(s, buf, len, flags, to, tolen);
}

WINFN(int) ws_recv(SOCKET s, char *buf, int len, int flags)
{
	return sock_recv(s, buf, len, flags, NULL, NULL);
}

WINFN(int) ws_recvfrom(SOCKET s, char *buf, int len, int flags, void *from,
		       int *fromlen)
{
	return sock_recv(s, buf, len, flags, from, fromlen);
}

/* The scatter/gather calls, done at once: there is no overlapped I/O. */
typedef struct {
	ULONG len;
	char *buf;
} WSABUF;

#define MAX_WSABUFS 64

/* bufs as host iovecs; -1 (WSAEFAULT or WSAEINVAL set) if they can't be. */
static int wsabufs(const WSABUF *bufs, DWORD n, struct iovec *iov)
{
	if (!bufs && n) {
		win_set_error(WSAEFAULT);
		return -1;
	}
	if (n > MAX_WSABUFS) {
		win_set_error(WSAEINVAL);
		return -1;
	}
	for (DWORD i = 0; i < n; i++) {
		iov[i].iov_base = bufs[i].buf;
		iov[i].iov_len = bufs[i].len;
	}
	return 0;
}

WINFN(int) ws_WSASendTo(SOCKET h, const WSABUF *bufs, DWORD n, DWORD *sent,
			DWORD flags, const void *to, int tolen, void *ov, void *cb)
{
	struct iovec iov[MAX_WSABUFS];
	struct sockaddr_storage ss;
	struct msghdr m = { 0 };
	struct sock *s;
	int fl, r, err;

	if (ov || cb)
		return fail(WSAEOPNOTSUPP);
	if (!(s = sock_get(h)))
		return SOCKET_ERROR;
	if (wsabufs(bufs, n, iov))
		return sock_fail_wsa(s, win_get_error());
	if ((fl = msg_flags((int)flags, 1)) < 0)
		return sock_fail_wsa(s, WSAEOPNOTSUPP);
	if (to && s->type != SOCK_STREAM) {
		socklen_t sl;

		if ((err = addr_in(to, tolen, &ss, &sl)))
			return sock_fail_wsa(s, err);
		m.msg_name = &ss;
		m.msg_namelen = sl;
	}
	m.msg_iov = iov;
	m.msg_iovlen = n;
	r = do_sendmsg(s, &m, fl);
	if (r < 0)
		return send_error(s, -r);
	if (sent)
		*sent = (DWORD)r;
	return sock_done(s, 0);
}

WINFN(int) ws_WSASend(SOCKET s, const WSABUF *bufs, DWORD n, DWORD *sent,
		      DWORD flags, void *ov, void *cb)
{
	return ws_WSASendTo(s, bufs, n, sent, flags, NULL, 0, ov, cb);
}

WINFN(int) ws_WSARecvFrom(SOCKET h, WSABUF *bufs, DWORD n, DWORD *got,
			  DWORD *flags, void *from, int *fromlen, void *ov,
			  void *cb)
{
	struct iovec iov[MAX_WSABUFS];
	struct sockaddr_storage ss;
	struct msghdr m = { 0 };
	struct sock *s;
	int fl, r;

	if (ov || cb)
		return fail(WSAEOPNOTSUPP);
	if (!(s = sock_get(h)))
		return SOCKET_ERROR;
	if (!flags)
		return sock_fail_wsa(s, WSAEFAULT);
	if (wsabufs(bufs, n, iov))
		return sock_fail_wsa(s, win_get_error());
	if ((fl = msg_flags((int)*flags, 0)) < 0)
		return sock_fail_wsa(s, WSAEOPNOTSUPP);
	if (from && (!fromlen || *fromlen < addr_size(s->family)))
		return sock_fail_wsa(s, WSAEFAULT);
	m.msg_name = &ss;
	m.msg_namelen = sizeof(ss);
	m.msg_iov = iov;
	m.msg_iovlen = n;
	if (recv_unbound(s))
		return sock_fail_wsa(s, WSAEINVAL);
	r = do_recvmsg(s, &m, fl);
	if (r < 0)
		return recv_error(s, -r);
	if (from && m.msg_namelen && s->type != SOCK_STREAM)
		addr_out(&ss, from, fromlen);
	if (got)
		*got = (DWORD)r;
	*flags = 0;
	return sock_done(s, 0);
}

WINFN(int) ws_WSARecv(SOCKET s, WSABUF *bufs, DWORD n, DWORD *got,
		      DWORD *flags, void *ov, void *cb)
{
	return ws_WSARecvFrom(s, bufs, n, got, flags, NULL, NULL, ov, cb);
}

/* Options. */

#define WIN_SOL_SOCKET    0xffff
#define WIN_IPPROTO_IP    0
#define WIN_IPPROTO_TCP   6
#define WIN_IPPROTO_IPV6  41

enum opt_kind {
	OPT_INT,	/* an int (a BOOL may be given as one byte) */
	OPT_BYTES,	/* passed through: same layout on both */
	OPT_LINGER,	/* struct linger of two u_shorts */
	OPT_DONTLINGER,	/* SO_DONTLINGER: the inverse of linger's on/off */
	OPT_EXCLUSIVE,	/* SO_EXCLUSIVEADDRUSE: the host's default */
	OPT_TIMEOUT,	/* a DWORD of milliseconds, a timeval in the host */
	OPT_BUFSIZE,	/* the host reports twice what was set */
	OPT_ERROR,	/* SO_ERROR, as a WSA code */
	OPT_MAXMSG,	/* SO_MAX_MSG_SIZE, which the host doesn't have */
	OPT_MREQ_SRC,	/* ip_mreq_source, whose last two fields swap */
};

static const struct sockopt {
	int wlevel, wname;
	int level, name;
	enum opt_kind kind;
} sockopts[] = {
	{ WIN_SOL_SOCKET, 0x0001, SOL_SOCKET, SO_DEBUG, OPT_INT },
	{ WIN_SOL_SOCKET, 0x0002, SOL_SOCKET, SO_ACCEPTCONN, OPT_INT },
	{ WIN_SOL_SOCKET, 0x0004, SOL_SOCKET, SO_REUSEADDR, OPT_INT },
	{ WIN_SOL_SOCKET, 0x0008, SOL_SOCKET, SO_KEEPALIVE, OPT_INT },
	{ WIN_SOL_SOCKET, 0x0010, SOL_SOCKET, SO_DONTROUTE, OPT_INT },
	{ WIN_SOL_SOCKET, 0x0020, SOL_SOCKET, SO_BROADCAST, OPT_INT },
	{ WIN_SOL_SOCKET, 0x0080, SOL_SOCKET, SO_LINGER, OPT_LINGER },
	{ WIN_SOL_SOCKET, 0x0100, SOL_SOCKET, SO_OOBINLINE, OPT_INT },
	{ WIN_SOL_SOCKET, ~0x0080, SOL_SOCKET, SO_LINGER, OPT_DONTLINGER },
	{ WIN_SOL_SOCKET, ~0x0004, SOL_SOCKET, SO_REUSEADDR, OPT_EXCLUSIVE },
	{ WIN_SOL_SOCKET, 0x1001, SOL_SOCKET, SO_SNDBUF, OPT_BUFSIZE },
	{ WIN_SOL_SOCKET, 0x1002, SOL_SOCKET, SO_RCVBUF, OPT_BUFSIZE },
	{ WIN_SOL_SOCKET, 0x1003, SOL_SOCKET, SO_SNDLOWAT, OPT_INT },
	{ WIN_SOL_SOCKET, 0x1004, SOL_SOCKET, SO_RCVLOWAT, OPT_INT },
	{ WIN_SOL_SOCKET, 0x1005, SOL_SOCKET, SO_SNDTIMEO, OPT_TIMEOUT },
	{ WIN_SOL_SOCKET, 0x1006, SOL_SOCKET, SO_RCVTIMEO, OPT_TIMEOUT },
	{ WIN_SOL_SOCKET, 0x1007, SOL_SOCKET, SO_ERROR, OPT_ERROR },
	{ WIN_SOL_SOCKET, 0x1008, SOL_SOCKET, SO_TYPE, OPT_INT },
	{ WIN_SOL_SOCKET, 0x2003, SOL_SOCKET, SO_TYPE, OPT_MAXMSG },
	{ WIN_IPPROTO_IP, 1, IPPROTO_IP, IP_OPTIONS, OPT_BYTES },
	{ WIN_IPPROTO_IP, 2, IPPROTO_IP, IP_HDRINCL, OPT_INT },
	{ WIN_IPPROTO_IP, 3, IPPROTO_IP, IP_TOS, OPT_INT },
	{ WIN_IPPROTO_IP, 4, IPPROTO_IP, IP_TTL, OPT_INT },
	{ WIN_IPPROTO_IP, 9, IPPROTO_IP, IP_MULTICAST_IF, OPT_BYTES },
	{ WIN_IPPROTO_IP, 10, IPPROTO_IP, IP_MULTICAST_TTL, OPT_INT },
	{ WIN_IPPROTO_IP, 11, IPPROTO_IP, IP_MULTICAST_LOOP, OPT_INT },
	{ WIN_IPPROTO_IP, 12, IPPROTO_IP, IP_ADD_MEMBERSHIP, OPT_BYTES },
	{ WIN_IPPROTO_IP, 13, IPPROTO_IP, IP_DROP_MEMBERSHIP, OPT_BYTES },
	{ WIN_IPPROTO_IP, 15, IPPROTO_IP, IP_ADD_SOURCE_MEMBERSHIP, OPT_MREQ_SRC },
	{ WIN_IPPROTO_IP, 16, IPPROTO_IP, IP_DROP_SOURCE_MEMBERSHIP, OPT_MREQ_SRC },
	{ WIN_IPPROTO_IP, 17, IPPROTO_IP, IP_BLOCK_SOURCE, OPT_MREQ_SRC },
	{ WIN_IPPROTO_IP, 18, IPPROTO_IP, IP_UNBLOCK_SOURCE, OPT_MREQ_SRC },
	{ WIN_IPPROTO_TCP, 1, IPPROTO_TCP, TCP_NODELAY, OPT_INT },
	{ WIN_IPPROTO_TCP, 3, IPPROTO_TCP, TCP_KEEPIDLE, OPT_INT },
	{ WIN_IPPROTO_TCP, 16, IPPROTO_TCP, TCP_KEEPCNT, OPT_INT },
	{ WIN_IPPROTO_TCP, 17, IPPROTO_TCP, TCP_KEEPINTVL, OPT_INT },
	{ WIN_IPPROTO_IPV6, 4, IPPROTO_IPV6, IPV6_UNICAST_HOPS, OPT_INT },
	{ WIN_IPPROTO_IPV6, 9, IPPROTO_IPV6, IPV6_MULTICAST_IF, OPT_INT },
	{ WIN_IPPROTO_IPV6, 10, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, OPT_INT },
	{ WIN_IPPROTO_IPV6, 11, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, OPT_INT },
	{ WIN_IPPROTO_IPV6, 12, IPPROTO_IPV6, IPV6_JOIN_GROUP, OPT_BYTES },
	{ WIN_IPPROTO_IPV6, 13, IPPROTO_IPV6, IPV6_LEAVE_GROUP, OPT_BYTES },
	{ WIN_IPPROTO_IPV6, 27, IPPROTO_IPV6, IPV6_V6ONLY, OPT_INT },
};

/* The option, or NULL with WSAEINVAL (unknown level) or WSAENOPROTOOPT set. */
static const struct sockopt *sockopt_find(int level, int name)
{
	int level_known = 0;

	for (size_t i = 0; i < sizeof(sockopts) / sizeof(sockopts[0]); i++) {
		if (sockopts[i].wlevel != level)
			continue;
		level_known = 1;
		if (sockopts[i].wname == name)
			return &sockopts[i];
	}
	win_set_error(level_known ? WSAENOPROTOOPT : WSAEINVAL);
	return NULL;
}

struct win_linger {
	unsigned short onoff, linger;
};

/* ip_mreq_source: Windows puts the source before the interface. */
struct win_mreq_source {
	BYTE group[4], source[4], iface[4];
};

WINFN(int) ws_setsockopt(SOCKET h, int level, int name, const char *val, int len)
{
	struct sock *s = sock_get(h);
	const struct sockopt *o;
	int v = 0, r;

	if (!s)
		return SOCKET_ERROR;
	if (!(o = sockopt_find(level, name)))
		return sock_fail_wsa(s, win_get_error());
	if (!val || len < 1)
		return sock_fail_wsa(s, WSAEFAULT);
	if (len >= (int)sizeof(int))
		memcpy(&v, val, sizeof(int));
	else
		v = (BYTE)val[0];

	switch (o->kind) {
	case OPT_INT:
	case OPT_BUFSIZE:
		r = setsockopt(s->fd, o->level, o->name, &v, sizeof(v));
		break;
	case OPT_BYTES:
		r = setsockopt(s->fd, o->level, o->name, val, (socklen_t)len);
		break;
	case OPT_LINGER:
	case OPT_DONTLINGER: {
		struct linger l = { 0, 0 };
		socklen_t ll = sizeof(l);

		if (o->kind == OPT_LINGER) {
			struct win_linger wl;

			if (len < (int)sizeof(wl))
				return sock_fail_wsa(s, WSAEFAULT);
			memcpy(&wl, val, sizeof(wl));
			l.l_onoff = wl.onoff != 0;
			l.l_linger = wl.linger;
		} else {
			getsockopt(s->fd, SOL_SOCKET, SO_LINGER, &l, &ll);
			l.l_onoff = !v;
		}
		r = setsockopt(s->fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
		break;
	}
	case OPT_EXCLUSIVE:
		/* Without SO_REUSEADDR the host's binding is already exclusive. */
		r = 0;
		if (v) {
			int off = 0;

			r = setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &off, sizeof(off));
		}
		break;
	case OPT_TIMEOUT: {
		struct timeval tv;

		if (len < (int)sizeof(DWORD))
			return sock_fail_wsa(s, WSAEFAULT);
		tv.tv_sec = (DWORD)v / 1000;
		tv.tv_usec = (DWORD)v % 1000 * 1000;
		r = setsockopt(s->fd, o->level, o->name, &tv, sizeof(tv));
		break;
	}
	case OPT_MREQ_SRC: {
		struct win_mreq_source w;
		struct ip_mreq_source m;

		if (len < (int)sizeof(w))
			return sock_fail_wsa(s, WSAEFAULT);
		memcpy(&w, val, sizeof(w));
		memcpy(&m.imr_multiaddr, w.group, 4);
		memcpy(&m.imr_sourceaddr, w.source, 4);
		memcpy(&m.imr_interface, w.iface, 4);
		r = setsockopt(s->fd, o->level, o->name, &m, sizeof(m));
		break;
	}
	default:	/* read-only */
		return sock_fail_wsa(s, WSAENOPROTOOPT);
	}
	if (r < 0)
		return sock_fail(s, errno);
	return sock_done(s, 0);
}

WINFN(int) ws_getsockopt(SOCKET h, int level, int name, char *val, int *len)
{
	struct sock *s = sock_get(h);
	const struct sockopt *o;
	socklen_t sl;
	int v = 0;

	if (!s)
		return SOCKET_ERROR;
	if (!(o = sockopt_find(level, name)))
		return sock_fail_wsa(s, win_get_error());
	if (!val || !len)
		return sock_fail_wsa(s, WSAEFAULT);

	switch (o->kind) {
	case OPT_BYTES:
		if (*len < 0)
			return sock_fail_wsa(s, WSAEFAULT);
		sl = (socklen_t)*len;
		if (getsockopt(s->fd, o->level, o->name, val, &sl) < 0)
			return sock_fail(s, errno);
		*len = (int)sl;
		return sock_done(s, 0);
	case OPT_LINGER: {
		struct linger l;
		struct win_linger wl;

		if (*len < (int)sizeof(wl))
			return sock_fail_wsa(s, WSAEFAULT);
		sl = sizeof(l);
		if (getsockopt(s->fd, SOL_SOCKET, SO_LINGER, &l, &sl) < 0)
			return sock_fail(s, errno);
		wl.onoff = l.l_onoff != 0;
		wl.linger = (unsigned short)l.l_linger;
		memcpy(val, &wl, sizeof(wl));
		*len = sizeof(wl);
		return sock_done(s, 0);
	}
	case OPT_MREQ_SRC:
		return sock_fail_wsa(s, WSAENOPROTOOPT);
	default:
		break;
	}

	if (*len < (int)sizeof(int))
		return sock_fail_wsa(s, WSAEFAULT);
	switch (o->kind) {
	case OPT_DONTLINGER: {
		struct linger l;

		sl = sizeof(l);
		if (getsockopt(s->fd, SOL_SOCKET, SO_LINGER, &l, &sl) < 0)
			return sock_fail(s, errno);
		v = !l.l_onoff;
		break;
	}
	case OPT_TIMEOUT: {
		struct timeval tv;

		sl = sizeof(tv);
		if (getsockopt(s->fd, o->level, o->name, &tv, &sl) < 0)
			return sock_fail(s, errno);
		v = (int)(tv.tv_sec * 1000 + tv.tv_usec / 1000);
		break;
	}
	case OPT_ERROR:
		/* A connect failure select already collected comes first. */
		/*
		 * The host read is under the lock too, so a select settling the
		 * connect can't take the error between the two; reading it here
		 * settles a connect still under way.
		 */
		pthread_mutex_lock(&s->lock);
		v = s->conn_err;
		s->conn_err = 0;
		if (!v) {
			sl = sizeof(v);
			if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &v, &sl) < 0) {
				int e = errno;

				pthread_mutex_unlock(&s->lock);
				return sock_fail(s, e);
			}
			if (v)
				s->connecting = 0;
		}
		pthread_mutex_unlock(&s->lock);
		v = v ? wsa_from_errno(v) : 0;
		break;
	case OPT_MAXMSG:
		if (s->type == SOCK_STREAM)
			return sock_fail_wsa(s, WSAENOPROTOOPT);
		v = s->family == AF_INET6 ? 65527 : 65507;
		break;
	default:
		sl = sizeof(v);
		if (getsockopt(s->fd, o->level, o->name, &v, &sl) < 0)
			return sock_fail(s, errno);
		if (sl < sizeof(v))		/* some IP options come as a byte */
			v &= (1 << (8 * sl)) - 1;
		if (o->kind == OPT_BUFSIZE)
			v /= 2;
		else if (o->kind == OPT_EXCLUSIVE)
			v = !v;
		break;
	}
	memcpy(val, &v, sizeof(v));
	*len = sizeof(v);
	return sock_done(s, 0);
}

/*
 * Winsock 1 numbered the IP options differently; wsock32 takes those and
 * means the same options.
 */
static int ws1_ip_option(int level, int name)
{
	static const BYTE v2[] = { 0, 1, 9, 10, 11, 12, 13, 4, 3, 14 };

	if (level != WIN_IPPROTO_IP || name < 2 || name > 9)
		return name;
	return v2[name];
}

WINFN(int) ws1_setsockopt(SOCKET s, int level, int name, const char *val, int len)
{
	return ws_setsockopt(s, level, ws1_ip_option(level, name), val, len);
}

WINFN(int) ws1_getsockopt(SOCKET s, int level, int name, char *val, int *len)
{
	return ws_getsockopt(s, level, ws1_ip_option(level, name), val, len);
}

#define WIN_FIONBIO     0x8004667e
#define WIN_FIONREAD    0x4004667f
#define WIN_SIOCATMARK  0x40047307

WINFN(int) ws_ioctlsocket(SOCKET h, LONG cmd, ULONG *arg)
{
	struct sock *s = sock_get(h);
	int v, fl;

	if (!s)
		return SOCKET_ERROR;
	if (!arg)
		return sock_fail_wsa(s, WSAEFAULT);
	switch ((DWORD)cmd) {
	case WIN_FIONBIO:
		fl = fcntl(s->fd, F_GETFL);
		if (fl < 0 || fcntl(s->fd, F_SETFL,
				    *arg ? fl | O_NONBLOCK : fl & ~O_NONBLOCK) < 0)
			return sock_fail(s, errno);
		s->nonblock = *arg != 0;
		return sock_done(s, 0);
	case WIN_FIONREAD:
		/* A listening socket has nothing to read, not an error. */
		if (ioctl(s->fd, FIONREAD, &v) < 0)
			v = 0;
		*arg = (ULONG)v;
		return sock_done(s, 0);
	case WIN_SIOCATMARK:
		/* TRUE when no urgent data waits, the host's answer inverted. */
		if (ioctl(s->fd, SIOCATMARK, &v) < 0)
			return sock_fail(s, errno);
		*arg = !v;
		return sock_done(s, 0);
	default:
		return sock_fail_wsa(s, WSAEINVAL);
	}
}

static int sock_name(SOCKET h, void *addr, int *len, int peer)
{
	struct sock *s = sock_get(h);
	struct sockaddr_storage ss;
	socklen_t sl = sizeof(ss);
	int err;

	if (!s)
		return SOCKET_ERROR;
	if (!addr || !len)
		return sock_fail_wsa(s, WSAEFAULT);
	if ((peer ? getpeername : getsockname)(s->fd, (struct sockaddr *)&ss, &sl) < 0)
		return sock_fail(s, errno);
	/* Windows has no name for a socket that isn't bound yet. */
	if (!peer && !sock_bound(s))
		return sock_fail_wsa(s, WSAEINVAL);
	if ((err = addr_out(&ss, addr, len)))
		return sock_fail_wsa(s, err);
	return sock_done(s, 0);
}

WINFN(int) ws_getpeername(SOCKET s, void *addr, int *len)
{
	return sock_name(s, addr, len, 1);
}

WINFN(int) ws_getsockname(SOCKET s, void *addr, int *len)
{
	return sock_name(s, addr, len, 0);
}

/* Winsock 1's blocking hooks: blocking calls block in the host instead. */
WINFN(int) ws_WSACancelBlockingCall(void) { return 0; }
WINFN(BOOL) ws_WSAIsBlocking(void) { return FALSE; }
WINFN(void *) ws_WSASetBlockingHook(void *hook) { (void)hook; return NULL; }
WINFN(int) ws_WSAUnhookBlockingHook(void) { return 0; }

/* struct timeval as Windows lays it out: two LONGs, on x64 as well. */
struct win_timeval {
	LONG sec, usec;
};

/* Milliseconds until deadline (-1: none), from a timeout on entry. */
static int remaining_ms(const struct timespec *deadline)
{
	struct timespec now;
	long long ms;

	if (!deadline)
		return -1;
	clock_gettime(CLOCK_MONOTONIC, &now);
	ms = (long long)(deadline->tv_sec - now.tv_sec) * 1000 +
	     (deadline->tv_nsec - now.tv_nsec + 999999) / 1000000;
	return ms < 0 ? 0 : ms > INT_MAX ? INT_MAX : (int)ms;
}

static void deadline_after(struct timespec *d, long long ms)
{
	clock_gettime(CLOCK_MONOTONIC, d);
	d->tv_sec += ms / 1000;
	d->tv_nsec += ms % 1000 * 1000000;
	if (d->tv_nsec >= 1000000000) {
		d->tv_sec++;
		d->tv_nsec -= 1000000000;
	}
}

/* poll() that keeps waiting out the time left when a signal interrupts it. */
static int poll_until(struct pollfd *p, size_t n, const struct timespec *deadline)
{
	int r;

	while ((r = poll(p, n, remaining_ms(deadline))) < 0 && errno == EINTR)
		;
	return r;
}

/* The connect state as one consistent reading. */
static void sock_conn_snapshot(struct sock *s, int *connecting, int *err)
{
	pthread_mutex_lock(&s->lock);
	*connecting = s->connecting;
	*err = s->conn_err;
	pthread_mutex_unlock(&s->lock);
}

struct select_entry {
	SOCKET h;
	struct sock *s;
	short want;		/* the events the sets asked for */
	int connected;		/* this wait saw its connect succeed */
};

/* Index of h in the table, adding it (with a reference) if new; -1 if not a socket. */
static int select_add(struct select_entry *t, struct pollfd *p, size_t *n,
		      SOCKET h, short events)
{
	size_t i;

	for (i = 0; i < *n && t[i].h != h; i++)
		;
	if (i == *n) {
		struct kobject *obj = NULL;

		if (h && h != INVALID_SOCKET && (UINT_PTR)(DWORD)h == h)
			obj = handle_ref((HANDLE)h, KOBJ_SOCKET);
		if (!obj)
			return -1;
		t[i].h = h;
		t[i].want = 0;
		t[i].connected = 0;
		t[i].s = (struct sock *)obj;
		p[i].fd = t[i].s->fd;
		p[i].events = 0;
		p[i].revents = 0;
		(*n)++;
	}
	p[i].events |= events;
	t[i].want |= events;
	return (int)i;
}

/*
 * Settles a connect select saw finish: whether it worked, keeping the error
 * (which reading SO_ERROR clears in the host) for getsockopt to report.
 * Only one thread settles it; every wait that saw it finish learns whether
 * the socket is now connected, so it keeps waiting for what it asked.
 */
static int select_connect(struct sock *s, struct pollfd *p)
{
	int err = 0, ok = 0;
	socklen_t el = sizeof(err);

	if (!(p->revents & (POLLOUT | POLLERR | POLLHUP)))
		return 0;
	pthread_mutex_lock(&s->lock);
	if (s->connecting) {
		if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &el) < 0)
			err = errno;
		s->connecting = 0;
		s->conn_err = err;
		ok = !err;
	} else {
		/*
		 * Another wait settled it first: connected unless it failed,
		 * which leaves the error pending or the socket in error.
		 */
		ok = !s->conn_err && !(p->revents & (POLLERR | POLLHUP));
	}
	pthread_mutex_unlock(&s->lock);
	return ok;
}

/*
 * Whether socket j is ready for set k (0 read, 1 write, 2 exception) after
 * the last poll.
 */
static int select_ready(int k, const struct select_entry *t,
			const struct pollfd *p, size_t j)
{
	short rv = p[j].revents;
	int connecting, err;

	sock_conn_snapshot(t[j].s, &connecting, &err);
	/*
	 * A failed connect is an exception and nothing else, until SO_ERROR
	 * has been read.
	 */
	if (err)
		return k == 2;
	if (k == 0)
		return (rv & (POLLIN | POLLHUP | POLLERR)) != 0;
	if (k == 1)
		return (rv & (POLLOUT | POLLERR)) != 0 && !connecting;
	return (rv & POLLPRI) != 0;
}

/* Counts the ready sockets in the sets; with keep, leaves only those in them. */
static int select_results(win_fd_set *const *sets, const struct select_entry *t,
			  const struct pollfd *p, int keep)
{
	int ready = 0;

	for (int k = 0; k < 3; k++) {
		UINT kept = 0;

		for (UINT i = 0; sets[k] && i < sets[k]->fd_count; i++) {
			SOCKET h = sets[k]->fd_array[i];
			size_t j;

			for (j = 0; t[j].h != h; j++)
				;
			if (!select_ready(k, t, p, j))
				continue;
			if (keep)
				sets[k]->fd_array[kept] = h;
			kept++;
		}
		if (sets[k] && keep)
			sets[k]->fd_count = kept;
		ready += kept;
	}
	return ready;
}

WINFN(int) ws_select(int nfds, win_fd_set *r, win_fd_set *w, win_fd_set *e,
		     const struct win_timeval *timeout)
{
	win_fd_set *sets[3] = { r, w, e };
	static const short wants[3] = { POLLIN, POLLOUT, POLLPRI };
	struct select_entry *t;
	struct pollfd *p;
	struct timespec deadline;
	size_t total = 0, n = 0;
	int ready = 0, ret;

	if (!__atomic_load_n(&started, __ATOMIC_SEQ_CST))
		return fail(WSANOTINITIALISED);
	if (timeout && (timeout->sec < 0 || timeout->usec < 0))
		return fail(WSAEINVAL);
	for (int k = 0; k < 3; k++)
		if (sets[k])
			total += sets[k]->fd_count;
	/* With nothing to wait on, Windows refuses rather than sleeping. */
	if (!total)
		return fail(WSAEINVAL);
	t = calloc(total, sizeof(*t));
	p = calloc(total, sizeof(*p));
	if (!t || !p) {
		free(t);
		free(p);
		return fail(WSAENOBUFS);
	}
	ret = 0;
	for (int k = 0; k < 3 && !ret; k++)
		for (UINT i = 0; sets[k] && i < sets[k]->fd_count; i++)
			if (select_add(t, p, &n, sets[k]->fd_array[i], wants[k]) < 0) {
				ret = fail(WSAENOTSOCK);
				break;
			}
	if (!ret) {
		/* A connect under way finishes as writable or as an exception. */
		for (size_t i = 0; i < n; i++) {
			int connecting, err;

			sock_conn_snapshot(t[i].s, &connecting, &err);
			if (connecting)
				p[i].events |= POLLOUT;
		}
		if (timeout) {
			long long ms = (long long)timeout->sec * 1000 +
				       (timeout->usec + 999) / 1000;

			deadline_after(&deadline, ms);
		}
		/*
		 * The host reports some conditions (a hang-up, a failed
		 * connect) whatever was asked, where Windows has nothing to
		 * report in the sets given; such a socket is left out of the
		 * rest of the wait, which runs to its timeout as on Windows.
		 * A connect that worked goes back to what the sets asked.
		 */
		for (;;) {
			if (poll_until(p, n, timeout ? &deadline : NULL) < 0) {
				ret = fail(wsa_from_errno(errno));
				break;
			}
			for (size_t i = 0; i < n; i++)
				t[i].connected = select_connect(t[i].s, &p[i]);
			ready = select_results(sets, t, p, 0);
			if (ready || (timeout && !remaining_ms(&deadline)))
				break;
			for (size_t i = 0; i < n; i++) {
				if (!p[i].revents)
					continue;
				if (t[i].connected)
					p[i].events = t[i].want;
				else
					p[i].fd = -1;
			}
		}
	}
	if (!ret)
		ret = select_results(sets, t, p, 1);
	for (size_t i = 0; i < n; i++)
		kobj_unref(&t[i].s->obj);
	free(t);
	free(p);
	return ret;
}

WINFN(int) ws___WSAFDIsSet(SOCKET s, win_fd_set *set)
{
	if (set)
		for (UINT i = 0; i < set->fd_count; i++)
			if (set->fd_array[i] == s)
				return 1;
	return 0;
}

/* WSAPoll: poll() with Windows' event bits. */
typedef struct {
	SOCKET fd;
	short events, revents;
} WSAPOLLFD;

#define WIN_POLLERR     0x0001
#define WIN_POLLHUP     0x0002
#define WIN_POLLNVAL    0x0004
#define WIN_POLLWRNORM  0x0010
#define WIN_POLLWRBAND  0x0020
#define WIN_POLLRDNORM  0x0100
#define WIN_POLLRDBAND  0x0200
#define WIN_POLLPRI     0x0400

/*
 * Requested events into the host's. Urgent TCP data is POLLPRI to the host
 * and POLLRDBAND to Winsock, which doesn't report POLLPRI.
 */
static short poll_events_in(short w)
{
	short h = 0;

	if (w & WIN_POLLRDNORM) h |= POLLIN;
	if (w & (WIN_POLLRDBAND | WIN_POLLPRI)) h |= POLLPRI;
	if (w & WIN_POLLWRNORM) h |= POLLOUT;
	if (w & WIN_POLLWRBAND) h |= POLLWRBAND;
	return h;
}

static short poll_events_out(short h)
{
	short w = 0;

	if (h & POLLIN) w |= WIN_POLLRDNORM;
	if (h & POLLPRI) w |= WIN_POLLRDBAND;
	if (h & POLLOUT) w |= WIN_POLLWRNORM;
	if (h & POLLWRBAND) w |= WIN_POLLWRBAND;
	if (h & POLLERR) w |= WIN_POLLERR;
	if (h & POLLHUP) w |= WIN_POLLHUP;
	if (h & POLLNVAL) w |= WIN_POLLNVAL;
	return w;
}

WINFN(int) ws_WSAPoll(WSAPOLLFD *fds, ULONG n, int timeout)
{
	struct sock **socks;
	struct pollfd *p;
	struct timespec deadline;
	int ret = 0, invalid = 0, valid = 0;

	if (!__atomic_load_n(&started, __ATOMIC_SEQ_CST))
		return fail(WSANOTINITIALISED);
	if (!fds || !n)
		return fail(WSAEINVAL);
	socks = calloc(n, sizeof(*socks));
	p = calloc(n, sizeof(*p));
	if (!socks || !p) {
		free(socks);
		free(p);
		return fail(WSAENOBUFS);
	}
	for (ULONG i = 0; i < n; i++) {
		struct kobject *obj = NULL;

		fds[i].revents = 0;
		if (fds[i].fd && fds[i].fd != INVALID_SOCKET && (UINT_PTR)(DWORD)fds[i].fd == fds[i].fd)
			obj = handle_ref((HANDLE)fds[i].fd, KOBJ_SOCKET);
		socks[i] = (struct sock *)obj;
		/* What isn't a socket is reported as such, as poll does. */
		p[i].fd = obj ? socks[i]->fd : -1;
		p[i].events = poll_events_in(fds[i].events);
		if (!obj) {
			fds[i].revents = WIN_POLLNVAL;
			invalid = 1;
		} else
			valid = 1;
	}
	/* With no socket at all, the array is refused. */
	if (!valid) {
		ret = fail(WSAEINVAL);
		goto out;
	}
	/* Otherwise an entry that isn't a socket is ready at once, as poll has it. */
	if (invalid)
		timeout = 0;
	if (timeout >= 0)
		deadline_after(&deadline, timeout);
	if (poll_until(p, n, timeout >= 0 ? &deadline : NULL) < 0)
		ret = fail(wsa_from_errno(errno));
	else
		for (ULONG i = 0; i < n; i++) {
			if (socks[i])
				fds[i].revents = poll_events_out(p[i].revents);
			if (fds[i].revents)
				ret++;
		}
out:
	for (ULONG i = 0; i < n; i++)
		if (socks[i])
			kobj_unref(&socks[i]->obj);
	free(socks);
	free(p);
	return ret;
}

/*
 * Names go to the host's resolver (its hosts file, DNS, services and
 * protocols databases), with the results laid out as Windows lays them out
 * and the errors in Winsock's numbering. The machine's own name, which
 * gethostname gives as GetComputerName does, stands for the host's, and
 * resolves to loopback where the host can't resolve its own.
 */

#define WSATRY_AGAIN         11002
#define WSANO_RECOVERY       11003
#define WSANO_DATA           11004
#define WSA_NOT_ENOUGH_MEMORY 8

static const char machine_name[] = "seance";

WINFN(int) ws_gethostname(char *name, int len)
{
	if (!name || len < (int)sizeof(machine_name))
		return fail(WSAEFAULT);
	memcpy(name, machine_name, sizeof(machine_name));
	return 0;
}

/* The name to ask the host about: its own for the machine's. */
static const char *host_name_for(const char *name, char *buf, size_t size)
{
	if (name && !strcasecmp(name, machine_name) && !gethostname(buf, size)) {
		buf[size - 1] = 0;
		return buf;
	}
	return name;
}

static int wsa_from_eai(int e)
{
	switch (e) {
	case 0: return 0;
	case EAI_AGAIN: return WSATRY_AGAIN;
	case EAI_BADFLAGS: return WSAEINVAL;
	case EAI_FAIL: return WSANO_RECOVERY;
	case EAI_FAMILY: return WSAEAFNOSUPPORT;
	case EAI_MEMORY: return WSA_NOT_ENOUGH_MEMORY;
	case EAI_NONAME: return WSAHOST_NOT_FOUND;
	case EAI_SERVICE: return WSATYPE_NOT_FOUND;
	case EAI_SOCKTYPE: return WSAESOCKTNOSUPPORT;
	case EAI_OVERFLOW: return WSAEFAULT;
#ifdef EAI_NODATA
	case EAI_NODATA: return WSANO_DATA;
#endif
#ifdef EAI_ADDRFAMILY
	case EAI_ADDRFAMILY: return WSANO_DATA;
#endif
	case EAI_SYSTEM: return wsa_from_errno(errno);
	default: return WSANO_RECOVERY;
	}
}

/* h_errno from the host's *_r lookups. */
static int wsa_from_herr(int e)
{
	switch (e) {
	case HOST_NOT_FOUND: return WSAHOST_NOT_FOUND;
	case TRY_AGAIN: return WSATRY_AGAIN;
	case NO_RECOVERY: return WSANO_RECOVERY;
	default: return WSANO_DATA;
	}
}

/* Windows' AI_ and NI_ flags into the host's. */
static int ai_flags_in(int f)
{
	int out = 0;

	if (f & 0x1) out |= AI_PASSIVE;
	if (f & 0x2) out |= AI_CANONNAME;
	if (f & 0x4) out |= AI_NUMERICHOST;
	if (f & 0x8) out |= AI_NUMERICSERV;
	if (f & 0x100) out |= AI_ALL;
	if (f & 0x400) out |= AI_ADDRCONFIG;
	if (f & 0x800) out |= AI_V4MAPPED;
	return out;
}

static int ni_flags_in(int f)
{
	int out = 0;

	if (f & 0x01) out |= NI_NOFQDN;
	if (f & 0x02) out |= NI_NUMERICHOST;
	if (f & 0x04) out |= NI_NAMEREQD;
	if (f & 0x08) out |= NI_NUMERICSERV;
	if (f & 0x10) out |= NI_DGRAM;
	return out;
}

/* Whether list already has an entry for this address. */
static int ai_has_addr(const struct win_addrinfo *list, const void *addr, size_t len)
{
	for (; list; list = list->ai_next)
		if (list->ai_addrlen == len && !memcmp(list->ai_addr, addr, len))
			return 1;
	return 0;
}

WINFN(void) ws_freeaddrinfo(struct win_addrinfo *ai);

/*
 * getaddrinfo into Windows' layout. Asked for no particular socket type,
 * Windows gives each address once with type and protocol 0, where the
 * host repeats it per type; so each address is kept once then.
 */
static int resolve(const char *node, const char *service,
		   const struct win_addrinfo *hints, struct win_addrinfo **res)
{
	struct addrinfo h, *found = NULL;
	struct win_addrinfo *head = NULL, **tail = &head;
	char own[256];
	int any_type, err, family = hints ? hints->ai_family : 0;

	if (res)
		*res = NULL;
	if (!res)
		return WSAEINVAL;
	if (!node && !service)
		return WSAHOST_NOT_FOUND;
	memset(&h, 0, sizeof(h));
	if (family && host_family(family) < 0)
		return WSAEAFNOSUPPORT;
	h.ai_family = family ? host_family(family) : AF_UNSPEC;
	h.ai_socktype = hints ? hints->ai_socktype : 0;
	h.ai_protocol = hints ? hints->ai_protocol : 0;
	h.ai_flags = hints ? ai_flags_in(hints->ai_flags) : 0;
	any_type = !h.ai_socktype && !h.ai_protocol;

	if (node && !strcasecmp(node, machine_name) && !(h.ai_flags & AI_NUMERICHOST)) {
		/* The machine's own name always resolves on Windows. */
		err = getaddrinfo(host_name_for(node, own, sizeof(own)), service, &h, &found);
		if (err == EAI_NONAME || err == EAI_AGAIN || err == EAI_FAIL)
			err = getaddrinfo("localhost", service, &h, &found);
	} else
		err = getaddrinfo(node, service, &h, &found);
	if (err)
		return wsa_from_eai(err);

	for (struct addrinfo *a = found; a; a = a->ai_next) {
		struct sockaddr_storage ss;
		struct win_addrinfo *w;
		int len = addr_size(a->ai_family);

		if (!len || a->ai_addrlen > sizeof(ss))
			continue;
		memset(&ss, 0, sizeof(ss));
		memcpy(&ss, a->ai_addr, a->ai_addrlen);
		w = calloc(1, sizeof(*w));
		if (!w || !(w->ai_addr = malloc(len)) || addr_out(&ss, w->ai_addr, &len)) {
			if (w)
				free(w->ai_addr);
			free(w);
			ws_freeaddrinfo(head);
			freeaddrinfo(found);
			return WSA_NOT_ENOUGH_MEMORY;
		}
		w->ai_addrlen = (SIZE_T)len;
		if (any_type && ai_has_addr(head, w->ai_addr, w->ai_addrlen)) {
			free(w->ai_addr);
			free(w);
			continue;
		}
		w->ai_family = a->ai_family == AF_INET ? WIN_AF_INET : WIN_AF_INET6;
		w->ai_socktype = any_type ? 0 : a->ai_socktype;
		w->ai_protocol = any_type ? 0 : a->ai_protocol;
		if (a->ai_canonname && !head && !(w->ai_canonname = strdup(a->ai_canonname))) {
			free(w->ai_addr);
			free(w);
			freeaddrinfo(found);	/* head is still empty */
			return WSA_NOT_ENOUGH_MEMORY;
		}
		*tail = w;
		tail = &w->ai_next;
	}
	freeaddrinfo(found);
	if (!head)
		return WSANO_DATA;
	*res = head;
	return 0;
}

WINFN(int) ws_getaddrinfo(const char *node, const char *service,
			  const struct win_addrinfo *hints, struct win_addrinfo **res)
{
	int err = resolve(node, service, hints, res);

	if (err)
		win_set_error(err);
	return err;
}

/* addrinfoW: the same, with the canonical name in UTF-16. */
WINFN(int) ws_GetAddrInfoW(const WCHAR *node, const WCHAR *service,
			   const struct win_addrinfo *hints, struct win_addrinfo **res)
{
	char *n = utf16_to_utf8_dup(node), *s = utf16_to_utf8_dup(service);
	int err;

	if ((node && !n) || (service && !s))
		err = WSA_NOT_ENOUGH_MEMORY;
	else
		err = resolve(n, s, hints, res);
	free(n);
	free(s);
	for (struct win_addrinfo *a = err ? NULL : *res; a; a = a->ai_next) {
		WCHAR *w;

		if (!a->ai_canonname)
			continue;
		w = utf8_to_utf16_dup(a->ai_canonname);
		free(a->ai_canonname);
		a->ai_canonname = (char *)w;
		if (!w) {
			ws_freeaddrinfo(*res);
			*res = NULL;
			err = WSA_NOT_ENOUGH_MEMORY;
			break;
		}
	}
	if (err)
		win_set_error(err);
	return err;
}

WINFN(void) ws_freeaddrinfo(struct win_addrinfo *ai)
{
	while (ai) {
		struct win_addrinfo *next = ai->ai_next;

		free(ai->ai_addr);
		free(ai->ai_canonname);
		free(ai);
		ai = next;
	}
}

WINFN(void) ws_FreeAddrInfoW(struct win_addrinfo *ai)
{
	ws_freeaddrinfo(ai);
}

static int name_info(const void *sa, int salen, char *host, DWORD hostlen,
		     char *serv, DWORD servlen, int flags)
{
	struct sockaddr_storage ss;
	socklen_t sl;
	int err;

	if (!sa)
		return WSAEFAULT;
	if ((err = addr_in(sa, salen, &ss, &sl)))
		return err;
	if (ss.ss_family != AF_INET && ss.ss_family != AF_INET6)
		return WSAEAFNOSUPPORT;
	err = getnameinfo((struct sockaddr *)&ss, sl, host && hostlen ? host : NULL,
			  host ? hostlen : 0, serv && servlen ? serv : NULL,
			  serv ? servlen : 0, ni_flags_in(flags));
	return wsa_from_eai(err);
}

WINFN(int) ws_getnameinfo(const void *sa, int salen, char *host, DWORD hostlen,
			  char *serv, DWORD servlen, int flags)
{
	int err = name_info(sa, salen, host, hostlen, serv, servlen, flags);

	if (err)
		win_set_error(err);
	return err;
}

/* Copies UTF-8 text into a UTF-16 buffer of len WCHARs; WSAEFAULT if it won't fit. */
static int to_wide(const char *s, WCHAR *dst, DWORD len)
{
	if (!dst || !len)
		return 0;
	return cp_to_utf16(CP_UTF8, s, -1, dst, (int)len, 0) < 0 ? WSAEFAULT : 0;
}

WINFN(int) ws_GetNameInfoW(const void *sa, int salen, WCHAR *host, DWORD hostlen,
			   WCHAR *serv, DWORD servlen, int flags)
{
	char h[1025], s[32];
	int err = name_info(sa, salen, host && hostlen ? h : NULL, sizeof(h),
			    serv && servlen ? s : NULL, sizeof(s), flags);

	if (!err && host && hostlen)
		err = to_wide(h, host, hostlen);
	if (!err && serv && servlen)
		err = to_wide(s, serv, servlen);
	if (err)
		win_set_error(err);
	return err;
}

/*
 * The databases' entries, as Windows lays them out, one of each kind per
 * thread as Windows keeps them. They are built in one block each.
 */
struct win_hostent {
	char *h_name;
	char **h_aliases;
	short h_addrtype, h_length;
	char **h_addr_list;
};

struct win_servent {
	char *s_name;
	char **s_aliases;
#ifdef __x86_64__
	char *s_proto;
	short s_port;
#else
	short s_port;
	char *s_proto;
#endif
};

struct win_protoent {
	char *p_name;
	char **p_aliases;
	short p_proto;
};

enum { DB_HOST, DB_SERV, DB_PROTO, DB_KINDS };

/* Each thread's entries, freed when the thread ends. */
static pthread_key_t db_key;
static pthread_once_t db_once = PTHREAD_ONCE_INIT;

static void db_free(void *entries)
{
	void **e = entries;

	for (int k = 0; k < DB_KINDS; k++)
		free(e[k]);
	free(e);
}

static void db_key_make(void)
{
	pthread_key_create(&db_key, db_free);
}

/* A block for this thread's entry of a kind, replacing the last one. */
static void *db_block(int kind, size_t size)
{
	void **e, *p;

	pthread_once(&db_once, db_key_make);
	e = pthread_getspecific(db_key);
	if (!e) {
		e = calloc(DB_KINDS, sizeof(*e));
		if (!e || pthread_setspecific(db_key, e)) {
			free(e);
			win_set_error(WSA_NOT_ENOUGH_MEMORY);
			return NULL;
		}
	}
	p = calloc(1, size);
	if (!p) {
		win_set_error(WSA_NOT_ENOUGH_MEMORY);
		return NULL;
	}
	free(e[kind]);
	e[kind] = p;
	return p;
}

/* Bytes a NULL-ended list of n strings takes: pointers and text. */
static size_t list_bytes(char **list, size_t *n)
{
	size_t bytes = 0;

	*n = 0;
	for (; list && list[*n]; (*n)++)
		bytes += strlen(list[*n]) + 1;
	return (*n + 1) * sizeof(char *) + bytes;
}

/* Lays out a copy of list at *cur (pointers first), moving *cur past it. */
static char **list_copy(char **list, size_t n, char **cur)
{
	char **out = (char **)*cur;
	char *text = *cur + (n + 1) * sizeof(char *);

	for (size_t i = 0; i < n; i++) {
		size_t len = strlen(list[i]) + 1;

		out[i] = memcpy(text, list[i], len);
		text += len;
	}
	out[n] = NULL;
	*cur = text;
	return out;
}

#define DB_ALIGN(cur) ((char *)(((UINT_PTR)(cur) + 7) & ~(UINT_PTR)7))

static struct win_hostent *hostent_out(const struct hostent *h)
{
	size_t naliases, naddrs = 0, size;
	struct win_hostent *w;
	char *cur;

	while (h->h_addr_list[naddrs])
		naddrs++;
	size = sizeof(*w) + 8 + list_bytes(h->h_aliases, &naliases) + 8 +
	       (naddrs + 1) * sizeof(char *) + naddrs * h->h_length +
	       strlen(h->h_name) + 1;
	if (!(w = db_block(DB_HOST, size)))
		return NULL;
	cur = DB_ALIGN((char *)(w + 1));
	w->h_aliases = list_copy(h->h_aliases, naliases, &cur);
	cur = DB_ALIGN(cur);
	w->h_addr_list = (char **)cur;
	cur += (naddrs + 1) * sizeof(char *);
	for (size_t i = 0; i < naddrs; i++) {
		w->h_addr_list[i] = memcpy(cur, h->h_addr_list[i], h->h_length);
		cur += h->h_length;
	}
	w->h_addr_list[naddrs] = NULL;
	w->h_name = strcpy(cur, h->h_name);
	w->h_addrtype = h->h_addrtype == AF_INET6 ? WIN_AF_INET6 : WIN_AF_INET;
	w->h_length = (short)h->h_length;
	return w;
}

/*
 * Runs a host *_r lookup with a buffer that grows while it is too small.
 * lookup returns 0 with *found set, or an errno; *herr gets h_errno.
 */
#define DB_LOOKUP(call, found, err_out)                                       \
	do {                                                                  \
		size_t blen_ = 1024;                                          \
		for (;;) {                                                    \
			char *buf_ = realloc(dbbuf, blen_);                   \
			if (!buf_) {                                          \
				(err_out) = ENOMEM;                           \
				break;                                        \
			}                                                     \
			dbbuf = buf_;                                         \
			(err_out) = (call);                                   \
			if ((err_out) != ERANGE || blen_ >= (1u << 20))       \
				break;                                        \
			blen_ *= 2;                                           \
		}                                                             \
		(void)(found);                                                \
	} while (0)

WINFN(struct win_hostent *) ws_gethostbyname(const char *name)
{
	struct hostent he, *found = NULL;
	struct win_hostent *w = NULL;
	char own[256], *dbbuf = NULL;
	int err = 0, herr = HOST_NOT_FOUND, own_name;

	if (!name) {
		win_set_error(WSAEFAULT);
		return NULL;
	}
	own_name = !strcasecmp(name, machine_name);
	name = host_name_for(name, own, sizeof(own));
	DB_LOOKUP(gethostbyname_r(name, &he, dbbuf, blen_, &found, &herr), found, err);
	if (!found && own_name)
		DB_LOOKUP(gethostbyname_r("localhost", &he, dbbuf, blen_, &found, &herr),
			  found, err);
	if (found)
		w = hostent_out(found);
	else
		win_set_error(err == ENOMEM ? WSA_NOT_ENOUGH_MEMORY : wsa_from_herr(herr));
	free(dbbuf);
	return w;
}

WINFN(struct win_hostent *) ws_gethostbyaddr(const char *addr, int len, int type)
{
	struct hostent he, *found = NULL;
	struct win_hostent *w = NULL;
	char *dbbuf = NULL;
	int err = 0, herr = HOST_NOT_FOUND, family = host_family(type);

	if (family < 0) {
		win_set_error(WSAEAFNOSUPPORT);
		return NULL;
	}
	if (!addr || len < (family == AF_INET ? 4 : 16)) {
		win_set_error(WSAEFAULT);
		return NULL;
	}
	DB_LOOKUP(gethostbyaddr_r(addr, family == AF_INET ? 4 : 16, family, &he,
				  dbbuf, blen_, &found, &herr), found, err);
	if (found)
		w = hostent_out(found);
	else
		win_set_error(err == ENOMEM ? WSA_NOT_ENOUGH_MEMORY : wsa_from_herr(herr));
	free(dbbuf);
	return w;
}

static struct win_servent *servent_out(const struct servent *s)
{
	size_t naliases, size;
	struct win_servent *w;
	char *cur;

	size = sizeof(*w) + 8 + list_bytes(s->s_aliases, &naliases) +
	       strlen(s->s_name) + strlen(s->s_proto) + 2;
	if (!(w = db_block(DB_SERV, size)))
		return NULL;
	cur = DB_ALIGN((char *)(w + 1));
	w->s_aliases = list_copy(s->s_aliases, naliases, &cur);
	w->s_name = strcpy(cur, s->s_name);
	cur += strlen(s->s_name) + 1;
	w->s_proto = strcpy(cur, s->s_proto);
	w->s_port = (short)s->s_port;	/* network order on both */
	return w;
}

static struct win_servent *serv_done(struct servent *found, int err, char *dbbuf)
{
	struct win_servent *w = NULL;

	if (found)
		w = servent_out(found);
	else
		win_set_error(err == ENOMEM ? WSA_NOT_ENOUGH_MEMORY : WSANO_DATA);
	free(dbbuf);
	return w;
}

WINFN(struct win_servent *) ws_getservbyname(const char *name, const char *proto)
{
	struct servent se, *found = NULL;
	char *dbbuf = NULL;
	int err = 0;

	if (!name) {
		win_set_error(WSAEFAULT);
		return NULL;
	}
	DB_LOOKUP(getservbyname_r(name, proto, &se, dbbuf, blen_, &found), found, err);
	return serv_done(found, err, dbbuf);
}

WINFN(struct win_servent *) ws_getservbyport(int port, const char *proto)
{
	struct servent se, *found = NULL;
	char *dbbuf = NULL;
	int err = 0;

	DB_LOOKUP(getservbyport_r(port, proto, &se, dbbuf, blen_, &found), found, err);
	return serv_done(found, err, dbbuf);
}

static struct win_protoent *proto_done(struct protoent *found, int err, char *dbbuf)
{
	struct win_protoent *w = NULL;
	size_t naliases, size;
	char *cur;

	if (!found) {
		win_set_error(err == ENOMEM ? WSA_NOT_ENOUGH_MEMORY : WSANO_DATA);
		free(dbbuf);
		return NULL;
	}
	size = sizeof(*w) + 8 + list_bytes(found->p_aliases, &naliases) +
	       strlen(found->p_name) + 1;
	if ((w = db_block(DB_PROTO, size))) {
		cur = DB_ALIGN((char *)(w + 1));
		w->p_aliases = list_copy(found->p_aliases, naliases, &cur);
		w->p_name = strcpy(cur, found->p_name);
		w->p_proto = (short)found->p_proto;
	}
	free(dbbuf);
	return w;
}

WINFN(struct win_protoent *) ws_getprotobyname(const char *name)
{
	struct protoent pe, *found = NULL;
	char *dbbuf = NULL;
	int err = 0;

	if (!name) {
		win_set_error(WSAEFAULT);
		return NULL;
	}
	DB_LOOKUP(getprotobyname_r(name, &pe, dbbuf, blen_, &found), found, err);
	return proto_done(found, err, dbbuf);
}

WINFN(struct win_protoent *) ws_getprotobynumber(int n)
{
	struct protoent pe, *found = NULL;
	char *dbbuf = NULL;
	int err = 0;

	DB_LOOKUP(getprotobynumber_r(n, &pe, dbbuf, blen_, &found), found, err);
	return proto_done(found, err, dbbuf);
}

#define E(name) { #name, 0, (void *)ws_##name }
#define O(name, n) { #name, n, (void *)ws_##name }

/* ws2_32's ordinals, as Windows numbers them. */
static const struct builtin_export exports[] = {
	O(accept, 1),
	O(bind, 2),
	O(closesocket, 3),
	O(connect, 4),
	O(getpeername, 5),
	O(getsockname, 6),
	O(getsockopt, 7),
	O(htonl, 8),
	O(htons, 9),
	O(ioctlsocket, 10),
	O(inet_addr, 11),
	O(inet_ntoa, 12),
	O(listen, 13),
	O(ntohl, 14),
	O(ntohs, 15),
	O(recv, 16),
	O(recvfrom, 17),
	O(select, 18),
	O(send, 19),
	O(sendto, 20),
	O(setsockopt, 21),
	O(shutdown, 22),
	O(socket, 23),
	O(gethostbyaddr, 51),
	O(gethostbyname, 52),
	O(getprotobyname, 53),
	O(getprotobynumber, 54),
	O(getservbyname, 55),
	O(getservbyport, 56),
	O(gethostname, 57),
	O(WSASetBlockingHook, 109),
	O(WSAUnhookBlockingHook, 110),
	O(WSAGetLastError, 111),
	O(WSASetLastError, 112),
	O(WSACancelBlockingCall, 113),
	O(WSAIsBlocking, 114),
	O(WSAStartup, 115),
	O(WSACleanup, 116),
	O(__WSAFDIsSet, 151),
	E(FreeAddrInfoW),
	E(GetAddrInfoW),
	E(GetNameInfoW),
	E(WSAPoll),
	E(WSARecv),
	E(WSARecvFrom),
	E(WSASend),
	E(WSASendTo),
	E(WSASocketA),
	E(WSASocketW),
	E(freeaddrinfo),
	E(getaddrinfo),
	E(getnameinfo),
	E(inet_ntop),
	E(inet_pton),
	BUILTIN_END
};

/* wsock32's: the same up to 9, then its own order. */
static const struct builtin_export wsock32_exports[] = {
	O(accept, 1),
	O(bind, 2),
	O(closesocket, 3),
	O(connect, 4),
	O(getpeername, 5),
	O(getsockname, 6),
	{ "getsockopt", 7, (void *)ws1_getsockopt },
	O(htonl, 8),
	O(htons, 9),
	O(inet_addr, 10),
	O(inet_ntoa, 11),
	O(ioctlsocket, 12),
	O(listen, 13),
	O(ntohl, 14),
	O(ntohs, 15),
	O(recv, 16),
	O(recvfrom, 17),
	O(select, 18),
	O(send, 19),
	O(sendto, 20),
	{ "setsockopt", 21, (void *)ws1_setsockopt },
	O(shutdown, 22),
	O(socket, 23),
	O(gethostbyaddr, 51),
	O(gethostbyname, 52),
	O(getprotobyname, 53),
	O(getprotobynumber, 54),
	O(getservbyname, 55),
	O(getservbyport, 56),
	O(gethostname, 57),
	O(WSASetBlockingHook, 109),
	O(WSAUnhookBlockingHook, 110),
	O(WSAGetLastError, 111),
	O(WSASetLastError, 112),
	O(WSACancelBlockingCall, 113),
	O(WSAIsBlocking, 114),
	O(WSAStartup, 115),
	O(WSACleanup, 116),
	O(__WSAFDIsSet, 151),
	BUILTIN_END
};

static const struct builtin_export *const tables[] = { exports, NULL };
static const struct builtin_export *const wsock32_tables[] = {
	wsock32_exports, NULL
};

const struct builtin_dll builtin_ws2_32 = { "ws2_32.dll", NULL, tables, 0 };
const struct builtin_dll builtin_wsock32 = { "wsock32.dll", NULL,
					     wsock32_tables, 0 };
