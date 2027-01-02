# Plan for Phase 1: Thin Slice with `MockBackend`

**Status:** accepted, January 2027, with all [decisions](#decisions). **All steps are done:** 1, [2](phase-1-step-2.md), [3](phase-1-step-3.md),
[4](phase-1-step-4.md), [5](phase-1-step-5.md), and [6](phase-1-step-6.md). It says how to do
[Phase 1 of the roadmap](roadmap.md#phase-1--thin-slice-with-mockbackend).
Steps 1 to 3 are planned in detail, and the others only as far as they can be now.

## In short

- **Six steps.** Each ends with tests in CI, and can be committed by itself.
- **The riskiest part comes early:** step 2 builds the worker process and its supervisor, and tests them without 9P.
- **What exists is used:** the daemon's frame comes from `apsiod`, the handling of processes is learned from the spike, and
  waits use the parked requests of libapsio.
- **The design was corrected first:** comparing it with the code of libapsio and libkasofs had shown gaps.

## Decisions

By the maintainer, January 2027. The other documents say the same.

| | Question | Decision |
| --- | --- | --- |
| 1 | The roadmap used parked requests from Phase 2 on, with a limit of 5 s for waits until then. Both libraries have them now. | **Use them at once** for `fsync` of `submit`. There is no limit of 5 s, which would be built only to be removed |
| 2 | `dispatch` needs a program id, but Phase 1 has no programs. How does a client name a built-in kernel? | **Program `0`** stands for the kernels that a backend brings along. Real programs count from 1, so it is free. Only `mock` has one, others answer `ENOENT` |
| 3 | Several `gpu-threads` can wait for one worker. Who reads its socket? | **Only the supervisor.** It gives each reply to the request with that number, and wakes its thread. So there is one place that checks what a worker says, and a cancelled context wakes its waiters even if the process is stuck. It costs one more change of threads for each request: step 4 measures that |
| 4 | How does the daemon find `9p-gpu-worker`? | **Relative to its own program:** `../libexec/9p-gpu/9p-gpu-worker`. The build directory has the same layout. No setting and no environment variable, as either could name another program |
| 5 | A session can have 8 requests at work, and there were to be 8 `gpu-threads`. So one client with a stuck context can hold all of them, until the time limit. | **16 `gpu-threads` by default,** as `apsiod` has for files. Two such sessions can still do it. But all sessions belong to one user, and the wait is limited |
| 6 | Which settings does the first daemon accept? | **Only those that work.** All others are unknown, and stop the start. So `docs/example.conf` stays the goal, and is not valid before Phase 2. Tests have their own settings |
| 7 | What do the tests use as a 9P client? | **The small Python client of `apsiod`'s integration tests,** extended by `fsync` and by requests sent together. Tests in C++ call `Supervisor` and `GpuFS` directly |

## What was added to the design

These follow from the code. They are in [architecture.md](architecture.md) now, and each needs a test.

- **`SIGTERM` while threads wait for a worker.** `Server::run` returns only when no thread works for it, and an
  allocation behind a kernel that hangs can take 20 s. So the control thread first has the supervisor kill all workers,
  and refuse new ones. Only then does it stop the server. The supervisor goes on to reap them.
- **Blocked signals are inherited.** The daemon blocks `SIGTERM` and others for its control thread. `posix_spawn` has to clear
  the mask for the worker.
- **No `PR_SET_PDEATHSIG`.** It is sent when the *thread* ends that started the worker, and not the process. The closed socket
  tells the worker that the daemon is gone.
- **Who frees a context.** The last reference to it unmaps the shared memory and closes descriptors. That must not be the
  server's thread. So the supervisor keeps a reference until the process was reaped, and is the one to drop the last. A thread
  that still works for the context can also be it.
- **A hang in the mock blocks transfers of its context too,** as a real driver does. Otherwise CI would not test the case that
  decision 5 is about.

## Steps

### 1. Build and an empty daemon — done

**Result:** `9p-gpud --check` and `--version` work. It listens on a Unix socket, lets its own user in, shows an empty tree, and ends
on `SIGTERM`.

| From `apsiod` | Files |
| --- | --- |
| Nearly as they are | `configure`, `Makefile.in`, `.clang-format`, `CPPLINT.cfg`, `cmake/compile_flags.cmake`, `src/{log,signals,threadPool}`, `test/test_{signals,threadPool}.cpp` |
| Shortened | `conanfile.py`, `CMakeLists.txt`, `ci/export-deps.sh`, `src/{main,config,daemon}` |
| Later | Gateway, TLS, memory guard, metrics, systemd, packages |

- **Dependencies:** libsolace, libtextparse, libstyxe, libkasofs, libapsio, libkvic, libclime, and liblogq, pinned to the commits that
  `apsiod` uses. They were tested together, and have parked requests. Move both when one needs something newer.
- **Settings:** `listen` (`unix:` only), `auth: local`, `share` (`mock:` only), `max-clients`, `memory-mib`, `gpu-threads`, and
  `log-level`. A setting arrives with the code that obeys it. What can be seen to fail without trying, such as a
  path that is too long, is found by `--check` too.
- **CI:** build and test with GCC and Clang, `make codecheck`, and the existing job for links and the spike.

**Tests:** each wrong setting stops the start, with its line. Root is refused. A client attaches and lists an empty directory. The
daemon ends within a second with a client connected.

### 2. Worker, protocol, and supervisor

**Result:** a library that starts a worker, asks it, and can always end it. There is no 9P in it yet.
Messages, states and threads are in [a document of their own](phase-1-step-2.md).

| File | Content |
| --- | --- |
| `src/workerProtocol.hpp` | Messages of fixed size with version, kind, and request number. Shared by both programs |
| `src/supervisor.{hpp,cpp}` | The thread with `epoll` over sockets, `pidfd`s, and an `eventfd` to wake it. Starts, time limits, kill, and reaping |
| `src/gpuContext.{hpp,cpp}` | One context: its worker, its shared memory in slots, its state, and its node for the supervisor's list |
| `src/worker/main.cpp` | The control thread, which ends the process when the socket closes, and the one that calls the backend |
| `src/worker/gpuBackend.hpp`, `mockBackend.{hpp,cpp}` | The interface, and buffers in host memory with the built-in kernels |

Order of work: start and "ready", then kill and reap, then allocation and transfers, then commands with their time limit.

**Tests**, all with real processes:

- Kill while the worker is idle, starts, allocates, transfers, sleeps, and hangs. It is reaped, and the quota is back, within a
  second
- The worker crashes, does not start, never says "ready", or has another version
- A worker that lies: a wrong size, an unknown request number or id, a reply that comes twice, and a message cut short. Each ends
  that context and nothing else. A small program in `test/` plays this worker
- The end of a context allocates nothing. All allocations fail during this test, as in libkasofs' `test_hostfsAllocation`
- A process that can not be reaped keeps its quota, and its waiters are woken. The supervisor is given a stand-in for the system
  calls here
- The process that started workers is killed: no worker is left
- All of it under AddressSanitizer and ThreadSanitizer, in CI

**Stop here if** the end of a context can not be kept free of waiting and allocation. Then the design has to change before
`GpuFS` depends on it.

### 3. `GpuFS` with contexts

**Result:** `version`, `info`, `clone`, `ctx/<cid>/ctl` with `alloc`, `free` and `destroy`, and `status`.
Its details are in [a document of their own](phase-1-step-3.md), which was checked with a mount of Linux.

- `src/gpuFs.{hpp,cpp}` is a `TreeFilesystem`. `prepare` returns a task for `clone` only. Everything else is a table in memory.
- `src/nodeId.hpp` has the [`fileId`](architecture.md#41-inodefileid), and `src/command.{hpp,cpp}` the parser for `ctl`.
- `open` of `clone` does not wait for the worker: its first read does.
- New settings: `vram-mib`, `max-contexts`, `max-buffers-per-context`, and `staging-mib`.

**Tests:**

- `clone` to clunk. Two leases, of which either is closed first. `destroy` with leases open
- A client disconnects while `clone` is being opened: no worker and no charged place is left
- Replies: each open `ctl` has its own, they can be read byte by byte and at any offset, and a new command replaces them
- All quotas of this step, with the error that the [specification](filesystem-spec.md#6-error-mapping) says
- All `fileId`s differ and none is 0. What is gone answers `ENOENT`, also by a fid from before
- `SIGTERM` during each of these

**Linux was looked at first,** with a throwaway server: see [what it does](phase-1-step-3.md#what-linux-does). That
changed the specification while little depended on it. The mount becomes a test.

### 4. `mem/<bid>`

Its details are in [a document of their own](phase-1-step-4.md).

Reads and writes through the slots of the shared memory, on `gpu-threads`. Tests for ends and sizes, parallel writes, `free` while
open, a full `staging-mib`, and transfers of others while one context hangs. Measure: bandwidth and time of a small request, beside
the plain copy of the spike.

### 5. `queue/0`

Its details are in [a document of their own](phase-1-step-5.md).

`dispatch` in `ctl`, and `fsync` of `submit` as a parked request. `kernel-timeout-ms` for each command. Tests: `fsync` before, during
and after the end of a command, `Tflush`, more waits than threads, and a context that is lost while others wait for it.

### 6. Exit criteria

Its details are in [a document of their own](phase-1-step-6.md).

The [walkthrough](filesystem-spec.md#5-end-to-end-shell-walkthrough) without the compiler steps, as a script in the virtual machine.
The scenarios of the roadmap once more against the whole daemon: clients that are gone, `hang`, `crash`, and `SIGTERM`. Then the
documents are compared with what was built.

## Not in Phase 1

Programs, binary batches, `events`, `fence`, `stats`, more queues, TLS, metrics, the memory guard, Landlock, and OpenCL. Opening
`submit` works, as `fsync` needs it, but writing to it fails with `EOPNOTSUPP` until Phase 2.

## Risks

| Risk | What is done about it |
| --- | --- |
| Races between supervisor, `gpu-threads`, and server | Step 2 tests them alone, under ThreadSanitizer |
| Linux' 9P client does something unexpected, as with [short answers](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/parked-requests.md#what-linux-does) | A mount in step 3 already |
| The supervisor's thread slows transfers down | Measured in step 4. The `gpu-threads` could read the socket themselves, but then decision 3 has to be made again |
| The mock hides what real drivers do | It behaves as Phase 0 measured: a hang blocks its context, and a crash ends the process. The rest is Phase 3 |
| CI of libapsio and apsiod builds all dependencies, which takes long | Cache Conan's packages by the pins, as they do |
