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

/* Name resolution is the host's: GETADDRINFO and GETNAMEINFO pend and
 * complete with a DONE event, instead of running on the thread pool. */

#include "uv.h"
#include "internal.h"
#include "idna.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uintptr_t node;
  size_t node_len;
  uintptr_t service;
  size_t service_len;
  int32_t flags;
  uint32_t family;
  uint32_t socktype;
  uint32_t protocol;
} uv__wasi_getaddrinfo_req_t;

typedef struct {
  uint32_t socktype;
  uint32_t protocol;
  uv__wasi_addr_t addr;
} uv__wasi_addrinfo_entry_t;

typedef struct {
  int32_t flags;
  uint32_t pad;
  uv__wasi_addr_t addr;
} uv__wasi_getnameinfo_req_t;


int uv__getaddrinfo_translate_error(int sys_err) {
  switch (sys_err) {
  case 0: return 0;
  case UV__WASI_EAI_NONAME: return UV_EAI_NONAME;
  case UV__WASI_EAI_AGAIN: return UV_EAI_AGAIN;
  case UV__WASI_EAI_FAIL: return UV_EAI_FAIL;
  case UV__WASI_EAI_FAMILY: return UV_EAI_FAMILY;
  case UV__WASI_EAI_SERVICE: return UV_EAI_SERVICE;
  case UV__WASI_EAI_NODATA: return UV_EAI_NODATA;
  case UV__WASI_EAI_BADFLAGS: return UV_EAI_BADFLAGS;
  case UV__WASI_EAI_SOCKTYPE: return UV_EAI_SOCKTYPE;
  case UV_ECANCELED: return UV_EAI_CANCELED;
  case UV_ENOMEM: return UV_EAI_MEMORY;
  }
  return sys_err < 0 ? sys_err : UV_EAI_FAIL;
}


static void uv__wasi_getaddrinfo_free_request(uv_getaddrinfo_t* req) {
  uv__free(req->hints);
  uv__free(req->hostname);
  uv__free(req->service);
  req->hints = NULL;
  req->hostname = NULL;
  req->service = NULL;
}


/* Builds the addrinfo list from a GETADDRINFO result. */
static int uv__wasi_addrinfo_parse(const char* buf,
                                   size_t len,
                                   struct addrinfo** out) {
  const uv__wasi_addrinfo_entry_t* e;
  struct addrinfo* head;
  struct addrinfo** tail;
  struct addrinfo* ai;
  uint32_t count;
  uint32_t canon_len;
  size_t off;
  size_t salen;
  uint32_t i;

  *out = NULL;
  if (len < 8)
    return UV_EAI_FAIL;
  memcpy(&count, buf, 4);
  memcpy(&canon_len, buf + 4, 4);
  off = 8 + ((canon_len + 7) & ~7u);
  if (off > len || count > (len - off) / sizeof(*e))
    return UV_EAI_FAIL;
  if (count == 0)
    return UV_EAI_NONAME;

  head = NULL;
  tail = &head;
  for (i = 0; i < count; i++) {
    e = (const uv__wasi_addrinfo_entry_t*) (buf + off) + i;
    ai = uv__calloc(1, sizeof(*ai) + sizeof(struct sockaddr_storage));
    if (ai == NULL) {
      uv_freeaddrinfo(head);
      return UV_EAI_MEMORY;
    }
    ai->ai_addr = (struct sockaddr*) (ai + 1);
    salen = sizeof(struct sockaddr_storage);
    uv__wasi_addr_to_sockaddr(&e->addr, ai->ai_addr, &salen);
    ai->ai_addrlen = salen;
    ai->ai_family = ai->ai_addr->sa_family;
    ai->ai_socktype = e->socktype == UV__WASI_SOCK_DGRAM ? SOCK_DGRAM
                                                          : SOCK_STREAM;
    ai->ai_protocol = ai->ai_socktype == SOCK_DGRAM ? IPPROTO_UDP
                                                    : IPPROTO_TCP;
    if (i == 0 && canon_len > 0) {
      ai->ai_canonname = uv__malloc(canon_len + 1);
      if (ai->ai_canonname == NULL) {
        uv__free(ai);
        uv_freeaddrinfo(head);
        return UV_EAI_MEMORY;
      }
      memcpy(ai->ai_canonname, buf + 8, canon_len);
      ai->ai_canonname[canon_len] = '\0';
    }
    *tail = ai;
    tail = &ai->ai_next;
  }

  *out = head;
  return 0;
}


static void uv__wasi_getaddrinfo_finish(uv_getaddrinfo_t* req,
                                        int status,
                                        uint64_t size) {
  struct { uint64_t token; } take;
  char* buf;
  int r;

  req->addrinfo = NULL;
  if (status == 0) {
    buf = size <= SIZE_MAX ? uv__malloc(size > 0 ? (size_t) size : 1) : NULL;
    if (buf == NULL) {
      uv__wasi_forget(req);
      status = UV_ENOMEM;
    } else {
      take.token = UV__WASI_TOKEN(req);
      r = uv__wasi_host_io(UV__WASI_OP_TAKE, &take, sizeof(take),
                           buf, (size_t) size, 0);
      if (r == 0)
        status = uv__wasi_addrinfo_parse(buf, (size_t) size, &req->addrinfo);
      else
        status = r;
      uv__free(buf);
    }
  }
  req->retcode = uv__getaddrinfo_translate_error(status);
  uv__wasi_getaddrinfo_free_request(req);
}


void uv__wasi_getaddrinfo_done(uv_getaddrinfo_t* req,
                               const uv__wasi_event_t* ev) {
  uv__req_unregister(req->loop, req);
  uv__wasi_getaddrinfo_finish(req, ev->status, ev->value);
  if (req->cb)
    req->cb(req, req->retcode, req->addrinfo);
}


static uint32_t uv__wasi_family(int family) {
  switch (family) {
  case AF_INET: return UV__WASI_AF_INET;
  case AF_INET6: return UV__WASI_AF_INET6;
  default: return UV__WASI_AF_NONE;
  }
}


int uv_getaddrinfo(uv_loop_t* loop,
                   uv_getaddrinfo_t* req,
                   uv_getaddrinfo_cb cb,
                   const char* hostname,
                   const char* service,
                   const struct addrinfo* hints) {
  uv__wasi_getaddrinfo_req_t r;
  char hostname_ascii[256];
  uint64_t size;
  long rc;
  int err;

  if (req == NULL || (hostname == NULL && service == NULL))
    return UV_EINVAL;

  if (hostname != NULL) {
    rc = uv__idna_toascii(hostname,
                          hostname + strlen(hostname),
                          hostname_ascii,
                          hostname_ascii + sizeof(hostname_ascii));
    if (rc < 0)
      return rc;
    hostname = hostname_ascii;
  }

  uv__req_init(loop, req, UV_GETADDRINFO);
  req->loop = loop;
  req->cb = cb;
  req->addrinfo = NULL;
  req->hints = NULL;
  req->service = NULL;
  req->hostname = NULL;
  req->retcode = 0;

  if (hostname != NULL)
    req->hostname = uv__strdup(hostname);
  if (service != NULL)
    req->service = uv__strdup(service);
  if ((hostname != NULL && req->hostname == NULL) ||
      (service != NULL && req->service == NULL)) {
    uv__wasi_getaddrinfo_free_request(req);
    uv__req_unregister(loop, req);
    return UV_ENOMEM;
  }

  memset(&r, 0, sizeof(r));
  r.node = (uintptr_t) req->hostname;
  r.node_len = req->hostname ? strlen(req->hostname) : 0;
  r.service = (uintptr_t) req->service;
  r.service_len = req->service ? strlen(req->service) : 0;
  if (hints != NULL) {
    r.flags = 0;
    if (hints->ai_flags & AI_PASSIVE) r.flags |= UV__WASI_AI_PASSIVE;
    if (hints->ai_flags & AI_CANONNAME) r.flags |= UV__WASI_AI_CANONNAME;
    if (hints->ai_flags & AI_NUMERICHOST) r.flags |= UV__WASI_AI_NUMERICHOST;
    if (hints->ai_flags & AI_V4MAPPED) r.flags |= UV__WASI_AI_V4MAPPED;
    if (hints->ai_flags & AI_ALL) r.flags |= UV__WASI_AI_ALL;
    if (hints->ai_flags & AI_ADDRCONFIG) r.flags |= UV__WASI_AI_ADDRCONFIG;
    if (hints->ai_flags & AI_NUMERICSERV) r.flags |= UV__WASI_AI_NUMERICSERV;
    r.family = uv__wasi_family(hints->ai_family);
    if (hints->ai_family != AF_UNSPEC && r.family == UV__WASI_AF_NONE) {
      uv__wasi_getaddrinfo_free_request(req);
      uv__req_unregister(loop, req);
      return UV_EAI_FAMILY;
    }
    if (hints->ai_socktype == SOCK_STREAM)
      r.socktype = UV__WASI_SOCK_STREAM;
    else if (hints->ai_socktype == SOCK_DGRAM)
      r.socktype = UV__WASI_SOCK_DGRAM;
    r.protocol = hints->ai_protocol;
  }

  if (cb == NULL) {
    err = uv__wasi_io_sync_token(UV__WASI_OP_GETADDRINFO, &r, sizeof(r),
                                 NULL, 0, UV__WASI_TOKEN(req), &size);
    uv__req_unregister(loop, req);
    uv__wasi_getaddrinfo_finish(req, err, size);
    return req->retcode;
  }

  err = uv__wasi_host_io(UV__WASI_OP_GETADDRINFO, &r, sizeof(r), NULL, 0,
                         UV__WASI_TOKEN(req));
  if (err < 0) {
    uv__wasi_getaddrinfo_free_request(req);
    uv__req_unregister(loop, req);
    return uv__getaddrinfo_translate_error(err);
  }
  return 0;
}


void uv_freeaddrinfo(struct addrinfo* ai) {
  struct addrinfo* next;

  while (ai != NULL) {
    next = ai->ai_next;
    uv__free(ai->ai_canonname);
    uv__free(ai);
    ai = next;
  }
}


static void uv__wasi_getnameinfo_finish(uv_getnameinfo_t* req,
                                        int status,
                                        uint64_t size) {
  struct { uint64_t token; } take;
  char buf[8 + NI_MAXHOST + NI_MAXSERV];
  uint32_t host_len;
  uint32_t serv_len;
  int r;

  req->host[0] = '\0';
  req->service[0] = '\0';
  if (status == 0) {
    take.token = UV__WASI_TOKEN(req);
    r = uv__wasi_host_io(UV__WASI_OP_TAKE, &take, sizeof(take),
                         buf, sizeof(buf), 0);
    if (r != 0) {
      uv__wasi_forget(req);
      status = r;
    } else {
      memcpy(&host_len, buf, 4);
      memcpy(&serv_len, buf + 4, 4);
      if (host_len >= NI_MAXHOST || serv_len >= NI_MAXSERV ||
          8 + (uint64_t) host_len + serv_len > size) {
        status = UV__WASI_EAI_FAIL;
      } else {
        memcpy(req->host, buf + 8, host_len);
        req->host[host_len] = '\0';
        memcpy(req->service, buf + 8 + host_len, serv_len);
        req->service[serv_len] = '\0';
      }
    }
  }
  req->retcode = uv__getaddrinfo_translate_error(status);
}


void uv__wasi_getnameinfo_done(uv_getnameinfo_t* req,
                               const uv__wasi_event_t* ev) {
  uv__req_unregister(req->loop, req);
  uv__wasi_getnameinfo_finish(req, ev->status, ev->value);
  if (req->getnameinfo_cb)
    req->getnameinfo_cb(req,
                        req->retcode,
                        req->retcode == 0 ? req->host : NULL,
                        req->retcode == 0 ? req->service : NULL);
}


int uv_getnameinfo(uv_loop_t* loop,
                   uv_getnameinfo_t* req,
                   uv_getnameinfo_cb getnameinfo_cb,
                   const struct sockaddr* addr,
                   int flags) {
  uv__wasi_getnameinfo_req_t r;
  uint64_t size;
  int err;

  if (req == NULL || addr == NULL)
    return UV_EINVAL;

  memset(&r, 0, sizeof(r));
  if (addr->sa_family == AF_INET)
    err = uv__wasi_addr_from_sockaddr(&r.addr, addr,
                                      sizeof(struct sockaddr_in));
  else if (addr->sa_family == AF_INET6)
    err = uv__wasi_addr_from_sockaddr(&r.addr, addr,
                                      sizeof(struct sockaddr_in6));
  else
    return UV_EINVAL;
  if (err)
    return err;

  if (flags & NI_NUMERICHOST) r.flags |= UV__WASI_NI_NUMERICHOST;
  if (flags & NI_NUMERICSERV) r.flags |= UV__WASI_NI_NUMERICSERV;
  if (flags & NI_NOFQDN) r.flags |= UV__WASI_NI_NOFQDN;
  if (flags & NI_NAMEREQD) r.flags |= UV__WASI_NI_NAMEREQD;
  if (flags & NI_DGRAM) r.flags |= UV__WASI_NI_DGRAM;

  uv__req_init(loop, req, UV_GETNAMEINFO);
  req->loop = loop;
  req->getnameinfo_cb = getnameinfo_cb;
  req->flags = flags;
  req->retcode = 0;
  memcpy(&req->storage, addr,
         addr->sa_family == AF_INET ? sizeof(struct sockaddr_in)
                                    : sizeof(struct sockaddr_in6));

  if (getnameinfo_cb == NULL) {
    err = uv__wasi_io_sync_token(UV__WASI_OP_GETNAMEINFO, &r, sizeof(r),
                                 NULL, 0, UV__WASI_TOKEN(req), &size);
    uv__req_unregister(loop, req);
    uv__wasi_getnameinfo_finish(req, err, size);
    return req->retcode;
  }

  err = uv__wasi_host_io(UV__WASI_OP_GETNAMEINFO, &r, sizeof(r), NULL, 0,
                         UV__WASI_TOKEN(req));
  if (err < 0) {
    uv__req_unregister(loop, req);
    return uv__getaddrinfo_translate_error(err);
  }
  return 0;
}


/* uv_cancel() for requests the host carries out. */
int uv__wasi_cancel(uv_req_t* req) {
  struct { uint64_t token; } r;

  r.token = UV__WASI_TOKEN(req);
  if (uv__wasi_host_io(UV__WASI_OP_CANCEL, &r, sizeof(r), NULL, 0, 0) != 0)
    return UV_EBUSY;
  return 0;
}
