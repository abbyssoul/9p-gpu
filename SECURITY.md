# Security

9p-gpu is **experimental**, and nobody but the author has reviewed its security yet. Whoever is let in can run any code on the GPU. So let in only whom you trust
with that computer, and do not offer it to the internet. Only the latest release gets corrections.

The [spike](spike/README.md) is a test program for computers of your own: it makes the GPU hang on purpose.

## Report a vulnerability

Use [Report a vulnerability](https://github.com/abbyssoul/9p-gpu/security/advisories/new) on GitHub, which only the maintainer can read. Doubts about the design are
welcome as public issues.

Faults of the protocol, TLS, or the file tree belong to [libapsio](https://github.com/abbyssoul/libapsio) and
[libkasofs](https://github.com/abbyssoul/libkasofs).

## What is to be protected

See [the worker process](docs/architecture.md#3-the-worker-process). In short: whoever has no accepted certificate must not
use the GPU. Code that clients send must not get at the daemon's keys, at the memory of other contexts, or at other files.

[What confines a worker](docs/architecture.md#36-confinement) also says what does not: among others, all workers share a directory for caches, and a driver is a large
part of the kernel that they can talk to.

Known, and by design: all clients are one user, and see each other's contexts. They also share the GPU: until `kernel-timeout-ms` is over, a kernel that hangs can stop those of others.
