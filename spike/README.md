# Phase 0 GPU Process Spike (Throwaway)

An OpenCL harness for Linux. It measures what the design of the worker process depends on: `SIGKILL` and the memory of the
GPU, a neighbour on the same GPU, invalid accesses, the cost of a context, memory that runs out, transfers through a `memfd`,
and Landlock.

## Build & Run

It needs `g++` with C++23 and the headers and loader of OpenCL, such as `ocl-icd-opencl-dev`.

```shell
make
./gpu-spike-driver | tee result.log
```

The exit code is 0 only if everything was measured and good. Otherwise the problems are listed at the end. **What could not
be measured is a problem too.** So on a GPU that shares memory with the host, a run always ends with one: memory must not run
out there.

Run it on a quiet computer. To see whether a GPU is reset, it reads the kernel's log: be in the group `adm` or
`systemd-journal`.

On a server, stop the other programs that compute on the GPU first, or the memory that they take and give back spoils the results.
`--test fault` leaves errors in the kernel's log, such as `Xid 31` with NVIDIA, which a monitoring system may report.

### Options

- `--platform N`, `--device N`: index of the OpenCL platform and GPU, by default 0. Only GPUs are used, and the memory is
  measured of that one, by its address on the PCI bus
- `--test all|self|cost|kill|hang|fault|alloc|bandwidth|landlock`: one test only
- `--hang-ms N`: how long a kernel that never ends runs before it is killed, by default 500. There is a small one, and one that
  fills the GPU. **Also use 15000 on a computer
  that nobody works at:** the GPU's driver may act by itself by then. The screen can freeze meanwhile
- `--skip-hang`: without that
- `--vram-mb N`: size of the buffer for `SIGKILL`, by default 256 MiB
- `--alloc-mb N`: limit of the allocation test. By default 125% of a GPU's own memory, or a quarter of what the host has
  free, at most 16 GiB
- `--no-neighbor`: without the other process

For a driver that is not installed, set `OCL_ICD_VENDORS` to a directory with its `.icd` file, and `SPIKE_ALLOW` to the
directory of its libraries, for the test of Landlock. Mesa's Rusticl needs `RUSTICL_ENABLE=radeonsi` on AMD.

`--test self` causes each kind of trouble that the others look for, and checks that it is noticed.

Results are in [docs/gpu-process-spike.md](../docs/gpu-process-spike.md).
