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

/* Terminals are the host's. The host says what a descriptor is (FDINFO),
 * switches the terminal's mode and reports its size; reading and writing
 * are ordinary stream I/O on the descriptor.
 */

#include "uv.h"
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>

/* The terminal whose mode was changed, for uv_tty_reset_mode(). */
static _Atomic int uv__wasi_tty_fd = -1;


uv_handle_type uv_guess_handle(uv_os_fd_t file) {
  int32_t req;
  uint32_t kind;

  if (file < 0)
    return UV_UNKNOWN_HANDLE;

  req = file;
  if (uv__wasi_host_io(UV__WASI_OP_FDINFO, &req, sizeof(req),
                       &kind, sizeof(kind), 0) != 0)
    return UV_UNKNOWN_HANDLE;

  switch (kind) {
  case UV__WASI_KIND_FILE: return UV_FILE;
  case UV__WASI_KIND_TTY: return UV_TTY;
  case UV__WASI_KIND_PIPE: return UV_NAMED_PIPE;
  case UV__WASI_KIND_LOCAL: return UV_NAMED_PIPE;
  case UV__WASI_KIND_TCP: return UV_TCP;
  case UV__WASI_KIND_UDP: return UV_UDP;
  default: return UV_UNKNOWN_HANDLE;
  }
}


int uv_tty_init(uv_loop_t* loop, uv_tty_t* tty, int fd, int unused) {
  uv_handle_type type;
  int saved_flags;
  int flags;
  int mode;
  (void) unused;

  type = uv_guess_handle(fd);
  if (type == UV_FILE || type == UV_UNKNOWN_HANDLE)
    return UV_EINVAL;

  do
    saved_flags = fcntl(fd, F_GETFL);
  while (saved_flags == -1 && errno == EINTR);

  if (saved_flags == -1)
    return UV__ERR(errno);
  mode = saved_flags & O_ACCMODE;

  uv__stream_init(loop, (uv_stream_t*) tty, UV_TTY);
  uv__nonblock(fd, 1);

  flags = 0;
  if (mode != O_WRONLY)
    flags |= UV_HANDLE_READABLE;
  if (mode != O_RDONLY)
    flags |= UV_HANDLE_WRITABLE;

  uv__stream_open((uv_stream_t*) tty, fd, flags);
  tty->mode = UV_TTY_MODE_NORMAL;

  return 0;
}


static int uv__wasi_tty_mode(int fd, uv_tty_mode_t mode) {
  struct { int32_t fd; uint32_t mode; } req;

  req.fd = fd;
  req.mode = mode;
  return uv__wasi_host_io(UV__WASI_OP_TTY_MODE, &req, sizeof(req),
                          NULL, 0, 0);
}


int uv_tty_set_mode(uv_tty_t* tty, uv_tty_mode_t mode) {
  int expected;
  int fd;
  int rc;

  if (tty->mode == (int) mode)
    return 0;

  fd = uv__stream_fd(tty);
  switch (mode) {
  case UV_TTY_MODE_NORMAL:
  case UV_TTY_MODE_RAW:
  case UV_TTY_MODE_IO:
    break;
  default:
    return UV_EINVAL;
  }

  rc = uv__wasi_tty_mode(fd, mode);
  if (rc)
    return rc;

  if (mode != UV_TTY_MODE_NORMAL) {
    expected = -1;
    atomic_compare_exchange_strong(&uv__wasi_tty_fd, &expected, fd);
  }
  tty->mode = mode;
  return 0;
}


int uv_tty_get_mode(const uv_tty_t* tty) {
  if (tty == NULL)
    return UV_EOF;
  if (tty->type != UV_TTY)
    return UV_EINVAL;
  return tty->mode;
}


int uv_tty_get_winsize(uv_tty_t* tty, int* width, int* height) {
  struct { int32_t cols; int32_t rows; } res;
  int32_t req;
  int rc;

  req = uv__stream_fd(tty);
  rc = uv__wasi_host_io(UV__WASI_OP_TTY_SIZE, &req, sizeof(req),
                        &res, sizeof(res), 0);
  if (rc)
    return rc;

  *width = res.cols;
  *height = res.rows;
  return 0;
}


int uv_tty_reset_mode(void) {
  int fd;

  fd = atomic_exchange(&uv__wasi_tty_fd, -1);
  if (fd == -1)
    return 0;
  return uv__wasi_tty_mode(fd, UV_TTY_MODE_NORMAL);
}


void uv_tty_set_vterm_state(uv_tty_vtermstate_t state) {
}


int uv_tty_get_vterm_state(uv_tty_vtermstate_t* state) {
  return UV_ENOTSUP;
}
