# Contributing

The first phase is done, and the [next ones](docs/phase-2-plan.md) are being built. Two things help most now:

- **Results of the [spike](spike/README.md) on more GPUs**, see [those we have](docs/gpu-process-spike.md). It needs a C++ compiler and OpenCL. Open an issue with
  its whole output. It makes the GPU hang for half a second, so save your work first.
- **Doubts about the [design](docs/architecture.md) or the [file tree](docs/filesystem-spec.md)**, as an issue.

## Build and test

It needs Linux, GCC 13 or Clang 16, CMake, Ninja, Conan 2, and the headers of OpenCL (`opencl-c-headers`). The libraries are not released yet, so they are exported to
Conan's cache first, at the commits that this repository wants:

```shell
bash ci/export-deps.sh
./configure
make
make test
make test-integration
make test-threads   # with ThreadSanitizer
make test-stress    # contexts that start and end at random, for 30 s
make fuzz           # any bytes for what reads batches and commands, for 60 s. It needs Clang
make bench          # how fast data and kernels get to a worker and back, with nothing else running
```

`./configure --enable-debug --enable-sanitizer` is for AddressSanitizer and UndefinedBehaviorSanitizer. The program is
`build/Release/bin/9p-gpud` or `build/Debug/bin/9p-gpud`. To try it, write a file such as this, and start it with `--config`:

```text
listen: unix:/tmp/9p-gpu.socket
share: gpu0 mock:0
auth: local
```

`test/vm/run.sh` mounts the daemon with the Linux kernel's client, in a virtual machine and without root. CI runs it too. It needs qemu,
[9p-serial](https://github.com/abbyssoul/9p-serial) beside this repository, and a kernel that you can read: `KERNEL=<copy of /boot/vmlinuz-*>`. Run it after changes to
`GpuFS` or `ctl`.

CI builds with Clang too. `CXX=clang++ ./configure` does not: Conan's default profile chooses the compiler, which is mostly GCC. After
`make tests`, this does:

```shell
cmake -S . -B build/Clang -G Ninja -DCMAKE_TOOLCHAIN_FILE=$PWD/build/Release/generators/conan_toolchain.cmake \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=23 -DCMAKE_CXX_COMPILER=clang++
cmake --build build/Clang --target test_9p-gpud && (cd build/Clang && ctest --output-on-failure)
```

`NINEP_GPUD=build/Release/bin/9p-gpud python3 test/integration/test_opencl.py` runs kernels on a real GPU, and compares the results. `NINEP_GPU=opencl:1` chooses another
one, and `NINEP_HARMFUL=1` adds a kernel that hangs and one with a wrong address: on some GPUs they stop all others for a moment, the screen included.

[Release](docs/releasing.md) says how the packages are made.

## Changes

- Read [AGENTS.md](AGENTS.md) first, whether you are a person or a program: it has the conventions and what must always hold.
- Keep a pull request to one subject, and say how you tested it. Claims about speed need the measurement.
- Before you send it:

  ```shell
  make test test-threads test-integration
  make codecheck
  python3 ci/check-links.py
  make -C spike   # only after changes to it
  ```

Contributions are under the [Apache License 2.0](LICENSE), as the rest is.
