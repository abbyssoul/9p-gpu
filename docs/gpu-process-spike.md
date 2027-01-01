# Phase 0 Spike: GPU Worker Process Behaviour

This document has the measurements of the throwaway Phase 0 spike ([spike/](../spike/)). It checks what
[architecture.md](architecture.md#3-the-worker-process) expects of one `9p-gpu-worker` process for each context.

> **Status:** complete, January 2027. Measured on **Intel Iris Xe (NEO)**, an **AMD Radeon RX 6400** with ROCm and with Mesa's
> Rusticl, and an **NVIDIA GeForce RTX 3050**. Open is only what Intel's driver does with a kernel that hangs for longer than
> 0.5 s, and when memory runs out. Other cards and drivers can differ: results are [welcome](../CONTRIBUTING.md).

| Question | Intel, NEO | AMD, ROCm | AMD, Rusticl | NVIDIA |
| --- | --- | --- | --- | --- |
| Is a killed process gone, and its memory back, within 5 s? | **Yes**, in 8 to 123 ms | **Yes**, in 19 to 46 ms | **Yes**, but up to 1.7 s after a long kernel | **Yes**, in 44 to 65 ms |
| Does that disturb others on the GPU? | No | No | **Yes: wrong results**, after a hang that fills the GPU | No |
| How long does a hang stop the others? | Until it is killed | Until it is killed, if it fills the GPU | 2 s, if it fills the GPU | **Not at all** |
| Does the driver stop a hang by itself? | Not within 0.5 s. Open for longer | **No**, not in 15 s | **Yes**, after 2 s, and reports success | **No**, not in 15 s |
| What does an access to invalid memory do? | Nothing, no error | **Ends the process** (`SIGABRT`) after 1 s | 2 s of waiting, then success is reported | **An error**, and the context can not be used any more |
| Host memory of a context | 38 to 47 MiB | 27 MiB | 59 to 62 MiB | 84 to 93 MiB |
| Memory of the GPU for a context | Hardly any | **about 155 MiB** | 14 to 24 MiB | **about 83 MiB** |
| Does an error come when the GPU's memory is full? | Open | **No**, the host's is used | **No**, the host's is used | **Yes, at the first use** |
| Is the copy through shared memory fast enough? | Yes, if the processor is not busy | Yes, 2.7 GiB/s and more | Yes, 1.5 GiB/s and more | Yes, 2.7 GiB/s and more |
| Does Landlock work? | Yes, three paths | Yes, five | Yes, three | Yes, six |

**What follows for the design:**

1. `SIGKILL` holds what the [worker process](architecture.md#3-the-worker-process) promises, with all four drivers. Nothing has to be
   reconsidered before Phase 1.
2. **On AMD, use ROCm when clients do not trust each other.** With Rusticl, one client can make the results of another wrong,
   and nobody is told.
3. Nothing but `vram-mib` limits the GPU's memory on AMD. It has to leave room for what each context takes by itself: 155 MiB
   with ROCm, 83 MiB with NVIDIA.
4. New buffers have to be filled when they are made. With NVIDIA, only that brings the error in time.
5. `kernel-timeout-ms` is how long one client can stop the others, on Intel and AMD. Neither ROCm nor NVIDIA's driver ends a
   hang by itself, so `9p-gpud` has to.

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

## 2. AMD Radeon RX 6400 — ROCm and Mesa Rusticl

### Environment
- **OS / Kernel:** Ubuntu 26.10, Linux 7.3.0-27-generic (`x86_64`), Core i7-14700. A server without a screen, and quiet
- **GPU:** AMD Navi 24 `[Radeon RX 6400]` (`1002:743f`, 12 CUs, 4 GiB of GDDR6). An Intel GPU is in the same computer
- **ROCm:** Ubuntu's `rocm-opencl-icd` 10.0, driver `3581.0 (HSA1.1,LC)`. AMD does not support this card, but it works, also
  without `HSA_OVERRIDE_GFX_VERSION`. All results below are without it
- **Rusticl:** Mesa 26.2.4 with `RUSTICL_ENABLE=radeonsi`. It warns that Ubuntu's `libclc` lacks Mesa's patches
- **Memory probe:** `mem_info_vram_used` and `mem_info_gtt_used` of the card. Back means within 8 MiB
- **The card needs `amdgpu.runpm=0` in this computer.** Otherwise the kernel cuts its power when it is idle, and it does not
  come back until the next boot: `retraining failed`, then `resume failed (-110)`. Each reset of a queue, which only happened with
  Rusticl, also gives one error of the PCIe bus that is corrected

### 2.1 `SIGKILL` with a buffer of 256 MiB, beside a neighbour

Lowest and highest of at least three runs. Each process was gone after 7 to 28 ms, with both drivers.

| State when killed | ROCm: memory back | Neighbour's longest round | Rusticl: memory back | Neighbour's longest round |
| --- | ---: | ---: | ---: | ---: |
| `idle` | 22 to 26 ms | 1 to 3 ms | 20 to 21 ms | 2 ms |
| `transfer` | 29 to 46 ms | 10 to 15 ms | 30 to 39 ms | 33 to 39 ms |
| `compile` | 20 to 22 ms | 1 to 2 ms | 21 to 22 ms | 1 to 4 ms |
| `long-kernel` | 24 to 36 ms | 385 to 387 ms | **1.6 to 1.7 s** | 749 to 824 ms |
| `hang`, 1,024 work items | 21 to 30 ms | 1 to 3 ms | **1.5 to 1.6 s** | 1 to 2 ms |
| `hang` that fills the GPU | 19 to 29 ms | 494 to 500 ms | **1.5 s** | **2.0 s** |

- With Rusticl, the kernel driver first waits for what the process had begun, and resets that queue after 2 s.
- A small hang leaves room for others on this GPU. One that fills it stops them, as on Intel.

### 2.2 A hang that nobody kills for 15 s

- **ROCm:** it ran for all of the 15 s, and the neighbour waited for as long. Then it was killed, and the neighbour went on with
  right results. Nothing in the kernel's log.
- **Rusticl:** after 2 s the kernel's log has `ring comp_1.1.0 timeout`, a reset of that queue, and `device wedged, but no
  recovery needed`. **`clFinish` of the kernel that hung returned `CL_SUCCESS`.**

**With Rusticl, a hang that fills the GPU can spoil the work of others.** In 3 of 5 runs the neighbour's kernel, which only
waited for its turn, was stopped as well. It too was told `CL_SUCCESS`, and its results were wrong. With ROCm that did not
happen in 7 runs. Killing the process after 500 ms does not help: it happened in two of those 3 runs.

### 2.3 Invalid memory

Writes and reads, at an address that belongs to nothing and at 8 GiB past a buffer. The kernel's log has a `page fault` for
each, and the neighbour was not disturbed.

- **ROCm** ends the process with `SIGABRT` after 1.1 s. So it is right that the daemon does not load it.
- **Rusticl** waits for 2 s, until the queue is reset. Then `clFinish` returns `CL_SUCCESS`, although after a read the rest of the
  kernel did not run.

### 2.4 Cost of a context

| | Ready after | Private host memory, from the second on | Memory of the GPU |
| --- | ---: | ---: | ---: |
| ROCm, idle | 31 to 57 ms | 27 MiB | 154 MiB |
| ROCm, after one kernel | 30 to 95 ms | 27 MiB | 156 MiB |
| Rusticl, idle | 44 to 51 ms | 59 MiB | 14 to 16 MiB |
| Rusticl, after one kernel | 53 to 143 ms | 61 to 62 MiB | 22 to 26 MiB |

`max-contexts: 16` would take 2.4 GiB of the GPU with ROCm, more than half of this card.

### 2.5 Buffers until memory runs out

Buffers of 256 MiB were made and filled, up to 125% of the card's memory. **Neither driver gave an error.** What did not fit went
to the memory of the host, and all content was there when it was read. ROCm's part of that is not even in
`mem_info_gtt_used`. So to fill new buffers with zeros clears them, but does not tell that memory is short.

### 2.6 Transfers

Median of 7 runs in GiB/s, direct and through the `memfd`. These differ less between runs than on the laptop.

| Chunk | ROCm, to the GPU | From the GPU | Rusticl, to the GPU | From the GPU |
| ---: | ---: | ---: | ---: | ---: |
| 1 MiB | 5.8, `memfd` 4.4 | 6.2, `memfd` 4.7 | 5.1, `memfd` 4.5 | 2.1, `memfd` 1.5 |
| 4 MiB | 6.0, `memfd` 2.9 | 6.3, `memfd` 2.7 | 5.2, `memfd` 4.3 | 2.9, `memfd` 2.9 |
| 16 MiB | 6.1, `memfd` 3.0 | 6.5, `memfd` 3.1 | 5.2, `memfd` 4.2 | 3.0, `memfd` 1.7 |

All are above the 1.16 GiB/s of 10 GbE. Chunks of 1 MiB lose the least with ROCm.

### 2.7 Landlock

ABI v11. TCP, abstract sockets and signals were denied, and a secret file, with both drivers.

- **Rusticl:** `/lib`, `/etc/OpenCL`, `/dev/dri`. It complains that it can not read `/sys`, and works.
- **ROCm:** `/lib`, `/dev/dri`, `/dev/kfd`, and read `/sys/devices/virtual`, where the list of GPUs is. It was unpacked to a
  directory of its own for the first runs. Installed from Ubuntu's package, it also needs `/etc/OpenCL`, so five paths.

---

## 3. NVIDIA GeForce RTX 3050

### Environment
- **OS / Kernel:** Ubuntu 26.04.1, Linux 7.0.0-56-generic (`x86_64`), Core i7-9700T
- **GPU:** NVIDIA GeForce RTX 3050 (`10de:2584`, 6 GB, 18 compute units). It also draws a login screen, 13 MiB
- **Driver:** 595.112.13 with the open kernel modules, and its OpenCL
- **Memory probe:** NVML. Back means within 8 MiB. Other programs that compute were stopped

### 3.1 `SIGKILL` with a buffer of 256 MiB, beside a neighbour

Lowest and highest of four runs, and three for `hang`. The memory was back as soon as the process was gone.

| State when killed | Process gone, memory back | Neighbour's longest round | Neighbour harmed |
| --- | ---: | ---: | --- |
| `idle` | 45 to 52 ms | 0.5 to 0.6 ms | no |
| `transfer` | 62 to 65 ms | 1.2 to 1.4 ms | no |
| `compile` | 47 to 49 ms | 0.4 to 0.5 ms | no |
| `long-kernel` | 49 to 51 ms | 0.4 to 0.5 ms | no |
| `hang`, small, and one that fills the GPU | 45 to 49 ms | 0.4 to 1.5 ms | no |
| The same, killed after 15 s | 45 to 49 ms | 0.6 ms | no |

- **A hang does not stop the others here.** In 15 s, the neighbour did 959 rounds, as many as alone. This driver seems to take the
  GPU away from a kernel that runs, and the others do not. The hang did run: it was not finished when it was killed, and the
  card got warmer, from 78 to 86 °C.
- The driver does not end it by itself, and the kernel's log has nothing.

### 3.2 Invalid memory

- **All four accesses give an error after 16 ms.** `clFinish` returns `CL_INVALID_COMMAND_QUEUE` (-36), and a read after that
  `CL_OUT_OF_RESOURCES`. So the context is lost, but the process lives, and the worker can report it.
- The kernel's log has `Xid 31`, an `MMU Fault`, with the address and the process. The neighbour notices nothing.

### 3.3 Cost of a context

| | Ready after | Private host memory, from the second on | Memory of the GPU |
| --- | ---: | ---: | ---: |
| Idle | 90 to 128 ms | 84 MiB | 82 MiB |
| After one kernel | 125 to 211 ms | 93 MiB | 84 MiB |

`max-contexts: 16` takes 1.3 GiB of the GPU, and 1.5 GiB of the host.

### 3.4 Buffers until memory runs out

- **`clCreateBuffer` alone promises what is not there:** 7 GiB on a card with 5.67 GiB, without an error, and none of it was
  taken.
- **Filled with zeros, and waited for, the error comes in time:** `CL_MEM_OBJECT_ALLOCATION_FAILURE` for the 22nd buffer of 256
  MiB, after 5.25 GiB. All buffers before it kept their content. So this is what the worker has to do.

### 3.5 Transfers

Median of 7 runs in GiB/s. The card has 8 lanes of PCIe.

| Chunk | To the GPU, direct | Through `memfd` | From the GPU, direct | Through `memfd` |
| ---: | ---: | ---: | ---: | ---: |
| 1 MiB | 4.6 | 3.3 | 4.1 | 2.7 |
| 4 MiB | 5.5 | 4.0 | 5.4 | 3.6 |
| 16 MiB | 5.7 | 4.2 | 5.9 | 4.1 |

### 3.6 Landlock

ABI v8. TCP, abstract sockets, signals and a secret file were denied. Needed are `/lib`, `/etc/OpenCL`, `/proc/self`,
`/dev/nvidiactl`, `/dev/nvidia-uvm` and `/dev/nvidia0`. Not needed are `/sys`, the rest of `/proc`, and the other devices.
