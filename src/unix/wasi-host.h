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

/* The host interface of the WASI backend.
 *
 * Files, clocks, entropy, arguments, environment and stdio go through WASI
 * preview1. Everything else goes through three functions imported from one
 * module, named by UV_WASI_HOST_MODULE:
 *
 *   wait(deadline: u64, events: P, capacity: u32, token: u64) -> i32
 *     Writes at most `capacity` (at least 1) event records to `events` and
 *     returns their number, or a negated WASI errno. With token 0 it is a
 *     loop poll, which receives every event except the terminal events of
 *     synchronous operations. With a nonzero token it receives only the
 *     terminal event of the synchronous operation started with that token
 *     (capacity 1 suffices). With deadline 0 it lets the host's own event
 *     loop run once, then returns the events there are, possibly none.
 *     Otherwise, when there is no event, it blocks until there is one or
 *     the monotonic clock (that of WASI clock_time_get(MONOTONIC)) reaches
 *     `deadline` ns, UINT64_MAX meaning no limit.
 *
 *   wake() -> ()
 *     Sets a sticky wake flag. The next loop poll returns a WAKE event at
 *     once.
 *
 *   io(op: u32, req: P, req_len: P, res: P, res_cap: P, token: u64) -> i32
 *     Starts operation `op` described by the record at `req`. Returns
 *     0 when it completed and its result record is in `res`, 1 when it is
 *     pending and exactly one terminal event carrying `token` will follow,
 *     or a negated WASI errno. The host copies everything it needs from
 *     `req` (and the buffers it points to) before returning. With
 *     UV__WASI_IO_SYNC set in `op` the operation is synchronous: its
 *     terminal event goes only to a wait or EVENTS with the same token.
 *     The operation UV__WASI_OP_EVENTS takes the events there are without
 *     waiting, by wait's rules for `token`: `res` receives at most
 *     res_cap / 24 (at least 1) event records, and io returns their number.
 *
 * Suspension. wait is the one import of this module the host may make
 * suspend the caller (with JSPI, every call of it is a suspension point,
 * even one that finds an event ready), so it may be called only from an
 * entry the host can suspend; wake and io, EVENTS included, never suspend
 * and may be called from any entry. libuv takes the events there are with
 * EVENTS and calls wait only where it may block: in a loop poll of
 * UV_RUN_DEFAULT or UV_RUN_ONCE with nothing ready, and for a synchronous
 * operation the host has not completed yet (uv_tcp_bind, uv_udp_bind,
 * uv_spawn, and uv_getaddrinfo or uv_getnameinfo without a callback); and
 * with deadline 0 in a loop poll of UV_RUN_DEFAULT or UV_RUN_ONCE that has
 * not let the host run for a millisecond, so that a loop that always has
 * an event ready does not starve the host. A loop poll of UV_RUN_NOWAIT
 * never suspends. A suspendable caller can give active file watchers one
 * host turn before such a poll when file watchers are active.
 * Letting the host run while the module computes outside libuv is the
 * business of the module's scheduler.
 *
 * The preview1 imports that may wait (fd_read, sock_recv and poll_oneoff)
 * suspend the caller only when they must wait: a read that finds data, end
 * of file or an error, a read in non-blocking mode, and a poll_oneoff with
 * a subscription already ready (or a clock already due) complete without
 * suspending, from any entry. A call that must wait suspends, so it needs
 * an entry the host can suspend; called from another, a poll_oneoff that
 * waits for clocks only blocks the host's thread instead, if the host can,
 * and any other such call fails as JSPI makes it (SuspendError). fd_write
 * never waits: in blocking mode the host takes every byte. Around a
 * suspension in these imports the host saves and restores the module's
 * __stack_pointer, which it can reach only if the module exports that
 * global: a module that runs several executions must export it.
 *
 * Paths. The module names files by absolute paths in its own name space,
 * made of the directories the host preopens (preview1 fd_prestat). Each
 * path record below carries a preopened (or opened) directory descriptor
 * and a path relative to it, which the host resolves component by
 * component, following symbolic links, without leaving the preopened
 * directory: an escape through ".." or a link fails with -EPERM. A
 * directory descriptor whose directory has moved since it was opened
 * fails with -ESTALE, except the working directory retained by CHDIR.
 * ACCESS and STATFS follow a link in the last component whatever the
 * record's flags say. Other absolute paths are mapped through the
 * preopens, and relative SPAWN and FS_WATCH paths use the cwd; a recursive
 * FS_WATCH below a preopen the host cannot keep it inside fails with
 * -ENOTSUP. Children run outside this name space: SPAWN's file,
 * arguments and environment go to the host as they are. A host that
 * confines the module's paths may refuse SPAWN, and KILL of any process
 * the module did not start, with -EPERM. A SPAWN without a working
 * directory or environment gives the child the module's.
 *
 * Interrupts. A module may export `interrupt` (no parameters, no result).
 * When the user interrupts the module (SIGINT, or the terminal's interrupt
 * character in raw mode when the module does not read the terminal, which
 * then does not arrive as input), the host calls it, then sets the wake
 * flag: at once if the module is suspended in wait or a preview1 import,
 * otherwise when the module next enters one (wait of any deadline). A
 * preview1 import that waits, or would start waiting with an interrupt
 * pending, returns EINTR once the interrupt is delivered. The export must
 * only record the request. A module that computes without entering wait
 * receives no interrupt until it does: to be interruptible it calls wait
 * with deadline 0 periodically.
 *
 * Executions. The module may run several executions (engine stacks) over
 * one linear memory. The execution that makes a loop poll owns the poll
 * until it returns; at most one loop poll blocks at a time, and a second
 * blocking loop poll (deadline not 0) fails with -EBUSY. While a loop
 * poll blocks, the loop's events (token 0) are its own: a wait of token 0
 * with deadline 0, or EVENTS of token 0, from another execution returns
 * none of them. A yield that is not a loop poll (a scheduler letting the
 * host run) calls wait with deadline 0 and a token that names no operation
 * (such as UINT64_MAX), which takes no event. Synchronous waits are keyed
 * by their tokens and may block alongside a loop poll and each other.
 * While an execution is suspended others may run and move the linear stack
 * pointer (__stack_pointer); the waiting execution restores its own value
 * when the wait returns.
 *
 * P is a pointer or size of the target: i32 on wasm32, i64 on wasm64.
 * Records are little endian; their fields have the widths given below, with
 * uintptr_t and size_t fields being P. Every file descriptor here is a WASI
 * descriptor in the same table as preview1's.
 */

#ifndef UV_WASI_HOST_H_
#define UV_WASI_HOST_H_

#include <stddef.h>
#include <stdint.h>

#ifndef UV_WASI_HOST_MODULE
# define UV_WASI_HOST_MODULE "uv_host"
#endif

#define UV__WASI_IMPORT(name)                                                 \
  __attribute__((import_module(UV_WASI_HOST_MODULE), import_name(name)))

UV__WASI_IMPORT("wait")
int32_t uv__wasi_host_wait_import(uint64_t deadline,
                                  void* events,
                                  uint32_t capacity,
                                  uint64_t token);
UV__WASI_IMPORT("wake")
void uv__wasi_host_wake(void);
UV__WASI_IMPORT("io")
int32_t uv__wasi_host_io(uint32_t op,
                         const void* req,
                         size_t req_len,
                         void* res,
                         size_t res_cap,
                         uint64_t token);

#define UV__WASI_IO_DONE     0
#define UV__WASI_IO_PENDING  1

/* Set in io's op: the operation is synchronous (see wait). */
#define UV__WASI_IO_SYNC     0x80000000u

/* Event record, 24 bytes. */
typedef struct {
  uint64_t token;
  uint32_t kind;
  int32_t status;
  uint64_t value;
} uv__wasi_event_t;

enum {
  /* token 0, which no other event carries. The wake flag was set (value
   * 0), or the host delivers signal `value` (an interrupt). */
  UV__WASI_EV_WAKE = 0,
  /* token = fd + 1; value = UV__WASI_POLL_* bits now true for it. Level
   * triggered: reported by every loop poll while true and watched, at most
   * once per poll. */
  UV__WASI_EV_READY = 1,
  /* Terminal completion of a pending io call: status 0 or -errno; value is
   * op-specific (result size for TAKE, a descriptor, a count). */
  UV__WASI_EV_DONE = 2,
  /* A child started by SPAWN ended: token from SPAWN, status = exit code,
   * value = terminating signal (0 if none). Terminal. */
  UV__WASI_EV_EXIT = 3,
  /* A watch started by FS_WATCH saw a change: token from FS_WATCH,
   * value = UV__WASI_FS_* bits, status = length of the name to TAKE (0 if
   * none) or -errno. Not terminal; FS_UNWATCH ends it. */
  UV__WASI_EV_FS = 4
};

enum {
  UV__WASI_POLL_IN = 1,
  UV__WASI_POLL_OUT = 2,
  UV__WASI_POLL_ERR = 4,
  UV__WASI_POLL_HUP = 8
};

enum {
  UV__WASI_FS_RENAME = 1,
  UV__WASI_FS_CHANGE = 2
};

/* Address record, 144 bytes. family: 0 none, 1 IPv4, 2 IPv6, 3 local
 * (path). IPv4 addresses are in addr[0..3], network order. A local path
 * uses the module's file name space or is relative to its working
 * directory; the empty path is an unnamed socket. */
typedef struct {
  uint16_t family;
  uint16_t port;
  uint32_t flowinfo;
  uint32_t scope_id;
  uint8_t addr[16];
  uint32_t path_len;
  char path[112];
} uv__wasi_addr_t;

enum {
  UV__WASI_AF_NONE = 0,
  UV__WASI_AF_INET = 1,
  UV__WASI_AF_INET6 = 2,
  UV__WASI_AF_LOCAL = 3
};

enum {
  UV__WASI_SOCK_STREAM = 1,
  UV__WASI_SOCK_DGRAM = 2
};

/* Opcodes. For each: request record -> result record. */
enum {
  /* {domain u32, type u32} -> {fd i32} */
  UV__WASI_OP_SOCKET = 1,
  /* {fd i32, flags u32, addr} -> {} ; may pend (the host binds
   * asynchronously). flags: 1 = IPv6 only, 2 = reuse port. */
  UV__WASI_OP_BIND = 2,
  /* {fd i32, backlog i32} -> {} */
  UV__WASI_OP_LISTEN = 3,
  /* {fd i32, pad, addr} -> {} ; returns -EINPROGRESS when started:
   * completion is reported as POLL_OUT readiness, its status by
   * GETSOCKOPT(SO_ERROR). */
  UV__WASI_OP_CONNECT = 4,
  /* {fd i32} -> {addr} */
  UV__WASI_OP_GETSOCKNAME = 5,
  UV__WASI_OP_GETPEERNAME = 6,
  /* {fd i32, opt u32, value i64} -> {} ; opt: UV__WASI_SO_* */
  UV__WASI_OP_SETSOCKOPT = 7,
  /* {fd i32, opt u32} -> {value i64} */
  UV__WASI_OP_GETSOCKOPT = 8,
  /* {fd i32, flags u32, addr, iov P, iovcnt P} -> {count u64}. iov is an
   * array of {base P, len P}. addr.family 0: connected peer. */
  UV__WASI_OP_SENDTO = 9,
  /* {fd i32, flags u32, iov P, iovcnt P} -> {count u64, flags u32, pad,
   * addr} ; -EAGAIN when nothing is queued. Result flags 1: truncated. */
  UV__WASI_OP_RECVFROM = 10,
  /* {flags u32} -> {fd0 i32, fd1 i32}. flags 1: both ends read and write
   * (socketpair); otherwise fd0 reads, fd1 writes. */
  UV__WASI_OP_PIPE = 11,
  /* see uv__wasi_spawn_req_t -> pending; DONE value = pid. Afterwards one
   * EXIT event carries the request's exit_token. */
  UV__WASI_OP_SPAWN = 12,
  /* {pid i32, signum i32} -> {} */
  UV__WASI_OP_KILL = 13,
  /* {node P, node_len P, service P, service_len P, flags i32, family u32,
   * socktype u32, protocol u32} -> pending; DONE value = result size.
   * Result (by TAKE): {count u32, canon_len u32, canon[canon_len] padded
   * to 8, count x {socktype u32, protocol u32, addr}} */
  UV__WASI_OP_GETADDRINFO = 14,
  /* {flags i32, pad, addr} -> pending; DONE value = result size.
   * Result: {host_len u32, serv_len u32, host, serv} */
  UV__WASI_OP_GETNAMEINFO = 15,
  /* {token u64} -> the retained result of a completed operation, which
   * the host then releases. Returns -ENOENT if none, -ENOBUFS if res_cap
   * is too small (the result stays). */
  UV__WASI_OP_TAKE = 16,
  /* {token u64} -> {} ; the pending operation ends with one terminal event
   * of status -ECANCELED, unless it already produced its terminal event. */
  UV__WASI_OP_CANCEL = 17,
  /* {fd i32, events u32} -> {} ; the UV__WASI_POLL_* bits wait reports
   * for fd. 0 stops reporting. */
  UV__WASI_OP_POLL = 18,
  /* {fd i32} -> {kind u32} ; UV__WASI_KIND_* */
  UV__WASI_OP_FDINFO = 19,
  /* {fd i32, mode u32} -> {} ; mode as uv_tty_mode_t */
  UV__WASI_OP_TTY_MODE = 20,
  /* {fd i32} -> {cols i32, rows i32} */
  UV__WASI_OP_TTY_SIZE = 21,
  /* {signum i32, on u32} -> {} ; while on, signum is reported as a WAKE
   * event with value = signum. */
  UV__WASI_OP_SIGNAL = 22,
  /* {path P, path_len P, flags u32} -> {} ; FS events carry token. The
   * path is absolute or relative to the working directory. */
  UV__WASI_OP_FS_WATCH = 23,
  /* {token u64} -> {} */
  UV__WASI_OP_FS_UNWATCH = 24,
  /* {} -> uv__wasi_sysinfo_t */
  UV__WASI_OP_SYSINFO = 25,
  /* {fd i32} -> {fd i32} ; a new descriptor for the same open object. */
  UV__WASI_OP_DUP = 26,
  /* {fd i32, how u32} -> {} ; how: 1 read, 2 write, 3 both */
  UV__WASI_OP_SHUTDOWN = 27,
  /* {fd i32} -> {count u64} bytes readable now */
  UV__WASI_OP_NREAD = 28,
  /* {token u64} -> {} ; no further events carry token, and a result kept
   * for it is released. For objects that go away (a closed process
   * handle, a stopped watch). */
  UV__WASI_OP_FORGET = 29,
  /* {} -> event records (see io above); returns their number. */
  UV__WASI_OP_EVENTS = 30,
  /* The file operations below name their file with a uv__wasi_path_t:
   * `path` relative to the directory descriptor `fd`, which the host
   * resolves without leaving that directory, or with
   * UV__WASI_PATH_EMPTY the file `fd` itself. */
  /* {path} -> uv__wasi_stat_t */
  UV__WASI_OP_STAT = 31,
  /* {path, mode u32, pad} -> {} ; mode: permission bits (07777) */
  UV__WASI_OP_CHMOD = 32,
  /* {path, uid u32, gid u32} -> {} ; UV__WASI_NO_ID leaves one as it is */
  UV__WASI_OP_CHOWN = 33,
  /* {path, mode u32, pad} -> {} ; mode: UV__WASI_ACCESS_* bits, 0 for
   * existence. Answers for the host process's own credentials. */
  UV__WASI_OP_ACCESS = 34,
  /* {path} -> uv__wasi_statfs_t */
  UV__WASI_OP_STATFS = 35,
  /* {path, flags u32, mode u32} -> {fd i32} ; flags: UV__WASI_OPEN_*;
   * mode: permission bits of a file it creates (the host's umask
   * applies). */
  UV__WASI_OP_OPEN = 36,
  /* {path, mode u32, pad} -> {} ; makes a directory (the host's umask
   * applies). */
  UV__WASI_OP_MKDIR = 37,
  /* {fd i32, newfd i32} -> {fd i32} ; newfd then refers to the object of
   * fd, whatever it referred to before, which is closed (dup2). */
  UV__WASI_OP_DUP2 = 38,
  /* {} -> {count u32, pad, count x uv__wasi_ifaddr_t} ; res receives the
   * entries that fit in res_cap, count is the number there are. */
  UV__WASI_OP_IFADDRS = 39,
  /* see uv__wasi_mcast_req_t -> {} ; multicast membership and interface
   * of a datagram socket. */
  UV__WASI_OP_MCAST = 40,
  /* Operation 41 is reserved for code installation. */
  /* {} -> {home as a C string}, or its byte count if res_cap is zero. */
  UV__WASI_OP_HOME = 42,
  /* {lease u64, fd i32, pad} -> same layout when acquiring (lease zero).
   * A nonzero lease checks ownership of the slot and returns -EBADF if lost. */
  UV__WASI_OP_FD_LEASE = 43,
  /* Operation 44 is reserved for host HTTP. */
  /* {path} -> {fd i32}; replace the working directory on success. */
  UV__WASI_OP_CHDIR = 45,
  /* {} -> {working directory as a C string}, or its size with zero capacity. */
  UV__WASI_OP_CWD = 46
};

typedef struct {
  int32_t fd;
  uint32_t flags;
  uintptr_t path;
  size_t path_len;
} uv__wasi_path_t;

enum {
  UV__WASI_PATH_FOLLOW = 1,   /* follow a symbolic link in the last component */
  UV__WASI_PATH_EMPTY = 2     /* the operation applies to fd; path is unused */
};

#define UV__WASI_NO_ID 0xffffffffu

enum {
  UV__WASI_ACCESS_X = 1,
  UV__WASI_ACCESS_W = 2,
  UV__WASI_ACCESS_R = 4
};

enum {
  UV__WASI_OPEN_READ = 1,
  UV__WASI_OPEN_WRITE = 2,
  UV__WASI_OPEN_CREAT = 4,
  UV__WASI_OPEN_EXCL = 8,
  UV__WASI_OPEN_TRUNC = 16,
  UV__WASI_OPEN_DIRECTORY = 32,
  UV__WASI_OPEN_APPEND = 64,
  UV__WASI_OPEN_NONBLOCK = 128,
  UV__WASI_OPEN_SYNC = 256,
  UV__WASI_OPEN_DSYNC = 512
};

/* File status, 96 bytes. mode is a POSIX st_mode: the file type in the
 * bits of 0170000 with the usual values (0100000 regular, 0040000
 * directory, 0120000 symbolic link, 0020000 character device, 0060000
 * block device, 0010000 FIFO, 0140000 socket) and the permission bits.
 * Times are nanoseconds since the Unix epoch. */
typedef struct {
  uint64_t dev;
  uint64_t ino;
  uint64_t nlink;
  uint64_t size;
  uint64_t rdev;
  uint64_t blksize;
  uint64_t blocks;
  uint32_t mode;
  uint32_t uid;
  uint32_t gid;
  uint32_t pad;
  int64_t atim;
  int64_t mtim;
  int64_t ctim;
} uv__wasi_stat_t;

/* File system status, 56 bytes. */
typedef struct {
  uint64_t type;
  uint64_t bsize;
  uint64_t blocks;
  uint64_t bfree;
  uint64_t bavail;
  uint64_t files;
  uint64_t ffree;
} uv__wasi_statfs_t;

/* Interface address, 320 bytes. flags: UV__WASI_IF_*. */
typedef struct {
  char name[16];
  uint32_t index;
  uint32_t flags;
  uint8_t phys[8];
  uv__wasi_addr_t addr;
  uv__wasi_addr_t netmask;
} uv__wasi_ifaddr_t;

enum {
  UV__WASI_IF_INTERNAL = 1
};

/* MCAST request. group and source are addresses of the socket's family;
 * iface is an interface address for IPv4 (family 0: any) and an interface
 * index for IPv6 (in iface.scope_id). */
typedef struct {
  int32_t fd;
  uint32_t op;
  uv__wasi_addr_t group;
  uv__wasi_addr_t source;
  uv__wasi_addr_t iface;
} uv__wasi_mcast_req_t;

enum {
  UV__WASI_MCAST_JOIN = 1,
  UV__WASI_MCAST_LEAVE = 2,
  UV__WASI_MCAST_JOIN_SOURCE = 3,
  UV__WASI_MCAST_LEAVE_SOURCE = 4,
  UV__WASI_MCAST_INTERFACE = 5      /* iface only */
};

enum {
  UV__WASI_KIND_UNKNOWN = 0,
  UV__WASI_KIND_FILE = 1,
  UV__WASI_KIND_TTY = 2,
  UV__WASI_KIND_PIPE = 3,
  UV__WASI_KIND_TCP = 4,
  UV__WASI_KIND_UDP = 5,
  UV__WASI_KIND_LOCAL = 6
};

enum {
  UV__WASI_SO_ERROR = 1,
  UV__WASI_SO_REUSEADDR = 2,
  UV__WASI_SO_KEEPALIVE = 3,
  UV__WASI_SO_BROADCAST = 4,
  UV__WASI_SO_SNDBUF = 5,
  UV__WASI_SO_RCVBUF = 6,
  UV__WASI_SO_TYPE = 7,
  UV__WASI_SO_ACCEPTCONN = 8,
  UV__WASI_TCP_NODELAY = 9,
  UV__WASI_TCP_KEEPIDLE = 10,
  UV__WASI_IP_TTL = 11,
  UV__WASI_IP_MULTICAST_TTL = 12,
  UV__WASI_IP_MULTICAST_LOOP = 13,
  UV__WASI_IPV6_V6ONLY = 14
};

typedef struct {
  int32_t fd;
  uint32_t flags;
  uv__wasi_addr_t addr;
} uv__wasi_fd_addr_req_t;

typedef struct {
  int32_t fd;
  uint32_t flags;
  uv__wasi_addr_t addr;
  uintptr_t iov;
  size_t iovcnt;
} uv__wasi_sendto_req_t;

typedef struct {
  int32_t fd;
  uint32_t flags;
  uintptr_t iov;
  size_t iovcnt;
} uv__wasi_recvfrom_req_t;

typedef struct {
  uint64_t count;
  uint32_t flags;
  uint32_t pad;
  uv__wasi_addr_t addr;
} uv__wasi_recvfrom_res_t;

/* stdio entry of SPAWN. */
enum {
  UV__WASI_STDIO_IGNORE = 0,
  UV__WASI_STDIO_FD = 1      /* the child gets descriptor `fd` */
};

typedef struct {
  uint32_t mode;
  int32_t fd;
} uv__wasi_stdio_t;

/* SPAWN request. Strings are NUL-terminated; argv and env are arrays of P
 * string pointers of the given counts. flags: UV__WASI_SPAWN_*. A NULL
 * or empty cwd inherits the working directory. */
typedef struct {
  uintptr_t file;
  uintptr_t argv;
  size_t argc;
  uintptr_t env;
  size_t envc;
  uintptr_t cwd;
  uintptr_t stdio;
  size_t stdio_count;
  uint32_t flags;
  uint32_t uid;
  uint32_t gid;
  uint32_t pad;
  uint64_t exit_token;
} uv__wasi_spawn_req_t;

enum {
  UV__WASI_SPAWN_DETACHED = 1,
  UV__WASI_SPAWN_ENV = 2,           /* use env instead of the host's */
  UV__WASI_SPAWN_HIDE = 4,
  UV__WASI_SPAWN_VERBATIM = 8
};

typedef struct {
  int32_t pid;
  int32_t ppid;
  uint32_t ncpu;
  uint32_t page_size;
  uint64_t total_memory;
  uint64_t free_memory;
  uint64_t constrained_memory;
  uint64_t rss;
  uint64_t uptime_ms;
  double loadavg[3];
  char hostname[64];
} uv__wasi_sysinfo_t;

/* Resolver errors (status of GETADDRINFO and GETNAMEINFO). */
enum {
  UV__WASI_EAI_NONAME = -1001,
  UV__WASI_EAI_AGAIN = -1002,
  UV__WASI_EAI_FAIL = -1003,
  UV__WASI_EAI_FAMILY = -1004,
  UV__WASI_EAI_SERVICE = -1005,
  UV__WASI_EAI_NODATA = -1006,
  UV__WASI_EAI_BADFLAGS = -1007,
  UV__WASI_EAI_SOCKTYPE = -1008
};

/* GETADDRINFO flags. */
enum {
  UV__WASI_AI_PASSIVE = 1,
  UV__WASI_AI_CANONNAME = 2,
  UV__WASI_AI_NUMERICHOST = 4,
  UV__WASI_AI_V4MAPPED = 8,
  UV__WASI_AI_ALL = 16,
  UV__WASI_AI_ADDRCONFIG = 32,
  UV__WASI_AI_NUMERICSERV = 64
};

/* GETNAMEINFO flags. */
enum {
  UV__WASI_NI_NUMERICHOST = 1,
  UV__WASI_NI_NUMERICSERV = 2,
  UV__WASI_NI_NOFQDN = 4,
  UV__WASI_NI_NAMEREQD = 8,
  UV__WASI_NI_DGRAM = 16
};

/* Guest side. */

/* Takes the events there are with EVENTS; if none, and deadline is not 0,
 * blocks in wait and restores the linear stack pointer the calling
 * execution had (see Executions above). Aborts if the host returns more
 * events than `capacity`. */
int uv__wasi_host_wait(uint64_t deadline,
                       void* events,
                       uint32_t capacity,
                       uint64_t token);

/* If the host has not run (in wait) for a millisecond, calls wait with
 * deadline 0 for a loop poll and returns the events it gave, restoring the
 * linear stack pointer as uv__wasi_host_wait does; otherwise returns 0. */
int uv__wasi_host_yield(void* events, uint32_t capacity);

/* Submits op as a synchronous operation; when it pends, waits for its
 * terminal event, which no loop poll receives. Returns 0 or a UV_E* error;
 * *value receives the terminal event's value. Blocks (see Suspension). */
int uv__wasi_io_sync(uint32_t op,
                     const void* req,
                     size_t req_len,
                     void* res,
                     size_t res_cap,
                     uint64_t* value);

/* The same with a given token (for operations whose result is taken with
 * TAKE afterwards). */
int uv__wasi_io_sync_token(uint32_t op,
                           const void* req,
                           size_t req_len,
                           void* res,
                           size_t res_cap,
                           uint64_t token,
                           uint64_t* value);

/* Tokens of pending operations are guest addresses: of the uv_req_t for
 * DONE events, of the uv_process_t for EXIT, of the uv_fs_event_t for FS. */
#define UV__WASI_TOKEN(p) ((uint64_t) (uintptr_t) (p))

/* The token of readiness events for descriptor fd, and back. */
#define UV__WASI_FD_TOKEN(fd) ((uint64_t) (uint32_t) (fd) + 1)
#define UV__WASI_TOKEN_FD(token) ((int) ((token) - 1))

/* Translation between libc and the wire. */
int uv__wasi_addr_from_sockaddr(uv__wasi_addr_t* out,
                                const void* sa,
                                size_t salen);
int uv__wasi_addr_to_sockaddr(const uv__wasi_addr_t* in,
                              void* sa,
                              size_t* salen);

#endif /* UV_WASI_HOST_H_ */
