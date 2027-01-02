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
"""Run many kernels with one write, and learn when each was done. To use it in a program, copy Batch and events_of.

usage: batch.py <where the GPU is mounted, such as /mnt/gpu0> [kernels]
"""

import array
import collections
import os
import struct
import sys
import time

KERNEL = """
kernel void step_(global uint* x, uint factor, uint add) {
    size_t i = get_global_id(0);
    x[i] = x[i] * factor + add;
}
"""


class Batch:
    """Commands for a queue, as its file "submit" takes them: see 3.8 in docs/filesystem-spec.md. bytes() of it is to be written at once."""

    def __init__(self, number, profile=False):
        """@param number 1 for the first one of a queue, and one more for each after it."""
        self.number, self.flags, self.count, self.commands = number, int(profile), 0, bytearray()

    def add(self, opcode, payload=b""):
        size = 8 + (len(payload) + 7) // 8 * 8
        self.commands += struct.pack("<HHI", opcode, 0, size) + payload.ljust(size - 8, b"\0")
        self.count += 1
        return self

    def bind(self, program, kernel):
        """This kernel is meant from now on. Its arguments have to be set after that."""
        name = kernel.encode()
        return self.add(1, struct.pack("<QII", int(program), len(name), 0) + name)

    def buffer(self, index, buffer, offset=0):
        return self.add(2, struct.pack("<IIQQ", index, 0, int(buffer), offset))

    def value(self, index, form, *values):
        """@param form As of struct.pack, such as "I" for uint and "f" for float. Several are a vector or struct."""
        data = struct.pack("<" + form, *values)
        return self.add(3, struct.pack("<II", index, len(data)) + data)

    def local(self, index, size):
        return self.add(4, struct.pack("<IIQ", index, 0, size))

    def dispatch(self, *sizes, local=(), offset=()):
        def three(numbers):
            return [*numbers, 0, 0, 0][:3]
        return self.add(5, struct.pack("<II9Q", len(sizes), bool(local), *three(offset), *three(sizes), *three(local)))

    def barrier(self):
        """Only needed in a queue that is out-of-order: what comes after it waits for what was before."""
        return self.add(6)

    def copy(self, source, target, size, source_offset=0, target_offset=0):
        return self.add(7, struct.pack("<5Q", int(source), int(target), source_offset, target_offset, size))

    def fill(self, buffer, offset, size, pattern):
        return self.add(8, struct.pack("<3QII16s", int(buffer), offset, size, len(pattern), 0, pattern))

    def write(self, buffer, offset, data):
        """Up to 64 KiB. More goes into the file of the buffer."""
        return self.add(9, struct.pack("<QQII", int(buffer), offset, len(data), 0) + data)

    def __bytes__(self):
        return struct.pack("<4sHHIIQ", b"9PGQ", 1, self.flags, self.count, 24 + len(self.commands), self.number) + self.commands


Event = collections.namedtuple("Event", "batch command status submitted_ns start_ns end_ns")
WHOLE_BATCH = 0xFFFFFFFF  # Instead of the index of a command


def events_of(data):
    """What was read from "events"."""
    return [Event(*fields) for fields in struct.iter_unpack("<QIIQQQ", data)]


def ask(file, command):
    os.write(file, command.encode() + b"\n")
    state, _, value = os.read(file, 4096).decode().strip().partition(" ")
    if state != "ok":
        sys.exit(f"{command}: {value}")
    return value


def main(gpu, count=100):
    items = 65536
    clone = os.open(os.path.join(gpu, "clone"), os.O_RDONLY)  # The context ends when this is closed
    context = os.path.join(gpu, "ctx", os.read(clone, 32).decode().strip())
    ctl = os.open(os.path.join(context, "ctl"), os.O_RDWR)
    buffer = ask(ctl, f"alloc {4 * items}")
    program = ask(ctl, "prog")
    with open(os.path.join(context, "prog", program, "source"), "w", encoding="utf-8") as file:
        file.write(KERNEL)
    ask(os.open(os.path.join(context, "prog", program, "build"), os.O_RDWR), "format=opencl-c")
    submit = os.open(os.path.join(context, "queue/0/submit"), os.O_WRONLY)
    events = os.open(os.path.join(context, "queue/0/events"), os.O_RDONLY)  # Before the batch is submitted

    values = array.array("I", range(items))
    begin = time.monotonic()
    batch = Batch(1, profile=True)
    for at in range(0, 4 * items, 65536):
        batch.write(buffer, at, values.tobytes()[at:at + 65536])
    batch.bind(program, "step_").buffer(0, buffer).value(1, "I", 3)
    for i in range(count):
        batch.value(2, "I", i).dispatch(items)  # The other arguments stay
    os.write(submit, bytes(batch))
    done = []
    while not done or done[-1].command != WHOLE_BATCH:  # Each read waits until there is something
        done += events_of(os.read(events, 40 * 1024))
    took = time.monotonic() - begin
    if any(event.status for event in done):
        sys.exit(f"It has failed: {os.strerror(done[-1].status)}")
    os.fsync(submit)  # The same answer, if only the end is of interest

    with open(os.path.join(context, "mem", buffer), "rb", buffering=0) as file:
        found = array.array("I", file.read(4 * items))
    factor, offset = 1, 0
    for i in range(count):
        factor, offset = factor * 3 % 2**32, (offset * 3 + i) % 2**32
    if found != array.array("I", ((value * factor + offset) % 2**32 for value in values)):
        sys.exit("The result is wrong")
    kernels = sum(event.end_ns - event.start_ns for event in done if event.command != WHOLE_BATCH)
    print(f"{count} kernels: {kernels / 1e6:.1f} ms on the GPU, all {took * 1e3:.1f} ms")
    print("The result is right")


if __name__ == "__main__":
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    main(sys.argv[1], *map(int, sys.argv[2:]))
