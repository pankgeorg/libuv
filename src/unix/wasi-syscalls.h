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

/* The socket, pipe and descriptor calls that WASI preview1's libc does not
 * have, provided by wasi-syscalls.c over the host's io import, and the
 * constants and types the rest of src/unix needs to name them. The names are
 * mapped to uv__wasi_* so that nothing here clashes with a libc that later
 * gains the real functions.
 */

#ifndef UV_WASI_SYSCALLS_H_
#define UV_WASI_SYSCALLS_H_

/* Everything that declares a name mapped below is included first, so that
 * the mapping applies to calls only. */
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#include "wasi-host.h"

/* preview1's sockaddr_un has no path. */
struct uv__wasi_sockaddr_un {
  sa_family_t sun_family;
  char sun_path[108];
};
#define sockaddr_un uv__wasi_sockaddr_un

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
#ifndef IP_TTL
# define IP_TTL 2
#endif
#ifndef IP_MULTICAST_IF
# define IP_MULTICAST_IF 32
#endif
#ifndef IP_MULTICAST_TTL
# define IP_MULTICAST_TTL 33
#endif
#ifndef IP_MULTICAST_LOOP
# define IP_MULTICAST_LOOP 34
#endif
#ifndef IP_ADD_MEMBERSHIP
# define IP_ADD_MEMBERSHIP 35
#endif
#ifndef IP_DROP_MEMBERSHIP
# define IP_DROP_MEMBERSHIP 36
#endif
#ifndef IPV6_UNICAST_HOPS
# define IPV6_UNICAST_HOPS 16
#endif
#ifndef IPV6_MULTICAST_IF
# define IPV6_MULTICAST_IF 17
#endif
#ifndef IPV6_MULTICAST_HOPS
# define IPV6_MULTICAST_HOPS 18
#endif
#ifndef IPV6_MULTICAST_LOOP
# define IPV6_MULTICAST_LOOP 19
#endif
#ifndef IPV6_JOIN_GROUP
# define IPV6_JOIN_GROUP 20
#endif
#ifndef IPV6_LEAVE_GROUP
# define IPV6_LEAVE_GROUP 21
#endif
#ifndef IPV6_ADD_MEMBERSHIP
# define IPV6_ADD_MEMBERSHIP IPV6_JOIN_GROUP
#endif
#ifndef IPV6_DROP_MEMBERSHIP
# define IPV6_DROP_MEMBERSHIP IPV6_LEAVE_GROUP
#endif
#ifndef IPV6_V6ONLY
# define IPV6_V6ONLY 26
#endif
#ifndef TCP_NODELAY
# define TCP_NODELAY 1
#endif
#ifndef TCP_KEEPIDLE
# define TCP_KEEPIDLE 4
#endif
#ifndef TCP_KEEPINTVL
# define TCP_KEEPINTVL 5
#endif
#ifndef TCP_KEEPCNT
# define TCP_KEEPCNT 6
#endif
#ifndef SOMAXCONN
# define SOMAXCONN 128
#endif
#ifndef MSG_NOSIGNAL
# define MSG_NOSIGNAL 0x4000
#endif
#ifndef MSG_TRUNC
# define MSG_TRUNC 0x0020
#endif
#ifndef MSG_DONTWAIT
# define MSG_DONTWAIT 0x0040
#endif

#ifndef SCM_RIGHTS
struct cmsghdr {
  socklen_t cmsg_len;
  int cmsg_level;
  int cmsg_type;
};
# define SCM_RIGHTS 0x01
# define CMSG_ALIGN(len)                                                      \
  (((len) + sizeof(size_t) - 1) & (size_t) ~(sizeof(size_t) - 1))
# define CMSG_DATA(cmsg) ((unsigned char*) (((struct cmsghdr*) (cmsg)) + 1))
# define CMSG_SPACE(len) (CMSG_ALIGN(len) + CMSG_ALIGN(sizeof(struct cmsghdr)))
# define CMSG_LEN(len) (CMSG_ALIGN(sizeof(struct cmsghdr)) + (len))
# define CMSG_FIRSTHDR(mhdr)                                                  \
  ((size_t) (mhdr)->msg_controllen >= sizeof(struct cmsghdr)                  \
       ? (struct cmsghdr*) (mhdr)->msg_control                                \
       : (struct cmsghdr*) 0)
# define CMSG_NXTHDR(mhdr, cmsg) ((struct cmsghdr*) 0)
#endif

int uv__wasi_socket(int domain, int type, int protocol);
int uv__wasi_socketpair(int domain, int type, int protocol, int fds[2]);
int uv__wasi_bind(int fd, const struct sockaddr* addr, socklen_t len);
int uv__wasi_listen(int fd, int backlog);
int uv__wasi_connect(int fd, const struct sockaddr* addr, socklen_t len);
int uv__wasi_getsockname(int fd, struct sockaddr* addr, socklen_t* len);
int uv__wasi_getpeername(int fd, struct sockaddr* addr, socklen_t* len);
int uv__wasi_setsockopt(int fd,
                        int level,
                        int name,
                        const void* value,
                        socklen_t len);
int uv__wasi_getsockopt(int fd,
                        int level,
                        int name,
                        void* value,
                        socklen_t* len);
ssize_t uv__wasi_sendmsg(int fd, const struct msghdr* msg, int flags);
ssize_t uv__wasi_recvmsg(int fd, struct msghdr* msg, int flags);
ssize_t uv__wasi_sendto(int fd,
                        const void* buf,
                        size_t len,
                        int flags,
                        const struct sockaddr* addr,
                        socklen_t addrlen);
ssize_t uv__wasi_recvfrom(int fd,
                          void* buf,
                          size_t len,
                          int flags,
                          struct sockaddr* addr,
                          socklen_t* addrlen);
int uv__wasi_shutdown(int fd, int how);
/* Set by uv_run for the poll it is about to make: whether it may block. */
extern int uv__wasi_may_suspend;

ssize_t uv__wasi_read(int fd, void* buf, size_t len);
ssize_t uv__wasi_readv(int fd, const struct iovec* iov, int iovcnt);
int uv__wasi_pipe(int fds[2]);
int uv__wasi_dup(int fd);
int uv__wasi_dup2(int fd, int newfd);
char* uv__wasi_mkdtemp(char* path);
int uv__wasi_mkstemp(char* path);
int uv__wasi_chown(const char* path, uid_t uid, gid_t gid);
int uv__wasi_lchown(const char* path, uid_t uid, gid_t gid);
int uv__wasi_fchown(int fd, uid_t uid, gid_t gid);
int uv__wasi_chmod(const char* path, mode_t mode);
int uv__wasi_fchmod(int fd, mode_t mode);
int uv__wasi_stat(const char* path, struct stat* st);
int uv__wasi_lstat(const char* path, struct stat* st);
int uv__wasi_fstat(int fd, struct stat* st);
int uv__wasi_access(const char* path, int mode);
int uv__wasi_statvfs(const char* path, struct statvfs* buf);
int uv__wasi_open(const char* path, int flags, ...);
int uv__wasi_mkdir(const char* path, mode_t mode);
unsigned int uv__wasi_if_nametoindex(const char* name);
int uv__wasi_gethostname(char* buf, size_t size);
int uv__wasi_accept4(int fd, struct sockaddr* addr, socklen_t* len, int flags);

#define socket uv__wasi_socket
#define socketpair uv__wasi_socketpair
#define bind uv__wasi_bind
#define listen uv__wasi_listen
#define connect uv__wasi_connect
#define getsockname uv__wasi_getsockname
#define getpeername uv__wasi_getpeername
#define setsockopt uv__wasi_setsockopt
#define getsockopt uv__wasi_getsockopt
#define sendmsg uv__wasi_sendmsg
#define recvmsg uv__wasi_recvmsg
#define sendto uv__wasi_sendto
#define recvfrom uv__wasi_recvfrom
#define shutdown uv__wasi_shutdown
#define read uv__wasi_read
#define readv uv__wasi_readv
#define pipe uv__wasi_pipe
#define dup uv__wasi_dup
#define dup2 uv__wasi_dup2
#define mkdtemp uv__wasi_mkdtemp
#define mkstemp uv__wasi_mkstemp
#define chown uv__wasi_chown
#define lchown uv__wasi_lchown
#define fchown uv__wasi_fchown
#define chmod uv__wasi_chmod
#define fchmod uv__wasi_fchmod
#define stat(path, st) uv__wasi_stat((path), (st))
#define lstat(path, st) uv__wasi_lstat((path), (st))
#define fstat(fd, st) uv__wasi_fstat((fd), (st))
#define access uv__wasi_access
#define statvfs(path, buf) uv__wasi_statvfs((path), (buf))
#define open uv__wasi_open
#define mkdir uv__wasi_mkdir
#define if_nametoindex uv__wasi_if_nametoindex
#define gethostname uv__wasi_gethostname
#define getpid uv__wasi_getpid
#define getppid uv__wasi_getppid
#define getuid() ((uid_t) UV_WASI_SYNTHETIC_ID)
#define geteuid() ((uid_t) UV_WASI_SYNTHETIC_ID)
#define getgid() ((gid_t) UV_WASI_SYNTHETIC_ID)
#define getegid() ((gid_t) UV_WASI_SYNTHETIC_ID)
#define accept4 uv__wasi_accept4
#define accept(fd, addr, len) uv__wasi_accept4((fd), (addr), (len), 0)

/* Backend internals shared between the wasi*.c files. */
int uv__work_run_queued(void);
void uv__wasi_forget(void* object);
void uv__wasi_signal_deliver(int signum);
int uv__wasi_signal_dispatch(uv_loop_t* loop);
void uv__wasi_getaddrinfo_done(uv_getaddrinfo_t* req,
                               const uv__wasi_event_t* ev);
void uv__wasi_getnameinfo_done(uv_getnameinfo_t* req,
                               const uv__wasi_event_t* ev);
void uv__wasi_process_exit(uv_process_t* process, const uv__wasi_event_t* ev);
void uv__wasi_fs_event(uv_fs_event_t* handle, const uv__wasi_event_t* ev);
uv_pid_t uv__wasi_getpid(void);
uv_pid_t uv__wasi_getppid(void);
int uv__wasi_ncpu(void);
int uv__wasi_cancel(uv_req_t* req);

#endif /* UV_WASI_SYSCALLS_H_ */
