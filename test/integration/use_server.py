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
"""Run kernels on a 9p-gpud that is installed, over the network, and compare the results. It needs no root and no mount.

  use_server.py <host> <directory that "9p-gpu-keys client" has made> [share] [port]
"""

import array
import os
import random
import socket
import ssl
import sys
import time

os.environ.setdefault("NINEP_GPUD", "/usr/sbin/9p-gpud")  # Not used here, but the module wants one

import test_9p_gpud as gpud
import test_opencl as opencl

# The mock has it too, in case that no driver works
VEC_ADD = """kernel void vec_add(global const float* a, global const float* b, global float* c) {
    c[get_global_id(0)] = a[get_global_id(0)] + b[get_global_id(0)]; }"""


def connect(host, port, keys):
    context = ssl.create_default_context(cafile=os.path.join(keys, "server-ca.crt"))
    context.load_cert_chain(os.path.join(keys, "client.crt"), os.path.join(keys, "client.key"))
    client = gpud.Client(context.wrap_socket(socket.create_connection((host, port), 30), server_hostname=host))
    client.version()
    return client


def main(host, keys, share="gpu0", port="5641"):
    with connect(host, int(port), keys) as client:
        client.attach(share, user="gpu9p", uid=gpud.NOFID)
        print(client.read_text("info"), end="")
        context = opencl.Context(client)
        count = 1 << 20
        a, b = (array.array("f", random.Random(seed).choices(range(1 << 20), k=count)) for seed in (1, 2))
        begin = time.monotonic()
        buffers = context.buffer(a.tobytes()), context.buffer(b.tobytes()), context.buffer(4 * count)
        program = context.program(VEC_ADD)
        context.run(f"{program} vec_add {count} --args buf:{buffers[0]} buf:{buffers[1]} buf:{buffers[2]}")
        found = context.read(buffers[2], 4 * count)
        took = time.monotonic() - begin
        expected = array.array("f", (x + y for x, y in zip(a, b)))  # Whole numbers, so they are exact
        if found != expected.tobytes():
            sys.exit("The results are wrong")
        print(f"{count} results are right, after {1000 * took:.0f} ms")


if __name__ == "__main__":
    main(*sys.argv[1:])
