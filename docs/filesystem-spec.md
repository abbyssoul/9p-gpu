# 9P Synthetic GPU Filesystem Specification (v1)

This document defines the synthetic directory tree, file formats, binary command stream, and 9P2000.L wire semantics
exposed by `9p-gpud` via `libapsio` and `libkasofs`.

**All of it exists and is tested,** with the mock in CI, and with OpenCL on GPUs of AMD, NVIDIA and Intel.

## 1. Protocol Dialect & Mount Model

- **Wire protocol:** `9P2000.L` (via `libstyxe` and `libapsio`).
- **Recommended extensions:** `9P2000.L+ordered+changes` (see `libapsio`'s
  [ordered requests](https://github.com/abbyssoul/libapsio/blob/master/docs/ordered-requests.md) and
  [change notifications](https://github.com/abbyssoul/libapsio/blob/master/docs/change-news.md)). The Linux kernel's client (`v9fs`, via
  `mount.9ps`) works without extensions, with more round trips. `mount.9pfuse` is
  [not supported](architecture.md#71-mounts).
- **Mount caching rule:** When mounting via Linux `v9fs`, clients **must** pass `-o cache=none`. Synthetic control,
  clone, fence, and event files produce dynamic responses per `OpenFID` and must never be served from the client page
  cache.
- **Not every Linux can do that.** With 6.8, which is the original kernel of Ubuntu 24.04, each `read` of a file whose size is 0 gives nothing, and so do
  `clone`, `ctl`, and all other control files. Nothing that a server answers helps. 6.17 and 7.0 work, and `linux-generic-hwe-24.04` has one of them. To find out:
  `cat version` has to print `9p-gpu 1`.
- **Shares (following `apsiod`):** Each configured `share: <name> <backend>:<selector>` mounts one `GpuFS`
  (`kasofs::TreeFilesystem`) instance at `/<name>` under the VFS root.
  - Attaching with `aname = "gpu0"` roots the client directly at that GPU's synthetic tree.
  - Attaching with `aname = ""` (root) exposes a read-only directory listing all configured GPU shares (`gpu0/`,
    `gpu1/`, ...).
- **Recommended `msize`:** 1 MiB to 16 MiB (`apsio::Server::BaseConfig::MaxMessageSize`). Larger `msize` directly
  reduces per-message overhead during bulk VRAM transfers. The Linux kernel's client uses at most 1 MiB over a socket, and only 128 KiB without
  `msize=1048576` in the options of the mount.
- **Byte order:** All binary structures are **little-endian**, matching 9P2000.L.

---

## 2. Directory Tree Schema (Per Exported GPU Share)

```text
/                                   (0555 dir)  Share root (one physical or mock GPU)
├── version                         (0444 file) Schema version string: "9p-gpu 1\n"
├── info                            (0444 file) Static device capabilities (RFC 822 / libkvic key-value)
├── stats                           (0444 file) Live GPU telemetry (RFC 822 / libkvic key-value)
├── clone                           (0666 file) Plan 9 context allocator & lease handle
└── ctx/                            (0555 dir)  Active execution contexts belonging to this daemon's user
    └── <cid>/                      (0555 dir)  Context directory (decimal id, never reused)
        ├── ctl                     (0666 file) Line-oriented context control & per-open reply channel
        ├── status                  (0444 file) Current context state, VRAM usage, and last error detail
        ├── mem/                    (0555 dir)  VRAM buffer objects
        │   └── <bid>               (0666 file) Fixed-size seekable VRAM buffer (st_size = allocated bytes)
        ├── prog/                   (0555 dir)  Compute programs / kernels
        │   └── <pid>/              (0555 dir)  Program directory
        │       ├── source          (0666 file) Program bytes (OpenCL C text or SPIR-V binary)
        │       ├── build           (0666 file) Write build spec to compile; read build status
        │       ├── log             (0444 file) Compiler diagnostics
        │       └── kernels         (0444 file) Its kernels with their arguments, for programs
        └── queue/                  (0555 dir)  Execution command queues (queue `0` created with context)
            └── <qid>/              (0555 dir)  Queue directory
                ├── ctl             (0666 file) Text queue control & simple debug dispatch
                ├── submit          (0222 file) Binary command-buffer submission; Tfsync waits for completion
                ├── fence           (0444 file) Latest completed batch sequence number ("<seq>\n"); watchable
                └── events          (0444 file) Stream of completed fence records (40 bytes each)
```

### Naming & Identity Rules

- `<cid>`, `<bid>`, `<pid>`, `<qid>` are increasing decimal integers (`1`, `2`, `3`, ...; the default queue
  is `0`, and so is the [program of built-in kernels](#37-ctxcidprogpid--compute-kernels)), and are not reused while the daemon runs. A context id has at most 26 bits, the others 25. They fit into the
  64-bit fields of the binary formats. When they run out, `clone` or the command fails with `ENOSPC`.
- Every synthetic node has a stable, unique `INode::fileId` that is never 0
  ([encoded](architecture.md#41-inodefileid) from kind and ids), so `libkasofs` `TreeNodes` and 9P Qids never collide.
- Symbolic links and hard links are unsupported (`EOPNOTSUPP`). Renames are unsupported (`EOPNOTSUPP`).
- `Tunlinkat` / `Tremove` is unsupported too. Buffers, programs, and queues are destroyed by [commands of `ctl`](#35-ctxcidctl-0666--ctxcidstatus-0444).
  A session stands still while a name is removed, so behind a GPU that hangs, an `rm` would stop the whole mount.

- **Permissions say what can be done with a file, and not by whom:** everybody can open all files. The daemon lets a single user in, and
  files belong to that account of *its* computer. On another one it has another number or does not exist, so with 0660 only
  root could open them there. Who may use a mount is the choice of its option `access=`.

### Truncation

Shells open files with `O_TRUNC` for `>`, so that has to work where it makes sense:

| File | Truncate to 0 | Any other size |
| --- | --- | --- |
| `ctl`, `build`, `queue/<qid>/ctl`, `submit` | Succeeds, and does nothing | `EOPNOTSUPP` |
| `source` | Removes the source, and the program is `unbuilt` | `EOPNOTSUPP` |
| `mem/<bid>` | Succeeds, and does nothing, as with a disk: what is not written stays as it was | Succeeds only for the size that it has |

This only changes memory of the daemon, so it may run on the server's thread.

### Text files

Text files and control files report a size of 0, as their content is made when they are opened. Clients have to read until
they get 0 bytes, and must not rely on the size.

---

## 3. File Semantics & Formats

### 3.1 `version` (0444)
Fixed UTF-8 text:
```text
9p-gpu 1
```

### 3.2 `info` (0444)
Read-only RFC 822 / `libkvic`-compatible key-value document describing device capabilities. Stable for the lifetime of
the daemon.

```text
schema-version: 1
backend: opencl
vendor: Advanced Micro Devices, Inc.
name: AMD Radeon RX 7900 XTX
driver-version: 3625.0
vram-total-bytes: 25769803776
vram-limit-bytes: 8589934592
vram-per-context-bytes: 8589934592
compute-units: 96
max-workgroup-size: 1024
max-workgroup-dims: 1024 1024 1024
max-local-mem-bytes: 65536
max-alloc-bytes: 4294967296
max-contexts: 16
max-batch-bytes: 1044480
formats: opencl-c spirv
extensions: int64 fp16 fp64 atomics64 subgroups
buffer-offset-alignment: 128
kernel-timeout-ms: 10000
cl-device-version: OpenCL 3.0
cl-device-opencl-c-version: OpenCL C 3.0
cl-device-extensions: cl_khr_fp16 cl_khr_fp64 …
cl-device-max-clock-frequency: 2500
…
```

Lines whose values are not known are missing. Lines that begin with `cl-` are there if the backend is `opencl`. Each is
a property of `clGetDeviceInfo` under its own name, in lower case and with `-`, so that the OpenCL ICD can answer
programs such as `clinfo`. Numbers and flags are decimal, and [deviceFacts.hpp](../src/deviceFacts.hpp) has the whole list. `buffer-offset-alignment` is in bytes.

### 3.3 `stats` (0444)
Snapshot-on-open key-value telemetry for the GPU share:

```text
active-contexts: 2
vram-allocated-bytes: 536870912
vram-limit-bytes: 8589934592
buffers-live: 14
programs-live: 3
queues-live: 2
dispatches-total: 18420
bytes-htod-total: 2147483648
bytes-dtoh-total: 134217728
timeouts-total: 0
contexts-lost-total: 0
workers-stuck: 0
```

- **What is there now:** `active-contexts` and `…-live` leave out contexts that were lost. `vram-allocated-bytes` counts until a process is gone, like the quota.
- **Totals** are since the daemon has started, and not for the next one. `dispatches-total` are kernels that were accepted. `bytes-htod-total` has gone to buffers, `OP_WRITE_BUF`
  included, and `bytes-dtoh-total` came from them.
- `contexts-lost-total` has those of `timeouts-total` in it. `workers-stuck` are processes that were killed more than 5 s ago, and are still there.

### 3.4 `clone` (0666) — Context Allocation & Lease Handle
Follows the Plan 9 `/net/tcp/clone` pattern:

1. **`Tlopen` on `clone`** (mode `O_RDONLY` or `O_RDWR`):
   - Checks the quota `max-contexts` (`ENOSPC` if it is reached). It counts contexts whose process has not ended yet, and those that were lost,
     until they are closed.
   - Starts a [worker process](architecture.md#3-the-worker-process) for a new GPU context `<cid>` and its queue `0`,
     but does not wait until that is ready.
   - Binds `<cid>` to this open file, which is the first lease of the context.
2. **`Tread`** returns `"<cid>\n"` at offset 0, and 0 bytes past its end. **It waits until the worker is ready.** If
   that fails, or takes more than 10 s, each read gives `EIO`.
3. **`Tclunk`**, or the end of the connection, gives the lease back. Without any open `clone` or `ctx/<cid>/ctl`:
   - Waiting requests end with `ECANCELED`.
   - The worker process is killed, and with it all work, buffers, programs and queues.
   - `ctx/<cid>/` disappears at once. The quota is given back when the process has ended.

Every open of `clone` makes a context, also one by `cat` or `grep -r`. Writing to it fails with `EOPNOTSUPP`.

**Why `open` does not wait:** libapsio does nothing else for a session while it opens a file, and a mount is one
session. So all its programs would stand still while a worker starts.

#### When a client is gone

- **It was killed, or closed its connection:** libapsio clunks all fids of the session at once.
- **It is silent**, as after a loss of power or network: the server only notices when keepalive probes are not answered,
  which can take about two and a half minutes. The context and its VRAM stay until then.

#### Lost contexts

If a command or build takes longer than its [limit](architecture.md#35-time-limits), or the worker ends by itself, the
context is `lost`. Then `status` tells why, every other operation in it fails with `EIO`, and `<cid>` stays until its leases
are closed. Nothing in it can be used again: open `clone` for a new one. Other contexts go on, unless the driver had to reset
the GPU.

### 3.5 `ctx/<cid>/ctl` (0666) & `ctx/<cid>/status` (0444)

Opening `ctx/<cid>/ctl` also increments the context lease count (decremented on clunk), so a client may either hold
`clone` open or hand off the lease to `ctx/<cid>/ctl`.

Each open `ctl` has **its own reply** of up to 256 bytes. Every reply is a single `\n`-terminated line, as is every
command. A command has at most 256 bytes too, and its `\n` can be missing. A `Twrite` is one command, whatever its
offset; its reply replaces the one before and resets the reply read position to 0. `Tread` returns the part of the reply
that was not read yet, **whatever its offset**, and then 0 bytes. So a shell can write and read through one descriptor,
whose position both move. Others who open `ctl` have replies of their own. A client must not send a `Tread` before it
has the answer to the `Twrite`.

**In one mount, only one program at a time should use the `ctl` of a context.** If another has it open and wrote more
bytes, Linux believes that the file is that long, and a `read` can fail with `ENODATA`. The reply is lost then. To call
`fstat` before each `read` avoids it. Other contexts, and clients with a connection of their own, are not affected.

#### Supported `ctl` commands (newline-terminated UTF-8)

Spaces or tabs separate the words, and numbers are decimal, without a sign. All else gives `EINVAL`, also a second line or a word too many: nothing is
ignored.

| Command | Effect | Reply | Error cases |
| --- | --- | --- | --- |
| `alloc <bytes> [flags]` | Allocates VRAM buffer `<bid>` of `<bytes>`, **filled with zeros** (optional flags: `rw` default, `ro`, `wo`) | `ok <bid>\n` | `EINVAL`, `ENOMEM`, `ENOSPC` |
| `free <bid>` | Destroys VRAM buffer `<bid>` at once, also if somebody has it open. Commands that were accepted before still use it, and it is charged until they are done | `ok\n` | `ENOENT` |
| `prog` | Creates a new empty program directory [`prog/<pid>/`](#37-ctxcidprogpid--compute-kernels) | `ok <pid>\n` | `ENOSPC` |
| `free-prog <pid>` | Destroys program `<pid>`. Commands that were accepted before still use it | `ok\n` | `ENOENT`, or `EBUSY` while it is built |
| `queue [in-order\|out-of-order]` | Creates a new command queue `queue/<qid>/` (default: `in-order`) | `ok <qid>\n` | `ENOSPC`, `EINVAL` |
| `free-queue <qid>` | Destroys queue `<qid>`. `0` can not be freed | `ok\n` | `ENOENT`, or `EBUSY` for `0`, and while batches are not done |
| `destroy` | Ends context `<cid>` at once, whatever leases it has | `ok\n` | `ECANCELED` the second time |

**If a command fails, the `Twrite` succeeds, and the reply is `error <name> <text>\n`**, such as `error ENOMEM
vram-mib`. `<name>` is that of an `errno`, for programs. The text is for people, and can change. Only if the file was
opened for writing alone, as with `>` in a shell, the `Twrite` fails with that `errno`, as nobody could read the reply.
In both cases, `ctx/<cid>/status` has it as `last-error`, until the next failure: `last-error: ENOMEM vram-mib`.

A context that was lost answers `error EIO <lost-reason>`, and one that was destroyed `error ECANCELED closed`. Before it is ready, commands other than
`destroy` get `EAGAIN`.

The reason is Linux, see [errors through a mount](#errors-through-a-mount).

#### `ctx/<cid>/status` (0444)
Snapshot-on-open key-value text:
```text
context-id: 1
state: active
lost-reason: none
vram-allocated-bytes: 16777216
buffers: 3
programs: 1
queues: 1
last-error: none
```
`state` is `starting`, `active` or `lost`. `lost-reason` is `none`, `kernel-timeout`, `build-timeout`, `worker-timeout`,
`worker-exit` or `protocol`.

### 3.6 `ctx/<cid>/mem/<bid>` (0666) — Seekable VRAM Buffer

- **`Tgetattr`:** Reports `st_size == <allocated_bytes>`. Buffers are fixed-size after allocation (see
  [truncation](#truncation)): allocate a new one instead.
- **New buffers contain zeros**, never what another context has left there.
- **Order against queues:** see [4](#4-ordering-and-round-trips). A transfer does not wait for batches, and batches do not wait
  for it.
- **`Twrite(offset, data)`:** Copies `data` into VRAM `[offset, offset + len)` on `Workers::files` via
  `SharedContent::write`.
  - Writing past `st_size` returns `EFBIG`, and writes nothing (or `EINVAL` if `offset >= st_size`).
  - Multiple concurrent `Twrite` requests at **disjoint offsets** are permitted and execute in parallel across
    `Workers::files` (enabling full-rate pipelined uploads).
  - Overlapping concurrent `Twrite`s to the same byte range have undefined ordering (caller must serialize).
- **`Tread(offset, count)`:** Copies VRAM `[offset, min(offset + count, st_size))` to host buffer on `Workers::files`
  via `SharedContent::read`.
  - Reads `>= 128 KiB` are encrypted and sent off-thread via `Workers::sends` (kernel TLS when enabled).
  - Reads at or past `st_size` return `0` bytes (EOF).
- An `Rwrite` means that the data is in the buffer: batches submitted after the client has received it see the data.
- **`Tfsync`** has nothing left to do and succeeds. Under `+ordered` it comes after all earlier `Twrite`s of the session, so
  one answer tells that they are done, but not that they succeeded.
- **After `free`,** files that are still open give `ENOENT`, and have 0 links. To have a buffer open is no lease of its context.
  After `destroy` they give `ECANCELED`, and in a [lost context](#lost-contexts) `EIO`.
- **`mmap`** works on Linux only if it is private.
- **If the GPU hangs,** a program that waits for a transfer can not be killed before the [time limit](architecture.md#35-time-limits). Eight such requests stop
  a whole session, and so all programs of a mount. A program that must not wait for others needs a connection of its own.

### 3.7 `ctx/<cid>/prog/<pid>/` — Compute Kernels

**Program `0`** stands for the kernels that a backend brings along. It has no directory and can not be freed. Only `mock` has one,
with these kernels. With other backends, it is unknown: `ENOENT`.

| Kernel | Arguments | For each `i` of its work |
| --- | --- | --- |
| `vec_add` | `buf` a, `buf` b, `buf` out | `out[i] = a[i] + b[i]`, with `float` |
| `saxpy` | `f32` a, `buf` x, `buf` y | `y[i] = a * x[i] + y[i]`, with `float` |
| `copy` | `buf` from, `buf` to | `to[i] = from[i]`, 4 bytes each |
| `fill` | `buf` to, `u32` value | `to[i] = value` |
| `sleep_ms` | `u32` time | Sleeps once, and keeps the GPU meanwhile |
| `hang`, `crash`, `fail` | | Never ends, ends the worker, or fails with `EIO` |

Their work has one dimension. If it goes past the end of a buffer, they are refused with `EINVAL`: a real GPU need not notice that.

1. **`source` (0666):** OpenCL C as text, or a SPIR-V module.
   - It is written and read like a file, with offsets. `>` and `O_TRUNC` empty it.
   - At most 16 MiB, or `EFBIG`. All sources of a context have 64 MiB together, or `ENOMEM`. They are in the worker's memory.
   - Any change makes the program `unbuilt`. While it is built, `EBUSY`.
2. **`build` (0666):** one line starts the compiler, and the `Twrite` has its answer when that is done:
   ```text
   format=opencl-c options=-cl-fast-relaxed-math -DN=4
   ```
   - `format` is `opencl-c` or `spirv`. `options` is optional, and has all the rest of the line, 2,048 bytes at most.
   - **It fails with `EINVAL`** if the compiler refuses the source. Whoever has opened it for reading too gets a reply instead, `ok` or
     `error EINVAL …`, as for [`ctl`](#35-ctxcidctl-0666--ctxcidstatus-0444).
   - A context builds one program at a time, and others wait. Transfers and commands go on meanwhile.
   - A build that takes longer than `build-timeout-ms` ends the context, see [lost contexts](#lost-contexts).
   - Who opens it can read its state first: `unbuilt`, `building`, `failed` or `ready`. Only what is ready has more than that line:
     ```text
     state: ready
     format: opencl-c
     kernels: vec_add saxpy
     ```
3. **`log` (0444):** what the compiler said at the last build, 64 KiB at most. What is longer loses its end.
4. **`kernels` (0444):** what only the compiler knows, for programs. It is empty unless the program is ready, and has 64 KiB at most. Each kernel has a line, and after it one for
   each argument:
   ```text
   kernel: vec_add 256 32 0 0 0 0 0
   argument: global none const a float*
   argument: private none none n uint
   ```
   - After the name: the largest work-group, the multiple of it that is best, bytes of local and of private memory, and the three sizes of `reqd_work_group_size`, or zeros.
   - Of an argument: its address space (`global`, `constant`, `local`, `private`), its access if it is an image, `const`, `restrict` and `volatile` with commas between them, its
     name, and its type, which can have spaces. What the driver does not tell is `none`.

### 3.8 `ctx/<cid>/queue/<qid>/` — Command Submission & Synchronization

#### Batches and their numbers

Work is submitted in **batches**. Each has a number, `batch_seq`: 1 for the first one of a queue, and one more for each
after it. This number is also what `fence` and `events` report. There are no others.

- **The client numbers its batches** in `submit`. The server starts them in this order, **not** in the order in which they
  arrive, as `Twrite`s that are sent together can overtake each other.
- A batch can be up to 16 ahead of the next one that the queue needs. It waits for those before it. One that is further
  ahead, or whose number was used already, fails with `EINVAL` and changes nothing.
- `dispatch` in `queue/<qid>/ctl` takes the next number itself. So use a queue either with `dispatch` or with `submit`, and
  from one client only. While a batch is missing, `dispatch` fails with `EINVAL`.
- **A batch that gets `EBUSY` has not used its number:** there was no room, and it can be sent again. After `ENOMEM`, either is possible, so use `reset`.

If a batch is refused or fails, **the queue is broken**: batches after it, including those that wait already, end with
`ECANCELED`, as they may need its results. `reset` makes the queue usable again. A time limit or a GPU fault is worse: it
ends the whole [context](#lost-contexts).

`reset` also gives up what is missing: the next batch has the number after the last one that arrived. Errors from before it are forgotten, and batches that
were accepted before it still end with `ECANCELED`.

A command for `ctl` that is refused, such as a `dispatch`, only breaks the queue if nobody could read the reply, because `ctl` was opened for writing
alone, as by `>`. Otherwise the program knows it, and nothing has changed: after `EBUSY`, it can try again.

#### `queue/<qid>/ctl` (0666)
Text commands for shells and tests. Replies and syntax are as for [`ctl`](#35-ctxcidctl-0666--ctxcidstatus-0444) of the context. But `dispatch` can have 4,096
bytes, and **must end with `\n`:** `bash` and `dd` divide longer text, and the first part could otherwise run with its last number cut off.

| Command | Effect |
| --- | --- |
| `dispatch <pid> <kernel> <gx> [<gy> [<gz>]] [--offset <ox> …] [--local <lx> …] [--args <spec> …]` | Submits a batch with one kernel (arguments: `buf:<bid>`, `u32:<v>`, `u64:<v>`, `f32:<v>`, `f64:<v>`, `local:<bytes>`). `--offset` and `--local` need as many numbers as there are sizes, and come in this order. Program 0 has the kernels of the backend, if there are any. Replies `ok <batch_seq>\n`. `EBUSY` if 64 batches of the context are not done yet. |
| `cancel` | Ends all requests that wait for this queue with `ECANCELED`. The work goes on, and so does the queue. |
| `reset` | Makes a broken queue usable again. Replies `ok <batch_seq>\n` with the number that the next batch must have. |

To wait, use `fsync` on `submit`. That of this `ctl` does the same, so one line can start a kernel, and tell whether it went well:

```shell
dd if=/dev/null of="$ctx/queue/0/submit" conv=notrunc,fsync status=none
printf 'dispatch …\n' | dd of="$ctx/queue/0/ctl" bs=4k conv=notrunc,fsync status=none
```

- **Do not use `sync FILE`.** That of uutils 0.2.2, which Ubuntu 25.10 has, ignores the file, and **succeeds without waiting**. The server can not
  notice it.
- **Linux sends one `fsync` of a file after the other,** and no `write` to this file meanwhile. So who waits with `ctl` keeps others
  of the same mount from it. A program that waits for its turn can not be killed until then.

#### `queue/<qid>/submit` (0222) — Binary Command Batches
A `Twrite` is one whole batch, and its offset is ignored. `info` has the largest size, `max-batch-bytes`. It must also fit
into a message: the kernel's client splits larger writes, and then each part is refused.

##### Batch Header (24 bytes, little-endian)

```text
Offset  Size  Field
0       4     magic       = "9PGQ" (0x51475039)
4       2     version     = 1
6       2     flags       = bit 0: PROFILE (report each command in events). Others must be 0
8       4     cmd_count   = number of commands following header
12      4     total_bytes = total byte length of header + all commands (must match Twrite size)
16      8     batch_seq   = number of this batch in its queue, from 1
```

##### Command Record Framing (8-byte aligned)

Each command starts with an 8-byte header followed by opcode-specific payload, padded to an 8-byte boundary:

```text
Offset  Size  Field
0       2     opcode      Command opcode (see table below)
2       2     flags       Must be 0
4       4     length      Total bytes of this command record including 8-byte header (multiple of 8)
```

| Opcode | Name | Payload (after 8-byte record header) |
| --- | --- | --- |
| `0x0001` | `OP_BIND_PROG` | `prog_id[8]`, `entry_len[4]`, `reserved[4]`, `entry_utf8[entry_len]` (padded to 8B) |
| `0x0002` | `OP_SET_ARG_BUF` | `arg_index[4]`, `reserved[4]`, `buf_id[8]`, `byte_offset[8]` (multiple of `buffer-offset-alignment`) |
| `0x0003` | `OP_SET_ARG_SCALAR` | `arg_index[4]`, `value_len[4]`, `value_bytes[value_len]` (padded to 8B; e.g., 4B `u32`/`f32`, 8B `u64`/`f64`, or struct) |
| `0x0004` | `OP_SET_ARG_LOCAL` | `arg_index[4]`, `reserved[4]`, `byte_size[8]` (shared/local workgroup memory) |
| `0x0005` | `OP_DISPATCH` | `dim[4]` (1..3), `has_local[4]`, `offset_x/y/z[8]` each, `global_x/y/z[8]` each, `local_x/y/z[8]` each |
| `0x0006` | `OP_BARRIER` | *(no payload)* — later commands see the effects of earlier ones. Only needed in an `out-of-order` queue |
| `0x0007` | `OP_COPY_BUF` | `src_buf_id[8]`, `dst_buf_id[8]`, `src_off[8]`, `dst_off[8]`, `byte_len[8]` |
| `0x0008` | `OP_FILL_BUF` | `dst_buf_id[8]`, `dst_off[8]`, `byte_len[8]`, `pattern_len[4]` (1,2,4,8,16), `reserved[4]`, `pattern[16]` |
| `0x0009` | `OP_WRITE_BUF` | `dst_buf_id[8]`, `dst_off[8]`, `byte_len[4]` (1..65536), `reserved[4]`, `data[byte_len]` (padded to 8B) |

- Reserved fields and padding must be 0. Arguments and the bound program hold for the rest of the batch, and not for the next. To bind a program forgets the
  arguments of the one before, also if it is the same.
- **Limits:** 1,044,480 bytes, 16,384 commands, and 128 arguments of a kernel, each of 4,096 bytes at most.
- OpenCL has no offset for a buffer argument, so the backend makes a sub-buffer from `byte_offset` to the end of the buffer.
  That is why it has to be aligned.
- **Batches of a queue start in order, and each after the one before has completed**, also in an `out-of-order` queue: there,
  only the commands within a batch can overlap. Different queues are independent.
- **Validation:** the daemon checks the whole batch when it arrives, and passes on all of it or nothing. Bad framing or
  arguments give `EINVAL`, unknown objects `ENOENT`. If `batch_seq` was valid, a refused batch uses up its number and breaks
  the queue.
- **`Rwrite` means accepted**, not done. Objects that the batch names stay until it is done, even if they are freed.
- **`Tfsync`** waits until all batches that were accepted before it are done. Then it fails with the first error if the queue was
  broken when it began or one of these batches failed, with `EIO` or `ECANCELED` if the context has ended, and with `EINVAL` if a number before an accepted batch is missing. With `+ordered`, it comes after all earlier
  `Twrite`s, so a client can send batch and `Tfsync` together. It has to check both answers.

#### `queue/<qid>/fence` (0444)
Reading at offset `0` returns the number of the last batch that is done, whether it succeeded or not (`"42\n"`), and `"0\n"`
before the first. This never waits.

#### `queue/<qid>/events` (0444)
A stream of records, from those that are made after it was opened. So open it before submitting. Each open file has its
own position, and the offset of a `Tread` does not change it. `count` must be 40 or more, and only whole records are returned.

```text
Offset  Size  Field
0       8     batch_seq     Number of the batch
8       4     command       Index of the command in its batch, or 0xFFFFFFFF for the whole batch
12      4     status        0 = OK, otherwise POSIX errno
16      8     submitted_ns  When the GPU's driver got it
24      8     start_ns      When it began
32      8     end_ns        When it ended
```

- The times are from one clock of the device: only differences between them mean something. All are 0 if they are not known.
- There is one record for each batch that was accepted, and with `PROFILE` one for each of its dispatches, copies, fills and writes before it. Other commands have none, as
  the GPU does nothing for them. A batch that was refused has no record: its `Twrite` failed.
- The queue keeps the last 1024 records. A reader that is further behind gets one with `status` `EOVERFLOW`, whose
  `batch_seq` is the last batch that is done, and goes on from there.
- **It has no end while the context lives,** so `cat` and `grep -r` wait here.
- **A `Tread` waits if there is no record.** A second one on the same open file meanwhile fails with `EBUSY`. It returns 0
  bytes when the context ends. Waiting does nothing to the queue, however long it takes.
- **After an answer with fewer bytes than `count`,** the next `Tread` of the same open file at exactly the offset where it
  ended returns 0 bytes, once, and whatever its `count` is. The Linux kernel sends that one by itself, and gives the program
  nothing [before it is answered](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/parked-requests.md#what-linux-does). Programs on a mount do not
  notice. Clients that speak 9P themselves always read at offset 0, so for them 0 bytes only mean the end of the context.
- **`9P2000.L+changes`:** clients can watch `queue/<qid>/fence` with bit 63 of `Tgetattr`, and read the news from `/changes`.
  That tells them that batches are done, without a waiting read for each queue. Several batches can be one change, so read `fence` after it. The end of a queue or context is
  a change too. No other file can be watched, and the answer to `Tgetattr` says so.

---

## 4. Ordering and Round Trips

What may be sent without waiting for answers, with `9P2000.L+ordered`:

| First | Then | Sent together? |
| --- | --- | --- |
| `Twrite(mem)` | `Twrite(mem)`, at other offsets | Yes, in any order of effect |
| `Twrite(submit)` | `Twrite(submit)` | Yes: `batch_seq` decides the order |
| `Twrite(submit)` | `Tfsync(submit)` | Yes: the `Tfsync` covers it |
| `Tfsync(submit)` | `Twrite(submit)` of more than one batch | **No:** they can overtake each other, and then the `Tfsync` gives `EINVAL`, as one is missing. To keep on sending, learn from `events` |
| `Twrite(mem)` | `Twrite(submit)` of a batch that uses the data | **No:** wait for all `Rwrite`s, or use `OP_WRITE_BUF` |
| `Twrite(submit)` | `Twrite(mem)` or `Tread(mem)` of a buffer that the batch uses | **No:** wait until the batch is done |
| `Tfsync(submit)` | `Tread(mem)` of its results | **No:** wait for `Rfsync`, as reads can overtake it |

Reading or writing a buffer while a batch uses it gives undefined content, but harms nothing else.

### Pattern A: Upload → Compute → Download

```text
Flight 1 (Upload):
  Twrite(mem/1, off=0,    1 MiB)  ─┐
  ...                              ├─ in parallel on Workers::files
  Twrite(mem/1, off=15MiB, 1 MiB) ─┘
  <-- wait for all Rwrite, and check them

Flight 2 (Compute + Wait):
  Twrite(queue/0/submit, batch_seq=1, [bind, args, dispatch × N])
  Tfsync(queue/0/submit)           ── waits until batch 1 is done
  <-- wait for Rwrite and Rfsync, and check both

Flight 3 (Download):
  Tread(mem/2, off=0,    1 MiB)   ─┐
  ...                              ├─ in parallel; encrypted on Workers::sends
  Tread(mem/2, off=15MiB, 1 MiB)  ─┘
  <-- receive all Rread(mem/2)
```

That is **3 round trips** of waiting, however many kernels the batch has, in addition to the time for transfers and the GPU.
It assumes that the connection is kept busy. The server works on a limited number of requests of a session at once (8 by
default), so with small messages on a fast network, a large transfer waits for more round trips.

### Pattern B: Steady State (Resident Weights)

The weights stay in VRAM, and each step only has a small input of up to 64 KiB for each `OP_WRITE_BUF`:

- **Flight 1:** `Twrite(submit, [OP_WRITE_BUF input, bind, args, dispatch × N])` and `Tfsync(submit)`.
- **Flight 2:** `Tread` of the output.

That is **2 round trips** for each step. Larger inputs need one more. To hide them, upload the next input into a second buffer
while the GPU works on the first.

---

## 5. End-to-End Shell Walkthrough

```bash
# Mount exported GPU over TLS 1.3 (cache=none is mandatory for synthetic files), for one user of this computer
sudo mount -t 9ps gpuhost.lan:/gpu0 /mnt/gpu0 \
    -o port=5641,cert=$HOME/.certs/me.crt,key=$HOME/.certs/me.key,ca=$HOME/.certs/ca.crt,cache=none,msize=1048576,access=$(id -u)

# Inspect device capabilities
cat /mnt/gpu0/info

# Allocate a leased context and keep fd 3 open for its lifetime
exec 3< /mnt/gpu0/clone
read -r cid <&3
ctx="/mnt/gpu0/ctx/$cid"

# Replies are read through the same descriptor, and begin with "ok" or "error"
exec 4<> "$ctx/ctl"
ask() { printf '%s\n' "$1" >&4; read -r is value <&4; [ "$is" = ok ] || { echo "$1: $value" >&2; exit 1; }; }

# Allocate three 4 MiB VRAM buffers (A, B, C)
ask 'alloc 4194304'; buf_a=$value
ask 'alloc 4194304'; buf_b=$value
ask 'alloc 4194304'; buf_c=$value

# Upload input vectors directly into VRAM
cp a.bin "$ctx/mem/$buf_a"
cp b.bin "$ctx/mem/$buf_b"

# Create and compile an OpenCL C kernel
ask 'prog'; pid=$value
cat vec_add.cl > "$ctx/prog/$pid/source"
printf 'format=opencl-c\n' > "$ctx/prog/$pid/build" || cat "$ctx/prog/$pid/log"

# Dispatch 1,048,576 work-items, and wait for completion with fsync(2). "sync FILE" does not do that everywhere
printf 'dispatch %s vec_add 1048576 --args buf:%s buf:%s buf:%s\n' \
    "$pid" "$buf_a" "$buf_b" "$buf_c" > "$ctx/queue/0/ctl"
dd if=/dev/null of="$ctx/queue/0/submit" conv=notrunc,fsync status=none || cat "$ctx/status"

# Read results back from VRAM
cp "$ctx/mem/$buf_c" c.bin

# Close both leases: the context ends, and all of its VRAM is freed
exec 4>&-
exec 3<&-
```

---

## 6. Error Mapping

| Condition | 9P `Rlerror` (`errno`) | Notes |
| --- | --- | --- |
| Unknown command, malformed binary batch, invalid offset/args, shader compile error | `EINVAL` | Detailed text written to `ctx/<cid>/status` or `prog/<pid>/log` |
| Unknown context, buffer, program, queue, or kernel entry name | `ENOENT` | — |
| Write past buffer `st_size` or source limit | `EFBIG` | — |
| Quota exceeded (`max-contexts`, `max-buffers-per-context`, etc.) | `ENOSPC` | — |
| VRAM budget (`vram-mib`, `vram-per-context-mib`) or host staging RAM exhausted | `ENOMEM` | Checked before calling backend allocator |
| Operation unsupported on node (e.g., most sizes of `truncate`, `symlink`, `rename`, freeing queue `0`) | `EOPNOTSUPP` / `EBUSY` | — |
| A batch failed, or one before it, and the queue was not `reset` | `ECANCELED`, or the first error | For `Tfsync` of `submit` |
| A time limit, a GPU fault, or the end of the worker | `EIO` | The context is `lost`, `status` has the reason |
| Wait ended by `cancel`, `destroy`, or the end of the context | `ECANCELED` | At the end of the context, `events` returns 0 bytes |
| Too many requests wait for the GPU | `EBUSY` | More than 64 of a session |
| Too many batches are not done yet | `EBUSY` | More than 64 of a context |
| The client has given up a parked request with `Tflush` | `EINTR` | — |

### Errors through a mount

Measured with `cache=none`. Errors of `open` and `read` arrive as they are. **Those of `write` depend on the kernel.** Linux 7.0 passes them on.
With 6.17, `write` returns 0, and the next `write` to that file fails with `EIO` and **is never sent**, also if it is from another
program. So:

- Replies of `ctl` tell errors, see [3.5](#35-ctxcidctl-0666--ctxcidstatus-0444).
- Shells notice a failed `>`, as they try again after 0. With 6.17 they always say "Input/output error".
- For other files, such as `mem/<bid>`: a program has to take 0 for an error. `fsync` then gives the real one, and the
  next `write` works again. Without it, the next call for that file fails with `EIO`, also if it is a `read`.

Clients with a connection of their own get every error at once.

**Do not use `umount -f`** while programs use the mount. It says "target is busy", but Linux has given up the connection: everything in the mount fails
with "Input/output error", and contexts stay until a real `umount`, as it does not tell the daemon anything any more. End the programs first, and then
use `umount`.
