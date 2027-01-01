# Project Objectives & Feasibility Study

## 1. Problem Statement

Homelab setups frequently have a powerful GPU (AMD or NVIDIA) installed in a server or compute box while day-to-day
development happens on a thin workstation or laptop. In the Plan 9 tradition, a machine with a device exports that
device as a 9P filesystem, and another machine mounts it over the network and uses it as if it were local.

The initial question behind `9p-gpu` was:

> Can we export `/dev/nvidia*`, `/dev/kfd`, or `/dev/dri/renderD*` over 9P using `libapsio` so that existing CUDA or
> ROCm tools on a workstation can use a remote GPU for compute?

## 2. Feasibility Analysis: Why Raw Linux `/dev` Export Does Not Work

Direct export of Linux GPU device nodes over 9P is **not feasible**. Although Linux places GPUs under `/dev` and
`/sys`, modern GPU drivers (`nvidia.ko` + `nvidia-uvm.ko`, `amdgpu` + `amdkfd`) do not expose Plan 9-style byte-stream
files. Their `/dev` nodes are handles to a local kernel ABI that violates the file abstraction in four ways:

1. **`ioctl()` with embedded userspace pointers.** Compute runtimes do not `read()`/`write()` `/dev/nvidia0` or
   `/dev/kfd`. They issue hundreds of driver-specific `ioctl()` calls whose structs contain nested `__u64` virtual
   memory pointers dereferenced by the kernel (`copy_from_user`). 9P2000.L has no `Tioctl` message (Linux `v9fs`
   returns `ENOTTY`), and opening a character device node on a 9P mount resolves major/minor numbers against the
   *client* kernel's local driver table. Even with CUSE or a custom `Tioctl`, marshaling version-locked, undocumented
   pointer graphs is fragile and driver-specific.
2. **`mmap()` of hardware BARs (zero-syscall submission).** After setup, both ROCm (`/dev/kfd`) and CUDA
   (`/dev/nvidia0`) `mmap()` GPU hardware doorbell registers and command rings directly into process memory. Launching
   a kernel is a userspace store to the mapped doorbell address with no syscall at all. 9P `mmap()` maps page-cache
   file data, not MMIO registers.
3. **Direct DMA into local host RAM (`userptr`, HMM, UVM).** Both stacks pass plain host `malloc()` pointers to the
   kernel, which pins local pages and programs the GPU IOMMU/page tables so the GPU DMAs directly over PCIe (and
   triggers page faults for Unified Memory). A remote GPU cannot PCIe-DMA into the workstation's RAM without
   Distributed Shared Memory (DSM).
4. **Kernel-local file descriptors and side-channels.** GPU `ioctl()` calls mint kernel-local FDs (`dma-buf`,
   syncobjs, fences) for `poll()`/`epoll()`, while runtimes cross-check `/dev` major/minor numbers against
   `/sys/class/kfd/kfd/topology`, `/sys/bus/pci`, and `/proc/driver/nvidia`.

## 3. Why the Plan 9 Synthetic Filesystem Approach *Does* Work

Plan 9 devices (`/dev/draw`, `/dev/audio`, `/net`) work seamlessly over 9P because they avoid `ioctl`, hardware-BAR
`mmap`, and shared host-DMA pointers by design. Every operation is an explicit message on a control/data file, and
every bulk transfer is an explicit `read`/`write`.

By moving the 9P boundary **one layer above `/dev`** — onto a synthetic filesystem served by `9p-gpud` on the GPU
host — the model becomes clean, vendor-neutral (AMD and NVIDIA alike), and a natural fit for `libapsio` and
`libkasofs`:

- The server translates file operations into explicit compute API calls, made by a separate worker process for each context.
- VRAM buffers become seekable files (`mem/<bid>`), where `Twrite` and `Tread` perform explicit host↔device copies.
- Programs/kernels become files (`prog/<pid>/{source,build,log}`).
- Work submission becomes batched writes to a command queue file (`queue/<qid>/submit`) paired with explicit fence
  synchronization (`Tfsync`, `events`, or `9P2000.L+changes`).
- Context lifetime is tied to an open `clone` fid. When that is closed, also because the client crashed, the worker process is
  killed, and the GPU driver takes its resources back.

## 4. Prior Art & Positioning

Several existing systems solve remote GPU compute using custom RPC protocols:

| Project | Layer | Transport | Vendors | Tradeoffs |
| --- | --- | --- | --- | --- |
| **PoCL-Remote** (`pocld`) | OpenCL ICD | Custom TCP | AMD, NVIDIA, Intel, CPU | Production-capable OpenCL remoting; custom protocol, not a filesystem |
| **SCUDA** | CUDA API (`LD_PRELOAD`) | Custom TCP/IP | NVIDIA only | Lightweight CUDA-over-IP; chases closed NVIDIA ABI |
| **Cricket** | CUDA API (ONC RPC) | TCP / InfiniBand / SHM | NVIDIA only | Academic, supports checkpoint/restart; partial modern CUDA coverage |
| **rCUDA** | CUDA + cuBLAS/cuDNN | TCP / InfiniBand RDMA | NVIDIA only | Mature HPC middleware; closed-source |
| **`ggml-rpc`** | Tensor graph (`llama.cpp`) | Custom TCP | Any GGML backend | Best efficiency for LLMs; application-specific (GGML only) |
| **`9p-gpu` (this project)** | **Synthetic 9P FS + OpenCL ICD** | **9P2000.L over TLS 1.3** | **AMD & NVIDIA** | **Inspectable/mountable Plan 9 filesystem, strong TLS auth & resource isolation, vendor-neutral compute, layered OpenCL ICD** |

`9p-gpu` is deliberately an engineering exploration of **file-centric remote compute**: proving how far a clean,
high-performance 9P server (`libapsio` + `libkasofs`) can go as a real compute fabric, first via native file I/O and
then transparently via an OpenCL ICD.

PoCL-Remote already offers remote OpenCL. What sets this project apart is the GPU as a filesystem that can be mounted,
inspected and scripted. So that is built and judged first, and the OpenCL ICD only follows if it is worth it beside
PoCL-Remote: see the decision after Phase 3 of the [roadmap](roadmap.md).

## 5. Project Objectives

### Primary Objectives
1. **Build `9p-gpud`**, a hardened, `apsiod`-grade 9P2000.L server daemon exporting local AMD and/or NVIDIA GPUs as a
   synthetic `kasofs::TreeFilesystem` over TLS 1.3 and Unix sockets.
2. **Design and validate the synthetic GPU filesystem schema** so that a complete compute workflow (query device →
   allocate context → upload buffers → compile kernel → submit batched dispatches → wait for fence → read results →
   auto-cleanup on clunk) works using standard 9P file operations.
3. **Achieve high LAN utilization** by pipelining large `Twrite`/`Tread` transfers (1–16 MiB `msize`), batching kernel
   launches, keeping all waiting for the GPU off `libapsio`'s reactor thread, and leveraging `9P2000.L+ordered+changes`.
4. **Ship a minimal OpenCL ICD (`lib9pgpu-ocl.so`)** built on a direct 9P client library (`lib9pgpu-client`) so
   unmodified OpenCL compute programs run against a remote homelab GPU with zero source changes.
5. **Maintain strong operational hygiene** matching `apsiod`: no root privileges, strict config validation (`--check`),
   explicit VRAM/context/timeout quotas, non-blocking logging and telemetry, and full GPU-free CI testing via a mock
   CPU backend.
6. **Contain failures:** a kernel that hangs, a fault of the GPU, or a crash of its driver's runtime ends one context, and
   never the daemon or the connections of others.

### Non-Goals
- **No graphics / display / rendering remoting** (no X11/Wayland/OpenGL/Vulkan swapchains). Compute only.
- **No `/dev/nvidia*` or `/dev/kfd` emulation** (no `Tioctl`, no CUSE kernel shim).
- **No rescue of a context** after a time limit or a fault, and no contexts that survive a lost connection. Clients start anew.
- **No Unified Memory / SVM / coherent host-pointer sharing** across the network. Buffers are explicitly uploaded and
  downloaded.
- **No full CUDA / cuDNN / PyTorch interception in v1.** OpenCL ICD is the first drop-in compatibility layer because
  its explicit buffer/queue model maps 1:1 to 9P and works identically on AMD and NVIDIA. (A `ggml` backend or narrow
  HIP/CUDA Driver shim may be explored later if desired.)

## 6. Network & Workload Reality Check

Over Ethernet, the interconnect is orders of magnitude slower than local PCIe:

| Link | Peak Bandwidth | Typical RTT |
| --- | --- | --- |
| PCIe Gen4 x16 | ~32 GB/s | ~1–2 µs |
| 10 GbE LAN | ~1.2 GB/s | ~50–150 µs |
| 1 GbE LAN | ~125 MB/s | ~150–400 µs |

- **Target workloads (good fit):** High compute-to-byte ratio — matrix/tensor compute where weights stay resident in
  remote VRAM, scientific/physics simulations, batch media/signal processing, raytracing/compute-shader rendering,
  iterative solvers that batch many dispatches per sync.
- **Poor fit:** Chatty loops issuing thousands of tiny synchronous kernel launches per second or copying small buffers
  back and forth on every iteration.

## 7. Success Criteria

1. **Shell-drivable compute:** From a mounted `/mnt/gpu` (`mount.9ps -o cache=none`), a shell or
   Python script using only `open`/`read`/`write`/`fsync`/`close` runs a real vector-add / GEMM kernel on a remote AMD
   or NVIDIA GPU and verifies exact output.
2. **Crash safety:** When a client is killed or closes its connection during a kernel, even one that never ends, all of its
   VRAM is back within 5 s. The same holds after `kernel-timeout-ms` for a kernel that takes too long. The daemon and the
   connections of others go on, and so do their contexts, unless the driver resets the GPU. A client that only falls silent
   is noticed by keepalive, within about two and a half minutes. Phase 0 [confirmed](gpu-process-spike.md) the 5 s: it took 1.7 s at most.
3. **Throughput & latency:** Bulk VRAM upload/readback saturates >= 80% of available 1 GbE / 10 GbE TLS link
   bandwidth; a batch of 100 dispatches completes in one network round trip.
4. **OpenCL interoperability:** Standard OpenCL compute benchmarks (e.g., `clinfo`, vector addition, SGEMM, and a real
   compute app) run unmodified on a GPU-less workstation via `/etc/OpenCL/vendors/9pgpu.icd`.
