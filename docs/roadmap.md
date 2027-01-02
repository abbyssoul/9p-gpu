# Roadmap

The phases are ordered by risk: what could change the design comes first. From Phase 1 on, each one ends with something that
runs, and with CI that needs no GPU.

---

## Phase 0 — Spike: What GPU Drivers Do When They Are Killed

**Done,** January 2027: see the [results](gpu-process-spike.md). The worker process holds what the design promises.

**Goal:** find out on real AMD and NVIDIA hardware whether the [worker process](architecture.md#3-the-worker-process) holds
what the design promises. The code is thrown away: one small OpenCL program, and one that starts and kills it.

### Questions

- Kill a process with `SIGKILL` while it is idle, transfers, compiles, runs a long kernel, and runs one that never ends. How
  long until the process is gone, and until all of its VRAM is back?
- Does that disturb another process that computes on the same GPU? Does the driver reset the GPU?
- What does a kernel that accesses invalid memory do to its process, and to others?
- What does each context cost: time to start, host memory, and VRAM?
- Does filling a new buffer with zeros make the allocation real, so that `ENOMEM` comes in time?
- How much bandwidth does the additional copy through shared memory cost?
- Does the driver work with the confinement by Landlock, and which paths does it need?

**Exit criteria:** the answers are in `docs/gpu-process-spike.md`, with hardware and driver versions. The limits and success
criteria in the other documents are confirmed or corrected. If a driver does not give VRAM back after `SIGKILL`, the design is
reconsidered before Phase 1.

---

## Phase 1 — Thin Slice with `MockBackend`

**Done,** January 2027. The [plan](phase-1-plan.md) has the steps and the decisions.

**Goal:** one complete path through all layers, over a Unix socket.

### Deliverables
- Build as in `apsiod`: `CMakeLists.txt`, `conanfile.py`, `Makefile.in`, `configure`, `.clang-format`, `CPPLINT.cfg`,
  `ci/export-deps.sh`, `LICENSE`.
- A minimal daemon: command line, strict settings with `--check`, log, signals, `gpu-threads`, and a Unix socket.
- `9p-gpu-worker` with `MockBackend`, the protocol between both, and the supervisor with its time limits.
- `GpuFS` with `version`, `info`, `clone`, `ctx/<cid>/{ctl,status}`, `mem/<bid>`, and `queue/0/{ctl,submit}`: text `dispatch`,
  and `fsync` to wait, as a parked request of libapsio.
- Tests over a socket:
  - `clone` → `alloc` → write → `dispatch` → `fsync` → read → `clunk`
  - A client that goes away during `sleep_ms` and `hang`, and a worker that ends by `crash`: the quota is back, and other
    clients go on
  - `SIGTERM` during each of them: the daemon ends in time
  - Nothing on the server's thread allocates when a context is closed
  - All kinds of `fileId` differ, and none is 0
  - Shell behaviour: one descriptor for writing and reading `ctl`, and `>` on control files

**Exit criteria:** the steps of the [walkthrough](filesystem-spec.md#5-end-to-end-shell-walkthrough) that need no compiler
run from a shell on a mount with the Linux kernel's client and `cache=none`, with a built-in kernel of `MockBackend`. `mount.9ps` needs TLS, and so Phase 2.

---

## Phase 2 — The Complete Daemon

**Done,** January 2027.

**Goal:** the whole v1 schema, for clients on the network.

The [plan](phase-2-plan.md) is one with that of Phase 3, as what a first release needs comes first.

### Deliverables
- Programs (`source`, `build`, `log`), more queues, `fence`, `events`, `stats`, and change notifications.
- Binary `9PGQ` batches, with a fuzzer for the parser.
- All quotas, and a test for each.
- TLS 1.3, `send-threads`, and the `MemoryGuard`.
- Tests: waiting clients do not stop the transfers of others, `Tflush` ends a wait, and batches that arrive in the wrong order
  run in the right one. On a Linux mount, a program gets each record of `events` at once.

**Exit criteria:** the whole walkthrough runs over TLS with `MockBackend`. All commands and error cases of the
[specification](filesystem-spec.md) have tests.

---

## Phase 3 — `OpenCLBackend`

**Goal:** real kernels on remote AMD and NVIDIA GPUs, with nothing but files.

### Deliverables
- `OpenCLBackend`: selection of devices, `info`, buffers that are cleared, transfers, builds with logs, batches, and times.
- Confinement of the worker: `no_new_privs`, limits, Landlock, and a daemon that it can not attach to.
- Examples: `vec_add` and `sgemm`, as shell scripts and as a small C++ program.
- The tests of Phase 0 again, now with the daemon: hang, fault, and kill, with a second client at work.

**Exit criteria:** SGEMM and vector addition on a remote GPU give the same results as a reference on the CPU, and the crash
safety in the [success criteria](objectives.md#7-success-criteria) is measured.

**Decision:** this is the point where the mountable filesystem has shown what it is worth. PoCL-Remote already offers remote
OpenCL, so Phases 4 and 5 are only worth it if there is a use for them beside it. Compare both before going on.

---

## Phase 4 — `lib9pgpu-client` and Benchmarks

**Goal:** a direct client without the kernel's 9P client in between, and numbers.

### Deliverables
- `lib9pgpu-client`, for `9P2000.L+ordered+changes` over TLS 1.3 and Unix sockets. This is a project of its own: libstyxe has
  the messages, but connection, TLS, tags, fids, flow control and pipelining are new.
- A builder for batches, and a loop for events.
- Benchmarks in `test/bench/`, with results in `docs/benchmarks.md`:
  - Transfers in both directions, compared with `iperf3` and `apsiod`, on 1 and 10 GbE
  - Time for 1, 10, 100, and 1,000 kernels in a batch
  - One client with a heavy load beside one that makes small requests
  - The same program with PoCL-Remote

**Exit criteria:** transfers reach 80% of what TLS alone does on the same link. 100 kernels in a batch need one round trip.
Under load, the server's thread answers small requests within a millisecond.

---

## Phase 5 — Minimal OpenCL ICD (`lib9pgpu-ocl.so`)

**Goal:** unmodified OpenCL programs on a workstation without a GPU.

### Deliverables
- The functions in [the mapping](architecture.md#73-lib9pgpu-oclso-a-minimal-opencl-icd), including `clEnqueueMapBuffer` and
  global offsets.
- `~/.config/9p-gpu/client.conf`, and `NINEPGPU_CONFIG` for another file. Several GPUs are devices of one platform.
- Tests in CI with `MockBackend`, and on hardware with `clinfo`, `clpeak`, SGEMM, and one real program. Before this phase
  begins, list the OpenCL functions that `clpeak` and that program use, and compare them with the mapping.

**Exit criteria:** these programs run unmodified through `/etc/OpenCL/vendors/9pgpu.icd`.

---

## Phase 6 — Hardening and Packages

- systemd units, man pages, and Debian packages, as in `apsiod`: a first version comes [earlier](phase-2-plan.md). The unit must end workers together with the daemon.
- Metrics through `libmetriq`: VRAM, transferred bytes, commands, waiting time, lost contexts, and time limits.
- `seccomp` for the worker.
- `VulkanBackend` with SPIR-V, for hosts without OpenCL.
- GPUs of several hosts in one OpenCL platform.
- To explore: a `ggml` backend on `lib9pgpu-client`, compared with `ggml-rpc`, and support for `mount.9pfuse`.
