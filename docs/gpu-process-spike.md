# Phase 0 Spike: GPU Worker Process Behaviour

This document has the measurements of the throwaway Phase 0 spike ([spike/](../spike/)). It checks what
[architecture.md](architecture.md#3-the-worker-process) expects of one `9p-gpu-worker` process for each context.

> **Status:** measured on **Intel Iris Xe (NEO)**, except for memory that runs out and for a kernel that hangs for longer than
> 0.5 s. **AMD** and **NVIDIA** are still to be measured, and Phase 0 is open until then.

| Question | Intel | AMD | NVIDIA |
| --- | --- | --- | --- |
| Is a killed process gone, and its memory back, within 5 s? | **Yes**, 256 MiB in 8 to 123 ms | — | — |
| Does that disturb others on the GPU? | **No**, but [a kernel that hangs does](#11-sigkill-with-a-buffer-of-256-mib-beside-a-neighbour) | — | — |
| Does the driver reset the GPU? | Not within 0.5 s. **Open** for longer | — | — |
| What does an access to invalid memory do? | **Nothing, not even an error** | — | — |
| What does a context cost? | 38 to 47 MiB of the host, 30 ms to start | — | — |
| Does an error come in time when memory runs out? | **Open**, can not be tried safely | — | — |
| Does the copy through shared memory cost too much? | **No**, if the processor is not busy | — | — |
| Does Landlock work? | **Yes**, with three paths | — | — |

## How to Run on Another Host

Copy `spike/` to the host. It needs a C++23 compiler and the headers of OpenCL, e.g. `ocl-icd-opencl-dev`. See its
[README](../spike/README.md) for the options.

```shell
cd spike
make
./gpu-spike-driver | tee result.log
./gpu-spike-driver --test hang --hang-ms 15000 | tee -a result.log   # only if nobody works at this computer
```

Everything that failed, or could not be measured, is listed at the end, and the exit code is 1 then.

---

## 1. Intel Iris Xe Graphics (Intel NEO)

### Environment
- **OS / Kernel:** Linux 6.17.0-41-generic (`x86_64`), driver `i915`
- **GPU:** Intel Corporation Raptor Lake-P `[Iris Xe Graphics]` (`8086:a7a0`, 96 EUs), which shares 57.32 GiB with the host
- **OpenCL driver:** `Intel(R) OpenCL Graphics` / NEO `25.31.034666`
- **Memory probe:** `Shmem` in `/proc/meminfo`, where `i915` keeps buffers. Programs of the desktop move it by up to 16 MiB, so
  "back" means within 32 MiB
- A laptop in use. Other programs kept it busy at times. Where that matters, it is said

### 1.1 `SIGKILL` with a buffer of 256 MiB, beside a neighbour

The neighbour computes all the time, and checks each result. Alone, a round of it takes 4 ms at most. Lowest and highest of
three runs, the last of them while the computer became busy:

| State when killed | Process gone | Memory back | Neighbour's longest round | Neighbour harmed |
| --- | ---: | ---: | ---: | --- |
| `idle` | 6 to 11 ms | 8 to 11 ms | 1 to 2 ms | no |
| `transfer` | 16 to 118 ms | 16 to 123 ms | 1 to 6 ms | no |
| `compile` | 11 to 28 ms | 11 to 34 ms | 1 to 6 ms | no |
| `long-kernel` (about 3.5 s) | 4 to 19 ms | 17 to 34 ms | 78 to 134 ms | no |
| `hang` (never ends), killed after 500 ms | 5 to 14 ms | 16 to 27 ms | **502 to 515 ms** | no |

- Each process was still at work when it was killed, and all of its memory came back. With 10 GiB it took 60 ms, and with
  16 GiB on a busy computer 0.8 s.
- **A kernel that hangs stops everybody on the GPU until it is killed.** The neighbour waited for the whole 500 ms. Its error
  was none, and it went on at once. So `kernel-timeout-ms`, by default 10 s, is also how long one client can stop the others.
- The kernel's log has nothing about a reset. But 500 ms are too short to tell: `i915` itself looks at the GPU every 2.5 s, and
  gives a compute kernel 7.5 s to make room for another. **What it does to the neighbour then is open.**

### 1.2 Invalid memory

A write and a read, at an address that belongs to nothing (`0x00005EAD00000000`) and at 8 GiB past a buffer of 16 MiB:

- **All four go unnoticed.** `clFinish` and all that follows return `CL_SUCCESS`, the rest of the kernel runs, writes are lost,
  and reads give 0. The kernel's log has nothing, and the neighbour notices nothing.
- So on this GPU, clients do not learn of such a mistake in their kernels. The daemon can not tell them either.
- Written as `buf[id + offset]`, with 8 GiB as the offset, the same access lands **in the buffer**: the compiler uses offsets
  of 32 bits. The spike computes the address as a number to avoid that.

### 1.3 Cost of a context

Four at once, without buffers of the user:

| | Ready after | RSS | PSS of the fourth | Private, from the second on | Memory of the GPU |
| --- | ---: | ---: | ---: | ---: | ---: |
| Idle | 28 to 38 ms | 118 MiB | 57 MiB | 38 MiB | less than can be measured |
| After compiling and running one small kernel | 146 to 162 ms | 212 MiB | 87 MiB | 47 MiB | less than can be measured |

- `max-contexts: 16` costs about **0.9 GiB** of the host: 47 MiB for each, and some 160 MiB that they share. Large programs take
  more while they are compiled: 170 MiB (PSS) were seen for one.
- The driver's files were in the page cache. The first start after booting was not measured.

### 1.4 Buffers until memory runs out

| 256 MiB each | Got | In | Memory in use afterwards |
| --- | ---: | ---: | ---: |
| Only `clCreateBuffer` | 10 GiB | 1.1 s | +10.0 GiB |
| Also filled with zeros, and `clFinish` | 10 GiB | 1.4 s | +10.0 GiB |

- **`clCreateBuffer` alone takes the memory here.** Nothing is put off until it is used. Buffers are to be cleared for another
  reason: they may have what others left.
- **Whether an error comes in time is open.** The GPU uses the memory of the host, so to try it could end other programs. On
  such a GPU only `vram-mib` protects the host, and it must leave enough for it.
- `drm-resident-*` in `fdinfo` can not be relied on here. With 16 GiB it showed 1 GiB at times, while all 16 were taken.

### 1.5 Transfers

Median of 7 runs on the quiet computer, with lowest and highest, in GiB/s. Through the `memfd` means: one more copy by the
daemon, and a message to the worker and back for each chunk.

| Chunk | To the GPU, direct | Through `memfd` | From the GPU, direct | Through `memfd` |
| ---: | ---: | ---: | ---: | ---: |
| 1 MiB | 23.2 (20.6 to 23.8) | 10.3 (4.3 to 10.5) | 21.9 (19.0 to 22.8) | 7.3 (4.5 to 9.8) |
| 4 MiB | 19.6 (19.4 to 19.6) | 3.7 (3.2 to 9.0) | 18.3 (14.2 to 18.8) | 6.4 (3.7 to 7.9) |
| 16 MiB | 25.7 (20.5 to 27.3) | 4.7 (4.5 to 4.9) | 31.5 (25.9 to 31.6) | 5.9 (4.6 to 8.8) |

- It costs more than half of the speed. What is left is still 3 to 9 times what 10 GbE carries (1.16 GiB/s).
- **While other programs kept the computer busy, all of this was up to ten times slower:** 2.0 to 2.8 GiB/s direct, and 1.0 to
  1.4 through the `memfd`, which is just what 10 GbE needs. TLS comes on top of it. So the copy matters on a slow or busy
  processor, and Phase 2 should measure it together with TLS.
- A GPU in a PCIe slot is another case, and direct transfers are slower there.

### 1.6 Landlock

The worker confines itself before it loads the driver, with an empty cache directory and an environment of cache paths only. It
then compiles and runs a kernel, and checks the result. Landlock has ABI v7 here.

- **Three paths are enough** besides the cache: read and execute `/lib` (which is `/usr/lib`), read `/etc/OpenCL`, and use
  `/dev/dri`. Each of these was needed, and it works each time without all others, `/sys` and `/proc` included. Whether the
  driver is slower without them was not measured.
- **Denied:** a secret file (`EACCES`), all of TCP (`EACCES`, from ABI v4), and abstract sockets and signals to the daemon
  (`EPERM`, from ABI v6). The driver does not need them. Files alone are not enough: the worker runs as the daemon's user, so
  it could send it signals.
- The daemon should pass a **new** environment. To append to its own does nothing: the first value of a name counts.

---

## 2. AMD GPU (ROCm / Mesa Rusticl) — *pending*

What to look for, besides the table at the top:
- `hang`, also with `--hang-ms 15000`: does `amdgpu` reset the whole GPU, and what happens to the neighbour?
- Invalid memory: ROCm's runtime is reported to abort the process.
- Memory that runs out: `amdgpu` can move buffers to the host. The test shows VRAM and the sum with that.
- Landlock: `/dev/kfd` and `/sys/class/kfd`.

## 3. NVIDIA GPU (proprietary / open kernel modules) — *pending*

- `hang` as above. The kernel's log has lines with `Xid`.
- VRAM of a context without buffers, so that the advice for `vram-mib` is right.
- Memory that runs out: does `clCreateBuffer` already fail, or the first use?
- Landlock: `/dev/nvidia*`, and `/proc/driver/nvidia`.

The probes for both (sysfs and NVML) were only tested with stand-ins for these drivers. If one does not see a buffer, the
spike says so.
