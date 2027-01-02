# Step 4 of Phase 1: Buffers as Files

**Status:** accepted, January 2027, with all [decisions](#decisions). **Both [parts](#order-of-work) are built.** It has the details for
[step 4 of the plan](phase-1-plan.md#4-membid).

**Result:** `ctx/<cid>/mem/<bid>`: programs and shells read and write the memory of the GPU as a file, such as `cp a.bin mem/1`.

## In short

- **Little is missing.** `GpuContext::read` and `write` exist since step 2, with their tests. This step gives buffers names, sizes, and files.
- **The plan was tried with Linux** and a throwaway server. `cp`, `cat`, `dd`, `cmp`, and `>` work, if a size of 0 is accepted.
- **Speed is no problem.** With several requests at once, the daemon transfers 1.7 GiB/s or more over a Unix socket, and 10 GbE can carry
  1.2. The worker and the supervisor add 12 to 50 µs to a small request.
- **A GPU that hangs is one.** Who waits for it can not be killed for up to 20 s, and eight of them stop a whole mount.

## Decisions

Where this differs from the plan, or from what the specification said before.

| | Question | Decision |
| --- | --- | --- |
| 1 | The specification refuses `>` for buffers, and asks for `conv=notrunc`. Then `cp a.bin mem/1` and `cat a.bin > mem/1` fail. | **A size of 0 succeeds and does nothing,** as for `ctl`, and as Linux does with disks. A shorter file leaves the rest of the buffer as it was. Any size but 0 and its own stays `EOPNOTSUPP` |
| 2 | What happens if a buffer is freed while somebody has it open? The specification keeps it until the last close. But to free it needs the worker, and closing must not wait. Also, `free` would say `ok` while its memory stays charged. | **It is gone at once.** Open files then get `ENOENT`, as they get `ECANCELED` after `destroy`. Commands that were accepted still keep it, as built in step 2 |
| 3 | `rm mem/1` was to free a buffer too. libapsio does nothing else for a session while a name is removed. So behind a GPU that hangs, one `rm` stops its whole mount for up to 20 s. `free` in `ctl` does not. | **Leave `rm` out:** `free` is the only way, and `mem/` has mode 0550. The same for programs and queues later. If somebody needs it, the worker can be asked without waiting for the answer |
| 4 | Who waits for a GPU that hangs can not be killed before the limit, 20 s with `kernel-timeout-ms: 10000`, as libapsio does not stop what a thread does. And a session has at most 8 requests at work: with 8 such, **`cat version` in the same mount took 15 s**. | **Accept both in Phase 1, and document them.** Other connections go on, as there are 16 `gpu-threads`, but two mounts with 8 such requests each stop the transfers of all. Whoever shares a mount with strangers' kernels needs one of their own. `destroy` ends the wait at once, if it still gets through. To give transfers no thread would need a change of libapsio. Decide that after Phase 3 has shown how often real drivers hang |
| 5 | The plan asks whether `gpu-threads` should read the socket of a worker themselves, as the supervisor costs one more change of threads. | **Leave it.** A request takes 12 µs with all of its changes of threads if the computer is quick, and one that comes over a socket 50 to 160 µs |

## What Linux does

Linux 6.17, `cache=none`, in the virtual machine, with the daemon of step 3 and a throwaway `mem/`.

| | Result |
| --- | --- |
| `cp a.bin mem/1`, `cat a.bin > mem/1`, `dd` with `conv=notrunc`, `cmp`, `cat <> mem/1` | Right, if a size of 0 succeeds. Linux still shows the size of the buffer afterwards |
| `>>` | Fails: it begins at the end, and there is no room |
| Read at the end, or past it | What there is, or 0 bytes |
| Write of 2.5 MB, of which 2 MB fit | Linux divides it into requests. Those before the end are written, and `write` returns their size. The request that goes past the end writes nothing |
| `write` that fails at once | Returns 0. **The next call for that file fails with `EIO`, also if it is a read,** and is never sent. `fsync` tells the real error, such as `EFBIG`, and then all works again |
| `dd` with more than fits | It notices that, and ends with 1 |
| `mmap` | Private and read-only works. Shared gives `EINVAL`, also if it is only read |
| `O_DIRECT` | Works |
| `truncate -s 5` | `EOPNOTSUPP` |
| Buffer that was freed, while open | `fstat` shows 0 links and size 0. `read` gives `ENOENT`, and `write` 0 as above |
| Program that is killed while its transfer hangs | Gone after 19.5 s, when the context was lost |
| One transfer hangs, and others use the mount | They are not delayed: 1 ms. With 9 that hang, they waited for 15 s |
| Without `msize` in the options | Here each request had 128 KiB. `msize=1048576` made `dd` some 30% faster |

## Measured

On a desktop computer with 20 threads, release build, and the mock, whose memory is that of the host. Real GPUs are slower or faster
in the last step only. The first numbers are the best of the prototype. `make bench` now measures the same, and gives **down to half of
them,** as the desktop saves power and does other work: compare only what was measured one after the other.

| | 4 KiB | 1 MiB |
| --- | --- | --- |
| `GpuContext` alone, 1 thread | 13 µs, 300 MiB/s | 300 µs, 3.3 GiB/s |
| `GpuContext` alone, 8 threads | 1.7 GiB/s | 5.5 to 7 GiB/s |
| Unix socket, 1 request at a time | 150 to 160 µs | 1.2 to 2.2 GiB/s |
| Unix socket, 8 at a time | 18 µs each, 210 MiB/s | 3.1 to 4.5 GiB/s |
| Mount in the virtual machine, `dd` | 50 to 70 µs, 60 to 80 MB/s | 1.8 GB/s |
| One copy by `memcpy`, for comparison | | 6.4 GiB/s |

The client of the socket was written in Python, which takes a part of it. Each byte is copied three times after it was received: into the message,
into the shared memory, and into the buffer. That is not worth a change before a network is faster than this.

## Files

- **`mem/`** lists buffers by their number, in order. The offset of an entry is its number, so that a list stays right when others come and go,
  as in `ctx/`. A buffer that is being made or freed is not listed.
- **Attributes of `mem/<bid>`:** mode 0660, the size of the buffer, and the times of its context. They come from the table in `GpuContext`, whose
  mutex nobody holds while waiting.
- **`ro` and `wo` of `alloc`** are for kernels. Clients can always read and write.
- **Lost contexts:** the names stay until the context is closed, and each transfer gives `EIO`. After `destroy`, it is `ECANCELED`.
- **To have a buffer open is no lease.** Otherwise a program that forgets a file would keep the GPU's memory of all others. The file does not even
  have a reference to its context that keeps it, or it would take a place of `max-contexts`. Once the context is closed, it gives `ECANCELED`.
- **Order:** requests of the same client can overtake each other. Who needs an order waits for the answer, as the
  [specification](filesystem-spec.md#4-ordering-and-round-trips) says. `fsync` comes after all earlier writes, and has nothing to do.

| Request | Answer |
| --- | --- |
| Write that begins at the end or behind it | `EINVAL` |
| Write that begins before the end and goes past it | `EFBIG`, and nothing of it is written |
| Transfer of a buffer that was freed | `ENOENT`. If it has more than 1 MiB, a part can have been done |
| Transfer after `destroy`, or in a lost context | `ECANCELED`, `EIO` |
| `alloc` still runs | There is no such name yet: the number comes with the reply |
| Create, `rm`, rename, links, `chmod` | As everywhere, see [step 3](phase-1-step-3.md#everything-else) |

## Threads

| Operation | Thread | |
| --- | --- | --- |
| `lookup`, `stat`, `readDirectory`, `open`, `close` | Server | Tables. `open` allocates, and `close` does not |
| `read`, `write` of any size | `gpu-threads` | `readAtOnce` always says that it would have to wait. `wait` has nothing to offer, so libapsio takes a thread |
| `truncate`, `fsync` | Server, `gpu-threads` | Nothing to do |

**`staging-mib`** limits how many transfers of a context go on at once, as each takes 1 MiB. With 1, they take turns. Who waits
for a place holds a thread, and is woken when the context ends.

## Code

| File | Change |
| --- | --- |
| `src/memFile.{hpp,cpp}` | `MemFile`: a `SharedContent` of one open buffer. It has a weak reference to the `Context`, and the number. It is made once by `open`, so that requests allocate nothing |
| `src/gpuFs.cpp` | `mem` in a context, its list, sizes, and `open`. About 60 lines |
| `src/gpuContext.{hpp,cpp}` | `nextBuffer(after)`: number and size of the next one, for the list |

## Tests

- **Through a `Vfs`, in C++:** names, sizes, and lists while buffers come and go. Each end, offset and size around 1 MiB and its multiples. Random
  transfers beside a plain array as the right answer. Parallel writes to parts that do not overlap. `free` and `destroy` during transfers.
  `staging-mib: 1` with more threads than places.
- **Another context hangs:** transfers of this one go on, with fewer waiting than there are threads.
- **Without memory:** each request with failing allocations, and `close`.
- **With the Python client:** large messages, 8 at a time, and a client that leaves in the middle. `SIGTERM` during transfers.
- **In the virtual machine:** each line of [what Linux does](#what-linux-does).
- AddressSanitizer, ThreadSanitizer, and faults on purpose with a control run, as before.
- **Speed:** the program that measured this is kept as `test/bench/`, for `make bench`, so that Phase 3 can compare real GPUs.

## Order of work

Each is a commit with its tests:

1. **The files** *(done)*: names, lists, sizes, `MemFile`, and truncation, with the tests in C++. 18 faults that were caused on purpose were all
   noticed, two of them only after a better test. A third one showed that a check in `open` was not needed: the `Vfs` refuses a buffer
   that is gone before that.
2. **Whole daemon** *(done)*: the Python client, the mount, clients that leave, `SIGTERM`, and the program that measures. All 14 faults that were
   caused on purpose were noticed. It found that the daemon counted too few open files for itself: libapsio keeps up to 32 pipes for
   large reads. And the first version of the benchmark measured how fast Python copies.

**Stop if** a transfer of one context has to wait for another that hangs while threads are free, or if a request over the socket copies data on the
server's thread.
