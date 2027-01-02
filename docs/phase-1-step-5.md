# Step 5 of Phase 1: The Queue

**Status:** accepted, January 2027, with all [decisions](#decisions). **All [parts](#order-of-work) are built.** It has the details for
[step 5 of the plan](phase-1-plan.md#5-queue0).

**Result:** `ctx/<cid>/queue/0/`: a shell starts a built-in kernel with one line of text, and waits for its end without a thread of the daemon.

## In short

- **Little is missing.** `GpuContext::run`, the time limit of each command, and parked requests exist. This step gives them a parser, two files,
  and waits that end with a command.
- **`sync FILE` can not be trusted to wait.** That is what the specification told shells to use. On Ubuntu 25.10, it returned 0 after 19 ms
  while a kernel of 400 ms was running. `dd` with `conv=fsync` waits everywhere where it was tried.
- **The whole way was tried with Linux** and a throwaway server: `alloc`, `cp`, `dispatch`, wait, read the sum. Hangs, crashes,
  `destroy`, and programs that are killed behave as designed.
- **A command that is cut in two could run with a wrong number.** So `dispatch` has to end with a newline.

## Decisions

Where this differs from the plan, or from what the specification said before.

| | Question | Decision |
| --- | --- | --- |
| 1 | How does a shell wait? `sync` of uutils 0.2.2, which Ubuntu 25.10 has, opens the file, and then calls `sync()` for the whole computer. The server never learns of it, so it can not even refuse. That of GNU is right. | **`dd if=/dev/null of=…/submit conv=notrunc,fsync status=none`,** in all documents, with a warning about `sync`. `dd` of GNU, uutils, and BusyBox wait, and programs call `fsync` anyway. The other way is one more file, whose `read` waits: then `cat` is enough. But it would be a second way for the same, and Phase 2 brings `events` |
| 2 | Does a `dispatch` that is refused break the queue, so that all after it fail until `reset`? The specification said so. But a program that reads the reply knows it already, and only wants to try again after `EBUSY`. | **Only if nobody could read the reply,** because `ctl` was opened for writing only, as by `>`. A script that goes on after the error then gets it once more when it waits, and not the results of half of its work. With a reply, nothing changes |
| 3 | Which of the other commands does Phase 1 need? | **`reset`, but not `cancel`.** Without `reset`, a typing error costs the context and its buffers. `cancel` ends waits, for which a program can be killed today. Until Phase 2 it gives `EOPNOTSUPP` |
| 4 | What does `fsync` of `queue/0/ctl` do? To succeed at once, as for other files, would say that the work is done. | **It waits too,** like that of `submit`. Then one line starts a kernel, waits, and tells whether it went well: `printf 'dispatch …\n' \| dd of=…/ctl bs=4k conv=notrunc,fsync status=none`. The price: meanwhile, Linux lets nobody else of the same mount write to this `ctl` |
| 5 | How long can `dispatch` be? All commands have at most 256 bytes now, which is too little for 128 arguments. And longer text can arrive in parts: `bash` divides it after 4,096 bytes, and `dd` after 512 if it gets no `bs`. The first part can be a complete command, with the last number cut off. | **4,096 bytes, and it must end with a newline.** So a part is refused, and never runs. The other commands stay as they are |

## What Linux does

Linux 6.17, `cache=none`, in the virtual machine, with the daemon of step 4 and a throwaway `queue/`.

**Ways to wait** for a kernel of 400 ms, with mode 0220 for `submit`:

| | Result |
| --- | --- |
| `sync FILE` of GNU, also with `-d` | Waits. It first tries to open for reading, and then for writing |
| `sync FILE` of uutils | **Returns 0 at once.** Mode 0660 changes nothing. An ordinary file neither gets an `fsync`, as `strace` shows |
| `sync -d FILE` of uutils | Crashes, as it can not open for reading. With mode 0660 it waits |
| `sync FILE` of BusyBox | Fails, as it can not open for reading |
| `dd if=/dev/null of=FILE conv=notrunc,fsync` of GNU, uutils, and BusyBox | Waits |
| `os.fsync` of Python, `sync` of Perl's `IO::Handle` | Waits |

**All else:**

| | Result |
| --- | --- |
| `fsync` with nothing to wait for | 26 µs |
| `dispatch` that is refused, with `>` | `bash` and `dash` say "I/O error" and go on. The real error is in `status` |
| `fsync` of `ctl` after a `dispatch` that was refused | The real error, here `ENOENT` |
| `destroy`, or the last lease closed, during an `fsync` | It ends at once with `ECANCELED` |
| `crash` during an `fsync` | `EIO` at once |
| `hang`, with a command behind it | `EIO` after 10.04 s, and `status` has `kernel-timeout` |
| Program killed while it waits, or ended by Ctrl-C | Gone after 2 to 6 ms |
| The same, but the program handles the signal, as Python does with Ctrl-C | Goes on waiting until the command ends. Only a signal that ends the program ends an `fsync` |
| 100 `fsync` of the same file at once | All succeed. **Linux sends one after the other,** as it locks the file, so the server sees one. None got `EBUSY` |
| The second one of these, killed | **Stays until the first one ends,** here 1.1 s. At worst that is the time limit for each command before it |
| `write` to the same file during an `fsync` | Waits for it. `submit` is another file than `ctl`, so `dispatch` goes on |
| `alloc` while a kernel runs | 1.2 s, as the mock lets one thing at a time use its GPU. Like a [transfer](phase-1-step-4.md#decisions), it takes a thread for that long |

## Files

| File | Mode | |
| --- | --- | --- |
| `queue/`, `queue/0/` | 0550 | There from the start. No others in Phase 1: `create`, `rm`, and `mkqueue` fail as everywhere |
| `queue/0/ctl` | 0660 | `dispatch`, `reset`. Replies as in `ctl` of the context |
| `queue/0/submit` | 0220 | Only for `fsync`. `write` gives `EOPNOTSUPP` until Phase 2, and does not break the queue |

- **A size of 0 succeeds and does nothing,** for both, or `>` and `dd` would fail. `status` gets the line `queues: 1`.
- **To have one open is no lease,** as for [buffers](phase-1-step-4.md#files). The file has a weak reference. Once the context is closed, it gives `ECANCELED`.

### `dispatch`

```text
dispatch <pid> <kernel> <gx> [<gy> [<gz>]] [--offset <ox> …] [--local <lx> …] [--args <spec>…]
```

- `<pid>` is 0, the kernels of the backend. Any other gives `ENOENT` until Phase 2.
- `--offset` and `--local` need as many numbers as there are sizes. `--args` comes last, and can be left out if there are none.
- Integers are decimal, and must fit their type. `f32:` and `f64:` take what `std::from_chars` does, also `1e-3`, `inf` and `nan`. A number that
  its type can not hold is refused, also one that is too close to 0.
- The name of a kernel has at most 256 bytes, without blanks or control characters.
- **The reply is `ok <batch_seq>`:** 1 for the first command that the worker accepted, and one more for each after it. What is refused takes no number.
- Two that are sent without waiting for the first answer can overtake each other, as all `Twrite`s can. The reply tells the order. Shells always wait.

| Error | When |
| --- | --- |
| `EINVAL` | Not understood, too long, or without a newline. Or the kernel does not take these sizes or arguments |
| `ENOENT` | No such program, kernel, or buffer |
| `EBUSY` | 64 commands of the context are not done yet |
| `ECANCELED` | The queue is broken, or the context was destroyed |
| `EIO` | The context is lost |

**Each has words of its own,** as users see them, such as "there is no such kernel".

### A broken queue

- It breaks by a kernel that fails, or by a command for `ctl` that is refused without a reply, see [decision 2](#decisions). That is any command: one that
  is not understood can have been a `dispatch` too.
- It keeps the **first** error, for each `fsync` until `reset`. What is refused only because the queue is broken does not replace `last-error` in
  `status`. With the throwaway server it did, and the reason was lost.
- `reset` replies `ok <batch_seq>` with the next number. For a queue that is not broken, it does nothing else.
- In Phase 1, no command can fail without ending the context. What happens to those that the worker has already, if one before them
  fails, stays [open until Phase 2](phase-1-step-2.md).

### `fsync`

- **It waits for the commands that were accepted when it begins,** not for later ones. libapsio lets it begin when all earlier `Twrite`s of the
  session are done. So the number has to be taken in `FileWait::start`. In `Filesystem::wait` it would miss a `dispatch` that was sent just before.
- **It fails if the queue was broken when it began,** if one of its commands failed, or if the context has ended, even if all its work was done
  before that: the results are gone. It waits in each case first, so that buffers are not in use any more when it returns.
- A `dispatch` that is refused later does not change what it returns.
- A session can have 64 that wait. One more gets `EBUSY`. Through a mount that takes as many different files.

## Time limits

`kernel-timeout-ms` is read from the configuration: 100 to 3,600,000, by default 10,000. It is the limit for each command, from when the
one before it has ended. Allocations and transfers get 10 s on top. `info` gets the line
`kernel-timeout-ms`, as the specification says.

An `fsync` has no limit of its own. At worst, it takes that of each command before it: 64 × 10 s. `destroy` or a signal ends it before.

## Threads

| Operation | Thread | |
| --- | --- | --- |
| `dispatch` | `gpu-threads` | Until the worker has accepted it, not until it has run |
| `reset`, `open`, `close`, names | As `ctl` and the tables now | |
| `fsync` | None | `start` takes the number, and puts the wait into a list |
| End of a command | Supervisor | Moves waits that are over into the list of those that are ready, and wakes the server. No allocation, no waiting |
| Answer | Server | `take` |

**The list is in order of the numbers,** as they only grow. So the end of a command looks at the first ones only, however many wait.

**Two counters must never go back:** the last number that was accepted, and the last that has finished, also if the context ended. With the
throwaway server, which used what `GpuContext` has now, the first one went back when a context was lost.

**No end is missed:** `start` compares both with the mutex of the list, and the supervisor counts first and then takes this mutex. That is how waits for the
start of a context work already.

## Code

| File | Change |
| --- | --- |
| `src/command.{hpp,cpp}` | `parseQueueCommand`: `dispatch` and `reset`. It makes a `KernelRun`, without allocating |
| `src/queueFile.{hpp,cpp}` | `QueueFile`: the `SharedContent` of an open `queue/0/ctl`. Replies, which `CtlFile` has too, are in `src/replyFile.{hpp,cpp}` |
| `src/contextWaits.{hpp,cpp}` | The list of waits for commands, both counters, and the first error of the queue |
| `src/gpuContext.{hpp,cpp}` | `run` returns the number of the command. Words for its errors |
| `src/gpuFs.cpp` | `queue` and its files, `wait` for `Sync` |
| `src/config.{hpp,cpp}`, `src/daemon.cpp` | `kernel-timeout-ms` |

## Tests

- **Parser:** each part missing, twice, too large, in the wrong order. 128 and 129 arguments, and 4,096 and 4,097 bytes. Every beginning of a right command is
  refused. Random text.
- **Through a `Vfs`, in C++:** each built-in kernel beside the right answer, with offsets. `fsync` before, during, and after the end, and thousands of
  times at the very moment when a command ends. Several waits that end in order. `destroy`, `crash`, and `hang` with commands and waits behind them.
  Breaking and `reset`, with and without a reply. 64 commands, and 65.
- **`ro` and `wo` of `alloc` reach the worker.** Step 2 left that for now.
- **Without memory:** `start`, the end of a command, `close`.
- **With the Python client:** `dispatch` and `fsync` sent together, `Tflush`, 64 waits and one more, more waits than `gpu-threads`
  with transfers meanwhile, a client that leaves while it waits, and `SIGTERM`. `kernel-timeout-ms` from the configuration.
- **In the virtual machine:** each line of [what Linux does](#what-linux-does), but for `sync` of uutils, which is not ours to test.
- AddressSanitizer, ThreadSanitizer, and faults on purpose with a control run, as before.
- **Speed:** `make bench` measures a `dispatch` with its `fsync`, see [Measured](#measured).

## Measured

With `make bench`, the release build, and a kernel that sets one number, on a desktop computer that did other work too. So these are rough.

| | |
| --- | --- |
| `GpuContext::run` and the end of the command, one after the other | 40 to 170 µs |
| The same, with up to 64 under way | 55 to 85 µs each, as each waits until the worker has accepted it |
| Unix socket: `fsync` with nothing to wait for | 30 to 40 µs |
| Unix socket: `dispatch` and `fsync`, sent together | 120 to 200 µs |
| Unix socket: 8 `dispatch` and one `fsync`, sent together | 215 to 360 µs for all |
| Mount in the virtual machine: `dispatch`, its reply, and `fsync` | 130 to 150 µs, with the throwaway server |

What costs is that each `dispatch` waits for the worker. Binary batches in Phase 2 have many commands in one request.

## Order of work

Each is a commit with its tests:

1. **Below the files** *(done)*: the parser, numbers and words of `run`, and `kernel-timeout-ms`. Of 33 faults that were caused on purpose, 32
   were noticed, two of them only after better tests. The last one changes nothing: if the daemon does not look whether a buffer exists, the worker
   does.
2. **The files and waits** *(done)*, with the tests in C++. Of 36 faults that were caused on purpose, 31 were noticed at first, and all after better tests.
   One of them has a kernel that gets more work if a wait came too late, and less if it was too early, so that thousands of waits begin when the command
   ends: a fixed delay missed that moment with ThreadSanitizer. The mock refuses kernels that read a `wo` buffer, or write to a `ro` one.
3. **Whole daemon** *(done)*: the Python client, the mount, and the benchmark. Of 5 faults that were caused on purpose in the daemon, 4 were noticed at
   first, and all after a better test: one had sent the slow kernel before the `fsync` that should wait for it, and not together with it.
   Ten runs at once with AddressSanitizer then found a mistake of part 2 that no other test had: when a request is given up, the supervisor could still
   find its wait in a list after `~CommandWait`, and write to it. So what the supervisor uses is in `ContextWait` now, whose destructor takes it out of the
   list. UBSan had only printed such errors, and now they end the test.

**Stop if** an `fsync` needs a thread while it waits, or if the supervisor has to allocate or wait to end one.
