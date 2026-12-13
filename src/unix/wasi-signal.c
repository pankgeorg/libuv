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

/* Signals are the host's: while a handle watches signal N, the host reports
 * each delivery of N to the process as a WAKE event with value N. A signal
 * that no handle watches is ignored or has its default action, as the host
 * was last told. Numbers are Linux's at both ends.
 */

#include "uv.h"
#include "internal.h"

#include <assert.h>
#include <string.h>

#define UV__WASI_NSIG 65

static struct uv__queue uv__wasi_signal_handles = {
  &uv__wasi_signal_handles,
  &uv__wasi_signal_handles
};
static unsigned int uv__wasi_signal_watchers[UV__WASI_NSIG];
static unsigned char uv__wasi_signal_modes[UV__WASI_NSIG];
enum {
  UV__WASI_SIGNAL_WATCHED = 1,
  UV__WASI_SIGNAL_IGNORED = 2,
  UV__WASI_SIGNAL_DEFER_DEFAULT = 4,
  UV__WASI_SIGNAL_TERMINATE = 8
};
static int uv__wasi_signal_pending;


static int uv__wasi_signal_set(int signum, unsigned int mode) {
  struct { int32_t signum; uint32_t mode; } req;

  req.signum = signum;
  req.mode = mode;
  return uv__wasi_host_io(UV__WASI_OP_SIGNAL, &req, sizeof(req), NULL, 0, 0);
}


static int uv__wasi_signal_watch(int signum) {
  return uv__wasi_signal_set(signum, uv__wasi_signal_modes[signum] |
      (uv__wasi_signal_watchers[signum] ? UV__WASI_SIGNAL_WATCHED : 0));
}


static int uv__wasi_signal_mode(int signum, unsigned int bit, int enabled) {
  unsigned char old;
  int err;

  if (signum <= 0 || signum >= UV__WASI_NSIG)
    return UV_EINVAL;
  old = uv__wasi_signal_modes[signum];
  uv__wasi_signal_modes[signum] = enabled ? old | bit : old & ~bit;
  err = uv__wasi_signal_watch(signum);
  if (err)
    uv__wasi_signal_modes[signum] = old;
  return err;
}


int uv_wasi_signal_ignore(int signum, int ignore) {
  return uv__wasi_signal_mode(signum, UV__WASI_SIGNAL_IGNORED, ignore);
}


int uv_wasi_signal_is_ignored(int signum) {
  return signum > 0 && signum < UV__WASI_NSIG &&
         (uv__wasi_signal_modes[signum] & UV__WASI_SIGNAL_IGNORED) != 0;
}


int uv_wasi_signal_defer_default(int signum) {
  return uv__wasi_signal_mode(signum, UV__WASI_SIGNAL_DEFER_DEFAULT, 1);
}


int uv_wasi_signal_terminate(int signum) {
  if (signum <= 0 || signum >= UV__WASI_NSIG)
    return UV_EINVAL;
  return uv__wasi_signal_set(signum, UV__WASI_SIGNAL_TERMINATE);
}


void uv__signal_global_once_init(void) {
}


void uv__signal_cleanup(void) {
  int signum;

  for (signum = 1; signum < UV__WASI_NSIG; signum++)
    if (uv__wasi_signal_watchers[signum] != 0) {
      uv__wasi_signal_watchers[signum] = 0;
      uv__wasi_signal_watch(signum);
    }
}


void uv__signal_loop_cleanup(uv_loop_t* loop) {
  struct uv__queue* q;
  struct uv__queue* next;
  uv_signal_t* handle;

  for (q = uv__queue_head(&uv__wasi_signal_handles);
       q != &uv__wasi_signal_handles;
       q = next) {
    next = uv__queue_next(q);
    handle = uv__queue_data(q, uv_signal_t, tree_entry);
    if (handle->loop == loop)
      uv_signal_stop(handle);
  }
}


int uv_signal_init(uv_loop_t* loop, uv_signal_t* handle) {
  uv__handle_init(loop, (uv_handle_t*) handle, UV_SIGNAL);
  handle->signum = 0;
  handle->caught_signals = 0;
  handle->dispatched_signals = 0;
  return 0;
}


static int uv__signal_start(uv_signal_t* handle,
                            uv_signal_cb signal_cb,
                            int signum,
                            int oneshot) {
  int err;

  assert(!uv__is_closing(handle));

  if (signum <= 0 || signum >= UV__WASI_NSIG)
    return UV_EINVAL;

  if (signum == handle->signum) {
    handle->signal_cb = signal_cb;
    return 0;
  }

  if (handle->signum != 0)
    uv_signal_stop(handle);

  if (uv__wasi_signal_watchers[signum]++ == 0) {
    err = uv__wasi_signal_watch(signum);
    if (err) {
      uv__wasi_signal_watchers[signum]--;
      return err;
    }
  }

  handle->signum = signum;
  handle->signal_cb = signal_cb;
  if (oneshot)
    handle->flags |= UV_SIGNAL_ONE_SHOT;
  else
    handle->flags &= ~UV_SIGNAL_ONE_SHOT;
  /* tree_entry is libuv's red-black tree link; this list uses its first two
   * pointers. */
  uv__queue_insert_tail(&uv__wasi_signal_handles,
                        (struct uv__queue*) &handle->tree_entry);
  uv__handle_start(handle);
  return 0;
}


int uv_signal_start(uv_signal_t* handle, uv_signal_cb signal_cb, int signum) {
  return uv__signal_start(handle, signal_cb, signum, 0);
}


int uv_signal_start_oneshot(uv_signal_t* handle,
                            uv_signal_cb signal_cb,
                            int signum) {
  return uv__signal_start(handle, signal_cb, signum, 1);
}


static void uv__signal_stop(uv_signal_t* handle) {
  if (handle->signum == 0)
    return;

  uv__queue_remove((struct uv__queue*) &handle->tree_entry);
  if (--uv__wasi_signal_watchers[handle->signum] == 0)
    uv__wasi_signal_watch(handle->signum);
  handle->signum = 0;
  uv__handle_stop(handle);
}


int uv_signal_stop(uv_signal_t* handle) {
  assert(!uv__is_closing(handle));
  uv__signal_stop(handle);
  return 0;
}


void uv__signal_close(uv_signal_t* handle) {
  uv__signal_stop(handle);
}


void uv__wasi_signal_deliver(int signum) {
  struct uv__queue* q;
  uv_signal_t* handle;

  uv__queue_foreach(q, &uv__wasi_signal_handles) {
    handle = uv__queue_data(q, uv_signal_t, tree_entry);
    if (handle->signum == signum) {
      handle->caught_signals++;
      uv__wasi_signal_pending = 1;
    }
  }
}


int uv__wasi_signal_dispatch(uv_loop_t* loop) {
  struct uv__queue* q;
  struct uv__queue* next;
  uv_signal_t* handle;
  int signum;
  int n;

  if (!uv__wasi_signal_pending)
    return 0;

  uv__wasi_signal_pending = 0;
  n = 0;
  for (q = uv__queue_head(&uv__wasi_signal_handles);
       q != &uv__wasi_signal_handles;
       q = next) {
    next = uv__queue_next(q);
    handle = uv__queue_data(q, uv_signal_t, tree_entry);
    if (handle->caught_signals == handle->dispatched_signals)
      continue;
    if (handle->loop != loop) {
      uv__wasi_signal_pending = 1;
      continue;
    }
    signum = handle->signum;
    while (handle->dispatched_signals != handle->caught_signals &&
           handle->signum == signum) {
      handle->dispatched_signals++;
      if (handle->flags & UV_SIGNAL_ONE_SHOT) {
        handle->dispatched_signals = handle->caught_signals;
        uv_signal_stop(handle);
      }
      handle->signal_cb(handle, signum);
      n++;
    }
    /* The callbacks may have stopped or closed any handle. */
    next = uv__queue_head(&uv__wasi_signal_handles);
  }
  return n;
}
