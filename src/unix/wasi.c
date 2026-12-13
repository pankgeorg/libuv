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

/* Platform layer for WASI preview1 with the host interface of wasi-host.h.
 *
 * The poller keeps libuv's watcher model: each uv__io_t's interest is sent
 * to the host with POLL, and wait() reports readiness for watched
 * descriptors, completions of pending io calls, child exits, file system
 * events and wake-ups. Events that belong to another loop are kept in a
 * queue and delivered by the next poll of their loop. Synchronous
 * operations wait for their own completion, which no poll receives.
 */

#include "uv.h"
#include "internal.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wasi/api.h>

#define UV__WASI_EVENTS 64

/* Events received but not yet delivered. */
static uv__wasi_event_t* uv__wasi_kept;
static size_t uv__wasi_kept_count;
static size_t uv__wasi_kept_size;

/* What each descriptor's watch is at the host, as UV__WASI_POLL_* bits. */
static unsigned char* uv__wasi_watched;
static unsigned int uv__wasi_watched_size;


/* An event kind no host sends: a batch entry made void. */
#define UV__WASI_EV_VOID 0xffffffffu

/* The batch uv__io_poll is dispatching, so that objects going away during
 * a callback can void their entries in it. */
static uv__wasi_event_t* uv__wasi_batch;
static int uv__wasi_batch_len;


static void uv__wasi_keep(const uv__wasi_event_t* ev) {
  uv__wasi_event_t* p;
  size_t i;
  size_t n;

  /* Readiness is a level and a wake a flag: one kept copy of each holds. */
  if (ev->kind == UV__WASI_EV_READY || ev->kind == UV__WASI_EV_WAKE)
    for (i = 0; i < uv__wasi_kept_count; i++)
      if (uv__wasi_kept[i].kind == ev->kind &&
          uv__wasi_kept[i].token == ev->token &&
          (ev->kind == UV__WASI_EV_READY ||
           uv__wasi_kept[i].value == ev->value)) {
        uv__wasi_kept[i].value = ev->value;
        return;
      }

  if (uv__wasi_kept_count == uv__wasi_kept_size) {
    n = uv__wasi_kept_size ? 2 * uv__wasi_kept_size : 16;
    p = uv__reallocf(uv__wasi_kept, n * sizeof(*p));
    if (p == NULL)
      abort();
    uv__wasi_kept = p;
    uv__wasi_kept_size = n;
  }
  uv__wasi_kept[uv__wasi_kept_count++] = *ev;
}


void uv_wasi_signal_flush(uv_signal_t* handle) {
  uv__wasi_event_t local[UV__WASI_EVENTS];
  uv__wasi_event_t* events = local;
  uint32_t cap = UV__WASI_EVENTS;
  int i;
  int n;

  /* A full batch may contain level-triggered readiness. Increase capacity
   * until the synchronous snapshot fits, even if those fds stay ready. */
  for (;;) {
    n = uv__wasi_host_wait(0, events, cap, 0);
    if (n < 0)
      abort();
    for (i = 0; i < n; i++)
      if (events[i].kind == UV__WASI_EV_WAKE && events[i].value != 0)
        uv__wasi_signal_deliver((int) events[i].value);
      else
        uv__wasi_keep(&events[i]);
    if (n < (int) cap)
      break;
    if (cap > INT_MAX / 2 || cap > SIZE_MAX / sizeof(*events) / 2)
      abort();
    cap *= 2;
    if (events != local)
      uv__free(events);
    events = uv__malloc(cap * sizeof(*events));
    if (events == NULL)
      abort();
  }
  if (events != local)
    uv__free(events);

  if (handle != NULL)
    while (handle->dispatched_signals != handle->caught_signals) {
      handle->dispatched_signals++;
      handle->signal_cb(handle, handle->signum);
    }
}


/* Voids the entries of the batch being dispatched that carry token with
 * one of the kinds in mask (bits 1 << kind). */
static void uv__wasi_void_batch(uint64_t token, unsigned int mask) {
  int i;

  for (i = 0; i < uv__wasi_batch_len; i++)
    if (uv__wasi_batch[i].token == token &&
        uv__wasi_batch[i].kind < 32 &&
        (mask & (1u << uv__wasi_batch[i].kind)))
      uv__wasi_batch[i].kind = UV__WASI_EV_VOID;
}


/* Drops the events for a token whose object is going away: at the host,
 * kept, and in the batch being dispatched. */
void uv__wasi_forget(void* object) {
  struct { uint64_t token; } req;
  size_t i;
  size_t j;

  req.token = UV__WASI_TOKEN(object);
  uv__wasi_host_io(UV__WASI_OP_FORGET, &req, sizeof(req), NULL, 0, 0);
  for (i = 0, j = 0; i < uv__wasi_kept_count; i++)
    if (uv__wasi_kept[i].token != req.token ||
        uv__wasi_kept[i].kind == UV__WASI_EV_READY ||
        uv__wasi_kept[i].kind == UV__WASI_EV_WAKE)
      uv__wasi_kept[j++] = uv__wasi_kept[i];
  uv__wasi_kept_count = j;
  uv__wasi_void_batch(req.token,
                      (1u << UV__WASI_EV_DONE) | (1u << UV__WASI_EV_EXIT) |
                      (1u << UV__WASI_EV_FS));
}


int uv__wasi_io_sync(uint32_t op,
                     const void* req,
                     size_t req_len,
                     void* res,
                     size_t res_cap,
                     uint64_t* value) {
  uint64_t token;

  token = UV__WASI_TOKEN(&token);
  return uv__wasi_io_sync_token(op, req, req_len, res, res_cap, token, value);
}


int uv__wasi_io_sync_token(uint32_t op,
                           const void* req,
                           size_t req_len,
                           void* res,
                           size_t res_cap,
                           uint64_t token,
                           uint64_t* value) {
  uv__wasi_event_t ev;
  int n;
  int r;

  r = uv__wasi_host_io(op | UV__WASI_IO_SYNC, req, req_len, res, res_cap,
                       token);
  if (r != UV__WASI_IO_PENDING) {
    if (value != NULL)
      *value = 0;
    return r;
  }

  do
    n = uv__wasi_host_wait(UINT64_MAX, &ev, 1, token);
  while (n == 0);
  if (n < 0)
    return n;
  if (ev.token != token)
    abort();
  if (value != NULL)
    *value = ev.value;
  return ev.status;
}


int uv__platform_loop_init(uv_loop_t* loop) {
  return 0;
}


void uv__platform_loop_delete(uv_loop_t* loop) {
}


static unsigned int uv__wasi_poll_bits(unsigned int events) {
  unsigned int bits;

  bits = 0;
  if (events & (POLLIN | UV__POLLPRI | UV__POLLRDHUP))
    bits |= UV__WASI_POLL_IN;
  if (events & POLLOUT)
    bits |= UV__WASI_POLL_OUT;
  return bits;
}


static unsigned int uv__wasi_revents(uint64_t bits) {
  unsigned int revents;

  revents = 0;
  if (bits & UV__WASI_POLL_IN)
    revents |= POLLIN;
  if (bits & UV__WASI_POLL_OUT)
    revents |= POLLOUT;
  if (bits & UV__WASI_POLL_ERR)
    revents |= POLLERR;
  if (bits & UV__WASI_POLL_HUP)
    revents |= POLLHUP;
  return revents;
}


static void uv__wasi_watch(int fd, unsigned int bits) {
  struct { int32_t fd; uint32_t events; } req;
  unsigned char* p;
  unsigned int n;

  if ((unsigned int) fd >= uv__wasi_watched_size) {
    if (bits == 0)
      return;
    n = uv__wasi_watched_size ? uv__wasi_watched_size : 64;
    while (n <= (unsigned int) fd)
      n *= 2;
    p = uv__reallocf(uv__wasi_watched, n);
    if (p == NULL)
      abort();
    memset(p + uv__wasi_watched_size, 0, n - uv__wasi_watched_size);
    uv__wasi_watched = p;
    uv__wasi_watched_size = n;
  }

  if (uv__wasi_watched[fd] == bits)
    return;

  req.fd = fd;
  req.events = bits;
  if (uv__wasi_host_io(UV__WASI_OP_POLL, &req, sizeof(req), NULL, 0, 0) == 0)
    uv__wasi_watched[fd] = bits;
  else
    uv__wasi_watched[fd] = 0;
}


void uv__platform_invalidate_fd(uv_loop_t* loop, int fd) {
  size_t i;
  size_t j;

  assert(fd >= 0);
  uv__wasi_watch(fd, 0);
  for (i = 0, j = 0; i < uv__wasi_kept_count; i++)
    if (uv__wasi_kept[i].kind != UV__WASI_EV_READY ||
        uv__wasi_kept[i].token != UV__WASI_FD_TOKEN(fd))
      uv__wasi_kept[j++] = uv__wasi_kept[i];
  uv__wasi_kept_count = j;
  uv__wasi_void_batch(UV__WASI_FD_TOKEN(fd), 1u << UV__WASI_EV_READY);
}


int uv__io_check_fd(uv_loop_t* loop, int fd) {
  struct { int32_t fd; } req;
  uint32_t kind;
  int r;

  req.fd = fd;
  r = uv__wasi_host_io(UV__WASI_OP_FDINFO, &req, sizeof(req),
                       &kind, sizeof(kind), 0);
  if (r < 0)
    return r;
  if (kind == UV__WASI_KIND_FILE)
    return UV_EINVAL;
  return 0;
}


/* The loop an event belongs to, or NULL for any loop. */
static uv_loop_t* uv__wasi_event_loop(const uv__wasi_event_t* ev) {
  uv_req_t* req;

  switch (ev->kind) {
  case UV__WASI_EV_DONE:
    req = (uv_req_t*) (uintptr_t) ev->token;
    switch (req->type) {
    case UV_GETADDRINFO:
      return ((uv_getaddrinfo_t*) req)->loop;
    case UV_GETNAMEINFO:
      return ((uv_getnameinfo_t*) req)->loop;
    default:
      return NULL;
    }
  case UV__WASI_EV_EXIT:
    return ((uv_handle_t*) (uintptr_t) ev->token)->loop;
  case UV__WASI_EV_FS:
    return ((uv_handle_t*) (uintptr_t) ev->token)->loop;
  default:
    return NULL;
  }
}


/* Delivers one event to `loop`. Returns 1 if it was a user-visible event. */
static int uv__wasi_dispatch(uv_loop_t* loop, const uv__wasi_event_t* ev) {
  uv__io_t* w;
  uv_req_t* req;
  unsigned int revents;
  int fd;

  switch (ev->kind) {
  case UV__WASI_EV_WAKE:
    return 0;

  case UV__WASI_EV_READY:
    fd = UV__WASI_TOKEN_FD(ev->token);
    if (fd < 0 || (unsigned) fd >= loop->nwatchers ||
        loop->watchers[fd] == NULL) {
      if ((unsigned) fd < uv__wasi_watched_size && fd >= 0)
        uv__wasi_watch(fd, 0);
      return 0;
    }
    w = loop->watchers[fd];
    revents = uv__wasi_revents(ev->value) & (w->pevents | POLLERR | POLLHUP);
    if (revents == 0)
      return 0;
    uv__metrics_update_idle_time(loop);
    w->cb(loop, w, revents);
    return 1;

  case UV__WASI_EV_DONE:
    req = (uv_req_t*) (uintptr_t) ev->token;
    uv__metrics_update_idle_time(loop);
    switch (req->type) {
    case UV_GETADDRINFO:
      uv__wasi_getaddrinfo_done((uv_getaddrinfo_t*) req, ev);
      return 1;
    case UV_GETNAMEINFO:
      uv__wasi_getnameinfo_done((uv_getnameinfo_t*) req, ev);
      return 1;
    default:
      return 0;
    }

  case UV__WASI_EV_EXIT:
    uv__metrics_update_idle_time(loop);
    uv__wasi_process_exit((uv_process_t*) (uintptr_t) ev->token, ev);
    return 1;

  case UV__WASI_EV_FS:
    uv__metrics_update_idle_time(loop);
    uv__wasi_fs_event((uv_fs_event_t*) (uintptr_t) ev->token, ev);
    return 1;
  }

  return 0;
}


/* Async handles whose pending flag is set. Checked on every poll so that a
 * wake consumed by another loop's poll is not lost. */
static int uv__wasi_async_pending(uv_loop_t* loop) {
  struct uv__queue* q;
  uv_async_t* h;

  uv__queue_foreach(q, &loop->async_handles) {
    h = uv__queue_data(q, uv_async_t, queue);
    if (atomic_load_explicit((_Atomic int*) &h->pending,
                             memory_order_relaxed) != 0)
      return 1;
  }
  return 0;
}


void uv__io_poll(uv_loop_t* loop, int timeout) {
  uv__loop_internal_fields_t* lfields;
  uv__wasi_event_t events[UV__WASI_EVENTS];
  uv__wasi_event_t* outer_batch;
  uv__wasi_event_t ev;
  struct uv__queue* q;
  uv__io_t* w;
  uint64_t deadline;
  uint64_t time_base;
  unsigned int fd;
  uv_loop_t* owner;
  int outer_batch_len;
  int may_suspend;
  int nevents;
  int user_timeout;
  int reset_timeout;
  size_t i;
  size_t j;
  int n;
  int k;

  lfields = uv__get_internal_fields(loop);
  may_suspend = uv__wasi_may_suspend;
  uv__wasi_may_suspend = 0;

  while (!uv__queue_empty(&loop->watcher_queue)) {
    q = uv__queue_head(&loop->watcher_queue);
    uv__queue_remove(q);
    uv__queue_init(q);

    w = uv__queue_data(q, uv__io_t, watcher_queue);
    assert(w->pevents != 0);
    assert(w->fd >= 0);
    assert(w->fd < (int) loop->nwatchers);

    uv__wasi_watch(w->fd, uv__wasi_poll_bits(w->pevents));
    w->events = w->pevents;
  }

  /* Watches whose uv__io_t stopped (uv__io_stop does not tell the
   * backend). */
  for (fd = 0; fd < uv__wasi_watched_size; fd++)
    if (uv__wasi_watched[fd] != 0 &&
        (fd >= loop->nwatchers || loop->watchers[fd] == NULL))
      uv__wasi_watch(fd, 0);

  /* Thread pool work runs here, on the loop's thread. */
  if (uv__work_run_queued() > 0)
    timeout = 0;

  if (uv__wasi_async_pending(loop))
    timeout = 0;

  assert(timeout >= -1);
  time_base = loop->time;

  if (lfields->flags & UV_METRICS_IDLE_TIME) {
    reset_timeout = 1;
    user_timeout = timeout;
    timeout = 0;
  } else {
    reset_timeout = 0;
    user_timeout = 0;
  }

  for (;;) {
    if (timeout != 0)
      uv__metrics_set_provider_entry_time(loop);
    lfields->current_timeout = timeout;

    nevents = 0;

    /* Kept events of this loop first; then whatever the host has. */
    n = 0;
    for (i = 0, j = 0; i < uv__wasi_kept_count; i++) {
      owner = uv__wasi_event_loop(&uv__wasi_kept[i]);
      if ((owner == NULL || owner == loop) && n < UV__WASI_EVENTS)
        events[n++] = uv__wasi_kept[i];
      else
        uv__wasi_kept[j++] = uv__wasi_kept[i];
    }
    uv__wasi_kept_count = j;

    if (n > 0 || timeout == 0)
      deadline = 0;
    else if (timeout == -1)
      deadline = UINT64_MAX;
    else
      deadline = uv__hrtime(UV_CLOCK_PRECISE) + (uint64_t) timeout * 1000000;

    /* One take from the host per poll, so that it reports a descriptor's
     * readiness at most once: what the yield gave, or else the wait's. */
    k = 0;
    if (may_suspend && n < UV__WASI_EVENTS) {
      k = uv__wasi_host_yield(events + n, UV__WASI_EVENTS - n);
      if (k < 0)
        abort();
      n += k;
    }
    if (k == 0 && n < UV__WASI_EVENTS) {
      k = uv__wasi_host_wait(deadline, events + n, UV__WASI_EVENTS - n, 0);
      if (k < 0)
        abort();
      n += k;
    }

    SAVE_ERRNO(uv__update_time(loop));

    /* Account for signals before any callback can change a disposition. */
    for (k = 0; k < n; k++)
      if (events[k].kind == UV__WASI_EV_WAKE && events[k].value != 0)
        uv__wasi_signal_deliver((int) events[k].value);

    /* A callback may run another loop, whose poll dispatches its own
     * batch. */
    outer_batch = uv__wasi_batch;
    outer_batch_len = uv__wasi_batch_len;
    uv__wasi_batch = events;
    uv__wasi_batch_len = n;
    for (k = 0; k < n; k++) {
      ev = events[k];
      if (ev.kind == UV__WASI_EV_VOID)
        continue;
      owner = uv__wasi_event_loop(&ev);
      if (owner != NULL && owner != loop) {
        uv__wasi_keep(&ev);
        continue;
      }
      nevents += uv__wasi_dispatch(loop, &ev);
      if (ev.kind == UV__WASI_EV_WAKE)
        nevents++;
    }
    uv__wasi_batch = outer_batch;
    uv__wasi_batch_len = outer_batch_len;

    /* The async scan also runs the thread pool's completions. */
    if (loop->async_io_watcher.fd != -1 && uv__wasi_async_pending(loop)) {
      uv__metrics_update_idle_time(loop);
      loop->async_io_watcher.cb(loop, &loop->async_io_watcher, POLLIN);
      nevents++;
    }
    nevents += uv__wasi_signal_dispatch(loop);

    uv__metrics_inc_events(loop, nevents);
    if (reset_timeout != 0) {
      timeout = user_timeout;
      reset_timeout = 0;
      uv__metrics_inc_events_waiting(loop, nevents);
      if (nevents == 0 && timeout != 0)
        continue;
    }

    if (nevents != 0)
      return;

    if (timeout == 0)
      return;

    if (timeout == -1)
      continue;

    assert(timeout > 0);
    if (loop->time - time_base >= (uint64_t) timeout)
      return;
    timeout -= loop->time - time_base;
    time_base = loop->time;
  }
}


/* System information. */

static int uv__wasi_sysinfo(uv__wasi_sysinfo_t* info) {
  memset(info, 0, sizeof(*info));
  return uv__wasi_host_io(UV__WASI_OP_SYSINFO, NULL, 0,
                          info, sizeof(*info), 0);
}


uv_pid_t uv__wasi_getpid(void) {
  uv__wasi_sysinfo_t info;

  if (uv__wasi_sysinfo(&info))
    return 1;
  return info.pid;
}


uv_pid_t uv__wasi_getppid(void) {
  uv__wasi_sysinfo_t info;

  if (uv__wasi_sysinfo(&info))
    return 0;
  return info.ppid;
}


int uv__wasi_gethostname(char* buf, size_t size) {
  uv__wasi_sysinfo_t info;
  size_t n;

  if (uv__wasi_sysinfo(&info)) {
    errno = ENOSYS;
    return -1;
  }
  n = strnlen(info.hostname, sizeof(info.hostname));
  if (n + 1 > size) {
    errno = ENAMETOOLONG;
    return -1;
  }
  memcpy(buf, info.hostname, n);
  buf[n] = '\0';
  return 0;
}


int uv__wasi_ncpu(void) {
  uv__wasi_sysinfo_t info;

  if (uv__wasi_sysinfo(&info) || info.ncpu == 0)
    return 1;
  return info.ncpu;
}


/* The program is the module the host runs, which WASI names only as
 * argv[0]. */
int uv_exepath(char* buffer, size_t* size) {
  __wasi_size_t argc;
  __wasi_size_t argv_size;
  uint8_t** argv;
  uint8_t* buf;
  size_t n;

  if (buffer == NULL || size == NULL || *size == 0)
    return UV_EINVAL;

  if (__wasi_args_sizes_get(&argc, &argv_size) != 0 || argc == 0)
    return UV_ENOSYS;
  argv = uv__malloc((argc + 1) * sizeof(*argv));
  buf = uv__malloc(argv_size);
  if (argv == NULL || buf == NULL) {
    uv__free(argv);
    uv__free(buf);
    return UV_ENOMEM;
  }
  if (__wasi_args_get(argv, buf) != 0) {
    uv__free(argv);
    uv__free(buf);
    return UV_ENOSYS;
  }
  n = strlen((char*) argv[0]);
  if (n > *size - 1)
    n = *size - 1;
  memcpy(buffer, argv[0], n);
  buffer[n] = '\0';
  *size = n;
  uv__free(argv);
  uv__free(buf);
  return 0;
}


void uv_loadavg(double avg[3]) {
  uv__wasi_sysinfo_t info;

  if (uv__wasi_sysinfo(&info)) {
    avg[0] = avg[1] = avg[2] = 0;
    return;
  }
  avg[0] = info.loadavg[0];
  avg[1] = info.loadavg[1];
  avg[2] = info.loadavg[2];
}


uint64_t uv_get_free_memory(void) {
  uv__wasi_sysinfo_t info;
  return uv__wasi_sysinfo(&info) ? 0 : info.free_memory;
}


uint64_t uv_get_total_memory(void) {
  uv__wasi_sysinfo_t info;
  return uv__wasi_sysinfo(&info) ? 0 : info.total_memory;
}


/* The module can grow linear memory to the limit of its address space. */
uint64_t uv_get_constrained_memory(void) {
  uv__wasi_sysinfo_t info;
  return uv__wasi_sysinfo(&info) ? 0 : info.constrained_memory;
}


uint64_t uv_get_available_memory(void) {
  uint64_t constrained;
  uint64_t total;

  total = uv_get_free_memory();
  constrained = uv_get_constrained_memory();
  if (constrained != 0 && constrained < total)
    return constrained;
  return total;
}


int uv_resident_set_memory(size_t* rss) {
  uv__wasi_sysinfo_t info;
  int r;

  r = uv__wasi_sysinfo(&info);
  if (r)
    return r;
  *rss = info.rss;
  return 0;
}


int uv_uptime(double* uptime) {
  uv__wasi_sysinfo_t info;
  int r;

  r = uv__wasi_sysinfo(&info);
  if (r)
    return r;
  *uptime = info.uptime_ms / 1e3;
  return 0;
}


int uv_cpu_info(uv_cpu_info_t** cpu_infos, int* count) {
  uv_cpu_info_t* cpus;
  int n;
  int i;

  n = uv__wasi_ncpu();
  cpus = uv__calloc(n, sizeof(*cpus));
  if (cpus == NULL)
    return UV_ENOMEM;
  for (i = 0; i < n; i++) {
    cpus[i].model = uv__strdup("wasm");
    if (cpus[i].model == NULL) {
      uv_free_cpu_info(cpus, i);
      return UV_ENOMEM;
    }
  }
  *cpu_infos = cpus;
  *count = n;
  return 0;
}


/* The host's interface table, allocated with uv__malloc; the entries
 * follow an 8-byte header. */
static int uv__wasi_ifaddrs(void** table, uv__wasi_ifaddr_t** entries) {
  uint32_t count;
  size_t cap;
  void* buf;
  int r;

  cap = 16;
  for (;;) {
    buf = uv__malloc(8 + cap * sizeof(uv__wasi_ifaddr_t));
    if (buf == NULL)
      return UV_ENOMEM;
    r = uv__wasi_host_io(UV__WASI_OP_IFADDRS, NULL, 0, buf,
                         8 + cap * sizeof(uv__wasi_ifaddr_t), 0);
    if (r < 0) {
      uv__free(buf);
      return r;
    }
    memcpy(&count, buf, sizeof(count));
    if (count <= cap)
      break;
    uv__free(buf);
    cap = count;
  }
  *table = buf;
  *entries = (uv__wasi_ifaddr_t*) ((char*) buf + 8);
  return (int) count;
}


int uv_interface_addresses(uv_interface_address_t** addresses, int* count) {
  uv_interface_address_t* out;
  uv__wasi_ifaddr_t* e;
  void* table;
  size_t len;
  int n;
  int i;

  *addresses = NULL;
  *count = 0;
  n = uv__wasi_ifaddrs(&table, &e);
  if (n < 0)
    return n;
  if (n == 0) {
    uv__free(table);
    return 0;
  }
  out = uv__calloc(n, sizeof(*out));
  if (out == NULL) {
    uv__free(table);
    return UV_ENOMEM;
  }
  for (i = 0; i < n; i++) {
    out[i].name = uv__strndup(e[i].name, sizeof(e[i].name));
    if (out[i].name == NULL) {
      uv_free_interface_addresses(out, i);
      uv__free(table);
      return UV_ENOMEM;
    }
    memcpy(out[i].phys_addr, e[i].phys, sizeof(out[i].phys_addr));
    out[i].is_internal = (e[i].flags & UV__WASI_IF_INTERNAL) != 0;
    len = sizeof(out[i].address);
    uv__wasi_addr_to_sockaddr(&e[i].addr, &out[i].address, &len);
    len = sizeof(out[i].netmask);
    uv__wasi_addr_to_sockaddr(&e[i].netmask, &out[i].netmask, &len);
  }
  uv__free(table);
  *addresses = out;
  *count = n;
  return 0;
}


/* The name of interface `index` into name (at least UV_IF_NAMESIZE bytes),
 * or 0 if there is none. Returns 0 or a UV_E* error. */
static int uv__wasi_if_lookup(unsigned int* index, char* name) {
  uv__wasi_ifaddr_t* e;
  void* table;
  int n;
  int i;

  n = uv__wasi_ifaddrs(&table, &e);
  if (n < 0)
    return n;
  for (i = 0; i < n; i++)
    if (*index != 0 ? e[i].index == *index
                    : strncmp(e[i].name, name, sizeof(e[i].name)) == 0)
      break;
  if (i == n) {
    uv__free(table);
    return UV_ENXIO;
  }
  *index = e[i].index;
  memcpy(name, e[i].name, sizeof(e[i].name));
  name[sizeof(e[i].name)] = '\0';
  uv__free(table);
  return 0;
}


int uv_if_indextoname(unsigned int ifindex, char* buffer, size_t* size) {
  char name[UV_IF_NAMESIZE + 1];
  size_t len;
  int r;

  if (buffer == NULL || size == NULL || *size == 0)
    return UV_EINVAL;
  if (ifindex == 0)
    return UV_ENXIO;
  r = uv__wasi_if_lookup(&ifindex, name);
  if (r)
    return r;
  len = strlen(name);
  if (*size <= len) {
    *size = len + 1;
    return UV_ENOBUFS;
  }
  memcpy(buffer, name, len + 1);
  *size = len;
  return 0;
}


int uv_if_indextoiid(unsigned int ifindex, char* buffer, size_t* size) {
  return uv_if_indextoname(ifindex, buffer, size);
}


unsigned int uv__wasi_if_nametoindex(const char* name) {
  char buf[UV_IF_NAMESIZE + 1];
  unsigned int index;
  int r;

  if (strlen(name) >= UV_IF_NAMESIZE) {
    errno = ENODEV;
    return 0;
  }
  strcpy(buf, name);
  index = 0;
  r = uv__wasi_if_lookup(&index, buf);
  if (r) {
    errno = r == UV_ENXIO ? ENODEV : -r;
    return 0;
  }
  return index;
}


void uv_free_interface_addresses(uv_interface_address_t* addresses,
                                 int count) {
  int i;

  for (i = 0; i < count; i++)
    uv__free(addresses[i].name);
  uv__free(addresses);
}


/* File system events, from the host's file watcher. */

int uv_fs_event_init(uv_loop_t* loop, uv_fs_event_t* handle) {
  uv__handle_init(loop, (uv_handle_t*) handle, UV_FS_EVENT);
  handle->path = NULL;
  handle->cb = NULL;
  return 0;
}


size_t uv_wasi_fs_event_count;


int uv_fs_event_start(uv_fs_event_t* handle,
                      uv_fs_event_cb cb,
                      const char* path,
                      unsigned int flags) {
  struct { uintptr_t path; size_t path_len; uint32_t flags; } req;
  int r;

  if (uv__is_active(handle))
    return UV_EINVAL;
  if (path[0] == '\0')
    return UV_ENOENT;

  handle->path = uv__strdup(path);
  if (handle->path == NULL)
    return UV_ENOMEM;

  req.path = (uintptr_t) path;
  req.path_len = strlen(path);
  req.flags = (flags & UV_FS_EVENT_RECURSIVE) ? 1 : 0;
  r = uv__wasi_host_io(UV__WASI_OP_FS_WATCH, &req, sizeof(req), NULL, 0,
                       UV__WASI_TOKEN(handle));
  if (r < 0) {
    uv__free(handle->path);
    handle->path = NULL;
    return r;
  }

  handle->cb = cb;
  uv_wasi_fs_event_count++;
  uv__handle_start(handle);
  return 0;
}


int uv_fs_event_stop(uv_fs_event_t* handle) {
  if (!uv__is_active(handle))
    return 0;

  uv_wasi_fs_event_count--;
  uv__wasi_forget(handle);
  uv__free(handle->path);
  handle->path = NULL;
  uv__handle_stop(handle);
  return 0;
}


void uv__fs_event_close(uv_fs_event_t* handle) {
  uv_fs_event_stop(handle);
}


void uv__wasi_fs_event(uv_fs_event_t* handle, const uv__wasi_event_t* ev) {
  struct { uint64_t token; } req;
  char name[UV__PATH_MAX];
  const char* filename;
  int events;
  int r;

  if (!uv__is_active(handle))
    return;

  if (ev->status < 0) {
    handle->cb(handle, NULL, 0, ev->status);
    return;
  }

  filename = NULL;
  if (ev->status > 0) {
    req.token = ev->token;
    r = uv__wasi_host_io(UV__WASI_OP_TAKE, &req, sizeof(req),
                         name, sizeof(name) - 1, 0);
    if (r == 0) {
      name[ev->status < (int) sizeof(name) ? ev->status : 0] = '\0';
      filename = name;
    }
  }

  events = 0;
  if (ev->value & UV__WASI_FS_RENAME)
    events |= UV_RENAME;
  if (ev->value & UV__WASI_FS_CHANGE)
    events |= UV_CHANGE;
  handle->cb(handle, filename, events, 0);
}
