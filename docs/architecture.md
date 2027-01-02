# Architecture: `9p-gpud`, `GpuFS`, and OpenCL ICD

`9p-gpud` is modeled on [apsiod](https://github.com/abbyssoul/apsiod/blob/master/README.md): a thin, hardened daemon around
[libapsio](https://github.com/abbyssoul/libapsio/blob/master/docs/design.md) and [libkasofs](https://github.com/abbyssoul/libkasofs/blob/master/docs/desing.md). Where `apsiod` mounts
`kasofs::HostFS` to export host directories, `9p-gpud` mounts `GpuFS`, a `kasofs::TreeFilesystem` of its own, to export
GPUs as synthetic trees.

It differs from `apsiod` in one important way: **the daemon never loads a GPU driver.** Each context has a worker process
that does, and that can be killed.

**It is the goal for version 1.** Missing so far: metrics (Phase 6), and all
[clients](#7-clients) but the mount.

---

## 1. Overview

```text
Workstation (no GPU required)                 GPU host (AMD / NVIDIA)
┌──────────────────────────────────┐          ┌───────────────────────────────────────────────────┐
│ Shell / Python / POSIX programs  │          │ 9p-gpud (unprivileged user)                       │
│   └─ mount.9ps -o cache=none     │ 9P2000.L │   apsio::Server    one reactor thread, TLS 1.3    │
│                                  │ +ordered │   kasofs::Vfs      one GpuFS per share            │
│ OpenCL programs                  │ +changes │   Workers::files   gpu-threads: talk to workers   │
│   └─ libOpenCL.so (ICD loader)   │ ◄══════► │   Workers::sends   send-threads: encrypt, send    │
│      └─ lib9pgpu-ocl.so          │ TLS 1.3  │   Supervisor       one thread: watchdog, reaping  │
│         └─ lib9pgpu-client       │          └──────┬─────────────────────┬──────────────────────┘
└──────────────────────────────────┘                 │ socketpair + shared │ memory, per context
                                              ┌──────▼───────────┐  ┌──────▼───────────┐
                                              │ 9p-gpu-worker    │  │ 9p-gpu-worker    │
                                              │ context 1        │  │ context 2        │
                                              │ GpuBackend       │  │ GpuBackend       │
                                              └──────┬───────────┘  └──────┬───────────┘
                                                     └─── GPU driver ──────┘
```

---

## 2. Daemon Structure

| Module | Role |
| --- | --- |
| `main.cpp` + `libclime` | Command line (`--config`, `--check`, `--version`) |
| `config.{hpp,cpp}` + `libkvic` | Strict settings: unknown, duplicate or ineffective ones stop the start |
| `daemon.{hpp,cpp}` | Owns everything below |
| `log.{hpp,cpp}` + `liblogq` | Non-blocking log (`discard_new`, never `stderr` directly) |
| `metrics.{hpp,cpp}`, `telemetry.{hpp,cpp}` + `libmetriq` | Fixed-size metrics, exported by a thread of their own |
| `shareQuota.hpp`, `shareStats.hpp` | What the contexts of a share may have, and have done: counters that any thread can change |
| `memoryGuard.{hpp,cpp}` | Watches the host's memory (`reserve-mib`), refuses new contexts, and refuses or closes the newest clients |
| `signals.{hpp,cpp}` | Control thread: `SIGTERM`/`SIGINT` stop the server, `SIGHUP` reloads credentials |
| `threadPool.{hpp,cpp}` | `apsio::Executor` pools for `Workers::files` and `Workers::sends` |
| `gpuFs.{hpp,cpp}` | `GpuFS`: the tree, and who has which file open |
| `context.{hpp,cpp}`, `contextWaits.{hpp,cpp}` | A context with its leases, and the requests that wait for it |
| `command.{hpp,cpp}`, `ctlFile`, `queueFile`, `replyFile`, `memFile` | Commands as text, and the content of files that use a worker |
| `gpuContext.{hpp,cpp}`, `workerProcess.{hpp,cpp}`, `sharedMemory.{hpp,cpp}` | One worker: what it was asked, its buffers and commands, its process, and the memory shared with it |
| `supervisor.{hpp,cpp}` | Starts, watches, kills and reaps workers |
| `worker/` | The separate program `9p-gpu-worker`, with the backends |

All but those from `gpuFs` on are ported from `apsiod`.

### Lifetime

Members of `Daemon` are destroyed in this order:

1. `_server`. It ends all sessions, which closes their fids and so cancels their contexts, and waits for its threads.
2. `_sendThreads` and `_gpuThreads`.
3. `_vfs`, with each `GpuFS`. Contexts are shared, so content that outlives the driver stays valid.
4. `_supervisor`. It kills what is left, waits for at most 5 s, and logs the workers that have not gone.
5. `_memory`.

---

## 3. The Worker Process

### 3.1 Why

- **A kernel can not be stopped from inside its process.** OpenCL has no call that aborts a running kernel. A time limit
  could only end the *wait*: the kernel would keep the GPU, its VRAM and a thread of the daemon.
- **The same holds for a compiler** that does not end: `clBuildProgram` can not be cancelled.
- **A GPU fault can end the process.** ROCm's runtime [does](gpu-process-spike.md#23-invalid-memory), which in the daemon would
  disconnect everyone.
- **Kernels and compilers run what clients send.** They must not share an address space with the daemon's TLS keys.
- **Contexts get separate GPU address spaces**, as each is a process of its own.

The price is a start-up delay for each context, host memory for each copy of the driver's runtime, some VRAM that the
driver takes, and one more copy of bulk data. Phase 0 of the [roadmap](roadmap.md) measures these.

### 3.2 Start

`open(clone)` is a `TreeTask` on `Workers::files`:

1. `prepare`, on the server's thread, reserves a place under `max-contexts`, and a number.
2. `run` starts `9p-gpu-worker <backend> <selector>` with `posix_spawn`. The daemon has threads, so it never runs code of
   its own between `fork` and `exec`. The daemon blocks signals for its control thread, and a worker would inherit that, so its
   signal mask is cleared. The worker inherits one end of a `SOCK_SEQPACKET` socket pair and a `memfd`, and
   nothing else. Its environment has only what the driver needs.
3. The worker creates the backend's context and default queue, and reports that it is ready. This takes at most 10 s.
   **Nobody waits for that in `open`**, as the session does nothing else meanwhile, and a mount is one session. The
   first read of `clone` waits, [without a thread](#44-waiting-for-the-gpu).
4. `take` adds the context to `GpuFS`, before the worker is ready. If the session has ended, the task is destroyed
   instead, which ends the context as in [3.4](#34-end).

At start-up, and for `--check`, the daemon starts a worker once per share to read the device's properties for `info`.

**Where the program is:** `../libexec/9p-gpu/9p-gpu-worker`, relative to the daemon's own program. The build directory has the same
layout. There is no setting and no environment variable for it, as either could name another program. The daemon opens the file once,
when it starts, and always runs that one. So an update that replaces the file does no harm to a daemon that still runs.

**Its output** goes to `/dev/null`, as it runs code of clients, which could write anything into the log. The daemon logs how each process
ended.

### 3.3 Protocol between daemon and worker

- Small fixed-size messages with a request number go over the socket pair. Bulk data goes through the shared memory of
  `staging-mib`, which the daemon divides into slots. Both programs come from one build: the first message has a version,
  and any difference is an error.
- **Only the supervisor reads the sockets.** It checks each reply, gives it to the request with that number, and wakes the thread
  that waits for it. So a context that is cancelled can wake its waiters even if its process is stuck in the kernel.
- **A context has at most 128 requests and 64 batches under way.** So the socket always has room, and to send never waits. More
  requests wait for a place, and more batches fail with `EBUSY`.
- **A batch is checked twice:** by the daemon, before it uses up its number, and by the worker, which makes commands of OpenCL from it. Both use `BatchReader`. The worker
  copies it out of the shared memory at once, so that those that wait take no place from transfers. That is at most 64 MiB for each context, which `staging-mib` does not count.
- **Each queue has a thread in the worker,** which starts a batch when the one before is done. So queues do not wait for each other, and the driver knows all commands of a
  batch at once. A queue that is out-of-order is that of OpenCL, for the commands within a batch.
- The `memfd` is sealed against shrinking, so that a worker can not cause `SIGBUS` in the daemon.
- **The daemon does not trust the worker.** It checks each size, id and state in a reply, and copies what it checks out of
  the shared memory first. An invalid reply ends the context.
- The worker answers control messages on a thread that never calls the driver. When the socket closes, that thread calls
  `_exit`, so workers do not outlive a daemon that crashed. `PR_SET_PDEATHSIG` is not used: it is sent when the *thread* ends
  that started the worker.
- **Sources of programs are in the worker too,** and it builds on a thread of its own, so that transfers and commands go on. The log and the names of the
  kernels come back in a place of the shared memory that is only for builds.
- The worker reports each completed batch, and with `PROFILE` each command of it. The supervisor uses batches as the sign of progress.

### 3.4 End

There is one way to end a worker, whatever the reason: `SIGKILL`, sent with `pidfd_send_signal`. It is used when the last
lease is closed, for `destroy`, for a time limit, an invalid reply, and shutdown. The kernel driver gives back the GPU
resources of a process that has ended. So the path that matters after a crash is the one that is used and tested each time.

1. On the server's thread, closing the lease marks the context as cancelled, sends the signal, and links the context into the
   supervisor's list. **None of this waits or allocates:** the list node is part of the context.
2. The supervisor wakes those who wait for the context. Nobody else finishes a request, so none can be finished twice. It polls the
   `pidfd`s: when a process has ended, it reaps it and gives its VRAM and place back to the quota.
3. A process can be stuck in the kernel driver and survive for a while. Its quota **stays charged** until it is gone. After
   5 s, this is logged and `stats` counts it in `workers-stuck`.

**Who frees a context:** its last reference unmaps the shared memory and closes descriptors, which must not happen on
the server's thread. So the supervisor keeps a reference until the process was reaped. If the context was lost, `GpuFS`
can have one for longer, and hands it over to the supervisor, which drops it on its own thread. So the last one is that
of the supervisor, or of a thread that still worked for the context.

**`SIGTERM`:** `Server::run` returns only when no thread works for it, and an allocation or transfer can wait for long
if a kernel hangs. So the control thread first has the supervisor kill all workers, and refuse new ones. Those who wait
get `ECANCELED`. Only then does it stop the server. The supervisor goes on to reap until the daemon [ends
it](#lifetime).

### 3.5 Time limits

| Limit | Applies to | When it is exceeded |
| --- | --- | --- |
| `kernel-timeout-ms` | Each batch, from when it could start: when it was accepted, or the one before it in its queue was done. So it has to be enough for all commands of a batch | The worker is killed, and the context is `lost` |
| `build-timeout-ms` | Each build, from when it could start | The same |
| `kernel-timeout-ms` + 10 s | Each allocation and transfer | The same |
| 10 s | Start of a worker | The same |

**Transfers get the time of a kernel on top,** as on Intel and AMD a kernel of *another* client can stop them for that long. With 10 s
alone, clients that did nothing wrong would lose their contexts.

A queue can not be rescued after a time limit, as the kernel still runs. The client has to open a new context. Contexts
share the GPU, so a command can also be slow because of others: the limit must leave room for that.

Some drivers reset the whole GPU if they can not stop a kernel. Then other contexts are lost too, but the daemon and its
connections survive. None of those [that were measured](gpu-process-spike.md) did, but with Mesa's Rusticl others can be harmed.

**Until the limit, a kernel that hangs can stop all contexts on the GPU.** On Intel and AMD, but not on NVIDIA, [another process waited until it was
killed](gpu-process-spike.md#11-sigkill-with-a-buffer-of-256-mib-beside-a-neighbour). So where clients do not trust each other,
`kernel-timeout-ms` should be as short as their longest command allows. ROCm and NVIDIA's driver do not end a hang by themselves. And a kernel that
accesses invalid memory need not fail: on Intel it goes on with zeros, and the client gets no error.

### 3.6 Confinement

The worker runs as the same user as the daemon, so a separate address space alone does not protect the key *file*. Before
it loads the driver or starts a thread, the worker:

- sets `no_new_privs`, turns off core dumps, and asks the kernel to end it before the daemon when memory runs out;
- uses Landlock to allow only what a driver needs. It can read and execute what is in `/usr`, `/lib`, `/lib64`, `/bin`, and
  `/opt/rocm*` or `/opt/amdgpu*`; read `/etc/OpenCL`, `/etc/ld.so.cache`, `/sys`, and a few files of `/proc` that say nothing
  of other processes; and use `/dev/dri`, `/dev/kfd`, `/dev/nvidia*`, `/dev/null` and the like. Key files and homes are not
  among them, and programs of clients can not `#include` them;
- also uses it to deny TCP (from ABI 4, Linux 6.7), and abstract sockets and signals to other processes (from ABI 6, Linux
  6.12), as it could otherwise send signals to the daemon. With an older kernel, the log says what is missing.

Compilers need a directory for caches and temporary files. The daemon makes an empty one in `$TMPDIR` or `/tmp`, and removes it
at its end. All workers use the same, so **they can read and change each other's caches there**. The environment of a worker
has nothing else of the daemon's.

The daemon sets itself as not dumpable, so the worker can not attach to it or read its memory. On a kernel without Landlock,
the daemon refuses to start, unless `worker-confinement: no` is set.

**What this does not do:** a worker can still connect to Unix sockets that have a path, if this user may, and use UDP. The
systemd service hides the sockets. Nothing limits the memory of a worker, as drivers reserve far more address space than they
use: the [memory guard](#6-security-and-quotas) refuses new contexts, and the service has a limit for all. A `seccomp` filter may
follow in Phase 6.

---

## 4. `GpuFS`: a `kasofs::TreeFilesystem`

```cpp
GpuFS::make(_supervisor, share.device, quotas)
    .then([this](std::unique_ptr<GpuFS>&& driver) { return _vfs.registerFilesystem(mv(driver)); })
    .then([&](kasofs::VfsId id) { return _vfs.mount(_vfs.rootId(), share.name, id); });
```

### 4.1 `INode::fileId`

`libapsio` puts the driver's id into the top bits of a qid, which leaves 56 bits. A `fileId` of 0 means "no file id" to it,
so that value must never be used:

```text
[55..51]   5 bits  Kind, from 1:
                     1 ShareRoot    2 Version     3 Info         4 Stats         5 Clone        6 CtxDir
                     7 CtxRoot      8 CtxCtl      9 CtxStatus   10 MemDir       11 MemBuf      12 ProgDir
                    13 ProgRoot    14 ProgSource 15 ProgBuild   16 ProgLog      17 QueueDir    18 QueueRoot
                    19 QueueCtl    20 QueueSubmit 21 QueueFence 22 QueueEvents
                    23 ProgKernels
                     0 is never used, 24 to 31 are reserved
[50..25]  26 bits  Context id, from 1, or 0 for nodes of the share
[24.. 0]  25 bits  Buffer, program or queue id, or 0 if the kind has none
```

That is 67,108,863 contexts for each run of the daemon, and 33,554,431 buffers, programs, and queues each per context. Ids
are not reused. When they run out, `clone` or the command fails with `ENOSPC`. A test checks that all kinds encode to
different values, and none to 0.

### 4.2 Which thread does what

| Operation | Hook | Thread | May wait for a worker? |
| --- | --- | --- | --- |
| `lookup`, `describe`, `stat`, `readDirectory` | `TreeFilesystem` | Server | **No**: tables in memory |
| `setAttributes`, `truncate` | `TreeFilesystem` | Server | **No**: see the [truncation rules](filesystem-spec.md#truncation) |
| `open(clone)` | `prepare(Open)` → `TreeTask` | `Workers::files` | No: it only starts the process, which takes some 2 ms |
| `read(clone)` | Parked, see [4.4](#44-waiting-for-the-gpu) | None | It waits without a thread |
| `open` of all others | `TreeFilesystem::open` | Server | **No**: `prepare` returns no task |
| Reads of text, `fence`, and replies of `ctl` | `readAtOnce` | Server | **No** |
| `write(ctl)`, `write(build)` | `SharedContent::write` | `Workers::files` | Yes |
| `read`/`write(mem/<bid>)` | `SharedContent` | `Workers::files` | Yes |
| `write(submit)` | `SharedContent::write` | `Workers::files` | To pass the batch on, never for the GPU |
| `sync(submit)`, `read(events)` | Parked, see [4.4](#44-waiting-for-the-gpu) | None | It waits without a thread |
| `remove(...)` | None: `EOPNOTSUPP` | Server | **No**: `ctl` destroys objects, as libapsio does nothing else for a session meanwhile |
| `close` of the last lease | `TreeFilesystem::close` | Server | **No**: see [3.4](#34-end) |

`readAtOnce` must return `none` for `mem/<bid>` and for `events` without a record: libapsio calls it on the server's thread,
before it uses another one.

### 4.3 Sharing between threads

- `SharedContent` must not refer to its driver or the VFS. So each has a reference to the `Context`, which has
  the connection to the worker, and never a pointer to `GpuFS`. That of an open buffer is weak, as it is no lease.
- A context has one mutex for its tables and replies. It is held for short, and **never** while anything waits for the worker
  or a system call. The server's thread takes it for metadata.
- Objects that a `ctl` command makes appear in the tree without the VFS having made them. Nobody is told: only `fence` can be watched. Clients must not remember
  names, as `cache=none` says.
- An operation that is under way when its context ends gets `ECANCELED`, or `EIO` if the context was lost. It does not wait
  for the process to end.
- **A stuck worker holds the threads that wait for it,** until the time limit. A session has at most 8 requests at work, so there are 16
  `gpu-threads` by default: one client alone can not hold them all. Two sessions can, but all belong to one user. In a session with 8 such requests, everything else
  waits too, and nobody who waits can be killed. This is [accepted](phase-1-step-4.md#decisions) until Phase 3 shows how often drivers hang.

### 4.4 Waiting for the GPU

`Tfsync` of `submit` and `Tread` of `events` can wait for long. In `SharedContent`, each would hold one of the `gpu-threads`:
a single client could take them all, and stop the transfers of everybody. libapsio also does not cancel work that has begun
when it gets a `Tflush`, so a program that was killed would hang in the kernel's 9P client until the wait is over.

**The solution is in libapsio and libkasofs: [parked requests](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/parked-requests.md)**,
like libapsio's waits for news and locks. They were tried with the Linux kernel's client: a program that is killed while it waits is
gone in less than 10 ms. `9p-gpud` uses them from the start, and has no other way to wait.
In short:

- `GpuFS` says that a request has to wait, and signals an `eventfd` when batches are done. libapsio then asks who is ready.
- A parked request uses no thread and no message buffer, and does not count against `maxRequests`. A session can have 64.
- `Tflush` ends it with `EINTR`. `Tclunk` of its fid ends a `Tread`, but not a `Tfsync`. The end of the session drops it.
- A parked `Tfsync` still takes effect after the `Twrite`s before it.

On Linux, only a signal that ends a program ends its wait. One that it handles, as Python does with Ctrl-C, has to wait for the
answer. Linux also asks for the rest after a short answer, before the program gets anything. So `readAtOnce` of `events` has to
[end the file once](filesystem-spec.md#queueqidevents-0444) after each, or a program would see a record only with the next one.

The end of a *wait* never changes the state of a queue. Only the supervisor decides that a *command* took too long.

Clients with `+changes` can watch `queue/<qid>/fence` instead, which already needs no thread. `GpuFS::changesDescriptor` is
an `eventfd` that is signaled when a watched queue completes a batch.

---

## 5. `GpuBackend`

Backends are part of `9p-gpu-worker` only. They can block, and need not be able to cancel: the process is killed instead.

```cpp
class GpuBackend {
public:
    virtual ~GpuBackend() = default;

    virtual auto info() -> Result<DeviceInfo> = 0;

    /// Allocate and clear. The memory must be there when this returns, and not only when it is used first.
    virtual auto allocBuffer(BufferId id, uint64 bytes, BufferFlags flags) -> Result<void> = 0;
    virtual auto freeBuffer(BufferId id) -> Result<void> = 0;
    virtual auto writeBuffer(BufferId id, uint64 offset, MemoryView src) -> Result<void> = 0;
    virtual auto readBuffer(BufferId id, uint64 offset, MutableMemoryView dest) -> Result<void> = 0;

    virtual auto buildProgram(ProgramId id, BuildRequest const& request) -> Result<BuildResult> = 0;
    virtual auto destroyProgram(ProgramId id) -> Result<void> = 0;

    virtual auto makeQueue(bool isOutOfOrder) -> Result<std::unique_ptr<GpuQueue>> = 0;

    /// Check a command, and keep what it needs. Its start(queue) gives it to the GPU, and finish() waits for it.
    virtual auto prepare(KernelRun const& kernel) -> Result<std::unique_ptr<GpuCommand>> = 0;
    // The same for copies, fills, writes and barriers
};
```

This is shortened: see [`gpuBackend.hpp`](../src/worker/gpuBackend.hpp).

A backend serves one context, so it needs no handles for contexts.

1. **`MockBackend` (Phase 1, required for CI):** buffers in host memory, and built-in kernels: `vec_add`, `saxpy`, `copy`,
   `fill`, `sleep_ms`, `hang`, `crash` and `fail`. They belong to [program `0`](filesystem-spec.md#37-ctxcidprogpid--compute-kernels), and
   `hang` blocks transfers of its context too, as real drivers do. It runs **in the worker process too**, so that CI tests the path that kills it.
2. **`OpenCLBackend` (Phase 3):** ROCm on AMD, and NVIDIA's OpenCL. It compiles OpenCL C, so clients need no
   compiler. New buffers are filled with zeros, which clears what another context has left there. With
   NVIDIA, that also makes the allocation real and brings `ENOMEM` in time. On AMD it does **not**: the drivers [use the host's memory](gpu-process-spike.md#25-buffers-until-memory-runs-out) when the
   GPU's is full. Only the quotas prevent that.
   **ROCm is the choice for AMD.** With Rusticl, a kernel that hangs can [spoil the results of other
   contexts](gpu-process-spike.md#22-a-hang-that-nobody-kills-for-15-s), and both are told that all went well.
3. **`VulkanBackend` (Phase 6):** headless Vulkan compute with SPIR-V, for hosts without OpenCL.

---

## 6. Security and Quotas

- **Never root:** the daemon refuses to start as root. Its user only needs the groups of the GPU's device nodes.
- **TLS 1.3 with client certificates or pinned keys**, from libapsio, with reload on `SIGHUP`.
- **One daemon, one user.** As with `apsiod`, several users have a gateway and a daemon each.
- **New buffers are zero.** VRAM is not cleared between processes by every driver.

Quotas are checked and charged before a worker is asked, and given back when the object or the worker is gone:

| Setting | Limit for | Error |
| --- | --- | --- |
| `vram-mib` | Buffers of all contexts of **one share** in this daemon | `ENOMEM` |
| `vram-per-context-mib` | Buffers of one context. By default, the limit of the share | `ENOMEM` |
| `max-contexts` | Contexts of one share, those that are ending included, and those that were lost until they are closed | `ENOSPC` |
| `max-buffers-per-context`, `max-programs-per-context`, `max-queues-per-context` | Objects of one context | `ENOSPC` |
| `staging-mib` | Shared memory of one context: transfers, program sources, and batches on their way to the worker | They wait, or `ENOMEM` |
| `memory-mib`, `reserve-mib` | Messages of clients, and the host's free memory, as in `apsiod` | The client waits or is closed |

- **Daemons do not know of each other.** If several use one GPU, the administrator has to choose each `vram-mib` so that the
  sum fits. Two shares of one daemon for the same device are refused at the start.
- The driver's own VRAM for a context is not counted. Leave room for it: [155 MiB with ROCm, 83 MiB with NVIDIA](gpu-process-spike.md).
- The memory of worker processes is not in `memory-mib`, but the `MemoryGuard` sees it. While less than `reserve-mib` is left, `clone` fails with
  `ENOMEM`. `max-contexts` limits it too.

---

## 7. Clients

### 7.1 Mounts

Only `mount.9ps -o cache=none`, the Linux kernel's 9P client, is supported. `mount.9pfuse` is **not**: it goes through the
kernel's page cache and relies on file sizes, so synthetic files would be empty or stale, as would buffers that the GPU has
changed. It also opens files again after it lost its connection, and for `clone` that would mean a new, empty context. To
support it, it would need `direct_io`, and would have to let open files fail after a lost connection.

### 7.2 `lib9pgpu-client`

A C++23 client library for `9P2000.L+ordered+changes` over TLS 1.3 or a Unix socket. `libstyxe` provides the messages. The
connection, its TLS, tags, fids, pipelining and flow control have to be written: libapsio has no client to reuse.

- Large `msize` of up to 16 MiB, and a window of parallel `Twrite`s or `Tread`s. The server works on 8 requests of a
  session at once by default, so a larger window only helps to keep the connection busy.
- It builds `9PGQ` batches, numbers them, and applies the [ordering rules](filesystem-spec.md#4-ordering-and-round-trips).
- It never reconnects by itself: a context does not survive its connection, and the caller has to know.

### 7.3 `lib9pgpu-ocl.so`, a minimal OpenCL ICD

Installed through `/etc/OpenCL/vendors/9pgpu.icd`, and configured with `~/.config/9p-gpu/client.conf` or the file named by
`NINEPGPU_CONFIG`.

| OpenCL | `9p-gpu` |
| --- | --- |
| `clGetPlatformIDs`, `clGetDeviceIDs`, `clGetDeviceInfo` | Read `info` once. Its `cl-*` lines have what only OpenCL asks for |
| `clCreateContext` / `clReleaseContext` | Open `clone` / `Tclunk` |
| `clCreateBuffer` / `clReleaseMemObject` | `alloc` / `free` in `ctl` |
| `clEnqueueWriteBuffer`, up to 64 KiB | `OP_WRITE_BUF` in the pending batch: ordered, and no round trip |
| `clEnqueueWriteBuffer`, larger | Wait for batches that use the buffer, then `Twrite`s. Later batches wait for their answers |
| `clEnqueueReadBuffer` | Flush, wait for the batches that write the buffer, then `Tread`s |
| `clEnqueueMapBuffer` / `clEnqueueUnmapMemObject` | A copy in host memory: read when mapped for reading, written back when unmapped after writing |
| `clEnqueueCopyBuffer`, `clEnqueueFillBuffer` | `OP_COPY_BUF`, `OP_FILL_BUF` |
| `clCreateSubBuffer` | Kept by the client, and sent as the offset of `OP_SET_ARG_BUF` |
| `clBuildProgram`, `clGetProgramBuildInfo` | `prog`, `source`, `build`, `log` |
| `clSetKernelArg` | Kept by the client |
| `clEnqueueNDRangeKernel`, with a global offset | `OP_BIND_PROG`, `OP_SET_ARG_*`, `OP_DISPATCH` in the pending batch |
| `clFlush` | One `Twrite` of the batch |
| `clFinish`, `clWaitForEvents` | The batch and a `Tfsync` in one flight, or `events` |
| `clGetEventProfilingInfo` | Batches with the flag `PROFILE`, and `submitted_ns`, `start_ns`, `end_ns` of `events` |

So 50 kernels in a row take one round trip, as long as the program does not wait or transfer large data in between.

**In the first version:** in-order queues, buffers with `READ_WRITE`, `READ_ONLY`, `WRITE_ONLY`, `COPY_HOST_PTR`,
`ALLOC_HOST_PTR` and `USE_HOST_PTR` (the last two as copies in host memory), programs from OpenCL C and from SPIR-V where
the device supports it, and everything in the table. Functions for rectangles are done as several copies.

**Not in it:** images, samplers, SVM, graphics interoperation, sub-devices, and out-of-order queues. A device must not
announce what does not work.
