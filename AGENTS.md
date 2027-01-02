# Working on 9p-gpu

`9p-gpu` is a synthetic 9P GPU compute server daemon (`9p-gpud`), client library, and OpenCL ICD built on
[libapsio](https://github.com/abbyssoul/libapsio) and [libkasofs](https://github.com/abbyssoul/libkasofs), following
the architecture and operational discipline of [apsiod](https://github.com/abbyssoul/apsiod).

When in doubt about daemon structure, configuration, logging, metrics, threading, TLS, or build/packaging conventions,
**follow `apsiod`**.

**Where things stand:** the [roadmap](docs/roadmap.md) has the phases, and the [plan for Phases 2 and 3](docs/phase-2-plan.md) the next steps
and the decisions. Do not open those again without a new reason.

## How to Work Here

- **Compare a plan with the code of libapsio and libkasofs before building it.** The design read well, but their headers and
  `Server::run` showed that `SIGTERM` could wait 10 s for a worker that starts, and that nobody had said who frees a context.
- **After a design decision, search all documents for the old one,** this file included: the 5 s limit for waits was in
  three files, and at several places. Then read the whole diff. Links are checked by `python3 ci/check-links.py`.
- **A test must fail if it could not measure.** The first spike said "ok" after a time limit, and measured another GPU than it used.
  Cause each fault on purpose and check that it is noticed, as `--test self` of the spike does.
- **An API that reports success proves nothing about a GPU.** Compare results with the right ones, in a second process too. With
  Rusticl, only that showed that one client's hang spoiled the results of another. Repeat such tests: it was 3 of 5 runs.
- **Faults on purpose need a control run** without any, under the same load. One test failed in it too, as its time limits were too short,
  and so had "noticed" every fault.
- **To test for a race, try thousands of times at the very moment,** and remove the lock to see whether the test notices. One try for each start of a
  worker never hit a window of nanoseconds.
- **Before you blame a change for a failure under load, run the old code under the same load.** The stress run failed once beside five builds, and
  the old code did as often. Give tests of time limits seconds.
- **Linux 6.17 does not pass on errors of `write`:** it returns 0, and loses the next one. 7.0 does, and 6.8 reads nothing from files of size 0. So
  mounts are tested with more than one kernel. See [errors through a
  mount](docs/filesystem-spec.md#errors-through-a-mount) before you design a file that programs write to.
- **Build with Clang before you push,** see [CONTRIBUTING.md](CONTRIBUTING.md): `CXX=clang++ ./configure` still uses GCC. CI failed for that, and
  the first fix was wrong too.
- **Try each new file through the daemon too, not only through a `Vfs` in C++.** No directory could be opened by clients, and a C++ test
  had confirmed the error as right.
- **ThreadSanitizer on the daemon reports hundreds of races in hand-overs of libapsio,** as it does not see the atomics of a library
  built without it. They are false: with libapsio and libkasofs built with `-fsanitize=thread` too, there were none. Do that before you
  believe or dismiss one.
- **GPU tests on a computer that others use:** ask first, and say what has to stop. Read the [results](docs/gpu-process-spike.md) for its
  driver. Go from harmless to harmful: `self`, `cost`, `kill`, then `alloc` and `fault`, and hangs of 15 s last. Look at the
  kernel's log and all services before and after.
- **`sync FILE` of uutils, which Ubuntu 25.10 has, never calls `fsync`,** and ends with 0. In scripts and documents, wait with `dd … conv=notrunc,fsync`.
- **`chmod` of GNU hides `EOPNOTSUPP`,** and ends with 0. Look at what programs say to an error, not only at what the server answers.
- **A benchmark measures its client too.** One in Python that joined and copied messages showed a third of the real speed. Before you write a
  number down, compare it with another client, one after the other.
- **If a fault on purpose goes unnoticed, first check that it changes anything,** and that your edit of it was applied. If it is noticed by tests
  that have nothing to do with it, look at their errors: once `/tmp` was full of such builds, and every fault seemed to be noticed.
- **Linux' 9P client is tested in a virtual machine,** without root. `test/vm/run.sh` takes seconds. It needs `KERNEL`, a copy of
  `/boot/vmlinuz-*` that you can read. Do it early: what Linux does after a short read was not expected.
- **This repository is public.** No names of computers, addresses, or paths in a home directory, also not in logs that are quoted.
  This may find nothing:

  ```shell
  git grep -nIE '192\.168\.|/home/|[A-Za-z0-9._-]+@[A-Za-z0-9-]+\.[a-z]+' -- ':!LICENSE' ':!AGENTS.md' |
      grep -vE 'users\.noreply\.github|@example\.|modprobe@|/home/tester'
  ```

- **Use it as another computer does.** All tests ran with the same user on both sides, and so none saw that nobody but root could open a file on
  another computer. `test/vm/mount.py` uses a user with TLS whom the server does not know.
- **After a change to the package, settings or the unit,** rehearse the [release](docs/releasing.md): CI then installs it, and uses the service as root made it.

## Coding Conventions

Apply [libsolace's C++ coding conventions](https://github.com/abbyssoul/libapsio/blob/master/docs/coding_convention.md) to all library, daemon, client, and
test code. Require C++23 or newer.

- Follow the library design principles: prefer fixed-size storage for known counts; the application owns threads,
  process lifetime, and logging destinations.
- Never allocate implicitly on hot paths. Resource-owning types are move-only and created by `make*` factories that
  return `Result<T, Error>`.
- Return expected failures as `Result` (`Ok`, `makeError`), and absence as `Optional` (`none`). Exceptions are only
  for contract violations (`assert*`).
- Return outputs by value. Use an output parameter only for caller-owned storage, as a writable view or `T& dest`,
  and never as a pointer. Constants are `PascalCase`.
- Use east const and default to `auto const` for initialised locals. Use `mv`/`fwd` rather than
  `std::move`/`std::forward`. Use `libsolace` views and containers where appropriate; pass views by value.
- Format with `.clang-format` (matching `apsiod`): tabs, 120 columns, return type on its own line in top-level
  definitions.

## Server & `libapsio` Invariants

- **Never block the `libapsio` server thread.** `apsio::Server::run()` runs on the main thread and shares VFS state
  without locks. All operations that can wait for a worker process — start, VRAM allocation/free, transfers, builds, and
  submission — **must** run off-thread via `kasofs::SharedContent` (on `Workers::files`) or
  `kasofs::TreeFilesystem::prepare` (`kasofs::TreeTask`).
- **The daemon never loads or calls a GPU driver.** Only `9p-gpu-worker` does, one process for each context: a kernel can not
  be aborted from inside its process, and a GPU fault can end it. `MockBackend` runs there too, so that CI tests this path.
- **A context ends in one way: `SIGKILL`.** Do not add a graceful path. Closing a lease only marks the context, signals the
  `pidfd`, and links the context's own node into the supervisor's list: no waiting, and no allocation. Its quota stays charged
  until the process was reaped.
- **Do not trust the worker.** It runs code of clients. Copy what it sends out of the shared memory, then check it.
- **Never perform slow GPU work inside `lookup`, `stat`, `readDirectory`, or `setAttributes`.** `libapsio` runs those
  on the server's reactor thread.
- **Keep worker waits bounded and cancellable.** `apsio::Server::run()` only returns when no worker thread is still
  running a task for it. Waits for the GPU (`events`, `Tfsync` of `submit`) are parked requests of libapsio, and never take a
  thread.
- **Only the supervisor reads the sockets of workers,** and it drops the last reference to a context: to free the shared
  memory can take 17 ms. Hand yours over with `Supervisor::drop`. On `SIGTERM`, it first kills all workers, or threads
  that wait delay the end. It still reaps until the daemon ends.
- **Read a worker's socket to its end.** If it had not read all itself, Linux reports `ECONNRESET` once, before what it has sent.
- **Refer to a `Context`, never to its `GpuContext`.** The last reference to that frees the shared memory, which takes long. `~Context` hands it over to
  the supervisor.
- **The tag of an error of `GpuContext` is read by users of `ctl`,** after the name of its `errno`. Write words, not `function:detail`.
- **A `ContextObserver` is called on the supervisor's thread:** it must not wait, or all contexts do. Each context gets `onStarted` once, and each
  accepted batch `onFinished`. It may not have references to contexts, or none is ever freed.
- **A wait that ends never changes a queue.** Only the supervisor enforces `kernel-timeout-ms`, for each batch.
- **A batch has one way to be written,** as all that means nothing has to be 0. `make fuzz` checks this: whatever is accepted, `BatchBuilder` writes the same bytes again. Keep
  that for new commands.
- **A number of a batch is used up once it was possible,** also if the batch is refused: others that came early wait for it. Only `EBUSY` gives it back.
- **Order:** libapsio can overlap `Twrite`s. Batches run in the order of `batch_seq`, never in that of their arrival.
- **A `fileId` is never 0**, which means "none" to libapsio, and has 56 bits.
- **Nothing `noexcept` may allocate.** `std::bad_alloc` must never escape handlers on the server thread.
- **Never run as root.** Refuse startup if `geteuid() == 0`. Access local GPUs via unprivileged group membership
  (e.g., `render` / `video`).
- **Fail closed on configuration.** Parse configuration with `libkvic`. Any unknown, duplicate, missing, or ineffective
  setting must stop startup; `--check` validates before serving.
- **Non-blocking logging and metrics.** Log through `liblogq` (`discard_new`, never `stderr`/`std::clog` directly).
  Report telemetry via `libmetriq` without client/file/kernel-name labels.
- **Enforce VRAM and object quotas before allocating.** Track VRAM budgets per context and per share, and object counts,
  in `GpuFS` so a single client cannot exhaust host or device memory. Clear new buffers.
  Mirror `apsiod`'s `MemoryGuard` for host RAM.
- **Dependencies & build.** Use Conan 2 + CMake 3.20+ (same layout as `apsiod`), exporting unreleased sibling
  dependencies (`libsolace`, `libstyxe`, `libkasofs`, `libapsio`, `libclime`, `libkvic`, `liblogq`, `libmetriq`) via
  `ci/export-deps.sh` (or `DEPS_SOURCE=.. bash ci/export-deps.sh`).
- **Always keep a GPU-free `MockBackend` working.** Protocol, fid-lifecycle, disconnect-cleanup, quota, and OpenCL ICD
  tests must run in CI without physical GPU hardware.
