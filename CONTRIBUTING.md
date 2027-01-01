# Contributing

The project is in its design phase, see the [roadmap](docs/roadmap.md). Two things help most now:

- **Results of the [spike](spike/README.md) on more GPUs**, see [those we have](docs/gpu-process-spike.md). It needs a C++ compiler and OpenCL. Open an issue with
  its whole output. It makes the GPU hang for half a second, so save your work first.
- **Doubts about the [design](docs/architecture.md) or the [file tree](docs/filesystem-spec.md)**, as an issue.

## Changes

- Read [AGENTS.md](AGENTS.md) first, whether you are a person or a program: it has the conventions and what must always hold.
- Keep a pull request to one subject, and say how you tested it. Claims about speed need the measurement.
- Before you send it:

  ```shell
  make -C spike
  python3 ci/check-links.py
  ```

Contributions are under the [Apache License 2.0](LICENSE), as the rest is.
