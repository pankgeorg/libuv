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

/* The C library's <sys/socket.h>, plus the calls a WASI preview1 C library
 * declares only for preview2, which libuv's WASI backend defines
 * (src/unix/wasi-posix.c), and the socket options they take. send() takes no
 * flags, so MSG_NOSIGNAL stays undefined. The descriptors are the host's, in the table of
 * preview1, so read, write, recv, send, poll, fcntl and close of the C
 * library work on them.
 */

#ifndef UV_WASI_POSIX_SYS_SOCKET_H
#define UV_WASI_POSIX_SYS_SOCKET_H

#include_next <sys/socket.h>

#if defined(__wasi__) && !defined(__wasilibc_use_wasip2)

/* The option names the backend's setsockopt and getsockopt recognize, with
 * the values of src/unix/wasi-syscalls.h. */
#ifndef SOL_IP
# define SOL_IP 0
#endif
#ifndef SOL_TCP
# define SOL_TCP 6
#endif
#ifndef SOL_UDP
# define SOL_UDP 17
#endif
#ifndef SOL_IPV6
# define SOL_IPV6 41
#endif
#ifndef SO_REUSEADDR
# define SO_REUSEADDR 2
#endif
#ifndef SO_ERROR
# define SO_ERROR 4
#endif
#ifndef SO_BROADCAST
# define SO_BROADCAST 6
#endif
#ifndef SO_SNDBUF
# define SO_SNDBUF 7
#endif
#ifndef SO_RCVBUF
# define SO_RCVBUF 8
#endif
#ifndef SO_KEEPALIVE
# define SO_KEEPALIVE 9
#endif
#ifndef SO_LINGER
# define SO_LINGER 13
#endif
#ifndef SO_REUSEPORT
# define SO_REUSEPORT 15
#endif
#ifndef SO_ACCEPTCONN
# define SO_ACCEPTCONN 30
#endif
#ifndef SOMAXCONN
# define SOMAXCONN 128
#endif

#ifdef __cplusplus
extern "C" {
#endif

int socket(int domain, int type, int protocol);
int connect(int fd, const struct sockaddr* addr, socklen_t len);
int bind(int fd, const struct sockaddr* addr, socklen_t len);
int listen(int fd, int backlog);
int getsockname(int fd, struct sockaddr* __restrict addr,
                socklen_t* __restrict len);
int getpeername(int fd, struct sockaddr* __restrict addr,
                socklen_t* __restrict len);
int setsockopt(int fd, int level, int name, const void* value,
               socklen_t len);
ssize_t sendto(int fd, const void* buf, size_t len, int flags,
               const struct sockaddr* addr, socklen_t addrlen);
ssize_t recvfrom(int fd, void* __restrict buf, size_t len, int flags,
                 struct sockaddr* __restrict addr,
                 socklen_t* __restrict addrlen);

#ifdef __cplusplus
}
#endif

#endif

#endif /* UV_WASI_POSIX_SYS_SOCKET_H */
