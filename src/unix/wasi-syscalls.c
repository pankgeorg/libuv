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

#include "uv.h"
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <wasi/api.h>
#include <wasi/libc-find-relpath.h>

_Static_assert(sizeof(uv__wasi_event_t) == 24, "event record");
_Static_assert(sizeof(uv__wasi_addr_t) == 144, "address record");
_Static_assert(sizeof(struct iovec) == 2 * sizeof(size_t), "iovec is {P, P}");
_Static_assert(sizeof(uv__wasi_spawn_req_t) == 8 * sizeof(size_t) + 24,
               "spawn record");
_Static_assert(offsetof(uv__wasi_spawn_req_t, exit_token) ==
               8 * sizeof(size_t) + 16, "spawn record");
_Static_assert(sizeof(uv__wasi_path_t) == 8 + 2 * sizeof(size_t),
               "path record");
_Static_assert(sizeof(uv__wasi_stat_t) == 96, "stat record");
_Static_assert(sizeof(uv__wasi_statfs_t) == 56, "statfs record");
_Static_assert(sizeof(uv__wasi_ifaddr_t) == 320, "interface record");
_Static_assert(sizeof(uv__wasi_mcast_req_t) == 8 + 3 * 144,
               "multicast record");

/* The linear stack pointer, a global of the module. */
extern void* __attribute__((address_space(1))) __stack_pointer;

int uv__wasi_may_suspend;

/* When the host last ran its own event loop (in wait). */
static uint64_t uv__wasi_host_ran;

__attribute__((noinline)) int uv__wasi_host_wait(uint64_t deadline,
                                                 void* events,
                                                 uint32_t capacity,
                                                 uint64_t token) {
  void* sp;
  int r;

  r = uv__wasi_host_io(UV__WASI_OP_EVENTS,
                       NULL,
                       0,
                       events,
                       (size_t) capacity * sizeof(uv__wasi_event_t),
                       token);
  if (r == 0 && deadline != 0) {
    sp = __stack_pointer;
    r = uv__wasi_host_wait_import(deadline, events, capacity, token);
    __stack_pointer = sp;
    uv__wasi_host_ran = uv__hrtime(UV_CLOCK_FAST);
  }
  if (r > (int) capacity)
    abort();
  return r;
}


__attribute__((noinline)) int uv__wasi_host_yield(void* events,
                                                  uint32_t capacity) {
  void* sp;
  int r;

  if (uv__hrtime(UV_CLOCK_FAST) - uv__wasi_host_ran < 1000000)
    return 0;
  sp = __stack_pointer;
  r = uv__wasi_host_wait_import(0, events, capacity, 0);
  __stack_pointer = sp;
  uv__wasi_host_ran = uv__hrtime(UV_CLOCK_FAST);
  if (r > (int) capacity)
    abort();
  return r;
}


/* Returns r, or -1 with errno set when r is a negated errno. */
static int uv__wasi_ret(int r) {
  if (r < 0) {
    errno = -r;
    return -1;
  }
  return r;
}


static int uv__wasi_io(uint32_t op,
                       const void* req,
                       size_t req_len,
                       void* res,
                       size_t res_cap) {
  return uv__wasi_host_io(op, req, req_len, res, res_cap, 0);
}


int uv__wasi_addr_from_sockaddr(uv__wasi_addr_t* out,
                                const void* sa_,
                                size_t salen) {
  const struct sockaddr* sa;
  const struct sockaddr_in* in;
  const struct sockaddr_in6* in6;
  const struct sockaddr_un* un;
  size_t n;

  memset(out, 0, sizeof(*out));
  sa = sa_;
  if (sa == NULL)
    return 0;
  if (salen < sizeof(sa_family_t))
    return UV_EINVAL;

  switch (sa->sa_family) {
  case AF_UNSPEC:
    return 0;
  case AF_INET:
    if (salen < sizeof(*in))
      return UV_EINVAL;
    in = sa_;
    out->family = UV__WASI_AF_INET;
    out->port = ntohs(in->sin_port);
    memcpy(out->addr, &in->sin_addr, 4);
    return 0;
  case AF_INET6:
    if (salen < sizeof(*in6))
      return UV_EINVAL;
    in6 = sa_;
    out->family = UV__WASI_AF_INET6;
    out->port = ntohs(in6->sin6_port);
    out->flowinfo = in6->sin6_flowinfo;
    out->scope_id = in6->sin6_scope_id;
    memcpy(out->addr, &in6->sin6_addr, 16);
    return 0;
  case AF_UNIX:
    un = sa_;
    if (salen <= offsetof(struct sockaddr_un, sun_path))
      return UV_EINVAL;
    n = salen - offsetof(struct sockaddr_un, sun_path);
    if (n > sizeof(un->sun_path))
      n = sizeof(un->sun_path);
    n = strnlen(un->sun_path, n);
    out->family = UV__WASI_AF_LOCAL;
    if (n == 0)
      return 0;
    if (n >= sizeof(out->path))
      return UV_ENAMETOOLONG;
    memcpy(out->path, un->sun_path, n);
    out->path_len = n;
    return 0;
  default:
    return UV_EAFNOSUPPORT;
  }
}


int uv__wasi_addr_to_sockaddr(const uv__wasi_addr_t* in,
                              void* sa,
                              size_t* salen) {
  union {
    struct sockaddr_storage storage;
    struct sockaddr_un un;
  } ss;
  struct sockaddr_in* sin;
  struct sockaddr_in6* sin6;
  struct sockaddr_un* sun;
  size_t len;
  size_t n;

  memset(&ss, 0, sizeof(ss));
  switch (in->family) {
  case UV__WASI_AF_INET:
    sin = (struct sockaddr_in*) &ss;
    sin->sin_family = AF_INET;
    sin->sin_port = htons(in->port);
    memcpy(&sin->sin_addr, in->addr, 4);
    len = sizeof(*sin);
    break;
  case UV__WASI_AF_INET6:
    sin6 = (struct sockaddr_in6*) &ss;
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(in->port);
    sin6->sin6_flowinfo = in->flowinfo;
    sin6->sin6_scope_id = in->scope_id;
    memcpy(&sin6->sin6_addr, in->addr, 16);
    len = sizeof(*sin6);
    break;
  case UV__WASI_AF_LOCAL:
    sun = (struct sockaddr_un*) &ss;
    sun->sun_family = AF_UNIX;
    n = in->path_len;
    if (n > sizeof(in->path) || n >= sizeof(sun->sun_path))
      return UV_ENAMETOOLONG;
    memcpy(sun->sun_path, in->path, n);
    len = offsetof(struct sockaddr_un, sun_path) + n + 1;
    break;
  default:
    ss.storage.ss_family = AF_UNSPEC;
    len = sizeof(sa_family_t);
    break;
  }

  if (sa != NULL)
    memcpy(sa, &ss, len < *salen ? len : *salen);
  *salen = len;
  return 0;
}


int uv__wasi_socket(int domain, int type, int protocol) {
  struct { uint32_t domain; uint32_t type; } req;
  int32_t fd;
  int r;

  switch (domain) {
  case AF_INET: req.domain = UV__WASI_AF_INET; break;
  case AF_INET6: req.domain = UV__WASI_AF_INET6; break;
  case AF_UNIX: req.domain = UV__WASI_AF_LOCAL; break;
  default: errno = EAFNOSUPPORT; return -1;
  }
  switch (type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) {
  case SOCK_STREAM: req.type = UV__WASI_SOCK_STREAM; break;
  case SOCK_DGRAM: req.type = UV__WASI_SOCK_DGRAM; break;
  default: errno = EPROTOTYPE; return -1;
  }
  (void) protocol;

  r = uv__wasi_io(UV__WASI_OP_SOCKET, &req, sizeof(req), &fd, sizeof(fd));
  if (r < 0)
    return uv__wasi_ret(r);
  if (type & SOCK_NONBLOCK)
    if (uv__nonblock_fcntl(fd, 1)) {
      SAVE_ERRNO(close(fd));
      return -1;
    }
  return fd;
}


static int uv__wasi_pipe_pair(uint32_t flags, int fds[2]) {
  int32_t res[2];
  int r;

  r = uv__wasi_io(UV__WASI_OP_PIPE, &flags, sizeof(flags), res, sizeof(res));
  if (r < 0)
    return uv__wasi_ret(r);
  fds[0] = res[0];
  fds[1] = res[1];
  return 0;
}


int uv__wasi_socketpair(int domain, int type, int protocol, int fds[2]) {
  (void) protocol;
  if (domain != AF_UNIX) {
    errno = EAFNOSUPPORT;
    return -1;
  }
  if (uv__wasi_pipe_pair(1, fds))
    return -1;
  if (type & SOCK_NONBLOCK)
    if (uv__nonblock_fcntl(fds[0], 1) || uv__nonblock_fcntl(fds[1], 1)) {
      SAVE_ERRNO(close(fds[0]); close(fds[1]));
      return -1;
    }
  return 0;
}


int uv__wasi_pipe(int fds[2]) {
  return uv__wasi_pipe_pair(0, fds);
}


int uv__wasi_dup(int fd) {
  int32_t req;
  int32_t res;
  int r;

  req = fd;
  r = uv__wasi_io(UV__WASI_OP_DUP, &req, sizeof(req), &res, sizeof(res));
  if (r < 0)
    return uv__wasi_ret(r);
  return res;
}


int uv_wasi_dup(int fd) {
  return uv__wasi_dup(fd);
}


int uv_wasi_dup2(int fd, int newfd) {
  return uv__wasi_dup2(fd, newfd);
}


int uv_wasi_fd_lease(int fd, uint64_t* lease) {
  struct {
    uint64_t lease;
    int32_t fd;
    uint32_t pad;
  } req = { *lease, fd, 0 }, res;
  int r;

  r = uv__wasi_io(UV__WASI_OP_FD_LEASE, &req, sizeof(req), &res, sizeof(res));
  if (r < 0)
    return uv__wasi_ret(r);
  if (*lease == 0) {
    *lease = res.lease;
    return res.fd;
  }
  return fd;
}


int uv__wasi_dup2(int fd, int newfd) {
  int32_t req[2];
  int32_t res;
  int r;

  req[0] = fd;
  req[1] = newfd;
  r = uv__wasi_io(UV__WASI_OP_DUP2, req, sizeof(req), &res, sizeof(res));
  if (r < 0)
    return uv__wasi_ret(r);
  return res;
}


int uv__wasi_bind(int fd, const struct sockaddr* addr, socklen_t len) {
  uv__wasi_fd_addr_req_t req;
  int r;

  r = uv__wasi_addr_from_sockaddr(&req.addr, addr, len);
  if (r)
    return uv__wasi_ret(r);
  req.fd = fd;
  req.flags = 0;
  r = uv__wasi_io_sync(UV__WASI_OP_BIND, &req, sizeof(req), NULL, 0, NULL);
  return uv__wasi_ret(r);
}


int uv__wasi_listen(int fd, int backlog) {
  struct { int32_t fd; int32_t backlog; } req;

  req.fd = fd;
  req.backlog = backlog;
  return uv__wasi_ret(uv__wasi_io(UV__WASI_OP_LISTEN, &req, sizeof(req),
                                  NULL, 0));
}


int uv__wasi_connect(int fd, const struct sockaddr* addr, socklen_t len) {
  uv__wasi_fd_addr_req_t req;
  int r;

  r = uv__wasi_addr_from_sockaddr(&req.addr, addr, len);
  if (r)
    return uv__wasi_ret(r);
  req.fd = fd;
  req.flags = 0;
  return uv__wasi_ret(uv__wasi_io(UV__WASI_OP_CONNECT, &req, sizeof(req),
                                  NULL, 0));
}


static int uv__wasi_sockpeername(uint32_t op,
                                 int fd,
                                 struct sockaddr* addr,
                                 socklen_t* len) {
  uv__wasi_addr_t res;
  int32_t req;
  size_t n;
  int r;

  req = fd;
  r = uv__wasi_io(op, &req, sizeof(req), &res, sizeof(res));
  if (r < 0)
    return uv__wasi_ret(r);
  n = *len;
  r = uv__wasi_addr_to_sockaddr(&res, addr, &n);
  if (r)
    return uv__wasi_ret(r);
  *len = n;
  return 0;
}


int uv__wasi_getsockname(int fd, struct sockaddr* addr, socklen_t* len) {
  return uv__wasi_sockpeername(UV__WASI_OP_GETSOCKNAME, fd, addr, len);
}


int uv__wasi_getpeername(int fd, struct sockaddr* addr, socklen_t* len) {
  return uv__wasi_sockpeername(UV__WASI_OP_GETPEERNAME, fd, addr, len);
}


/* The wire option for (level, name), or 0 if the host has none, or -1 if
 * the option is accepted and has no effect here. */
static int uv__wasi_sockopt(int level, int name) {
  if (level == SOL_SOCKET) {
    switch (name) {
    case SO_ERROR: return UV__WASI_SO_ERROR;
    case SO_REUSEADDR: return UV__WASI_SO_REUSEADDR;
    case SO_KEEPALIVE: return UV__WASI_SO_KEEPALIVE;
    case SO_BROADCAST: return UV__WASI_SO_BROADCAST;
    case SO_SNDBUF: return UV__WASI_SO_SNDBUF;
    case SO_RCVBUF: return UV__WASI_SO_RCVBUF;
    case SO_TYPE: return UV__WASI_SO_TYPE;
    case SO_ACCEPTCONN: return UV__WASI_SO_ACCEPTCONN;
    case SO_LINGER: return -1;
    case SO_REUSEPORT: return -1;
    }
  } else if (level == IPPROTO_TCP) {
    switch (name) {
    case TCP_NODELAY: return UV__WASI_TCP_NODELAY;
    case TCP_KEEPIDLE: return UV__WASI_TCP_KEEPIDLE;
    case TCP_KEEPINTVL: return -1;
    case TCP_KEEPCNT: return -1;
    }
  } else if (level == IPPROTO_IP) {
    switch (name) {
    case IP_TTL: return UV__WASI_IP_TTL;
    case IP_MULTICAST_TTL: return UV__WASI_IP_MULTICAST_TTL;
    case IP_MULTICAST_LOOP: return UV__WASI_IP_MULTICAST_LOOP;
    }
  } else if (level == IPPROTO_IPV6) {
    switch (name) {
    case IPV6_V6ONLY: return UV__WASI_IPV6_V6ONLY;
    case IPV6_UNICAST_HOPS: return UV__WASI_IP_TTL;
    case IPV6_MULTICAST_HOPS: return UV__WASI_IP_MULTICAST_TTL;
    case IPV6_MULTICAST_LOOP: return UV__WASI_IP_MULTICAST_LOOP;
    }
  }
  return 0;
}


/* An IPv4 interface address on the wire: family 0 for any interface. */
static void uv__wasi_iface4(uv__wasi_addr_t* out, const struct in_addr* a) {
  memset(out, 0, sizeof(*out));
  if (a->s_addr == htonl(INADDR_ANY))
    return;
  out->family = UV__WASI_AF_INET;
  memcpy(out->addr, a, 4);
}


static void uv__wasi_iface6(uv__wasi_addr_t* out, uint32_t index) {
  memset(out, 0, sizeof(*out));
  out->family = UV__WASI_AF_INET6;
  out->scope_id = index;
}


/* The multicast options, which carry structures. Returns 1 and sets *r if
 * (level, name) is one. */
static int uv__wasi_setsockopt_mcast(int fd,
                                     int level,
                                     int name,
                                     const void* value,
                                     socklen_t len,
                                     int* r) {
  uv__wasi_mcast_req_t req;
  const struct ip_mreq* m4;
  const struct ip_mreq_source* s4;
  const struct ipv6_mreq* m6;
  const struct group_source_req* s6;
  size_t n;
  int err;

  memset(&req, 0, sizeof(req));
  req.fd = fd;
  err = 0;
  if (level == IPPROTO_IP &&
      (name == IP_ADD_MEMBERSHIP || name == IP_DROP_MEMBERSHIP)) {
    if (len < sizeof(*m4))
      goto inval;
    m4 = value;
    req.op = name == IP_ADD_MEMBERSHIP ? UV__WASI_MCAST_JOIN
                                       : UV__WASI_MCAST_LEAVE;
    req.group.family = UV__WASI_AF_INET;
    memcpy(req.group.addr, &m4->imr_multiaddr, 4);
    uv__wasi_iface4(&req.iface, &m4->imr_interface);
  } else if (level == IPPROTO_IP &&
             (name == IP_ADD_SOURCE_MEMBERSHIP ||
              name == IP_DROP_SOURCE_MEMBERSHIP)) {
    if (len < sizeof(*s4))
      goto inval;
    s4 = value;
    req.op = name == IP_ADD_SOURCE_MEMBERSHIP ? UV__WASI_MCAST_JOIN_SOURCE
                                              : UV__WASI_MCAST_LEAVE_SOURCE;
    req.group.family = UV__WASI_AF_INET;
    memcpy(req.group.addr, &s4->imr_multiaddr, 4);
    req.source.family = UV__WASI_AF_INET;
    memcpy(req.source.addr, &s4->imr_sourceaddr, 4);
    uv__wasi_iface4(&req.iface, &s4->imr_interface);
  } else if (level == IPPROTO_IP && name == IP_MULTICAST_IF) {
    if (len < sizeof(struct in_addr))
      goto inval;
    req.op = UV__WASI_MCAST_INTERFACE;
    uv__wasi_iface4(&req.iface, value);
  } else if (level == IPPROTO_IPV6 &&
             (name == IPV6_JOIN_GROUP || name == IPV6_LEAVE_GROUP)) {
    if (len < sizeof(*m6))
      goto inval;
    m6 = value;
    req.op = name == IPV6_JOIN_GROUP ? UV__WASI_MCAST_JOIN
                                     : UV__WASI_MCAST_LEAVE;
    req.group.family = UV__WASI_AF_INET6;
    memcpy(req.group.addr, &m6->ipv6mr_multiaddr, 16);
    uv__wasi_iface6(&req.iface, m6->ipv6mr_interface);
  } else if (level == IPPROTO_IPV6 &&
             (name == MCAST_JOIN_SOURCE_GROUP ||
              name == MCAST_LEAVE_SOURCE_GROUP)) {
    if (len < sizeof(*s6))
      goto inval;
    s6 = value;
    req.op = name == MCAST_JOIN_SOURCE_GROUP ? UV__WASI_MCAST_JOIN_SOURCE
                                             : UV__WASI_MCAST_LEAVE_SOURCE;
    n = sizeof(s6->gsr_group);
    err = uv__wasi_addr_from_sockaddr(&req.group, &s6->gsr_group, n);
    if (err == 0)
      err = uv__wasi_addr_from_sockaddr(&req.source, &s6->gsr_source, n);
    uv__wasi_iface6(&req.iface, s6->gsr_interface);
  } else if (level == IPPROTO_IPV6 && name == IPV6_MULTICAST_IF) {
    if (len < sizeof(unsigned int))
      goto inval;
    req.op = UV__WASI_MCAST_INTERFACE;
    uv__wasi_iface6(&req.iface, *(const unsigned int*) value);
  } else {
    return 0;
  }
  if (err == 0)
    err = uv__wasi_io(UV__WASI_OP_MCAST, &req, sizeof(req), NULL, 0);
  *r = uv__wasi_ret(err);
  return 1;

inval:
  errno = EINVAL;
  *r = -1;
  return 1;
}


int uv__wasi_setsockopt(int fd,
                        int level,
                        int name,
                        const void* value,
                        socklen_t len) {
  struct { int32_t fd; uint32_t opt; int64_t value; } req;
  int opt;
  int r;

  if (uv__wasi_setsockopt_mcast(fd, level, name, value, len, &r))
    return r;
  opt = uv__wasi_sockopt(level, name);
  if (opt == 0) {
    errno = ENOPROTOOPT;
    return -1;
  }
  if (opt == -1)
    return 0;
  if (value == NULL || len < 1) {
    errno = EINVAL;
    return -1;
  }
  req.fd = fd;
  req.opt = opt;
  if (len >= sizeof(int))
    req.value = *(const int*) value;
  else
    req.value = *(const unsigned char*) value;
  return uv__wasi_ret(uv__wasi_io(UV__WASI_OP_SETSOCKOPT, &req, sizeof(req),
                                  NULL, 0));
}


int uv__wasi_getsockopt(int fd,
                        int level,
                        int name,
                        void* value,
                        socklen_t* len) {
  struct { int32_t fd; uint32_t opt; } req;
  int64_t res;
  int opt;
  int v;
  int r;

  opt = uv__wasi_sockopt(level, name);
  if (opt <= 0) {
    errno = ENOPROTOOPT;
    return -1;
  }
  if (value == NULL || len == NULL || *len < sizeof(int)) {
    errno = EINVAL;
    return -1;
  }
  req.fd = fd;
  req.opt = opt;
  r = uv__wasi_io(UV__WASI_OP_GETSOCKOPT, &req, sizeof(req), &res, sizeof(res));
  if (r < 0)
    return uv__wasi_ret(r);
  v = (int) res;
  if (opt == UV__WASI_SO_TYPE)
    v = res == UV__WASI_SOCK_DGRAM ? SOCK_DGRAM : SOCK_STREAM;
  memcpy(value, &v, sizeof(v));
  *len = sizeof(v);
  return 0;
}


/* The total length of an iovec array, or -1 when it exceeds SSIZE_MAX (a
 * transfer whose count cannot be returned). */
static ssize_t uv__wasi_iov_total(const struct iovec* iov, size_t n) {
  size_t total;
  size_t i;

  total = 0;
  for (i = 0; i < n; i++) {
    if (iov[i].iov_len > (size_t) SSIZE_MAX - total)
      return -1;
    total += iov[i].iov_len;
  }
  return (ssize_t) total;
}


ssize_t uv__wasi_sendmsg(int fd, const struct msghdr* msg, int flags) {
  uv__wasi_sendto_req_t req;
  uint64_t count;
  ssize_t total;
  int r;

  if (msg->msg_controllen > 0) {
    errno = EOPNOTSUPP;
    return -1;
  }
  total = uv__wasi_iov_total(msg->msg_iov, msg->msg_iovlen);
  if (total < 0) {
    errno = EINVAL;
    return -1;
  }
  r = uv__wasi_addr_from_sockaddr(&req.addr, msg->msg_name, msg->msg_namelen);
  if (r)
    return uv__wasi_ret(r);
  req.fd = fd;
  req.flags = 0;
  req.iov = (uintptr_t) msg->msg_iov;
  req.iovcnt = msg->msg_iovlen;
  r = uv__wasi_io(UV__WASI_OP_SENDTO, &req, sizeof(req), &count, sizeof(count));
  if (r < 0)
    return uv__wasi_ret(r);
  if (count > (uint64_t) total) {
    errno = EIO;
    return -1;
  }
  return (ssize_t) count;
}


ssize_t uv__wasi_recvmsg(int fd, struct msghdr* msg, int flags) {
  uv__wasi_recvfrom_req_t req;
  uv__wasi_recvfrom_res_t res;
  ssize_t total;
  size_t n;
  int r;

  total = uv__wasi_iov_total(msg->msg_iov, msg->msg_iovlen);
  if (total < 0) {
    errno = EINVAL;
    return -1;
  }
  req.fd = fd;
  req.flags = 0;
  req.iov = (uintptr_t) msg->msg_iov;
  req.iovcnt = msg->msg_iovlen;
  r = uv__wasi_io(UV__WASI_OP_RECVFROM, &req, sizeof(req), &res, sizeof(res));
  if (r < 0)
    return uv__wasi_ret(r);
  if (res.count > (uint64_t) total) {
    errno = EIO;
    return -1;
  }
  if (msg->msg_name != NULL) {
    n = msg->msg_namelen;
    uv__wasi_addr_to_sockaddr(&res.addr, msg->msg_name, &n);
    msg->msg_namelen = n;
  }
  msg->msg_controllen = 0;
  msg->msg_flags = (res.flags & 1) ? MSG_TRUNC : 0;
  return (ssize_t) res.count;
}


ssize_t uv__wasi_sendto(int fd,
                        const void* buf,
                        size_t len,
                        int flags,
                        const struct sockaddr* addr,
                        socklen_t addrlen) {
  struct msghdr msg;
  struct iovec iov;

  memset(&msg, 0, sizeof(msg));
  iov.iov_base = (void*) buf;
  iov.iov_len = len;
  msg.msg_name = (void*) addr;
  msg.msg_namelen = addrlen;
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  return uv__wasi_sendmsg(fd, &msg, flags);
}


ssize_t uv__wasi_recvfrom(int fd,
                          void* buf,
                          size_t len,
                          int flags,
                          struct sockaddr* addr,
                          socklen_t* addrlen) {
  struct msghdr msg;
  struct iovec iov;
  ssize_t r;

  memset(&msg, 0, sizeof(msg));
  iov.iov_base = buf;
  iov.iov_len = len;
  msg.msg_name = addr;
  msg.msg_namelen = addrlen != NULL ? *addrlen : 0;
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  r = uv__wasi_recvmsg(fd, &msg, flags);
  if (r >= 0 && addrlen != NULL)
    *addrlen = msg.msg_namelen;
  return r;
}


/* Reads through the host interface, which does not suspend: the loop may
 * read a stream from any entry. Only a read of a descriptor in blocking
 * mode that finds nothing waits, in preview1's fd_read. */
ssize_t uv__wasi_readv(int fd, const struct iovec* iov, int iovcnt) {
  uv__wasi_recvfrom_req_t req;
  uv__wasi_recvfrom_res_t res;
  __wasi_fdstat_t st;
  __wasi_size_t n;
  ssize_t total;
  int r;

  if (iovcnt < 0) {
    errno = EINVAL;
    return -1;
  }
  total = uv__wasi_iov_total(iov, (size_t) iovcnt);
  if (total < 0) {
    errno = EINVAL;
    return -1;
  }
  req.fd = fd;
  req.flags = 0;
  req.iov = (uintptr_t) iov;
  req.iovcnt = (size_t) iovcnt;
  r = uv__wasi_io(UV__WASI_OP_RECVFROM, &req, sizeof(req), &res, sizeof(res));
  if (r == -EAGAIN &&
      __wasi_fd_fdstat_get(fd, &st) == 0 &&
      !(st.fs_flags & __WASI_FDFLAGS_NONBLOCK)) {
    r = __wasi_fd_read(fd, (const __wasi_iovec_t*) iov, (size_t) iovcnt, &n);
    if (r != 0) {
      errno = r;
      return -1;
    }
    return (ssize_t) n;
  }
  if (r < 0)
    return uv__wasi_ret(r);
  if (res.count > (uint64_t) total) {
    errno = EIO;
    return -1;
  }
  return (ssize_t) res.count;
}


ssize_t uv__wasi_read(int fd, void* buf, size_t len) {
  struct iovec iov;

  iov.iov_base = buf;
  iov.iov_len = len;
  return uv__wasi_readv(fd, &iov, 1);
}


int uv__wasi_shutdown(int fd, int how) {
  struct { int32_t fd; uint32_t how; } req;

  req.fd = fd;
  switch (how) {
  case SHUT_RD: req.how = 1; break;
  case SHUT_WR: req.how = 2; break;
  case SHUT_RDWR: req.how = 3; break;
  default: errno = EINVAL; return -1;
  }
  return uv__wasi_ret(uv__wasi_io(UV__WASI_OP_SHUTDOWN, &req, sizeof(req),
                                  NULL, 0));
}


int uv__wasi_accept4(int fd, struct sockaddr* addr, socklen_t* len, int flags) {
  __wasi_fd_t newfd;
  __wasi_errno_t err;

  err = __wasi_sock_accept(
      fd, (flags & SOCK_NONBLOCK) ? __WASI_FDFLAGS_NONBLOCK : 0, &newfd);
  if (err != 0) {
    errno = err;
    return -1;
  }
  if (addr != NULL && len != NULL)
    if (uv__wasi_getpeername(newfd, addr, len))
      *len = 0;
  return newfd;
}


/* Replaces the trailing "XXXXXX" of path with random characters. */
static int uv__wasi_fill_template(char* path) {
  static const char chars[] =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  unsigned char rnd[6];
  size_t n;
  int i;

  n = strlen(path);
  if (n < 6 || memcmp(path + n - 6, "XXXXXX", 6) != 0) {
    errno = EINVAL;
    return -1;
  }
  if (getentropy(rnd, sizeof(rnd)))
    return -1;
  for (i = 0; i < 6; i++)
    path[n - 6 + i] = chars[rnd[i] % (sizeof(chars) - 1)];
  return 0;
}


char* uv__wasi_mkdtemp(char* path) {
  char* saved;
  int tries;

  saved = uv__strdup(path);
  if (saved == NULL)
    return NULL;
  for (tries = 0; tries < 100; tries++) {
    strcpy(path, saved);
    if (uv__wasi_fill_template(path))
      break;
    if (mkdir(path, 0700) == 0) {
      uv__free(saved);
      return path;
    }
    if (errno != EEXIST)
      break;
  }
  SAVE_ERRNO(strcpy(path, saved); uv__free(saved));
  return NULL;
}


int uv__wasi_mkstemp(char* path) {
  char* saved;
  int tries;
  int fd;

  saved = uv__strdup(path);
  if (saved == NULL)
    return -1;
  for (tries = 0; tries < 100; tries++) {
    strcpy(path, saved);
    if (uv__wasi_fill_template(path))
      break;
    fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd >= 0) {
      uv__free(saved);
      return fd;
    }
    if (errno != EEXIST)
      break;
  }
  SAVE_ERRNO(strcpy(path, saved); uv__free(saved));
  return -1;
}


/* The directory descriptor and relative path for a guest lookup.
 * The relative path is stored in buf. */
static int uv__wasi_path_req(uv__wasi_path_t* req,
                             const char* path,
                             uint32_t flags,
                             char* buf,
                             size_t size) {
  const char* prefix;
  char* rel;
  int fd;

  if (path == NULL || path[0] == '\0') {
    errno = ENOENT;
    return -1;
  }
  rel = buf;
  fd = __wasilibc_find_relpath(path, &prefix, &rel, size);
  if (fd == -1) {
    if (errno == ERANGE)
      errno = ENAMETOOLONG;
    return -1;
  }
  req->fd = fd;
  req->flags = flags;
  req->path = (uintptr_t) rel;
  req->path_len = strlen(rel);
  return 0;
}


/* Both libc and libuv resolve relative paths against the same directory. */
static int uv__wasi_cwd_fd = -1;


int __wasilibc_find_relpath_alloc(const char* path,
                                 const char** prefix,
                                 char** rel,
                                 size_t* capacity,
                                 int can_realloc) {
  const char* relative;
  char* buf;
  size_t size;
  int fd;

  if (path[0] == '\0') {
    errno = ENOENT;
    return -1;
  }
  if (path[0] != '/' && uv__wasi_cwd_fd >= 0) {
    fd = uv__wasi_cwd_fd;
    *prefix = "";
    relative = path;
  } else {
    fd = __wasilibc_find_abspath(path, prefix, &relative);
    if (fd < 0)
      return -1;
  }

  size = strlen(relative) + 1;
  if (*capacity < size) {
    if (!can_realloc) {
      errno = ERANGE;
      return -1;
    }
    buf = realloc(*rel, size);
    if (buf == NULL)
      return -1;
    *rel = buf;
    *capacity = size;
  }
  memcpy(*rel, relative, size);
  return fd;
}


int chdir(const char* path) {
  uv__wasi_path_t req;
  char rel[PATH_MAX];
  int32_t fd;
  int r;

  if (uv__wasi_path_req(&req, path, UV__WASI_PATH_FOLLOW, rel, sizeof(rel)))
    return -1;
  r = uv__wasi_io(UV__WASI_OP_CHDIR, &req, sizeof(req), &fd, sizeof(fd));
  if (r < 0)
    return uv__wasi_ret(r);
  uv__wasi_cwd_fd = fd;
  return 0;
}


char* getcwd(char* buf, size_t size) {
  char* allocated;
  int r;

  allocated = NULL;
  if (buf == NULL) {
    if (size == 0) {
      r = uv__wasi_io(UV__WASI_OP_CWD, NULL, 0, NULL, 0);
      if (r < 0) {
        errno = -r;
        return NULL;
      }
      size = r;
    }
    allocated = malloc(size);
    if (allocated == NULL)
      return NULL;
    buf = allocated;
  }
  r = size ? uv__wasi_io(UV__WASI_OP_CWD, NULL, 0, buf, size) : -ERANGE;
  if (r < 0) {
    free(allocated);
    errno = -r;
    return NULL;
  }
  return buf;
}


static void uv__wasi_fd_req(uv__wasi_path_t* req, int fd) {
  req->fd = fd;
  req->flags = UV__WASI_PATH_EMPTY;
  req->path = 0;
  req->path_len = 0;
}


static mode_t uv__wasi_mode(uint32_t wire) {
  mode_t mode;

  mode = wire & 07777;
  switch (wire & 0170000) {
  case 0100000: mode |= S_IFREG; break;
  case 0040000: mode |= S_IFDIR; break;
  case 0120000: mode |= S_IFLNK; break;
  case 0020000: mode |= S_IFCHR; break;
  case 0060000: mode |= S_IFBLK; break;
  case 0010000: mode |= S_IFIFO; break;
  case 0140000: mode |= S_IFSOCK; break;
  }
  return mode;
}


static struct timespec uv__wasi_timespec(int64_t ns) {
  struct timespec ts;
  int64_t sec;
  int64_t rem;

  sec = ns / 1000000000;
  rem = ns % 1000000000;
  if (rem < 0) {
    rem += 1000000000;
    sec -= 1;
  }
  ts.tv_sec = sec;
  ts.tv_nsec = rem;
  return ts;
}


static int uv__wasi_stat_req(const uv__wasi_path_t* req, struct stat* st) {
  uv__wasi_stat_t res;
  int r;

  r = uv__wasi_io(UV__WASI_OP_STAT, req, sizeof(*req), &res, sizeof(res));
  if (r < 0)
    return uv__wasi_ret(r);
  memset(st, 0, sizeof(*st));
  st->st_dev = res.dev;
  st->st_ino = res.ino;
  st->st_nlink = res.nlink;
  st->st_mode = uv__wasi_mode(res.mode);
  st->st_uid = res.uid;
  st->st_gid = res.gid;
  st->st_rdev = res.rdev;
  st->st_size = res.size;
  st->st_blksize = res.blksize;
  st->st_blocks = res.blocks;
  st->st_atim = uv__wasi_timespec(res.atim);
  st->st_mtim = uv__wasi_timespec(res.mtim);
  st->st_ctim = uv__wasi_timespec(res.ctim);
  return 0;
}


static int uv__wasi_stat_path(const char* path,
                              uint32_t flags,
                              struct stat* st) {
  uv__wasi_path_t req;
  char buf[PATH_MAX];

  if (uv__wasi_path_req(&req, path, flags, buf, sizeof(buf)))
    return -1;
  return uv__wasi_stat_req(&req, st);
}


int uv__wasi_stat(const char* path, struct stat* st) {
  return uv__wasi_stat_path(path, UV__WASI_PATH_FOLLOW, st);
}


int uv__wasi_lstat(const char* path, struct stat* st) {
  return uv__wasi_stat_path(path, 0, st);
}


int uv__wasi_fstat(int fd, struct stat* st) {
  uv__wasi_path_t req;

  uv__wasi_fd_req(&req, fd);
  return uv__wasi_stat_req(&req, st);
}


/* {path, a u32, b u32} requests. */
static int uv__wasi_path_op2(uint32_t op,
                             const char* path,
                             int fd,
                             uint32_t flags,
                             uint32_t a,
                             uint32_t b) {
  struct { uv__wasi_path_t path; uint32_t a; uint32_t b; } req;
  char buf[PATH_MAX];

  if (path == NULL)
    uv__wasi_fd_req(&req.path, fd);
  else if (uv__wasi_path_req(&req.path, path, flags, buf, sizeof(buf)))
    return -1;
  req.a = a;
  req.b = b;
  return uv__wasi_ret(uv__wasi_io(op, &req, sizeof(req), NULL, 0));
}


static uint32_t uv__wasi_id(unsigned int id) {
  return id == (unsigned int) -1 ? UV__WASI_NO_ID : id;
}


int uv__wasi_chown(const char* path, uid_t uid, gid_t gid) {
  return uv__wasi_path_op2(UV__WASI_OP_CHOWN, path, -1, UV__WASI_PATH_FOLLOW,
                           uv__wasi_id(uid), uv__wasi_id(gid));
}


int uv__wasi_lchown(const char* path, uid_t uid, gid_t gid) {
  return uv__wasi_path_op2(UV__WASI_OP_CHOWN, path, -1, 0,
                           uv__wasi_id(uid), uv__wasi_id(gid));
}


int uv__wasi_fchown(int fd, uid_t uid, gid_t gid) {
  return uv__wasi_path_op2(UV__WASI_OP_CHOWN, NULL, fd, 0,
                           uv__wasi_id(uid), uv__wasi_id(gid));
}


int uv__wasi_chmod(const char* path, mode_t mode) {
  return uv__wasi_path_op2(UV__WASI_OP_CHMOD, path, -1, UV__WASI_PATH_FOLLOW,
                           mode & 07777, 0);
}


int uv__wasi_fchmod(int fd, mode_t mode) {
  return uv__wasi_path_op2(UV__WASI_OP_CHMOD, NULL, fd, 0, mode & 07777, 0);
}


int uv__wasi_access(const char* path, int mode) {
  uint32_t bits;

  if (mode & ~(R_OK | W_OK | X_OK)) {
    errno = EINVAL;
    return -1;
  }
  bits = 0;
  if (mode & R_OK)
    bits |= UV__WASI_ACCESS_R;
  if (mode & W_OK)
    bits |= UV__WASI_ACCESS_W;
  if (mode & X_OK)
    bits |= UV__WASI_ACCESS_X;
  return uv__wasi_path_op2(UV__WASI_OP_ACCESS, path, -1, UV__WASI_PATH_FOLLOW,
                           bits, 0);
}


int uv__wasi_mkdir(const char* path, mode_t mode) {
  return uv__wasi_path_op2(UV__WASI_OP_MKDIR, path, -1, 0, mode & 07777, 0);
}


int uv__wasi_open(const char* path, int flags, ...) {
  uint32_t wire;
  mode_t mode;
  va_list ap;
  int32_t fd;
  int r;
  struct { uv__wasi_path_t path; uint32_t flags; uint32_t mode; } req;
  char buf[PATH_MAX];

  mode = 0;
  if (flags & O_CREAT) {
    va_start(ap, flags);
    mode = va_arg(ap, mode_t);
    va_end(ap);
  }

  wire = 0;
  switch (flags & O_ACCMODE) {
  case O_WRONLY: wire |= UV__WASI_OPEN_WRITE; break;
  case O_RDWR: wire |= UV__WASI_OPEN_READ | UV__WASI_OPEN_WRITE; break;
  default: wire |= UV__WASI_OPEN_READ; break;
  }
  if (flags & O_CREAT) wire |= UV__WASI_OPEN_CREAT;
  if (flags & O_EXCL) wire |= UV__WASI_OPEN_EXCL;
  if (flags & O_TRUNC) wire |= UV__WASI_OPEN_TRUNC;
  if (flags & O_DIRECTORY) wire |= UV__WASI_OPEN_DIRECTORY;
  if (flags & O_APPEND) wire |= UV__WASI_OPEN_APPEND;
  if (flags & O_NONBLOCK) wire |= UV__WASI_OPEN_NONBLOCK;
  if (flags & (O_SYNC | O_RSYNC)) wire |= UV__WASI_OPEN_SYNC;
  if (flags & O_DSYNC) wire |= UV__WASI_OPEN_DSYNC;

  if (uv__wasi_path_req(&req.path,
                        path,
                        (flags & O_NOFOLLOW) ? 0 : UV__WASI_PATH_FOLLOW,
                        buf,
                        sizeof(buf)))
    return -1;
  req.flags = wire;
  req.mode = mode & 07777;
  r = uv__wasi_io(UV__WASI_OP_OPEN, &req, sizeof(req), &fd, sizeof(fd));
  if (r < 0)
    return uv__wasi_ret(r);
  return fd;
}


int uv__wasi_statvfs(const char* path, struct statvfs* buf) {
  uv__wasi_path_t req;
  uv__wasi_statfs_t res;
  char rel[PATH_MAX];
  int r;

  if (uv__wasi_path_req(&req, path, UV__WASI_PATH_FOLLOW, rel, sizeof(rel)))
    return -1;
  r = uv__wasi_io(UV__WASI_OP_STATFS, &req, sizeof(req), &res, sizeof(res));
  if (r < 0)
    return uv__wasi_ret(r);
  memset(buf, 0, sizeof(*buf));
  buf->f_bsize = res.bsize;
  buf->f_frsize = res.bsize;
  buf->f_blocks = res.blocks;
  buf->f_bfree = res.bfree;
  buf->f_bavail = res.bavail;
  buf->f_files = res.files;
  buf->f_ffree = res.ffree;
  buf->f_favail = res.ffree;
  buf->f_namemax = 255;
  buf->f_type = res.type;
  return 0;
}
