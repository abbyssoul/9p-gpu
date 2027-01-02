# 9p-gpu

[![CI](https://github.com/abbyssoul/9p-gpu/actions/workflows/ci.yml/badge.svg)](https://github.com/abbyssoul/9p-gpu/actions/workflows/ci.yml)
[![License](https://img.shields.io/badge/license-Apache%202.0-blue.svg)](LICENSE)

A Plan 9-style synthetic 9P filesystem server for remote GPU compute, built on
[libapsio](https://github.com/abbyssoul/libapsio) and [libkasofs](https://github.com/abbyssoul/libkasofs), modeled
after [apsiod](https://github.com/abbyssoul/apsiod).

> **Experimental.** It works: a computer without a GPU mounts that of another one over the network, and runs OpenCL kernels on it. But whoever is let in can run any code
> there, and the security was not reviewed by anybody else yet. [Install it](docs/install.md) where you trust your clients. What is missing is in the [roadmap](docs/roadmap.md).

```shell
sudo mount -t 9ps gpuhost.local:/gpu0 /mnt/gpu0 -o port=5641,cert=…,key=…,ca=…,access=$(id -u)
cat /mnt/gpu0/info
/usr/share/9p-gpu-client/examples/sgemm.py /mnt/gpu0
```

## Idea

Plan 9 exports hardware devices as files so another machine can import them over 9P. On Linux, GPU device nodes
(`/dev/nvidia*`, `/dev/kfd`, `/dev/dri/renderD*`) cannot be exported over 9P as-is: they rely on driver-specific
`ioctl()` structs with embedded userspace pointers, `mmap()` of PCIe doorbell BARs, and direct GPU DMA into local
host RAM (`userptr` / HMM / UVM).

`9p-gpu` takes the actual Plan 9 approach instead: the daemon (`9p-gpud`) runs on a machine with one or more AMD or
NVIDIA GPUs, talks to the local GPU driver itself, and exposes a **clean synthetic 9P file tree** over TLS 1.3 (or a
Unix socket):

```text
/mnt/gpu0/
├── version              # "9p-gpu 1"
├── info                 # GPU capabilities (key-value text)
├── stats                # Live VRAM, contexts, and dispatch counters (planned)
├── clone                # Open to allocate a leased context; close to end it
└── ctx/
    └── <cid>/
        ├── ctl          # Context control & per-open reply channel
        ├── status       # Last error and state details
        ├── mem/         # Seekable VRAM buffer files (read/write = DtoH / HtoD)
        ├── prog/        # Compute kernels (OpenCL C / SPIR-V source, build, log)
        └── queue/       # Batched command submission, fences, and events
```

Clients can interact with a remote homelab GPU using plain file I/O (via `mount.9ps -o cache=none`), a direct
9P2000.L client library (`lib9pgpu-client`), or — once native file-I/O kernels work — a minimal **OpenCL ICD**
(`lib9pgpu-ocl.so`) so unmodified OpenCL compute applications can use remote GPUs transparently.

## Design Highlights (Following `apsiod`)

- **Always encrypted on the network.** TLS 1.3 with client certificates or pinned keys, inherited directly from
  `libapsio` and `apsiod`. Local development uses Unix sockets with peer credentials.
- **Never root.** Runs as a dedicated unprivileged user with access only to the local GPU device nodes (e.g. `render`
  group).
- **The daemon never loads a GPU driver.** Each context has a `9p-gpu-worker` process that does. A kernel that hangs, a GPU
  fault or a crash of the driver's runtime ends one context, and not the daemon. TLS keys and the GPU's compiler do not
  share an address space.
- **Non-blocking reactor.** Follows `apsiod`'s threading discipline: `libapsio`'s single reactor thread handles 9P
  framing and fast metadata only; whatever waits for a worker process runs on other threads via `kasofs::SharedContent`
  and `kasofs::TreeTask`.
- **Automatic cleanup on disconnect.** Contexts follow the Plan 9 `clone` lease pattern: when a client closes its
  `clone` fid or its connection ends, `libapsio` clunks the fids and `9p-gpud` kills the context's process, so that the
  GPU driver takes back all of its VRAM.
- **Pipelined for LAN latency.** Uses `9P2000.L+ordered+changes`, large `msize` (1–16 MiB), parallel `Twrite`/`Tread`
  buffer transfers, and batched binary command submission to minimize round trips.

## Planned Components

| Component | Role |
| --- | --- |
| `9p-gpud` | Server daemon (`libapsio` + `libkasofs` + `GpuFS`), modeled on `apsiod` |
| `9p-gpu-worker` | Process of one context, with a pluggable `GpuBackend`. Started and killed by `9p-gpud` |
| `lib9pgpu-client` | Direct userspace `9P2000.L+ordered+changes` client library (bypasses VFS/FUSE caching and latency) |
| `lib9pgpu-ocl` | Minimal OpenCL ICD (`lib9pgpu-ocl.so`) layered on `lib9pgpu-client` |

## Documentation

- [Install and use](docs/install.md) — from the packages to the first kernel on another computer.
- [Project Objectives & Feasibility Study](docs/objectives.md) — why Linux `/dev` remoting fails, prior art
  (`PoCL-Remote`, `SCUDA`, `Cricket`, `rCUDA`, `ggml-rpc`), goals, non-goals, and target workloads.
- [9P Synthetic Filesystem Specification](docs/filesystem-spec.md) — exact directory schema, file formats, binary
  command stream, ordering rules, fid/lease lifecycle, and error mapping.
- [Server & Client Architecture](docs/architecture.md) — the worker processes, how `GpuFS` plugs into `libkasofs` and
  `libapsio`, threading, quotas and security, backends, and the OpenCL ICD mapping.
- [Roadmap](docs/roadmap.md) — phases ordered by risk, from a spike on real GPUs over a mock backend to the OpenCL ICD.
- [Plan for Phase 1](docs/phase-1-plan.md) — its steps, its decisions, and what was done.
- [Plan for Phases 2 and 3](docs/phase-2-plan.md) — what comes next, up to a release.
- [Results of the spike](docs/gpu-process-spike.md) — what GPU drivers do when their process is killed.
- [Example Configuration](docs/example.conf) — what the package installs as `9p-gpud.conf`.
- [Release](docs/releasing.md) — how the packages are made.

## License

[Apache 2.0](LICENSE), as `apsiod` and `libapsio`. To report a vulnerability, see [SECURITY.md](SECURITY.md).
