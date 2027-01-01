# Security

9p-gpu is being designed. There is no server yet, and nothing here is fit for use. The [spike](spike/README.md) is a test
program for computers of your own: it makes the GPU hang on purpose.

## Report a vulnerability

Faults of the design are welcome as public issues while there is no release: that is the cheapest time to find them. For
anything that should not be public, use [Report a vulnerability](https://github.com/abbyssoul/9p-gpu/security/advisories/new)
on GitHub, which only the maintainer can read.

Faults of the protocol, TLS, or the file tree belong to [libapsio](https://github.com/abbyssoul/libapsio) and
[libkasofs](https://github.com/abbyssoul/libkasofs).

## What is to be protected

See [the worker process](docs/architecture.md#3-the-worker-process). In short: whoever has no accepted certificate must not
use the GPU. Code that clients send must not get at the daemon's keys, at the memory of other contexts, or at other files.

Known, and by design: clients share the GPU. Until `kernel-timeout-ms` is over, a kernel that hangs can stop those of others.
