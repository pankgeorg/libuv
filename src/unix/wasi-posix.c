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

/* The POSIX socket and resolver calls that WASI preview1's C library lacks,
 * for other C code linked into the module with libuv (declared by the
 * headers in include/uv/wasi-posix). Each is libuv's own implementation
 * over the host interface of wasi-host.h; the resolver calls wait for the
 * host as uv_getaddrinfo without a callback does, so they must be called
 * from an entry the host can suspend.
 */

#include "uv.h"
#include "internal.h"

#include <errno.h>
#include <string.h>

#undef socket
#undef connect
#undef bind
#undef listen
#undef getsockname
#undef getpeername
#undef setsockopt
#undef getsockopt
#undef sendto
#undef recvfrom

#define EAI_BADFLAGS   -1
#define EAI_NONAME     -2
#define EAI_AGAIN      -3
#define EAI_FAIL       -4
#define EAI_NODATA     -5
#define EAI_FAMILY     -6
#define EAI_SOCKTYPE   -7
#define EAI_SERVICE    -8
#define EAI_MEMORY     -10
#define EAI_SYSTEM     -11
#define EAI_OVERFLOW   -12


/* Each call below either does what it was asked or fails with errno set;
 * it never reports success for an operation the host did not perform. */

/* The socket type of fd, or -1 with errno EBADF or ENOTSOCK. */
static int uv__posix_socktype(int fd) {
  socklen_t n;
  int type;

  n = sizeof(type);
  if (uv__wasi_getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &n))
    return -1;
  return type;
}


/* Internet stream and datagram sockets and Unix-domain stream sockets; a
 * nonzero protocol must be the one the type implies. */
int socket(int domain, int type, int protocol) {
  int base;

  base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
  if (domain != AF_INET && domain != AF_INET6 && domain != AF_UNIX) {
    errno = EAFNOSUPPORT;
    return -1;
  }
  if (base != SOCK_STREAM && (base != SOCK_DGRAM || domain == AF_UNIX)) {
    errno = EPROTOTYPE;
    return -1;
  }
  if (protocol != 0 &&
      (domain == AF_UNIX ||
       protocol != (base == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP))) {
    errno = EPROTONOSUPPORT;
    return -1;
  }
  return uv__wasi_socket(domain, type, protocol);
}


/* A stream connect returns EINPROGRESS and completes as writability with
 * SO_ERROR. The host completes a datagram connect after the call would
 * return, so datagram sockets are refused. */
int connect(int fd, const struct sockaddr* addr, socklen_t len) {
  int type;

  type = uv__posix_socktype(fd);
  if (type < 0)
    return -1;
  if (type != SOCK_STREAM) {
    errno = EOPNOTSUPP;
    return -1;
  }
  return uv__wasi_connect(fd, addr, len);
}


int bind(int fd, const struct sockaddr* addr, socklen_t len) {
  return uv__wasi_bind(fd, addr, len);
}


/* The host starts listening in bind, with its fixed backlog of 511, and
 * reports bind's result; listen then only marks the socket. An unbound
 * socket is refused, and backlog is not used. */
int listen(int fd, int backlog) {
  struct sockaddr_storage ss;
  socklen_t n;
  int type;

  (void) backlog;
  type = uv__posix_socktype(fd);
  if (type < 0)
    return -1;
  if (type != SOCK_STREAM) {
    errno = EOPNOTSUPP;
    return -1;
  }
  n = sizeof(ss);
  if (uv__wasi_getsockname(fd, (struct sockaddr*) &ss, &n))
    return -1;
  if ((ss.ss_family == AF_INET &&
       ((struct sockaddr_in*) &ss)->sin_port == 0) ||
      (ss.ss_family == AF_INET6 &&
       ((struct sockaddr_in6*) &ss)->sin6_port == 0)) {
    errno = EDESTADDRREQ;
    return -1;
  }
  return uv__wasi_listen(fd, backlog);
}


int getsockname(int fd, struct sockaddr* addr, socklen_t* len) {
  return uv__wasi_getsockname(fd, addr, len);
}


int getpeername(int fd, struct sockaddr* addr, socklen_t* len) {
  return uv__wasi_getpeername(fd, addr, len);
}


/* Accepted on stream sockets only, with an int value: TCP_NODELAY and
 * SO_KEEPALIVE, which the host applies at once or when the connection
 * opens, and TCP_KEEPIDLE, applied with SO_KEEPALIVE. Every other option
 * fails with ENOPROTOOPT. */
int setsockopt(int fd, int level, int name, const void* value, socklen_t len) {
  socklen_t n;
  int keepalive;
  int type;

  type = uv__posix_socktype(fd);
  if (type < 0)
    return -1;
  if (type != SOCK_STREAM ||
      !((level == IPPROTO_TCP && (name == TCP_NODELAY || name == TCP_KEEPIDLE)) ||
        (level == SOL_SOCKET && name == SO_KEEPALIVE))) {
    errno = ENOPROTOOPT;
    return -1;
  }
  if (value == NULL || len < sizeof(int)) {
    errno = EINVAL;
    return -1;
  }
  if (uv__wasi_setsockopt(fd, level, name, value, sizeof(int)))
    return -1;
  if (level == IPPROTO_TCP && name == TCP_KEEPIDLE) {
    n = sizeof(keepalive);
    if (uv__wasi_getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, &n) ||
        uv__wasi_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, n))
      return -1;
  }
  return 0;
}


/* Replaces the C library's, which answers SO_TYPE only. */
int getsockopt(int fd, int level, int name, void* value, socklen_t* len) {
  return uv__wasi_getsockopt(fd, level, name, value, len);
}


/* Sockets only, and no flags: the host's transfers take none. */
ssize_t sendto(int fd,
               const void* buf,
               size_t len,
               int flags,
               const struct sockaddr* addr,
               socklen_t addrlen) {
  if (uv__posix_socktype(fd) < 0)
    return -1;
  if (flags != 0) {
    errno = EOPNOTSUPP;
    return -1;
  }
  return uv__wasi_sendto(fd, buf, len, flags, addr, addrlen);
}


ssize_t recvfrom(int fd,
                 void* buf,
                 size_t len,
                 int flags,
                 struct sockaddr* addr,
                 socklen_t* addrlen) {
  if (uv__posix_socktype(fd) < 0)
    return -1;
  if (flags != 0) {
    errno = EOPNOTSUPP;
    return -1;
  }
  return uv__wasi_recvfrom(fd, buf, len, flags, addr, addrlen);
}


static int uv__wasi_eai(int err) {
  switch (err) {
  case 0: return 0;
  case UV_EAI_BADFLAGS: return EAI_BADFLAGS;
  case UV_EAI_NONAME: return EAI_NONAME;
  case UV_EAI_AGAIN: return EAI_AGAIN;
  case UV_EAI_FAIL: return EAI_FAIL;
  case UV_EAI_NODATA: return EAI_NODATA;
  case UV_EAI_FAMILY: return EAI_FAMILY;
  case UV_EAI_SOCKTYPE: return EAI_SOCKTYPE;
  case UV_EAI_SERVICE: return EAI_SERVICE;
  case UV_EAI_MEMORY: return EAI_MEMORY;
  case UV_EAI_OVERFLOW: return EAI_OVERFLOW;
  case UV_EAI_CANCELED: return EAI_AGAIN;
  case UV_ENOMEM: return EAI_MEMORY;
  }
  errno = err < 0 ? -err : EIO;
  return EAI_SYSTEM;
}


/* The hints the host honours: these flags, a stream or datagram type, and
 * a protocol that matches it. AI_CANONNAME is refused: the host has no
 * canonical names. */
#define UV__POSIX_AI_FLAGS (AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV | \
                            AI_ADDRCONFIG | AI_V4MAPPED | AI_ALL)

int getaddrinfo(const char* node,
                const char* service,
                const struct addrinfo* hints,
                struct addrinfo** res) {
  struct addrinfo h;
  uv_getaddrinfo_t req;
  uv_loop_t* loop;
  int err;

  *res = NULL;
  if (node == NULL && service == NULL)
    return EAI_NONAME;
  memset(&h, 0, sizeof(h));
  if (hints != NULL) {
    if (hints->ai_flags & ~UV__POSIX_AI_FLAGS)
      return EAI_BADFLAGS;
    if (hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET &&
        hints->ai_family != AF_INET6)
      return EAI_FAMILY;
    if (hints->ai_socktype != 0 && hints->ai_socktype != SOCK_STREAM &&
        hints->ai_socktype != SOCK_DGRAM)
      return EAI_SOCKTYPE;
    h.ai_flags = hints->ai_flags;
    h.ai_family = hints->ai_family;
    h.ai_socktype = hints->ai_socktype;
    if (hints->ai_protocol == IPPROTO_TCP && h.ai_socktype != SOCK_DGRAM)
      h.ai_socktype = SOCK_STREAM;
    else if (hints->ai_protocol == IPPROTO_UDP && h.ai_socktype != SOCK_STREAM)
      h.ai_socktype = SOCK_DGRAM;
    else if (hints->ai_protocol != 0)
      return EAI_SOCKTYPE;
  }
  loop = uv_default_loop();
  if (loop == NULL)
    return EAI_MEMORY;
  err = uv_getaddrinfo(loop, &req, NULL, node, service, hints ? &h : NULL);
  if (err == 0)
    *res = req.addrinfo;
  return uv__wasi_eai(err);
}


void freeaddrinfo(struct addrinfo* ai) {
  uv_freeaddrinfo(ai);
}


const char* gai_strerror(int code) {
  switch (code) {
  case 0: return "Success";
  case EAI_BADFLAGS: return "Invalid flags";
  case EAI_NONAME: return "Name does not resolve";
  case EAI_AGAIN: return "Try again";
  case EAI_FAIL: return "Non-recoverable error";
  case EAI_NODATA: return "No address for name";
  case EAI_FAMILY: return "Unrecognized address family or invalid length";
  case EAI_SOCKTYPE: return "Unrecognized socket type";
  case EAI_SERVICE: return "Unrecognized service";
  case EAI_MEMORY: return "Out of memory";
  case EAI_SYSTEM: return "System error";
  case EAI_OVERFLOW: return "Overflow";
  }
  return "Unknown error";
}


/* NI_DGRAM is accepted only with NI_NUMERICSERV: the host looks services
 * up for TCP. At least one of host and serv must be requested, and both
 * are checked to fit before either is written. */
int getnameinfo(const struct sockaddr* addr,
                socklen_t addrlen,
                char* host,
                socklen_t hostlen,
                char* serv,
                socklen_t servlen,
                int flags) {
  uv_getnameinfo_t req;
  uv_loop_t* loop;
  size_t nhost;
  size_t nserv;
  int want_host;
  int want_serv;
  int err;

  if (flags & ~(NI_NUMERICHOST | NI_NUMERICSERV | NI_NOFQDN | NI_NAMEREQD |
                NI_DGRAM))
    return EAI_BADFLAGS;
  if ((flags & NI_DGRAM) && !(flags & NI_NUMERICSERV))
    return EAI_BADFLAGS;
  if (addr == NULL ||
      !((addr->sa_family == AF_INET &&
         addrlen >= sizeof(struct sockaddr_in)) ||
        (addr->sa_family == AF_INET6 &&
         addrlen >= sizeof(struct sockaddr_in6))))
    return EAI_FAMILY;
  want_host = host != NULL && hostlen > 0;
  want_serv = serv != NULL && servlen > 0;
  if (!want_host && !want_serv)
    return EAI_NONAME;
  loop = uv_default_loop();
  if (loop == NULL)
    return EAI_MEMORY;
  err = uv_getnameinfo(loop, &req, NULL, addr, flags & ~NI_DGRAM);
  if (err != 0)
    return uv__wasi_eai(err);
  nhost = strlen(req.host);
  nserv = strlen(req.service);
  if ((want_host && nhost >= hostlen) || (want_serv && nserv >= servlen))
    return EAI_OVERFLOW;
  if (want_host)
    memcpy(host, req.host, nhost + 1);
  if (want_serv)
    memcpy(serv, req.service, nserv + 1);
  return 0;
}
