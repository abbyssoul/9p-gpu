# Phase 0 GPU Process Spike (Throwaway)

Self-contained Linux OpenCL harness measuring worker-process isolation, `SIGKILL` teardown, VRAM reclamation, GPU fault
isolation, per-context cost, zero-fill allocation, `memfd` IPC bandwidth, and Landlock confinement.

## Build & Run

Needs only `g++` (C++23) and OpenCL headers/loader (`libOpenCL.so`, e.g. `sudo apt install ocl-icd-opencl-dev`).

```shell
make
./gpu-spike-driver
```

### Flags
- `--platform N` / `--device N` — select OpenCL platform and device index (default `0` / `0`)
- `--vram-mb N` — buffer size in MiB for `SIGKILL` tests (default: `min(256 MiB, GlobalMem / 8)`)
- `--test all|cost|kill|hang|fault|alloc|bandwidth|landlock` — run one test or all
- `--skip-hang` — skip the infinite-loop kernel test inside `--test kill` / `all`
- `--no-neighbor` — disable the co-tenant OpenCL neighbor process during `kill` and `fault`

Record results in [docs/gpu-process-spike.md](../docs/gpu-process-spike.md).
