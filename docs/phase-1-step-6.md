# Step 6 of Phase 1: Exit Criteria

**Status:** accepted, January 2027, with all [decisions](#decisions). It has the details for [step 6 of the plan](phase-1-plan.md#6-exit-criteria).

**Result:** it is shown, and stays shown, that Phase 1 does what the [roadmap](roadmap.md#phase-1--thin-slice-with-mockbackend) asks for, and the documents
say what exists.

## In short

- **The walkthrough works.** Cut out of the specification by a script, without its mount and its compiler, it gave the right results in `bash`, `dash`, `zsh`,
  and the `sh` of BusyBox.
- **One criterion can not be met as it is written.** It asks for `mount.9ps`, which only speaks TLS, and TLS comes in Phase 2.
- **Most scenarios have tests already,** and [five are missing](#scenarios). All of those were tried for this document with
  throwaway scripts, and behaved as designed.
- **No test with a mount runs in CI.** So what Phase 1 promises is only checked when somebody thinks of it.
- **The documents describe the goal,** and do not say what is missing. The README says that there are no kernels.

## Decisions

By the maintainer, January 2027.

| | Question | Decision |
| --- | --- | --- |
| 1 | The exit criterion is a mount with `mount.9ps -o cache=none`. That helper needs TLS, and the daemon only has Unix sockets. | **Mount with `mount -t 9p -o trans=unix,cache=none`** in Phase 1, and correct the roadmap. The file system in the kernel is the same, and only the connection differs. Phase 2 asks for the whole walkthrough over TLS anyway, and so for `mount.9ps` |
| 2 | Where is the script of the walkthrough? The test has a copy now, which can differ from the document. | **The test takes it from the [specification](filesystem-spec.md#5-end-to-end-shell-walkthrough).** It replaces two paragraphs, the mount and the compiler, and fails if it does not find each exactly once. So what people copy is what is tested. Scripts in a directory of examples come with Phase 3, when there are real kernels |
| 3 | Do the tests with a mount run in CI? | **Yes, as a job of its own.** The virtual machine needs no root, and its 30 tests take half a minute. It needs KVM, and a kernel with its 9P modules, see [below](#the-virtual-machine-in-ci). If its time limits prove too short on GitHub's computers, it runs every night instead, and not for each push. The other way is to run it by hand before each release |
| 4 | `prog`, `free-prog`, `queue`, and `free-queue` are in the specification, but get `EINVAL there is no such command`, as a typing error does. `cancel` gets `EOPNOTSUPP`. | **`EOPNOTSUPP` for all of them,** until Phase 2. So a client can tell a daemon that is too old from a mistake of its own |
| 5 | How do the documents say what exists? | **One table in each,** at the beginning of [specification](filesystem-spec.md) and [architecture](architecture.md), with what is missing and its phase. Not a note at each place: those would have to be found and removed again. Whoever builds something removes its line |

## Scenarios

Those of the roadmap, for the whole daemon. C++ tests of the parts are not counted, but where they are all there is.

| Scenario | Tested by | Missing |
| --- | --- | --- |
| `clone` → `alloc` → write → `dispatch` → `fsync` → read → clunk | `test_runs_kernels`, and `test_walkthrough` with a mount | Decision 2 |
| Client goes away during `sleep_ms` | `test_clients_that_leave_while_they_wait`, at random moments | — |
| Client goes away during `hang` | — | **1.** With a connection of its own. **2.** With a mount, where the program is killed that has the lease |
| Worker ends by `crash`, or by a time limit | `test_context_that_ends_during_fsync`, `test_time_limits` | — |
| The quota is back | After each of these, by the number of workers and open files | In 1, also by `vram-mib` and `max-contexts` that are used up, and can be used again within 5 s |
| Others go on | `harmsNobodyElse` in C++, without 9P and with a worker that lies | **3.** Another mount computes, and checks each result, while contexts hang and crash |
| `SIGTERM` during `sleep_ms` and `hang` | `test_sigterm_while_they_wait` | **4.** With a mount: the program that waits gets an error, and the mount can be removed |
| `SIGTERM` during `crash` | — | **5.** As another case of `test_sigterm_while_they_wait`, at random moments |
| Nothing allocates when a context is closed | `test_gpuFsAllocation`, `test_workersAllocation`, with commands and waits under way | — |
| All `fileId`s differ, and none is 0 | `test_nodeId` | — |
| One descriptor for `ctl`, and `>` on control files | `test_commands_of_shells`, `test_dispatch_that_is_refused` | — |

Each new test gets a fault on purpose that it has to notice, with a control run, as before.

## What was tried

With the daemon of step 5, and all but the last two lines in the virtual machine with Linux 6.17. The kernel was `hang`, with a `dd` that waited for
it, if nothing else is said.

| | Result |
| --- | --- |
| The walkthrough from the document, in four shells | Right results, no messages, and status 0 with `set -e` |
| The program with the lease is killed | The context and its worker are gone after 2 ms, and `dd` gets "Operation canceled" |
| `SIGTERM` for the daemon | It has ended after 9 ms. `dd` gets "Connection reset", and `umount` works |
| `SIGKILL` for the daemon, with two contexts | Both workers are gone after 3 ms |
| Another mount with 300 kernels, one after the other, while 40 contexts hang or crash | All 300 results are right |
| `umount -l` | The mount is gone for new programs. The contexts stay until the programs that have them end |
| **`umount -f`, while programs use the mount** | It says "target is busy", but **the mount is dead:** everything in it fails with "Input/output error". Linux also sends no `Tclunk` any more. So contexts stay, **also after all programs have ended,** until `umount` succeeds |
| Two clients of their own leave during `hang`, which had all of `max-contexts` and `vram-mib` | A third one can use all of it again after 10 ms at most, in 20 rounds. With AddressSanitizer, 36 ms |
| `SIGTERM` during `crash`, at random moments | 30 times, the daemon ended with status 0. The same with AddressSanitizer |

`umount -f` is how Linux works: it gives up the connection for this mount, but does not close it. The daemon sees a client that is silent. It
can not do anything about that, so the specification gets a warning: end the programs, and then use `umount` without `-f`.

## The virtual machine in CI

`test/vm/run.sh` starts the one of [9p-serial](https://github.com/abbyssoul/9p-serial), which shows the files of the computer to the machine, read-only.

- **KVM:** the computers that GitHub gives to public projects are said to have it, after a rule for `udev` that lets everybody use `/dev/kvm`. Without it,
  the job has to fail, and not become slow: `run.sh` of 9p-serial silently goes on without.
- **Kernel:** GitHub's own can lack the modules `9p`, `9pnet_virtio`, and `overlay`. So the job installs one of Ubuntu's `generic` kernels with its modules, and
  sets `KERNEL` and `KERNEL_VERSION`. It is not started on the computer itself.
- **9p-serial** at a fixed commit, as `apsiod` does in `ci/fetch-mount-helper.sh`. It is GPL, and only runs the tests: nothing of it is linked or shipped.
- **The daemon** is built with the cached packages of another job.

None of this was tried on GitHub, which needs a push. So it comes last among the tests, and may need several attempts.

## The documents and what was built

Compared for this document: the tree, `info`, `status`, the commands, the settings, and the architecture's claims about processes.

| Document | What is different |
| --- | --- |
| `README.md` | "There are no kernels yet". It says nothing on how to try the daemon |
| Roadmap | Phase 1 has no state. `mount.9ps`, see decision 1 |
| Specification, files | Missing: `stats`, `prog/`, other queues, `fence`, `events`, and binary batches. `+changes` tells nothing about buffers and contexts |
| Specification, `status` | The line `programs:` is missing. It comes with programs |
| Specification, commands | See decision 4 |
| Architecture, modules | Missing: metrics, telemetry, memory guard, and `send-threads`. Those for the files, which were made since, are not in the table |
| Architecture, confinement | **The daemon does not set itself as not dumpable,** and the worker has neither `no_new_privs`, nor limits, nor Landlock. Only Landlock is in the roadmap. All of it must be there before a worker runs code of clients, which is Phase 3: the roadmap gets the others too |
| Architecture, `GpuBackend` | The interface is that of Phase 3. A sentence says so, and links to the real one |
| `example.conf` | The goal, as it says itself. `CONTRIBUTING.md` has one that works |

The [plan](phase-1-plan.md) and the documents of its steps stay as they are, as a record of what was decided, with their states corrected.

## Order of work

1. **Commands and the daemon** *(done)*: decision 4, and the missing scenarios 1 and 5.
2. **The mount** *(done)*: decision 2, the missing scenarios 2, 3, and 4, and the one with `umount -f`.
3. **CI** *(done)*: decision 3. This needs pushes to try it.
4. **The documents** *(done)*: decisions 1 and 5, and the table above. Then Phase 1 is done.

**Stop if** a scenario shows that one client can harm another, or that a context can outlive its client. Then the design has to change before Phase 2.
