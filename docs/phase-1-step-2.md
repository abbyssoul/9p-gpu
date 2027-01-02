# Step 2 of Phase 1: Worker, Protocol, and Supervisor

**Status:** accepted, January 2027, with all [decisions](#decisions). **It is built,** all 5 parts. It has the details for [step 2 of the plan](phase-1-plan.md#2-worker-protocol-and-supervisor).

## In short

- **Anybody can end a context, but only the supervisor finishes it.** To end it is to note the reason, send `SIGKILL`, and put the
  context into a list. The supervisor then wakes who waits, reaps the process, and gives the quota back.
- **A thread that waits for a worker has no time limit of its own.** The supervisor has all of them, and always wakes it. So
  there is one place where a request can end.
- **Nothing is sent that could block.** The number of requests is limited so that the socket always has room.
- **Five decisions were made for it,** and two of them corrected the [architecture](architecture.md).

## Decisions

By the maintainer, January 2027.

| | Question | Decision |
| --- | --- | --- |
| 1 | The architecture gave each transfer 10 s. But on Intel and AMD, a kernel that hangs stops *all* contexts, for up to `kernel-timeout-ms`. Then transfers of others fail after 10 s too, and **clients that did nothing wrong lose their contexts**. | **`kernel-timeout-ms` + 10 s** for transfers and allocations. The start of a worker keeps its 10 s: who is refused there can try again, and loses nothing |
| 2 | After an update, the worker's file is a newer one than the daemon that still runs. The versions differ, so nobody could open a context until the daemon is restarted. | **Open the worker's file once, at the start,** and always run that one, through `/proc/self/fd`. This works even if the file was replaced, see [what Linux does](#what-linux-does) |
| 3 | How many requests and commands can one context have under way? | **128 requests and 64 commands.** More requests wait for a place. The 65th command that is not done fails with `EBUSY` |
| 4 | The architecture had the server's thread wake the waiters of a context that is closed. | **The supervisor does it,** some microseconds later. Otherwise two threads could finish the same request |
| 5 | Where does the output of a worker go? It runs code of clients. | **To `/dev/null`.** It could write anything into the log otherwise. The daemon logs how the process ended. Messages of GPU drivers are lost by that: Phase 3 can collect a limited number of bytes |

## Threads

| Thread | Does | Never |
| --- | --- | --- |
| Server's, one | Ends a context | Waits for a worker, allocates for that, or finishes a request |
| `gpu-threads` | Start workers, send requests, wait, copy data | Read a socket, or decide that something took too long |
| Supervisor, one | Reads all sockets, finishes requests, watches limits, reaps | Waits for one worker, or copies bulk data |
| Worker: control | Reads the socket, and ends the process when that closes | Calls the backend |
| Worker: requests | Allocates and transfers, one after the other | |
| Worker: commands | Runs the commands of the queue, in order | |

**Locks:** each context has a mutex for its state, requests, and commands. The supervisor has one for its lists. Nobody holds both, and
nobody makes a system call or waits while holding one. So the server's thread can take them.

**`MockBackend` has one lock that stands for the GPU.** A kernel holds it while it runs, so transfers wait for `sleep_ms` and `hang`, as
with real drivers.

## States of a context

```text
             ready                 end(reason)
 Starting ───────────► Active ───────────────► Ending ───────────► Gone
     │                                            ▲     reaped
     └────────────────────────────────────────────┘
                     end(reason)
```

| State | Process | Requests | Quota |
| --- | --- | --- | --- |
| `Starting` | May not exist yet | None but the start | Charged: a place |
| `Active` | Runs | Accepted | Charged: a place and its buffers |
| `Ending` | Was sent `SIGKILL`, and may be stuck in the kernel | New ones are refused. The supervisor wakes those that wait | **Still charged** |
| `Gone` | Was reaped | Refused | Given back |

These are about the process. A context that was lost keeps its directory and `status` until its leases are closed, also when its
process is `Gone`: that is the work of `GpuFS` in step 3.

The first reason stays. It decides what clients see:

| Reason | When | Error | `status` |
| --- | --- | --- | --- |
| `Closed` | Last lease, `destroy`, or the daemon ends | `ECANCELED` | The context is gone |
| `KernelTimeout` | A command is over its limit | `EIO` | `kernel-timeout` |
| `WorkerTimeout` | So is a start, a transfer, or an allocation | `EIO` | `worker-timeout` |
| `WorkerExit` | The process ended by itself | `EIO` | `worker-exit` |
| `Protocol` | It sent what it must not | `EIO` | `protocol` |

### To end a context

`end(reason)` is `noexcept`, for any thread, and may be called often:

1. With the mutex: if there is a reason already, return. Otherwise note this one.
2. If there is a process, send `SIGKILL` through its `pidfd`.
3. Link the context into the supervisor's list, by a node that is part of it, and write to the `eventfd`.

A start uses the same node, so it is only linked if it is not in the list already, and still known to the supervisor. All three took 12 µs. **While a worker starts,** there may be no process yet. So the starting
thread notes the `pidfd` and looks for a reason, both with the mutex. Whoever comes second sees the other, and kills.

### Who keeps it alive

The supervisor holds a `shared_ptr` from before the process exists until it was reaped. All descriptors and the shared memory belong to
the context, and are closed with its last reference. So nobody can send to a descriptor that was closed and used again for
something else.

Two traps, as events of `epoll` have a pointer to the context:

- There can be two events for the same context at once. If the first one reaps it, the second has a dangling pointer. So references
  are only dropped after all events of a round.
- A socket stays in `epoll` until somebody closes it, which can be long after the supervisor has dropped its reference. So it is taken out
  when the context ends, and not put in if that was before there was a process. ThreadSanitizer found this one.

## Messages

All have the same 64 bytes. A message of another size is a fault of the protocol.

```text
Offset  Size  Field
0       4     magic     "9PGW"
4       2     version   Of this protocol, from 1
6       2     kind
8       8     request   Number of the request, or of the command
16      4     status    0 or an errno, in answers
20      4     reserved  0
24      40    values    Five numbers of 64 bits, by kind. Those that are not used are 0
```

| To the worker | Values | Answer |
| --- | --- | --- |
| `Allocate` | Buffer, bytes, what kernels may do with it | `Done`, when it is there and contains zeros |
| `Free` | Buffer | `Done` |
| `Write` | Buffer, offset, bytes, place in the shared memory | `Done`, when the data is in the buffer |
| `Read` | The same | `Done`, when the data is in the shared memory |
| `Run` | 0, 0, size of the description, place in the shared memory | `Done` when it was copied and accepted, and `Finished` when it ran |

| From the worker | Values | When |
| --- | --- | --- |
| `Ready` | Memory of the device, largest buffer | Once, first |
| `Done` | | Once for each request |
| `Finished` | Times of start and end | Once for each command, in their order |

- **The backend and the device** are arguments of the program. Nothing has to be sent to start.
- **The daemon chooses the numbers.** A request has its place in the table in the low bits, and a counter above them. So an answer that
  comes twice has an old number, and is noticed.
- **There is no message to stop.** `SIGKILL` is the only way.
- The description of a command is its kernel's name and arguments. It has 4 KiB at most: 256 bytes for the name, and 128 arguments.
- **`Finished` has the number of its `Run`.** It can arrive before the thread that sent the `Run` has woken. So the supervisor puts the
  command into the queue when it reads the `Done`, and not that thread.

### What the daemon checks

Each of these ends the context with `Protocol`:

- Size, magic, version, kind, and that `reserved` and unused values are 0
- `Ready` comes first, and once. Its numbers are possible
- `Done` is for a request that waits
- `Finished` is for the oldest command that was accepted, and its end is not before its start
- `status` is 0, `ENOMEM`, `EINVAL`, `ENOENT`, or `EIO`. Another number would reach the client

Each has a case in `test/lyingWorker.cpp`, and `test/faults.hpp` lists them. All of them run, some at the same time, beside a context that
transfers data and runs kernels: it gets the right data, and does not wait for them.

A worker can also try what is no message:

- **Change the size of the shared memory.** It is sealed, or the daemon would be ended by `SIGBUS` when it uses what is gone.
- **Send a descriptor along.** The daemon does not ask for any, so Linux drops them.
- **Start other processes,** which would stay with what they have of the GPU when the worker is killed. As each worker has a session of its
  own, the supervisor also kills its process group, before it reaps the worker: until then, the number belongs to nobody else. A process that
  leaves the group escapes. Only a `seccomp` filter can prevent that, see the [roadmap](roadmap.md).

A worker can send only as many good messages as were asked for, and the first bad one ends it. So it can not keep the supervisor busy.

## Shared memory

- One `memfd` for each context, of the size `staging-mib`, sealed against shrinking and growing. Its pages exist only once they were used.
- It is divided into **places of 1 MiB**, the largest message that libapsio accepts by default. A request for more takes one after the
  other. A thread waits if none is free, and the end of the context wakes it. That wait has no limit of its own: whoever has
  the place has one.
- A place belongs to its request until that is done. The worker copies the description of a command before its `Done`, so a command
  that waits takes no place.
- What was read goes straight from there to the answer: its content is for the client, and the daemon does not look at it.

## Buffers and quota

- The bytes of a buffer are charged before the worker is asked, and given back when it has answered: after `Free`, or if it could
  not allocate. If the context ends, all of them are given back at once, when its process was reaped.
- **A `Free` that fails ends the context,** with `Protocol`. Nobody would know what the worker still has.
- A buffer that is being freed can not be found any more, but it counts until that is done. Numbers are not used again.
- A transfer that fails can have been done in part, as it is several requests if it is larger than a place.

| | Error |
| --- | --- |
| 0 bytes, or more than the largest buffer of the device | `EINVAL` |
| More buffers than a context may have | `ENOSPC` |
| More bytes than the share has left, or than the device has | `ENOMEM` |
| No such buffer | `ENOENT` |
| A write that begins at the end of the buffer or behind it, or goes past it | `EINVAL`, `EFBIG` |
| A read there | The bytes up to the end, or none |
| The context was not started yet | `EAGAIN` |

## Commands

- **Whoever submits learns of the end through an observer** of the context, a `ContextObserver`, which the supervisor calls once for each command that was accepted, in
  their order, also when the context ends. If `run` fails, it is not called. It must not wait. Step 5 finishes `fsync` and
  `events` from there, without a thread for each.
- **The daemon checks that the buffers exist, and the worker the rest:** kernel, arguments and sizes, before it accepts. So `run` fails
  with `ENOENT` or `EINVAL`, and nothing was submitted. The 65th command that is not done gets `EBUSY`.
- **A buffer that is freed while a command uses it stays charged until the last such command is done.** The worker has it until then,
  so a client could have more than its quota otherwise. As commands finish in order, each buffer only needs the number of its last one.
- **The mock's GPU is given to who came first.** With a plain mutex, commands that follow each other kept transfers out until those
  were over their limit. Phase 3 has to see what real drivers do.
- **Open until Phase 2:** if a command fails while it runs, those after it must not run, as the queue is
  [broken](filesystem-spec.md#batches-and-their-numbers). No kernel of the mock can fail then: it either ran, or the process is gone.

## Start

On one of the `gpu-threads`:

1. Charge a place to the quota. Make the socket pair, the `memfd`, and the context, and tell the supervisor.
2. `posix_spawn` with these descriptors only: 0 to 2 are `/dev/null`, 3 is the socket, 4 the `memfd`, and 5 the program. All
   above are closed. The signal mask and the environment are empty. It has a session of its own, so that Ctrl-C in the daemon's
   terminal does not end it. It lets Linux write no core dump: that would contain data of clients, and the daemon only notices a crash
   when one was written. Phase 3 has to see whether the GPU drivers accept this.
3. `pidfd_open`. This is safe, as nobody else reaps the process. Note it, and look whether the context was ended meanwhile.
4. Return: this is `Supervisor::begin`. The observer of the context learns, once, that it is `Active` or has ended, also if nobody has begun
   to start it. Tests use `start`, which waits for that.

**When the daemon stops,** `Supervisor::stop` refuses new contexts and ends all, as [step
3](phase-1-step-3.md#what-step-2-needs) changed it. The control thread will call it before `Server::stop`.

**When the supervisor is destroyed,** it ends all contexts, waits for at most 5 s, and logs the processes that are still there.

**When the daemon is killed,** the sockets close, and each worker ends itself. Only one that was stopped with `SIGSTOP` stays until it
goes on: systemd ends it with the service.

## Time limits

| What | Limit | From |
| --- | --- | --- |
| Start | 10 s | The call |
| Allocation, free, transfer, and acceptance of a command | `kernel-timeout-ms` + 10 s | When it was sent |
| Command | `kernel-timeout-ms` | When it was accepted, or the one before it finished |
| Time to be reaped | 5 s, then it is logged once and counted as stuck | `SIGKILL` |

The supervisor looks at them every 50 ms while anything waits, and sleeps otherwise. That is exact enough for limits of seconds, and
needs no sorted list of times.

If a process ends, the supervisor first reads what is left in its socket. So what was done before a crash counts. If the worker had
not read all itself, Linux reports `ECONNRESET` once before that, which must not end the reading: a command that had finished was
reported as failed once in some dozen runs.

## Files

| File | Content |
| --- | --- |
| `src/workerProtocol.hpp` | The message, its kinds, and the limits. It includes nothing of the daemon |
| `src/descriptor.hpp` | A file descriptor that is closed by its owner |
| `src/workerProcess.{hpp,cpp}` | System calls: start, kill, reap. An interface, so that a test can have a process that does not end |
| `src/sharedMemory.{hpp,cpp}` | The `memfd`, for the daemon and the worker |
| `src/gpuContext.{hpp,cpp}` | State, requests, commands, places, `end` |
| `src/supervisor.{hpp,cpp}` | The thread, its lists, limits |
| `src/shareQuota.hpp` | Places and bytes of a share, and what a context has charged |
| `src/worker/{main,mockBackend}.cpp`, `gpuBackend.hpp` | `9p-gpu-worker`, in `libexec/9p-gpu/` |
| `test/lyingWorker.cpp`, `faults.hpp` | A worker with a fault that its argument names |

`Supervisor` is given the path of the worker and its limits, so tests can use another program and shorter times.

## Order of work

Each is a commit with its tests:

1. **Start and end, done:** protocol, process, supervisor, `Ready`, kill and reap. Tests: each way to fail to start, `end` at any moment of a
   start, the daemon's process is killed, a process that does not end, and no allocation in `end`.
2. **Requests, done:** places, `Allocate`, `Free`, `Write`, `Read`, and the quota. Tests: parallel transfers, more threads than requests
   and places, the end of a context during each, and no allocation in transfers.
3. **Commands, done:** `Run`, `Finished`, limits, and the kernels of the mock. Tests: a hang that is killed in time, one that the client
   ends before, a crash with commands waiting, and transfers during both.
4. **The lying worker, done:** Each rule in [what the daemon checks](#what-the-daemon-checks) has a case. Another context goes on
   meanwhile, and its data stays right.
5. **Together, done:** 30 s with many threads that start, use and end contexts at random, then no process, descriptor, or charge is left.

`make test` runs part 5 for 5 s, and CI for 30 s with ThreadSanitizer. `make test-stress` takes 30 s, or `STRESS_SECONDS`. It fails if a run did
not end contexts for each reason, as it would have tested less than it says. `GPUD_STRESS_SEED` repeats the choices of a run, but not its timing.

ThreadSanitizer runs from the first commit on, as a job of its own in CI. It only builds this part and its tests: libraries that were
built without it can cause false alarms.

**Stop if** ending a context needs memory or waits, or if ThreadSanitizer finds a fault in the order above and not only in the code.

## What Linux does

Tried with a throwaway program, January 2027, Linux 6.17 and glibc 2.42, on a laptop in use:

| | Result |
| --- | --- |
| Program run through `/proc/self/fd/5`, its file deleted, the daemon not dumpable | It starts. It has only descriptors 0 to 5, no blocked signals, and an empty environment |
| Messages of 64 bytes that the socket takes before it is full | **278.** So 128 + 64 under way always fit |
| `SIGKILL` of a worker that had sent 100 messages | Gone after 0.7 ms, and all 100 could still be read |
| A second `SIGKILL`, before and after it was reaped | Success, then `ESRCH`. Never another process |
| Time to ask and get an answer, if the thread reads the socket itself | 9 to 12 µs |
| The same through the supervisor | 8 to 11 µs: **no difference that can be seen** |
| For comparison: to copy 1 MiB once | 40 µs |
| Start and end of an empty worker | 1.5 ms |

The real code with `MockBackend`, on the same laptop, one run:

| Threads | 1 byte | 64 KiB | 4 MiB, write and read |
| --- | --- | --- | --- |
| 1 | 13 to 15 µs | 3.0 to 3.7 GB/s | 10 GB/s |
| 2 | 12 µs | 7 GB/s | 17 and 10 GB/s |
| 4 | 23 µs | 7 GB/s | 8 GB/s |

Data is copied twice, and the worker does one request after the other. So more threads gain little: two can overlap, while one copies
and the other waits.

So on an idle computer, it costs nothing to have the supervisor as the only reader. Step 4 of the plan measures it with many clients.
