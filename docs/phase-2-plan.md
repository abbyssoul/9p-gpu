# Plan for Phases 2 and 3: To a Release

**Status:** January 2027. It follows the maintainer's goal: *download a Debian package from the release page, install it, start the daemon, import its GPU on
another machine over the network, run a kernel, and get the results.* The decisions below were made to get there, and can still be changed.

## In short

- **What a user needs comes first:** programs, TLS, and real kernels. Then a package, and a test on an AMD and a NVIDIA GPU. That is version 0.1.
- **Then the rest of Phase 2:** binary batches, more queues, `fence`, `events`, `stats`, and change notifications. They make it faster, and `dispatch` does all of
  it already, if slowly.
- **Nothing unsafe is released.** Workers run the code of clients, and a compiler that reads files by `#include`. So confinement is a part of version 0.1.

## Order of work

Each is a commit or more, with its tests, and CI stays green.

| | Step | Phase | Result |
| --- | --- | --- | --- |
| 1 | Programs with the mock *(done)* | 2 | `prog/<pid>/{source,build,log}`, `prog` and `free-prog`. The whole walkthrough runs |
| 2 | TLS *(done)* | 2 | `listen: tls:…`, client certificates, pinned keys, `SIGHUP`, `send-threads`, the memory guard. The walkthrough runs with `mount.9ps` |
| 3 | `OpenCLBackend` *(done)* | 3 | Devices, `info`, buffers, builds, kernels. The same tests as for the mock, where there is an OpenCL |
| 4 | Confinement *(done)* | 3 | `no_new_privs`, limits, and Landlock in the worker, and a daemon that can not be read by it |
| 5 | Package *(done)* | 6 | `.deb` with the daemon, its worker, a systemd unit, manual pages, and `mount.9ps` as a package of its own. A release on GitHub, made by CI from a tag |
| 6 | **Version 0.1** *(release candidate, see [below](#release-candidate))* | | Installed from the release page on machines with AMD and NVIDIA, and used from another one |
| 7 | Queues and batches *(done, see [below](#queues-and-batches))* | 2 | `queue`, `submit` with `9PGQ` and a fuzzer, `fence`, `events`, `cancel` |
| 8 | `stats`, news for `+changes`, and `vram-per-context-mib` *(done)* | 2 | The rest of the schema |

Phases 4 and 5, a client library and OpenCL for programs that know nothing of this, come after the [decision](roadmap.md#phase-3--openclbackend) at the end of
Phase 3: whether somebody needs them beside PoCL-Remote.

## Decisions

| | Question | Decision |
| --- | --- | --- |
| 1 | Where is the source of a program? The architecture had it in the shared memory, which would then be missing for transfers. In the daemon, 16 contexts with 64 programs of 16 MiB would be 16 GiB. | **In the worker,** like a buffer. The daemon only knows its size. A context has 64 MiB for all of its sources |
| 2 | A build can take a minute. What happens to transfers meanwhile? | **They go on.** The worker builds on a thread of its own, one program after the other. `build-timeout-ms` counts from when a build could begin |
| 3 | What compiles the mock? | **It looks for `kernel void <name>(`** in OpenCL C, and accepts the names that it has itself. All others, and `#error`, fail with a log. So the walkthrough of the specification runs unchanged |
| 4 | How does the worker get at OpenCL? To link it would make the package need a driver, also for the mock. | **`dlopen` of `libOpenCL.so.1`,** in the worker only, when a share needs it |
| 5 | Which device is `opencl:0`? | **The first of all GPUs, in the order of the platforms,** and after them all other devices, such as the processor with PoCL, which CI can use |
| 6 | Client certificates need an authority, and that is the hardest step for a user. | **`9p-gpu-keys`,** a script in the package, makes an authority, the server's key, and one for each client. Only `openssl` is needed |
| 7 | Does the package contain `mount.9ps`? It is GPL, and lives in 9p-serial. | **As a package of its own,** `9p-gpu-client`, built from a fixed commit. `apsiod` has one with the same program: each says that it conflicts with the other |

## Programs

```text
[ctl]    prog                 -> ok <pid>         free-prog <pid>   -> ok
[source] write, read, > (empties it)
[build]  format=opencl-c|spirv [options=<the rest of the line>]
[log]    what the compiler said, 64 KiB at most
```

- **States:** `unbuilt`, `building`, `ready`, `failed`. To write or empty `source` makes it `unbuilt`. While it is built, `source` and `build` give `EBUSY`, and so does
  `free-prog`.
- **`build` fails with `EINVAL`** if the compiler refuses the source. Whoever opened it for reading too gets a reply instead, as for `ctl`. Before the first
  command, it has the state to read.
- **`dispatch` of a program that is not ready** gives `EINVAL`. A command that was accepted keeps what it needs, also if its program is built again or freed.
- **A build that takes too long** ends the context, with the reason `build-timeout`. Nothing else can end a compiler.
- **Protocol:** `Source` (program, offset, bytes, place, how often it was emptied), `ReadSource`, `Build`, `FreeProgram`. The answer to `Build` has the log in its place
  of the shared memory. The daemon copies it, then checks its sizes.

## TLS

From `apsiod`, with its settings and tests: `tls-certificate`, `tls-key`, `tls-user-ca`, `tls-user-domain`, `tls-revoked`, `tls-pinned-keys`, `tls-kernel`,
`reserve-mib`, and `send-threads` (2, as others would wait for a large read otherwise). Only the user who runs the daemon gets in, whatever other certificates the authority has signed.

The memory guard also refuses new contexts while less than `reserve-mib` is left, with `ENOMEM`: each is a process with a driver, which takes more than many clients.

All tests with a mount run over TLS too, with `mount.9ps`, and some with its option `ktls`.

## OpenCL

- **Threads:** the worker has one for requests, one for commands, and one for builds. Transfers and commands have a queue of OpenCL each.
- **Arguments of a kernel belong to its command.** So each `dispatch` makes a kernel object. Programs are built with `-cl-kernel-arg-info`, so that a number is
  never taken for a pointer.
- **After any error, the worker tries whether the GPU still does anything.** If not, it ends, and so does the context. NVIDIA's driver needs that after a fault.
- **Buffers** are filled with zeros, and this is waited for. OpenCL gives errors of memory late: see the [spike](gpu-process-spike.md).
- **Checks that OpenCL does not make:** that a program is built for this device, and that `ro` and `wo` are kept, are left to it. A kernel can read past the end of
  a buffer, but only in the address space of its own process.
- **`info`** has the lines that the [specification](filesystem-spec.md#32-info-0444) lists. The worker writes them, so the daemon accepts only text of known form.

## Confinement

Done, as [architecture, 3.6](architecture.md#36-confinement) describes it. It happens before the driver is loaded, in a process that
has no other thread yet. Against the plan, there is no limit for a worker's memory: drivers reserve more address space than there is memory.
And `/proc` is not allowed as a whole, as other processes of the same user are there.

Tests have a worker try what is denied, and a program that includes a file of the same user: its content was in the log without confinement, and is not with it.

## Package

[Install](install.md) says what a user does, and [release](releasing.md) how it is made. Against the plan:

- **No authority for clients.** `9p-gpu-keys` puts the SHA-256 of a client's key on a list, `tls-pinned-keys`, as SSH does. To remove a client is to remove a line, where an
  authority would need lists of revoked certificates, which expire. The server does have an authority, so that its key can be replaced while clients keep theirs.
- **One service, one account** (`gpu9p`, as a name can not begin with a digit). All clients are this user: they share the quotas and see each other's contexts.
- **Files are open to all** (0666): on another computer, the account does not exist, and only root could open them. The option `access=` of the mount decides.

## Release candidate

`v0.1.0-rc1` from the release page, 3 January 2027. The daemon ran with TLS and confinement on a computer with the GPU, and another one without any
mounted it over the local network, with `9p-gpu-client` from the same page and Linux 6.17. The examples compare each result with that of the processor.

| GPU | Driver, system | 65,536 sums | SGEMM 1024²: kernel, all | SGEMM 2048²: kernel, all |
| --- | --- | --- | --- | --- |
| AMD RX 6400 | ROCm (3581.0), Ubuntu 26.10, Linux 7.3 | right | right: 383 ms, 707 ms | right: 4.4 s, 5.1 s |
| NVIDIA RTX 3050 | 595.112, Ubuntu 26.04, Linux 7.0 | right | right: 44 ms, 378 ms | right: 1.3 s, 2.0 s |

On these two, the package was unpacked and the daemon run by an ordinary user, not installed as a service. CI does that on Debian 12 and 13, and Ubuntu
22.04 and 24.04, with PoCL or the mock. What is left for 0.1.0 is the service on both computers.

## Queues and batches

As the [specification](filesystem-spec.md#38-ctxcidqueueqid--command-submission--synchronization) says. What was decided while it was built:

- **The time limit is that of a batch,** and no longer of a kernel. The daemon can not know how far the GPU is within one, unless it asks for times.
- **All commands of a batch are given to the driver at once.** 1,000 small kernels take 39 ms with Intel's driver in one batch, and 57 to 136 ms with 1,000 times `dispatch`, without
  any network. On a mount, each `dispatch` is a round trip too.
- **To bind a program forgets its arguments,** so that a batch never depends on what somebody else has set.
- **`EBUSY` gives the number back,** and all other errors do not. Batches that overtook this one wait for it, so they have to learn that it does not come.
- **A break is known to the worker too,** which may have got the next batches already. It ends them without running them, until `reset`.

`make fuzz` tries any bytes for the parser. It was checked with faults on purpose. It missed one of four, until accepted batches were written again and compared.

## Risks

| Risk | What is done about it |
| --- | --- |
| A driver needs a path that Landlock denies | Tried with Intel first, then with AMD and NVIDIA before the release. `worker-confinement: no` is the way out, and says what it costs |
| The package is built on an old Ubuntu, and lacks what it needs elsewhere | As in `apsiod`: built in 22.04, tested in containers of several releases |
| A release that does not work | It is a draft until it was installed from the release page on both machines |
