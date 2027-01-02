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
"""Multiply two matrices on a GPU of another computer, with nothing but files, and compare the result.

usage: sgemm.py <where the GPU is mounted, such as /mnt/gpu0> [rows]
"""

import array
import os
import random
import sys
import time

KERNEL = """
kernel void sgemm(global const float* a, global const float* b, global float* c, uint n) {
    size_t row = get_global_id(0), column = get_global_id(1);
    float sum = 0;
    for (uint i = 0; i < n; ++i) { sum += a[row * n + i] * b[i * n + column]; }
    c[row * n + column] = sum;
}
"""


class Context:
    """A process on the other computer, with its own memory on the GPU. It ends with this program, however that ends."""

    def __init__(self, gpu):
        self.clone = os.open(os.path.join(gpu, "clone"), os.O_RDONLY)
        self.path = os.path.join(gpu, "ctx", os.read(self.clone, 32).decode().strip())
        self.ctl = os.open(os.path.join(self.path, "ctl"), os.O_RDWR)
        self.queue = os.open(os.path.join(self.path, "queue/0/ctl"), os.O_RDWR)
        self.submit = os.open(os.path.join(self.path, "queue/0/submit"), os.O_WRONLY)

    @staticmethod
    def ask(file, command):
        """Errors of write do not get here with all kernels, so the answer has them."""
        os.write(file, command.encode() + b"\n")
        state, _, value = os.read(file, 4096).decode().strip().partition(" ")
        if state != "ok":
            sys.exit(f"{command}: {value}")
        return value

    def buffer(self, data=None, size=0):
        number = self.ask(self.ctl, f"alloc {size or len(data)}")
        if data:
            with open(os.path.join(self.path, "mem", number), "r+b") as file:
                file.write(data)
        return number

    def read(self, number):
        with open(os.path.join(self.path, "mem", number), "rb") as file:
            return file.read()

    def program(self, source):
        number = self.ask(self.ctl, "prog")
        path = os.path.join(self.path, "prog", number)
        with open(os.path.join(path, "source"), "w", encoding="utf-8") as file:
            file.write(source)
        build = os.open(os.path.join(path, "build"), os.O_RDWR)
        os.write(build, b"format=opencl-c\n")
        answer = os.read(build, 4096).decode()
        os.close(build)
        if not answer.startswith("ok"):
            with open(os.path.join(path, "log"), encoding="utf-8") as file:
                sys.exit(answer + file.read())
        return number

    def run(self, command):
        self.ask(self.queue, f"dispatch {command}")
        os.fsync(self.submit)  # Waits for all that was dispatched, and fails if that did


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__.strip())
    n = int(sys.argv[2]) if len(sys.argv) == 3 else 1024
    # Small whole numbers, as sums of these are exact in 32 bits. So the GPU has to give the very same bytes
    numbers = random.Random(1)
    a, b = (array.array("f", numbers.choices(range(-8, 9), k=n * n)) for _ in range(2))

    begin = time.monotonic()
    context = Context(sys.argv[1])
    buffers = [context.buffer(each.tobytes()) for each in (a, b)] + [context.buffer(size=4 * n * n)]
    program = context.program(KERNEL)
    ready = time.monotonic()
    context.run(f"{program} sgemm {n} {n} --args buf:{buffers[0]} buf:{buffers[1]} buf:{buffers[2]} u32:{n}")
    done = time.monotonic()
    c = array.array("f", context.read(buffers[2]))
    print(f"{n} x {n}: kernel {1000 * (done - ready):.1f} ms, all {1000 * (time.monotonic() - begin):.1f} ms")

    # To multiply on the processor takes long here. C * x = A * (B * x) for random x says as much, and is exact too
    for _ in range(4):
        x = numbers.choices((0, 1), k=n)
        row_times = lambda m, v: [sum(p * q for p, q in zip(m[i * n:i * n + n], v)) for i in range(n)]
        if row_times(c, x) != row_times(a, row_times(b, x)):
            sys.exit("The result is wrong")
    print("The result is right")


if __name__ == "__main__":
    main()
