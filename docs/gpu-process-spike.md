# Phase 0 Spike: GPU Worker Process Behaviour

This document records measurements from the throwaway Phase 0 spike ([spike/](../spike/)) validating the per-context
`9p-gpu-worker` process architecture in [architecture.md](architecture.md#3-the-worker-process).

> **Status:** Complete on **Intel Iris Xe (NEO)**. Pending runs on **AMD (ROCm / Mesa Rusticl)** and **NVIDIA**
> homelab hosts before marking Phase 0 closed.

## How to Run on Another Host

Copy `spike/` to the target GPU host (needs only a C++23 compiler and `libOpenCL` dev headers, e.g. `ocl-icd-opencl-dev`):

```shell
cd spike
make
./gpu-spike-driver
```

Options: `--platform N`, `--device N`, `--vram-mb N`, `--skip-hang`, `--no-neighbor`,
`--test all|cost|kill|fault|alloc|bandwidth|landlock`.

---

## 1. Intel Iris Xe Graphics (Intel NEO) — `carbon-ghost`

### Environment
- **OS / Kernel:** Linux 6.17.0-41-generic (`x86_64`)
- **GPU:** Intel Corporation Raptor Lake-P `[Iris Xe Graphics]` (`8086:a7a0`, 96 EUs/CUs, integrated unified memory)
- **OpenCL Driver:** `Intel(R) OpenCL Graphics` / NEO `25.31.034666` (`GlobalMem: 57.32 GiB`, `MaxAlloc: 4.00 GiB`)
- **Memory Probe:** `/proc/<pid>/fdinfo/*` (`drm-resident-*`) per process + `/proc/meminfo` system-wide delta
- **Landlock:** Kernel ABI v7 (`lockdown,capability,landlock,yama,apparmor,ima,evm`)

### 1.1 `SIGKILL` Teardown, Memory Reclamation & Co-Tenant Isolation (256 MiB buffer)

Neighbor baseline (continuous vector-add + verification): avg `2.4 ms`, max `4.1 ms`.

| Worker state at `SIGKILL` | Reaped? | `pidfd` exit | Memory reclaim | Neighbor ticks | Neighbor max stall | Neighbor error / died |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| `idle` | Yes | `9.3 ms` | `25.9 ms` | 27 | `2.6 ms` | `0` / no |
| `transfer` (active HtoD/DtoH) | Yes | `24.0 ms` | `37.5 ms` | 45 | `1.3 ms` | `0` / no |
| `compile` (active `clBuildProgram`) | Yes | `10.3 ms` | `11.6 ms` | 35 | `2.2 ms` | `0` / no |
| `long-kernel` (~3.5 s burn) | Yes | `3.6 ms` | `16.1 ms` | 30 | `67.2 ms` | `0` / no |
| `hang` (infinite loop, killed at 500 ms) | Yes | `5.1 ms` | `17.4 ms` | 28 | `503.9 ms` | `0` / no |

**Findings:**
- Every state — including an infinite GPU loop — exited within **3.6–24 ms** and returned all 256 MiB of GPU memory
  within **11.6–37.5 ms** (well inside the 5 s target).
- Killing a hung worker caused **no GPU reset** and **zero errors** in the co-tenant neighbor. The neighbor stalled
  only for the ~500 ms while the hung kernel was allowed to run before `SIGKILL`, then immediately resumed normal
  `~2 ms` iterations.

### 1.2 Invalid Memory Access (GPU Fault)

- **Test:** Kernel writes to unmapped GPU virtual address `0x0000DEAD00000000` and `+8 GiB` past a 16 MiB buffer.
- **Worker outcome:** `clFinish` returned `CL_SUCCESS` in `0.1 ms`; subsequent `clEnqueueReadBuffer` also returned
  `CL_SUCCESS`. Intel Gen12+ PPGTT / `i915` absorbs out-of-bounds writes into scratch/invalid page handling without
  crashing the process or faulting the engine.
- **Neighbor outcome:** Completely unaffected (`23` ticks, max `2.1 ms`, `err=0`, `died=no`).

### 1.3 Per-Context Cost (4 Concurrent Idle Workers, 0-byte User Allocation)

| Worker # | Startup (`posix_spawn` → ready) | `VmRSS` | `PSS` | `drm-fdinfo` | System RAM delta |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | `32.4 ms` | `116.5 MiB` | `112.3 MiB` | `0.0 MiB` | `+47 MiB` |
| 2 | `34.6 ms` | `116.5 MiB` | `75.5 MiB` | `0.0 MiB` | `+85 MiB` |
| 3 | `41.5 ms` | `116.5 MiB` | `63.2 MiB` | `0.0 MiB` | `+125 MiB` |
| 4 | `43.8 ms` | `116.5 MiB` | `57.1 MiB` | `0.0 MiB` | `+175 MiB` |

**Findings:**
- Context startup is **~32–44 ms** (fast enough for interactive `clone` opens).
- Shared library pages (~75 MiB) are shared across workers; marginal private host RAM cost is **~40–45 MiB per idle
  context** (so `max-contexts: 16` costs ~700 MiB host RAM on Intel NEO).

### 1.4 Lazy Allocation vs Zero-Fill Materialization (64 × 256 MiB = 16 GiB)

| Mode | Allocated | `drm-fdinfo` resident | System RAM delta | Notes |
| --- | ---: | ---: | ---: | --- |
| `alloc-lazy` (`clCreateBuffer` only) | `16.00 GiB` (64/64) | `769.6 MiB` | `+15,217 MiB` | GPU pages remain mostly unmapped until touched |
| `alloc-zero` (`clCreateBuffer` + `clEnqueueFillBuffer(0)` + `clFinish`) | `16.00 GiB` (64/64) | `9,747.4 MiB` | `+16,779 MiB` | Forces real GPU residency and zeroes prior contents |

*(On this 57.32 GiB unified-memory laptop, the spike caps at 64 chunks = 16 GiB to avoid triggering host OOM; discrete
VRAM OOM boundary testing will be observed on AMD and NVIDIA hosts.)*

### 1.5 Direct vs Shrink-Sealed `memfd` + `SOCK_SEQPACKET` Bandwidth

| Chunk size | HtoD Direct | HtoD `memfd`+IPC | DtoH Direct | DtoH `memfd`+IPC |
| ---: | ---: | ---: | ---: | ---: |
| `1 MiB` | `17.99 GiB/s` | `8.37 GiB/s` | `16.46 GiB/s` | `5.64 GiB/s` |
| `4 MiB` | `6.07 GiB/s` | `3.97 GiB/s` | `7.22 GiB/s` | `2.80 GiB/s` |
| `16 MiB` | `11.76 GiB/s` | `4.31 GiB/s` | `13.32 GiB/s` | `6.15 GiB/s` |

**Findings:**
- The extra copy through `memfd` + socketpair IPC sustains **2.8–8.4 GiB/s** (`22–67 Gbps`), which is **2.3×–6.7×
  faster than 10 GbE** (`1.25 GB/s`) and **22×–67× faster than 1 GbE** (`0.125 GB/s`). The worker-process IPC copy is
  not a network bottleneck.

### 1.6 Landlock Confinement

- **Result:** **PASS** on minimal allowlist (Landlock ABI v7).
- **Secret file probe:** `open("/tmp/9p-gpu-spike-*-secret.key", O_RDONLY)` denied with `errno=13 (EACCES)`.
- **Verified minimal allowlist for Intel OpenCL NEO:**
  - Read-only (`EXECUTE | READ_FILE | READ_DIR`): `/usr`, `/lib`, `/lib64`, `/etc/OpenCL`, `/etc/ld.so.cache`,
    `/etc/ld.so.conf`, `/etc/ld.so.conf.d`, `/dev/urandom`, `/sys/devices`, `/sys/class`, `/sys/bus`, `/sys/dev`,
    `/proc`
  - Read-write: `/dev/dri`, `/dev/null`, and a dedicated empty cache directory (`XDG_CACHE_HOME`, `NEO_CACHE_DIR`,
    `TMPDIR`, `HOME`)
- Inside this sandbox, `gpu-spike-worker` loaded the Intel ICD, opened `/dev/dri/renderD128`, allocated and zero-filled
  buffers, compiled an OpenCL C kernel, dispatched it, and verified exact readback results.

---

## 2. AMD GPU (ROCm / Mesa Rusticl) — *Pending Homelab Run*

Run `make && ./gpu-spike-driver` on the AMD homelab host and paste the output here to confirm:
- `SIGKILL` exit & `/sys/class/drm/card*/device/mem_info_vram_used` reclaim latency across all 5 states (especially
  `hang` — check whether `amdgpu` resets the whole GPU and kills `neighbor`!).
- Whether an invalid memory fault triggers a ROCm runtime abort (`SIGABRT`) or `CL_OUT_OF_RESOURCES`, and whether
  `neighbor` survives.
- Per-context `VmRSS`, `PSS`, idle VRAM cost, `alloc-zero` OOM boundary, `memfd` bandwidth, and minimal Landlock paths
  (confirm `/dev/kfd` + `/dev/dri` + `/sys/class/kfd`).

---

## 3. NVIDIA GPU (Proprietary / Open Kernel Modules) — *Pending Homelab Run*

Run `make && ./gpu-spike-driver` on the NVIDIA homelab host and paste the output here to confirm:
- `SIGKILL` exit & `nvidia-smi` VRAM reclaim latency across all 5 states (especially `hang`).
- Fault isolation (`bad_mem` kernel vs `neighbor` survival).
- Per-context `VmRSS`, `PSS`, idle VRAM cost (NVIDIA contexts typically reserve ~100–300 MiB VRAM per process — verify
  exact delta so `vram-mib` headroom guidance is accurate).
- `alloc-zero` OOM boundary, `memfd` bandwidth, and minimal Landlock paths (`/dev/nvidia*`, `/dev/nvidiactl`,
  `/dev/nvidia-uvm`, `/dev/nvidia-uvm-tools`, `/dev/nvidia-modeset`, `CUDA_CACHE_PATH`).
