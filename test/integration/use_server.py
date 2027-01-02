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

SUMS = "kernel void sums(global const uint* a, global uint* b) { size_t i = get_global_id(0); b[i] = a[i] * 3 + i; }"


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
        numbers = array.array("I", random.Random(1).choices(range(1 << 30), k=count))
        begin = time.monotonic()
        buffers = context.buffer(numbers.tobytes()), context.buffer(4 * count)
        program = context.program(SUMS)
        context.run(f"{program} sums {count} --args buf:{buffers[0]} buf:{buffers[1]}")
        found = context.read(buffers[1], 4 * count)
        took = time.monotonic() - begin
        expected = array.array("I", ((3 * n + i) % 2**32 for i, n in enumerate(numbers)))
        if found != expected.tobytes():
            sys.exit("The results are wrong")
        print(f"{count} results are right, after {1000 * took:.0f} ms")


if __name__ == "__main__":
    main(*sys.argv[1:])
