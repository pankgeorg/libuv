/* Copyright libuv project contributors. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

/* WASI preview1. The system has no resolver, terminal or user database
 * headers; the types libuv's public structures need from them are defined
 * here with musl's layout and values, which is what wasi-libc uses where it
 * does provide them.
 */

#ifndef UV_WASI_H
#define UV_WASI_H

#include <sys/socket.h>

#define UV_WASI_SYNTHETIC_ID 65534

#if defined(__has_include)
# if __has_include(<netdb.h>)
#  define UV__WASI_HAVE_NETDB 1
# endif
#endif

#if defined(UV__WASI_HAVE_NETDB)
# include <netdb.h>
#else
struct addrinfo {
  int ai_flags;
  int ai_family;
  int ai_socktype;
  int ai_protocol;
  socklen_t ai_addrlen;
  struct sockaddr* ai_addr;
  char* ai_canonname;
  struct addrinfo* ai_next;
};

# define AI_PASSIVE      0x01
# define AI_CANONNAME    0x02
# define AI_NUMERICHOST  0x04
# define AI_V4MAPPED     0x08
# define AI_ALL          0x10
# define AI_ADDRCONFIG   0x20
# define AI_NUMERICSERV  0x400

# define NI_NUMERICHOST  0x01
# define NI_NUMERICSERV  0x02
# define NI_NOFQDN       0x04
# define NI_NAMEREQD     0x08
# define NI_DGRAM        0x10
# define NI_NUMERICSCOPE 0x100
#endif

/* dup() and dup2() for the descriptors of this platform's host, for programs
 * whose C library has none that work. Each returns the new descriptor, or -1
 * with errno set. */
UV_EXTERN int uv_wasi_dup(int fd);
UV_EXTERN int uv_wasi_dup2(int fd, int newfd);
/* A zero lease duplicates fd and acquires its new slot's lease. A nonzero
 * lease checks that fd still has that lease. */
UV_EXTERN int uv_wasi_fd_lease(int fd, uint64_t* lease);

/* Active filesystem event handles on this thread's loops. */
extern UV_EXTERN size_t uv_wasi_fs_event_count;

/* Makes signal signum ignored (ignore nonzero), or gives it back its default
 * action (zero), for as long as no uv_signal_t watches it, as signal() with
 * SIG_IGN or SIG_DFL does elsewhere. It covers signals from other processes,
 * those the process sends itself, and SIGPIPE from a write that finds no
 * reader. The C library's own signal() is not seen by the host. Returns 0 or
 * a UV_E* code. */
UV_EXTERN int uv_wasi_signal_ignore(int signum, int ignore);
UV_EXTERN int uv_wasi_signal_is_ignored(int signum);
UV_EXTERN int uv_wasi_signal_defer_default(int signum);
UV_EXTERN int uv_wasi_signal_terminate(int signum);
/* Before changing a signal disposition, take the host's queued signals and
 * dispatch deliveries already pending for this handle, if it is non-NULL.
 * The handle must be active and its callback must leave it active. */
struct uv_signal_s;
UV_EXTERN void uv_wasi_signal_flush(struct uv_signal_s* handle);

#endif /* UV_WASI_H */
