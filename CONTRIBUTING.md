# Contributing

The project has just begun to be built, see the [plan](docs/phase-1-plan.md). Two things help most now:

- **Results of the [spike](spike/README.md) on more GPUs**, see [those we have](docs/gpu-process-spike.md). It needs a C++ compiler and OpenCL. Open an issue with
  its whole output. It makes the GPU hang for half a second, so save your work first.
- **Doubts about the [design](docs/architecture.md) or the [file tree](docs/filesystem-spec.md)**, as an issue.

## Build and test

It needs Linux, GCC 13 or Clang 16, CMake, Ninja, and Conan 2. The libraries are not released yet, so they are exported to
Conan's cache first, at the commits that this repository wants:

```shell
bash ci/export-deps.sh
./configure
make
make test
make test-integration
make test-threads   # with ThreadSanitizer
```

`./configure --enable-debug --enable-sanitizer` is for AddressSanitizer and UndefinedBehaviorSanitizer. The program is
`build/Release/bin/9p-gpud` or `build/Debug/bin/9p-gpud`. To try it, write a file such as this, and start it with `--config`:

```text
listen: unix:/tmp/9p-gpu.socket
share: gpu0 mock:0
auth: local
```

[example.conf](docs/example.conf) has settings that do not exist yet.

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
