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

/* Child processes, started by the host. The child's stdio are descriptors
 * of the module (files, pipe ends, sockets, the host's own stdio); the host
 * connects them to the child. Exit is reported by an EXIT event.
 */

#include "uv.h"
#include "internal.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int uv__process_init(uv_loop_t* loop) {
  int err;

  err = uv_signal_init(loop, &loop->child_watcher);
  if (err)
    return err;
  uv__handle_unref(&loop->child_watcher);
  loop->child_watcher.flags |= UV_HANDLE_INTERNAL;
  return 0;
}


static int uv__process_init_stdio(uv_stdio_container_t* container,
                                  int fds[2]) {
  int mask;
  int fd;

  mask = UV_IGNORE | UV_CREATE_PIPE | UV_INHERIT_FD | UV_INHERIT_STREAM;

  switch (container->flags & mask) {
  case UV_IGNORE:
    return 0;

  case UV_CREATE_PIPE:
    assert(container->data.stream != NULL);
    if (container->data.stream->type != UV_NAMED_PIPE)
      return UV_EINVAL;
    return uv_socketpair(SOCK_STREAM, 0, fds, 0, 0);

  case UV_INHERIT_FD:
  case UV_INHERIT_STREAM:
    if (container->flags & UV_INHERIT_FD)
      fd = container->data.file;
    else
      fd = uv__stream_fd(container->data.stream);

    if (fd == -1)
      return UV_EINVAL;

    fds[1] = fd;
    return 0;

  default:
    assert(0 && "Unexpected flags");
    return UV_EINVAL;
  }
}


static int uv__process_open_stream(uv_stdio_container_t* container,
                                   int pipefds[2]) {
  int flags;
  int err;

  if (!(container->flags & UV_CREATE_PIPE) || pipefds[0] < 0)
    return 0;

  err = uv__close(pipefds[1]);
  if (err != 0)
    abort();

  pipefds[1] = -1;
  uv__nonblock(pipefds[0], 1);

  flags = 0;
  if (container->flags & UV_WRITABLE_PIPE)
    flags |= UV_HANDLE_READABLE;
  if (container->flags & UV_READABLE_PIPE)
    flags |= UV_HANDLE_WRITABLE;

  return uv__stream_open(container->data.stream, pipefds[0], flags);
}


static void uv__process_close_stream(uv_stdio_container_t* container) {
  if (!(container->flags & UV_CREATE_PIPE))
    return;
  uv__stream_close(container->data.stream);
}


static size_t uv__process_count(char** list) {
  size_t n;

  n = 0;
  if (list != NULL)
    while (list[n] != NULL)
      n++;
  return n;
}


int uv_spawn(uv_loop_t* loop,
             uv_process_t* process,
             const uv_process_options_t* options) {
  uv__wasi_spawn_req_t req;
  uv__wasi_stdio_t stdio_storage[8];
  uv__wasi_stdio_t* stdio;
  int pipes_storage[8][2];
  int (*pipes)[2];
  int stdio_count;
  uint64_t pid;
  int exec_errorno;
  int err;
  int i;

  uv__handle_init(loop, (uv_handle_t*)process, UV_PROCESS);
  uv__queue_init(&process->queue);
  process->status = 0;
  process->pid = 0;

  if (options->cpumask != NULL)
    return UV_ENOTSUP;

  assert(options->file != NULL);
  assert(!(options->flags & ~(UV_PROCESS_DETACHED |
                              UV_PROCESS_SETGID |
                              UV_PROCESS_SETUID |
                              UV_PROCESS_WINDOWS_FILE_PATH_EXACT_NAME |
                              UV_PROCESS_WINDOWS_HIDE |
                              UV_PROCESS_WINDOWS_HIDE_CONSOLE |
                              UV_PROCESS_WINDOWS_HIDE_GUI |
                              UV_PROCESS_WINDOWS_VERBATIM_ARGUMENTS)));

  stdio_count = options->stdio_count;
  if (stdio_count < 3)
    stdio_count = 3;

  err = UV_ENOMEM;
  pipes = pipes_storage;
  stdio = stdio_storage;
  if (stdio_count > (int) ARRAY_SIZE(pipes_storage)) {
    pipes = uv__malloc(stdio_count * sizeof(*pipes));
    stdio = uv__malloc(stdio_count * sizeof(*stdio));
  }
  if (pipes == NULL || stdio == NULL)
    goto error;

  for (i = 0; i < stdio_count; i++) {
    pipes[i][0] = -1;
    pipes[i][1] = -1;
  }

  for (i = 0; i < options->stdio_count; i++) {
    err = uv__process_init_stdio(options->stdio + i, pipes[i]);
    if (err)
      goto error;
  }

  for (i = 0; i < stdio_count; i++) {
    stdio[i].mode = pipes[i][1] >= 0 ? UV__WASI_STDIO_FD
                                     : UV__WASI_STDIO_IGNORE;
    stdio[i].fd = pipes[i][1];
  }

  memset(&req, 0, sizeof(req));
  req.file = (uintptr_t) options->file;
  req.argv = (uintptr_t) options->args;
  req.argc = uv__process_count(options->args);
  /* As execvp: without options->env the child gets this program's
   * environment, which may differ from the host process's. */
  req.env = (uintptr_t) (options->env != NULL ? options->env : environ);
  req.envc = uv__process_count((char**) req.env);
  req.cwd = (uintptr_t) (options->cwd != NULL && options->cwd[0] != '\0'
                         ? options->cwd : ".");
  req.stdio = (uintptr_t) stdio;
  req.stdio_count = stdio_count;
  req.flags = UV__WASI_SPAWN_ENV;
  if (options->flags & UV_PROCESS_DETACHED)
    req.flags |= UV__WASI_SPAWN_DETACHED;
  if (options->flags & (UV_PROCESS_WINDOWS_HIDE |
                        UV_PROCESS_WINDOWS_HIDE_CONSOLE |
                        UV_PROCESS_WINDOWS_HIDE_GUI))
    req.flags |= UV__WASI_SPAWN_HIDE;
  if (options->flags & UV_PROCESS_WINDOWS_VERBATIM_ARGUMENTS)
    req.flags |= UV__WASI_SPAWN_VERBATIM;
  req.uid = (options->flags & UV_PROCESS_SETUID) ? options->uid : UINT32_MAX;
  req.gid = (options->flags & UV_PROCESS_SETGID) ? options->gid : UINT32_MAX;
  req.exit_token = UV__WASI_TOKEN(process);

  exec_errorno = uv__wasi_io_sync(UV__WASI_OP_SPAWN, &req, sizeof(req),
                                  NULL, 0, &pid);

  if (exec_errorno == 0) {
    process->pid = (int) pid;
    process->exit_cb = options->exit_cb;
    uv__queue_insert_tail(&loop->process_handles, &process->queue);
    uv__handle_start(process);
  }

  for (i = 0; i < options->stdio_count; i++) {
    err = uv__process_open_stream(options->stdio + i, pipes[i]);
    if (err == 0)
      continue;

    while (i--)
      uv__process_close_stream(options->stdio + i);

    goto error;
  }

  if (pipes != pipes_storage) {
    uv__free(pipes);
    uv__free(stdio);
  }

  return exec_errorno;

error:
  if (pipes != NULL) {
    for (i = 0; i < stdio_count; i++) {
      if (i < options->stdio_count)
        if (options->stdio[i].flags & (UV_INHERIT_FD | UV_INHERIT_STREAM))
          continue;
      if (pipes[i][0] != -1)
        uv__close_nocheckstdio(pipes[i][0]);
      if (pipes[i][1] != -1)
        uv__close_nocheckstdio(pipes[i][1]);
    }
  }
  if (pipes != pipes_storage) {
    uv__free(pipes);
    uv__free(stdio);
  }

  return err;
}


void uv__wasi_process_exit(uv_process_t* process, const uv__wasi_event_t* ev) {
  if (!uv__is_active(process))
    return;

  process->status = ev->status;
  uv__queue_remove(&process->queue);
  uv__queue_init(&process->queue);
  uv__handle_stop(process);

  if (process->exit_cb == NULL)
    return;

  process->exit_cb(process, ev->status, (int) ev->value);
}


int uv_process_kill(uv_process_t* process, int signum) {
  if (process->pid == 0)
    return UV_ESRCH;
  return uv_kill(process->pid, signum);
}


int uv_kill(int pid, int signum) {
  struct { int32_t pid; int32_t signum; } req;

  if (signum < 0 || signum >= 65)
    return UV_EINVAL;
  req.pid = pid;
  req.signum = signum;
  return uv__wasi_host_io(UV__WASI_OP_KILL, &req, sizeof(req), NULL, 0, 0);
}


void uv__process_close(uv_process_t* handle) {
  uv__queue_remove(&handle->queue);
  uv__queue_init(&handle->queue);
  uv__handle_stop(handle);
  uv__wasi_forget(handle);
}
