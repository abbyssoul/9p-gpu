#!/usr/bin/env python3
#  Copyright 2027 Ivan Ryabov
#
#  Licensed under the Apache License, Version 2.0 (the "License");
#  you may not use this file except in compliance with the License.
#  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
"""9p-gpud with a real device: whatever OpenCL finds on this computer, such as a GPU, or the processor with PoCL.

  NINEP_GPUD=path    the daemon binary to test. Required.
  NINEP_GPU=device   such as opencl:0, the default
  NINEP_HARMFUL=1    also what can disturb others that use the GPU: a kernel that hangs for a second, and one that
                     writes to memory that is not its own

Results are compared with those of this computer's processor: that an API reports success proves nothing.
"""

import array
import errno
import os
import random
import struct
import time
import unittest

import test_9p_gpud as gpud
from test_9p_gpud import WHOLE_BATCH, Batch, events_of

DEVICE = os.environ.get("NINEP_GPU", "opencl:0")
IS_HARMFUL = os.environ.get("NINEP_HARMFUL") == "1"
MIB = 1024 * 1024


class Context:
    """A context, and its files. Fids are its own, so several need a client each."""

    def __init__(self, client):
        self.client = client
        client.open(1, "clone", flags=os.O_RDWR)
        self.number = client.read(1).decode().split()[0]
        self.path = ("ctx", self.number)
        deadline = time.monotonic() + 60
        while "state: starting" in self.status():
            assert time.monotonic() < deadline, "it does not start"
            time.sleep(0.01)
        assert "state: active" in self.status(), self.status()
        client.open(2, *self.path, "ctl", flags=os.O_RDWR)
        client.open(3, *self.path, "queue", "0", "ctl", flags=os.O_RDWR)
        client.open(4, *self.path, "queue", "0", "submit", flags=os.O_WRONLY)
        self.fids = 20

    def status(self):
        return self.client.read_text(*self.path, "status")

    def ask(self, text, fid=2):
        kind, _, value = self.client.command(fid, text + "\n").strip().partition(" ")
        if kind != "ok":
            raise AssertionError(f"{text}: {value}")
        return value

    def open(self, *names, flags=os.O_RDWR):
        self.fids += 1
        self.client.open(self.fids, *self.path, *names, flags=flags)
        return self.fids

    def buffer(self, data, flags=""):
        """@param data What is in it, or its size, to leave it as it is."""
        size = data if isinstance(data, int) else len(data)
        number = self.ask(f"alloc {size} {flags}".strip())
        if not isinstance(data, int):
            self.write(number, data)
        return number

    def write(self, number, data):
        fid = self.open("mem", number)
        done = self.client.transfer(fid, [(at, data[at:at + MIB // 2]) for at in range(0, len(data), MIB // 2)])
        assert sum(done) == len(data), done
        self.client.clunk(fid)

    def read(self, number, size):
        fid = self.open("mem", number)
        parts = self.client.transfer(fid, [(at, min(MIB // 2, size - at)) for at in range(0, size, MIB // 2)])
        self.client.clunk(fid)
        return b"".join(parts)

    def build(self, source, options="", form="opencl-c"):
        """@return The program and the reply."""
        number = self.ask("prog")
        source = source.encode() if isinstance(source, str) else source
        fid = self.open("prog", number, "source", flags=os.O_WRONLY)
        self.client.write(fid, source)
        fid = self.open("prog", number, "build")
        return number, self.client.command(fid, f"format={form}" + (f" options={options}" if options else "") + "\n")

    def program(self, source, options=""):
        number, reply = self.build(source, options)
        assert reply == "ok\n", reply + self.log(number)
        return number

    def log(self, program):
        return self.client.read_text(*self.path, "prog", program, "log")

    def dispatch(self, text):
        return self.client.command(3, f"dispatch {text}\n")

    def run(self, text):
        reply = self.dispatch(text)
        assert reply.startswith("ok "), f"{text}: {reply}"
        self.client.fsync(4)


class OpenClTest(gpud.WorkerTest):
    DEADLINE = 120  # Seconds. The first build of a driver can take long

    def setUp(self):
        super().setUp()
        self.daemon = self.start_daemon(self.device_config())
        self.addCleanup(self.ends_well)

    def device_config(self, extra=""):
        return (f"listen: unix:{self.socket_path}\nshare: gpu0 {DEVICE}\nauth: local\nkernel-timeout-ms: 5000\n"
                f"vram-mib: 1024\n{extra}")

    def ends_well(self):
        if self.daemon.poll() is None:
            self.becomes([], lambda: self.children(self.daemon), "workers")
            self.stop(self.daemon)
        self.assertEqual(0, self.daemon.returncode, self._read_log(self.daemon))

    def restart(self, config):
        self.tearDown()
        self.ends_well()
        self.daemon = self.start_daemon(config, "other.conf")
        self.addCleanup(self.ends_well)

    def context(self):
        client = self.share()
        client.connection.settimeout(self.DEADLINE)
        self.addCleanup(client.connection.close)
        context = Context(client)
        self.contexts.append(context)
        return context

    def run(self, result=None):
        self.contexts = []
        return super().run(result)

    def tearDown(self):
        for context in self.contexts:
            context.client.connection.close()

    def info(self):
        with self.share() as client:
            return dict(line.split(": ", 1) for line in client.read_text("info").splitlines())

    def test_info(self):
        info = self.info()
        print(f"\n  {DEVICE}: {info['name']}, {info['driver-version']}, {info['cl-device-version']}")
        self.assertEqual(("opencl", "1"), (info["backend"], info["schema-version"]))
        for name in ("vram-total-bytes", "compute-units", "max-workgroup-size", "max-alloc-bytes",
                     "buffer-offset-alignment", "max-local-mem-bytes"):
            self.assertGreater(int(info[name]), 0, name)
        self.assertEqual(3, len(info["max-workgroup-dims"].split()))
        self.assertIn("opencl-c", info["formats"].split())
        self.assertIn(info["name"], self._read_log(self.daemon))

    def test_vec_add(self):
        context = self.context()
        count = 4 * MIB // 4 + 12345
        a, b = (array.array("f", (random.uniform(-1000, 1000) for _ in range(count))) for _ in range(2))
        program = context.program("""
            kernel void vec_add(global const float* a, global const float* b, global float* c) {
                c[get_global_id(0)] = a[get_global_id(0)] + b[get_global_id(0)];
            }""")
        ids = [context.buffer(a.tobytes()), context.buffer(b.tobytes()), context.buffer(4 * count)]
        context.run(f"{program} vec_add {count} --args " + " ".join(f"buf:{i}" for i in ids))
        expected = array.array("f", (x + y for x, y in zip(a, b)))
        self.assertTrue(expected.tobytes() == context.read(ids[2], 4 * count), "wrong results")

    def test_sgemm(self):
        """Products of matrices, compared with those of the processor."""
        rows, inner, columns = 48, 64, 40
        a = [[random.randint(-50, 50) for _ in range(inner)] for _ in range(rows)]
        b = [[random.randint(-50, 50) for _ in range(columns)] for _ in range(inner)]
        c = [[random.randint(-50, 50) for _ in range(columns)] for _ in range(rows)]
        context = self.context()
        program = context.program("""
            kernel void sgemm(uint inner, float alpha, global const float* a, global const float* b, float beta,
                              global float* c) {
                size_t i = get_global_id(0), j = get_global_id(1), columns = get_global_size(1);
                float sum = 0;
                for (uint k = 0; k < inner; ++k) { sum += a[i * inner + k] * b[k * columns + j]; }
                c[i * columns + j] = alpha * sum + beta * c[i * columns + j];
            }""")
        ids = [context.buffer(array.array("f", sum(m, [])).tobytes()) for m in (a, b, c)]
        for local in ("", " --local 8 8"):
            context.run(f"{program} sgemm {rows} {columns}{local} --args u32:{inner} f32:2 buf:{ids[0]} buf:{ids[1]} "
                        f"f32:0.5 buf:{ids[2]}")
            c = [[2 * sum(a[i][k] * b[k][j] for k in range(inner)) + 0.5 * c[i][j] for j in range(columns)]
                 for i in range(rows)]
            self.assertEqual(array.array("f", sum(c, [])),
                             array.array("f", context.read(ids[2], 4 * rows * columns)))

    def test_arguments(self):
        """All kinds of them, offsets of the work, and groups."""
        context = self.context()
        program = context.program("""
            kernel void every(global ulong* to, ulong a, uint b, float c, local uint* sums) {
                if (get_local_id(0) == 0) { sums[0] = 0; }
                barrier(CLK_LOCAL_MEM_FENCE);
                atomic_add((volatile local int*)sums, (int)get_global_id(0));
                barrier(CLK_LOCAL_MEM_FENCE);
                to[get_global_id(0)] = a + b + (ulong)c + sums[0];
            }""")
        size = 8 * 64
        buffer = context.buffer(size)
        big = (1 << 62) + 5
        context.run(f"{program} every 32 --offset 16 --local 8 --args buf:{buffer} u64:{big} u32:7 f32:3 "
                    "local:64")
        found = struct.unpack(f"<{size // 8}Q", context.read(buffer, size))
        expected = [0] * (size // 8)
        for i in range(16, 48):
            group = i // 8 * 8
            expected[i] = big + 10 + sum(range(group, group + 8))
        self.assertEqual(expected, list(found))
        for wrong in (f"buf:{buffer} u64:1 u32:1 f32:1", f"u64:{buffer} u64:1 u32:1 f32:1 local:64",
                      f"buf:{buffer} buf:{buffer} u32:1 f32:1 local:64",
                      f"buf:{buffer} u64:1 u32:1 f32:1 buf:{buffer}"):
            self.assertRegex(context.dispatch(f"{program} every 32 --args {wrong}"), "^error EINVAL ", wrong)
            context.ask("reset", 3)
        for sizes in ("0", "32 --local 7", "32 --local 32 --offset 1 1", "1048576 --local 1048576"):
            self.assertRegex(context.dispatch(f"{program} every {sizes} --args buf:{buffer} u64:1 u32:1 f32:1 local:64"),
                             "^error EINVAL ", sizes)
            context.ask("reset", 3)
        self.assertRegex(context.dispatch(f"{program} other 32"), "^error ENOENT ")
        context.ask("reset", 3)
        self.assertRegex(context.dispatch("0 fill 32"), "^error ENOENT ", "Only the mock has kernels")
        self.assertIn("state: active\n", context.status())

    def test_batch_with_all_commands(self):
        context = self.context()
        program = context.program("""
            typedef struct { uint a; float b; ulong c; } Three;
            kernel void from_struct(global ulong* to, Three t) {
                to[get_global_id(0)] += t.a + (ulong)t.b + t.c + get_global_id(0); }
            kernel void twice(global uint* x) { x[get_global_id(0)] *= 2; }""")
        size = 4096
        ids = [context.buffer(size) for _ in range(3)]
        offset = int(self.info()["buffer-offset-alignment"])
        data = random.randbytes(size - 3)
        for queue in ("", " out-of-order"):
            number = context.ask("queue" + queue)
            submit = context.open("queue", number, "submit", flags=os.O_WRONLY)
            events = context.open("queue", number, "events", flags=os.O_RDONLY)
            batch = Batch(1, profile=True)
            batch.write(ids[0], 3, data).fill(ids[1], 0, size, struct.pack("<Q", 5)).fill(ids[2], 16, 32, b"0123456789abcdef")
            batch.barrier().copy(ids[0], ids[1], 1000, 3, 2048).barrier()
            batch.bind(program, "from_struct").buffer(0, ids[1]).value(1, "IfQ", 1, 2.0, 1 << 40).dispatch(16)
            batch.barrier().dispatch(16)
            batch.bind(program, "twice").buffer(0, ids[2], offset).dispatch(4)
            context.client.write(submit, bytes(batch))
            context.client.fsync(submit)
            expected = bytearray(struct.pack("<Q", 5) * (size // 8))
            expected[:128] = struct.pack("<16Q", *(5 + 2 * ((1 << 40) + 3 + i) for i in range(16)))
            expected[2048:3048] = data[:1000]
            self.assertTrue(bytes(expected) == context.read(ids[1], size), queue)
            done = []
            while not done or done[-1].command != WHOLE_BATCH:
                done += events_of(context.client.read(events))
            self.assertEqual([0, 1, 2, 4, 9, 11, 14, WHOLE_BATCH], [event.command for event in done])
            self.assertEqual({0}, {event.status for event in done})
            for event in done:
                self.assertLessEqual(event.submitted_ns, event.start_ns)
                self.assertLessEqual(event.start_ns, event.end_ns)
            self.assertGreater(done[-1].end_ns, done[-1].start_ns)
            context.ask(f"free-queue {number}")
        # Sub-buffers: the part behind the offset was doubled twice, and what was 0 stays 0
        self.assertEqual(b"0123456789abcdef" * 2, context.read(ids[2], size)[16:48])

    def test_many_kernels_in_a_batch(self):
        """Each needs what the one before it has made."""
        context = self.context()
        program = context.program("""kernel void step_(global uint* x, uint factor, uint add) {
            x[get_global_id(0)] = x[get_global_id(0)] * factor + add; }""")
        count, items = 1000, 1024
        buffer = context.buffer(array.array("I", range(items)).tobytes())
        factor, offset, took = 1, 0, {}
        for way in ("one batch", "dispatch"):
            batch = Batch(1).bind(program, "step_").buffer(0, buffer).value(1, "I", 1664525)
            begin = time.monotonic()
            for i in range(count):
                factor, offset = factor * 1664525 % 2**32, (offset * 1664525 + i) % 2**32
                if way == "one batch":
                    batch.value(2, "I", i).dispatch(items)
                else:
                    reply = "error EBUSY"
                    while "EBUSY" in reply:
                        reply = context.dispatch(f"{program} step_ {items} --args buf:{buffer} u32:1664525 u32:{i}")
                    self.assertRegex(reply, "^ok ")
            if way == "one batch":
                context.client.write(4, bytes(batch))
            context.client.fsync(4)
            took[way] = time.monotonic() - begin
            self.assertEqual([(v * factor + offset) % 2**32 for v in range(items)],
                             list(array.array("I", context.read(buffer, 4 * items))), way)
        print(f"\n  {count} kernels: {took['one batch'] * 1e3:.0f} ms in one batch, {took['dispatch'] * 1e3:.0f} ms with dispatch")

    def test_batch_that_is_refused(self):
        context = self.context()
        program = context.program("kernel void one(global uint* x, uint v) { x[get_global_id(0)] = v; }")
        buffer = context.buffer(64)
        good = Batch(2).fill(buffer, 0, 64, b"abcd")
        context.client.write(4, bytes(good))
        for number, bad in enumerate((
                Batch(1).fill(buffer, 0, 64, b"1234").bind(program, "one").buffer(0, buffer).dispatch(16),
                Batch(3).bind(program, "one").buffer(0, buffer, 2).value(1, "I", 1).dispatch(4),
                Batch(4).bind(program, "one").buffer(0, buffer).value(1, "I", 1).dispatch(16, local=(7,)))):
            with self.assertRaises(gpud.RemoteError, msg=number) as refused:
                context.client.write(4, bytes(bad))
            self.assertEqual(errno.EINVAL, refused.exception.code)
            context.ask("reset", 3)
        context.client.fsync(4)
        self.assertEqual(bytes(64), context.read(buffer, 64), "nothing of them has run")
        self.assertIn("state: active\n", context.status())

    def test_builds(self):
        context = self.context()
        bad, reply = context.build("kernel void broken(global int* a) { a[0] = nothing; }")
        self.assertRegex(reply, "^error EINVAL ", self._read_log(self.daemon))
        self.assertIn("nothing", context.log(bad))
        for source, options in (("", ""), ("kernel void k() {}", "-no-such-option"), ("#error \"never\"", "")):
            program, reply = context.build(source, options)
            self.assertRegex(reply, "^error EINVAL ", (source, options, self._read_log(self.daemon)))
            self.assertNotEqual("", context.log(program))
        program, reply = context.build(b"kernel void k() {}  ", form="spirv")
        self.assertRegex(reply, "^error EINVAL ", self._read_log(self.daemon))
        self.assertNotEqual("", context.log(program))

        # The driver of Intel crashes with this one. That may cost the context, but nothing else
        victim = self.context()
        _, reply = victim.build(b"\x03\x02\x23\x07 and no real module ", form="spirv")
        self.assertRegex(reply, "^error (EINVAL .*|EIO worker-exit)\n$")

        two = context.program("kernel void one(global uint* a) { a[0] = N; } kernel void two(global uint* a) { a[1] = 2; }",
                              "-DN=41 -cl-fast-relaxed-math")
        state = context.client.read_text(*context.path, "prog", two, "build")
        self.assertRegex(state, "^state: ready\nformat: opencl-c\nkernels: (one two|two one)\n$")
        kernels = context.client.read_text(*context.path, "prog", two, "kernels").splitlines()
        self.assertRegex(kernels[0], r"^kernel: (one|two) [1-9]\d* [1-9]\d* \d+ \d+ 0 0 0$")
        self.assertEqual("argument: global none none a uint*", kernels[1])
        self.assertEqual(4, len(kernels))
        many = context.program("""kernel __attribute__((reqd_work_group_size(4, 2, 1)))
            void many(constant float* c, local int4* l, const global short* restrict g, float4 v, ulong u) { l[0] = g[0]; }""")
        lines = context.client.read_text(*context.path, "prog", many, "kernels").splitlines()
        self.assertRegex(lines[0], r"^kernel: many \d+ \d+ \d+ \d+ 4 2 1$")
        self.assertEqual(["constant none const c float*", "local none none l int4*", "global none const,restrict g short*",
                          "private none none v float4", "private none none u ulong"],
                         [line.removeprefix("argument: ").replace("constant none none", "constant none const")
                          for line in lines[1:]])
        buffer = context.buffer(8)
        context.run(f"{two} one 1 --args buf:{buffer}")
        context.run(f"{two} two 1 --args buf:{buffer}")
        context.ask(f"free-prog {two}")
        self.assertEqual((41, 2), struct.unpack("<2I", context.read(buffer, 8)))

    def test_sources_can_not_include_files(self):
        """A compiler shows what it does not understand. Without confinement, that is how to read a private key."""
        secret = self.write_config("7f3a91c0 is the secret\n", "secret.key")
        for setting in ("yes", "no"):
            with self.subTest(setting):
                if setting == "no":
                    self.restart(self.device_config("worker-confinement: no\n"))
                context = self.context()
                program, reply = context.build(f'#include "{secret}"\nkernel void k() {{}}')
                self.assertRegex(reply, "^error EINVAL ")
                log = context.log(program)
                # Some compilers show the line, and others only say where in the file it is
                self.assertEqual(setting == "no", "7f3a91c0" in log or "secret.key:1" in log, log)

    def test_new_buffers_have_zeros(self):
        """Also where another context has just had data."""
        size = 64 * MIB
        for size in (size, size - 3, 5):
            first = self.context()
            number = first.buffer(size)
            first.write(number, b"\xa5" * size)
            first.client.connection.close()
            second = self.context()
            self.assertTrue(second.read(second.buffer(size), size) == bytes(size), size)
            second.client.connection.close()

    def test_limits(self):
        context = self.context()
        self.assertEqual("error ENOMEM vram-mib\n", context.client.command(2, f"alloc {1024 * MIB + 4}\n"))
        numbers = [context.buffer(256 * MIB) for _ in range(4)]
        self.assertEqual("error ENOMEM vram-mib\n", context.client.command(2, "alloc 4\n"))
        context.ask(f"free {numbers[0]}")
        context.buffer(4)

    def test_eight_contexts_at_once(self):
        """Each has its own numbers, and nobody gets those of another."""
        source = """kernel void stir(global uint* a, uint seed) {
            uint v = a[get_global_id(0)];
            for (uint i = 0; i < 1000; ++i) { v = v * 1664525u + seed; }
            a[get_global_id(0)] = v; }"""
        count = 65536
        contexts = [self.context() for _ in range(8)]
        factor, offset = 1, 0
        for _ in range(1000):
            factor, offset = factor * 1664525 % 2**32, (offset * 1664525 + 1) % 2**32
        ready = [(c, c.program(source), c.buffer(array.array("I", range(count)).tobytes())) for c in contexts]
        values = [list(range(count)) for _ in contexts]
        for turn in range(5):
            for i, (context, program, buffer) in enumerate(ready):
                seed = 1000 * turn + i
                self.assertRegex(context.dispatch(f"{program} stir {count} --args buf:{buffer} u32:{seed}"), "^ok ")
                values[i] = [(v * factor + offset * seed) % 2**32 for v in values[i]]
        for i, (context, _, buffer) in enumerate(ready):
            context.client.fsync(4)
            self.assertTrue(array.array("I", values[i]).tobytes() == context.read(buffer, 4 * count), i)

    @unittest.skipUnless(IS_HARMFUL, "it can disturb others")
    def test_kernel_that_hangs(self):
        """Its context is lost after the time limit, and another one goes on with right results."""
        self.restart(self.device_config().replace("kernel-timeout-ms: 5000", "kernel-timeout-ms: 500"))
        other = self.context()
        program = other.program("kernel void twice(global uint* a) { a[get_global_id(0)] *= 2; }")
        buffer = other.buffer(array.array("I", range(1000)).tobytes())
        bad = self.context()
        hang = bad.program("""kernel void hang(global volatile uint* a) {
            while (a[0] != 7) { a[get_global_id(0) + 1] += 1; } }""")
        memory = bad.buffer(4 * 2048)
        self.assertRegex(bad.dispatch(f"{hang} hang 1024 --args buf:{memory}"), "^ok ")
        begin = time.monotonic()
        with self.assertRaises(gpud.RemoteError) as caught:
            bad.client.fsync(4)
        self.assertEqual(errno.EIO, caught.exception.code)
        self.assertTrue(0.4 < time.monotonic() - begin < 5, time.monotonic() - begin)
        self.assertIn("lost-reason: kernel-timeout\n", bad.status())
        other.run(f"{program} twice 1000 --args buf:{buffer}")
        self.assertEqual(list(range(0, 2000, 2)), list(array.array("I", other.read(buffer, 4000))))

    @unittest.skipUnless(IS_HARMFUL, "it can disturb others")
    def test_kernel_with_a_wrong_address(self):
        """What happens then depends on the driver, but never to others: the daemon, and another context."""
        other = self.context()
        program = other.program("kernel void twice(global uint* a) { a[get_global_id(0)] *= 2; }")
        buffer = other.buffer(array.array("I", range(1000)).tobytes())
        bad = self.context()
        wrong = bad.program("kernel void wrong(ulong at) { *(volatile global uint*)at = 1; }")
        bad.dispatch(f"{wrong} wrong 64 --args u64:{0x5EAD00000000}")
        try:
            bad.client.fsync(4)
            result = "the driver says nothing"
        except gpud.RemoteError as error:
            result = str(error)
        status = bad.status().replace("\n", ", ")
        print(f"\n  a wrong address: {result}; {status}")
        other.run(f"{program} twice 1000 --args buf:{buffer}")
        self.assertEqual(list(range(0, 2000, 2)), list(array.array("I", other.read(buffer, 4000))))


if __name__ == "__main__":
    unittest.main()
