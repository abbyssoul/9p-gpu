# Step 3 of Phase 1: `GpuFS` with Contexts

**Status:** accepted, January 2027, with all [decisions](#decisions). **All [6 parts](#order-of-work) are built.** It has the details for
[step 3 of the plan](phase-1-plan.md#3-gpufs-with-contexts).

**Result:** `version`, `info`, `clone`, and `ctx/<cid>/` with `ctl` (`alloc`, `free`, `destroy`) and `status`, for programs and for shells
on a mount.

## In short

- **The tree is a table in memory.** Only two things leave the server's thread: to make the process of a context, and the commands of `ctl`.
- **The plan was tried with the Linux kernel's client,** by a throwaway server with this tree. What shells do works: `>`, `<>`, `read`, and
  one `open` of `clone` makes one context. But it showed two faults of the specification, which decisions 1 and 2 corrected.
- **Comparing it with the code of step 2 and of libkasofs showed three gaps,** see [what step 2 needs](#what-step-2-needs).

## Decisions

By the maintainer, January 2027. The other documents say the same.

| | Question | Decision |
| --- | --- | --- |
| 1 | `open` of `clone` was to wait until the worker is ready: 30 to 210 ms with real drivers, and up to 10 s while a kernel of another client hangs. libapsio does nothing else for a session meanwhile, and **a mount is one session**. So all its programs stand still, even one that wants to `destroy` the context that hangs. | **`open` only starts the process, which takes about 2 ms. To read the number waits,** without a thread, as `fsync` will in step 5. If the start fails, each read gives `EIO` |
| 2 | A command that fails was to fail its `Twrite`. But Linux 6.17 tells programs of that in the wrong place: **`write` returns 0, and the next command on that file fails with `EIO` and is never sent**, also if it is from another program. | **The reply tells it:** `error <name> <text>`, such as `error ENOMEM vram-mib`, and the write succeeds. Only if the file was opened for writing alone, as with `>`, the write fails: nobody could read a reply, and shells notice it |
| 3 | If two programs of one mount have the same `ctl` open and one wrote more bytes, Linux believes that the file is that long. Then it throws away the other's reply, and `read` fails with `ENODATA`. The server can not prevent that. | **Document it:** in one mount, one program at a time uses the `ctl` of a context. Others open a context of their own, or call `fstat` before they read, which helped. Clients with a connection of their own are not affected |
| 4 | On `SIGTERM`, only contexts that *start* were to be ended before the server stops. But an `alloc` behind a kernel that hangs holds a thread for up to 20 s, and the server does not return before that. | **End all contexts first.** Clients get `ECANCELED`, and then their connection closes |
| 5 | What is the limit if `vram-mib` is missing? On AMD, nothing else protects the memory of the host. | **The device's memory with `mock`.** For real backends, Phase 3 makes the setting a must. More than the device has is refused at the start, as it would limit nothing |

## What Linux does

Linux 6.17, `mount -t 9p -o cache=none` in a virtual machine, with a throwaway server that logged each call of its driver.
`test/vm/mount.py` now tests it with the real daemon.

| | Result |
| --- | --- |
| `cat clone`; `exec 3<clone; read c <&3`; `exec 3<>clone` | One `open`, one context each. It is closed with the descriptor, or the last process that has it |
| `echo "alloc 16" > ctl` | Works. Linux sets the times of the file first, so `setAttributes` has to accept times |
| `exec 4<>ctl`, then `echo` and `read` in turn | Works, whatever offsets Linux sends |
| Replies read byte by byte | Work |
| 8 programs, each with a context and 20 commands | All replies right |
| `> clone` | Makes a context, and closes it at once |
| `truncate -s 5 clone` | Opens it too. Then the server itself opens `clone` to change the size: that has to fail with `EOPNOTSUPP`, and must not make a second context |
| `ls -l`, `stat`, `test -r` | Do not open `clone`. `grep -r` does |
| After `destroy`: the open `ctl` | Its reply can be read. `fstat` shows 0 links. Commands fail. New opens give `ENOENT` |
| A command that fails | `write` returns 0. Then the next `write` to that file fails with `EIO`, and the server never gets it. After `fsync`, which reports the real error, the next one works |
| The same in `bash` and `dash` with `>` | They notice it, as they try again after 0, and then see the `EIO`. Exit code 1, but always "Input/output error", or "I/O error" in `dash` |
| `chmod`, if the server answers `EOPNOTSUPP` | Ends with 0 and says nothing. So the answer is `EPERM` |
| `clone` opens after 2 s: `cat version` of another program | **Had to wait for the rest of the 2 s.** A program that was killed while it opened `clone` was gone after that, too |
| `clone` opens at once, and the read waits 1.5 s | `cat version` is not delayed. A program that is killed is gone after 27 ms, and its context too. If the start fails, `cat` says "Input/output error" |

**For steps 4 and 5:** writes to `mem/<bid>` and `submit` that fail have the same problem, and no reply that could tell. Programs on a mount
have to take a `write` that returns 0 for an error, and call `fsync` to learn which.

## Threads

| Operation | Thread | |
| --- | --- | --- |
| `lookup`, `describe`, `stat`, `readDirectory`, `setAttributes`, `open` and `close` of all but `clone` | Server | Tables, never a worker |
| `open(clone)` | Server, then `gpu-threads` | `prepare` takes the place and the number. `run` makes the shared memory and the process, but does not wait for it. `take` puts it into the tables |
| `read(clone)` | Server | `readAtOnce` if the worker is ready. Otherwise the request is parked |
| `read(ctl)`, and of text | Server | `readAtOnce` |
| `write(ctl)` | `gpu-threads` | `alloc` and `free` wait for the worker. `destroy` does not |
| Start is done, or has failed | Supervisor | Tells the observer, which signals the `eventfd` of `GpuFS`. libapsio then asks it who is ready |

## Objects

```text
GpuFS ──► Tables ──► Context ──► GpuContext (step 2)
             │          ▲
             └► open ───┘   CtlFile, CloneFile, TextFile
```

- **`Tables`:** contexts by number, and open files. Only the server's thread uses it. A `TreeTask` must not refer to its driver, as it can
  outlive it, so it has a `shared_ptr` to the tables.
- **`Context`:** number, number of leases, whether it was destroyed, the last error, and the `GpuContext`. All others refer to this, and never to the
  `GpuContext`: whoever has the last reference ends the process, and has the supervisor free the memory. State and reason are
  only in the `GpuContext`, so nothing can disagree.
- **`CtlFile`** is its own `SharedContent`: nothing is allocated for a command. It has a mutex, the reply of at most 256 bytes, and how much
  of it was read.
- **A lease** is counted in `open` and given back in `close`, **not when the object ends**: a command that still runs in a thread has
  a reference too, and must not keep the context alive.
- **The last lease:** the context leaves the table, and is ended. This neither waits nor allocates.
- **`destroy`** runs on another thread, so it only marks the context and ends it. The server's thread hides what is marked, and removes it with the
  last lease.

### Contexts that were lost

One that was lost has no process, so its place among the processes comes back. But its shared memory, up to `staging-mib`, stays until the last lease is
closed. So a client could have collected them without a limit. **`max-contexts` therefore also counts what somebody has open,** lost or not. A client that
lost one has to close it, and then can open another.

### `fileId`

As in [architecture.md](architecture.md#41-inodefileid), in `src/nodeId.hpp`, with `constexpr` functions and a test of all kinds. Numbers
are taken in `prepare`. One that was not used because the start failed is not used again.

### Nodes that are gone

`stat` **must not fail** for them, but answer with 0 links. Otherwise libkasofs reports `EBADF` for files that are still open. With 0 links, it says
`ENOENT` for others by itself. `lookup` and `describe` say `ENOENT`.

### Directories

The offset of an entry in `ctx/` is its number, and the next read goes on with a higher one. So entries that come and go meanwhile do no harm.

## Files

### `clone`

1. `prepare` takes a place of the quota: `ENOSPC` if there is none. It takes the number: `ENOSPC` after 2^26 - 1.
2. `run` makes the context and starts the process. If that fails, `open` does, with `ENOMEM`, `EAGAIN` or `EIO`.
3. `take` adds it to the tables with one lease. If the client has left meanwhile, libapsio closes the file, and with it the context.
4. `readAtOnce` has nothing until the worker is ready, `EIO` if it has failed, and then `<cid>\n`. This also stays if the context is lost
   later: `status` tells that.

Writing to `clone` fails with `EOPNOTSUPP`. So does its `open` without a task, which is how the server changes sizes.

**No wait may be missed:** a wait first enters the list of the context, and then looks at its state, both under the lock of the list. The
supervisor changes the state first, and then takes that lock to look for waits. So one of both sees the other.

### `ctl`

One `Twrite` is one command, whatever its offset. It is one line, with or without `\n`, of at most 256 bytes. Words are separated by spaces or
tabs. Numbers are decimal and have no sign. Anything else is `EINVAL`, also a second line: a command that is ignored without a word
is worse than one that is refused.

| Reply | When |
| --- | --- |
| `ok`, `ok <number>` | It was done |
| `error <name> <text>` | It was not. `<name>` is that of an `errno`, for programs. The text is for people, and can change |

- If the file was not opened for reading, a failed command fails the `Twrite` with that `errno`.
- Each failure is also in `last-error` of `status`, in the same words, such as `last-error: ENOMEM vram-mib`. It stays until the next failure.
- If commands of one open file overlap, the reply is that of the one that was done last. A client that needs each reply has to wait for the `Rwrite`.
- Commands for a context that is lost give `error EIO <reason>`, and after `destroy` `error ECANCELED closed`. While it starts, they give
  `EAGAIN`: nobody knows its number then, except from `ls`.
- `ctl` can be read before a command, and then is empty.

`flags` of `alloc` are `rw`, `ro` or `wo`, which step 5 passes on to kernels.

### `status`, `info`, `version`

- `status` is made when it is opened. `state` can also be `starting`. `programs` and `queues` come with their steps.
- `info` is made once, at the start of the daemon, from what a worker says. It only has lines whose values are known: `schema-version`, `backend`,
  `vram-total-bytes`, `vram-limit-bytes`, `max-alloc-bytes`, and `max-contexts`.

### Everything else

| Request | Answer |
| --- | --- |
| Create, `mkdir`, links, rename, remove | `EOPNOTSUPP`, or `EPERM` and `EACCES` from the permissions before that |
| Size 0 | Succeeds, and does nothing. Linux asks for it with `>`, and libapsio then need not ask the driver, as the size is 0 already |
| Another size | `EOPNOTSUPP` |
| `chmod` | `EPERM`. With `EOPNOTSUPP`, `chmod` of GNU says nothing and ends with 0, as it takes the file for a symbolic link |
| Times | Succeeds, and does nothing: `>` needs it |
| `fsync` | Succeeds: there is nothing to wait for yet |
| Another user than the daemon's | `EPERM` by the permissions. Nobody else can attach either |

Times of a file are when the daemon, or the context, was started.

## What step 2 needs

This is built. Two rules came out of it:

- **An observer may not have references to contexts,** as they have one to it: none would ever be freed.
- **`drop` does not end a context.** Whoever gives the last lease back calls `end` first.

| Gap | Change |
| --- | --- |
| `Supervisor::start` waits until the worker is ready | It is divided into `begin`, which returns once there is a process, and the wait, which tests keep using. The observer also learns that a start is over: `onStarted` |
| **The observer has to outlive the supervisor, but the daemon ends `GpuFS` before it.** The supervisor would report to an object that is gone | The context has a `shared_ptr` to its observer, which is not `GpuFS`, but the list of waits with its `eventfd` |
| **The last reference to a context must not be dropped by the server's thread:** it frees the shared memory, which took 4 ms for 64 MiB and 17 ms for 256 MiB. Nobody is served meanwhile. The supervisor keeps a reference until the process was reaped. But after a context was *lost*, the server always has the last one | `Supervisor::drop` takes a reference, and its thread drops it. As with `end`, the context itself is the node of the list: nothing is allocated. `Context` always uses it |
| `stopStarting` leaves threads that wait for active contexts | It becomes `stop`, which ends all, see decision 4 |
| `GpuContext` does not tell how many buffers it has, and their numbers have 64 bits | `bufferCount()`, and `ENOSPC` after 2^25 - 1 |

## Daemon

- **At the start, and for `--check`,** a worker is started for each share, and ended when it has told its numbers. If that fails, the daemon does not
  start. Signals wait until it serves, so a driver that hangs can delay `SIGTERM` by the 10 s that a start may take, for each share.
- **Open files are counted:** one for each client, 4 for each context that may exist, and 96 for the daemon, of which 64 are pipes that libapsio keeps for
  large reads. If the limit is too low for that, it does
  not start. Otherwise `clone` would fail later, or nobody could connect.
- **Order at the end:** the control thread calls `Supervisor::stop`, then `Server::stop`. When `run` returns, server, threads, VFS, and supervisor
  are destroyed in this order. With today's libapsio, `Server::stop` alone is as fast: it closes all sessions, the leases are given back, and that ends
  the contexts, and with them the waits of threads. `Supervisor::stop` does not rely on that.

New settings, each refused if it is out of range:

| Setting | Range | Default |
| --- | --- | --- |
| `vram-mib` | 1 to what the device has. The parser only knows that it is at most 16 TiB, and a worker tells the rest | See decision 5 |
| `max-contexts` | 1 to 1024 | 16 |
| `max-buffers-per-context` | 1 to 65536 | 256 |
| `staging-mib` | 1 to 1024 | 32 |

`kernel-timeout-ms` came with [step 5](phase-1-step-5.md#time-limits). Until then, the limits were those of step 2.

## Files of the source

| File | Content |
| --- | --- |
| `src/nodeId.hpp` | Kinds and numbers in a `fileId` |
| `src/command.{hpp,cpp}` | The parser of `ctl`, without any state |
| `src/gpuFs.{hpp,cpp}` | The `TreeFilesystem`, its tables, and the task of `clone` |
| `src/context.{hpp,cpp}` | `Context`, and the text of `status` |
| `src/contextWaits.{hpp,cpp}` | Requests that wait, the observer of each context, and the `eventfd` of the share. Step 5 uses it too |
| `src/ctlFile.{hpp,cpp}` | `CtlFile`: does commands, and has their reply |
| `test/vm/` | The mount, run by the script of `9p-serial`, as in libapsio |

## Order of work

Each is a commit with its tests:

1. **The supervisor** *(done)*: the five changes above. Tests: a start that nobody waits for, a context that is dropped after it was lost, all of it
   without memory, and `stop` while threads wait for answers, requests, and places. 14 faults that were caused on purpose were all noticed.
2. **Without threads** *(done)*: `fileId`, the parser, and the settings. Tests: all kinds differ, and none is 0. Each malformed command, with random bytes too, and
   compared with a second parser. 20 faults that were caused on purpose were all noticed.
3. **The tree** *(done)*: `version`, `info`, `clone`, `ctx/`, and `status`, used through a `Vfs` in C++. Tests: leases in each order, a start that is slow,
   fails, or ends while somebody waits, and a wait that ends at the moment when it begins. What is gone, also by a node from before.
   26 faults that were caused on purpose were all noticed, three only after the tests got better: to hit the
   moment when a wait could be missed takes thousands of waits for each start.
4. **`ctl`** *(done)*: replies read byte by byte and at any offset, commands at the same time, all quotas with their errors, and the two ways to report
   them. 18 faults that were caused on purpose were all noticed. That `ro` and `wo` reach the worker is not tested before kernels use buffers, in step 5.
5. **The daemon** *(done)*: `--check`, `SIGTERM` during each operation, and clients that leave at any moment of `clone`. Afterwards, no process, place, or
   descriptor is left. With the Python client, which found at once that no directory could be opened: the tests of part 3 list them
   by their nodes, as the server does, but it opens them before. 15 of 17 faults that were caused on purpose were noticed. The other two change
   nothing that can be seen: to leave out `Supervisor::stop`, for the reason above, and to destroy the supervisor before the server, as
   no context is left by then.
6. **The mount** *(done)*: each line of [what Linux does](#what-linux-does) is a test, and so are programs of other users, and a daemon that ends while
   programs wait. It does not run in CI, as it needs a kernel that can be read. It found that `chmod` seemed to work.
   16 faults that were caused on purpose were all noticed. One seemed not to be: it compared times in whole seconds, and so mostly
   changed nothing.

AddressSanitizer and ThreadSanitizer run on 1, 3 and 4, and faults are caused on purpose as in step 2.

**Stop if** closing the last lease has to wait or allocate, or if a mount needs another meaning of `clone` or `ctl` than this.
