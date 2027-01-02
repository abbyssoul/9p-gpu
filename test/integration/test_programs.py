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
"""Programs of others, which know nothing of 9p-gpu, with its driver for OpenCL. Those that are not there are left out, or
with NINEP_ALL_PROGRAMS=1 that is an error.

  NINEP_GPUD  the daemon
  NINEP_GPU   such as opencl:0, the default. The mock only has a few kernels
"""

import hashlib
import importlib.util
import os
import re
import shutil
import sys
import unittest

os.environ.setdefault("NINEP_GPU", "opencl:0")

import test_ocl  # noqa: E402  pylint: disable=wrong-import-position

PYOPENCL = """
import numpy, pyopencl as cl
devices = [d for p in cl.get_platforms() for d in p.get_devices()]
assert [d.platform.name for d in devices] == ["9p-gpu"], devices
context = cl.Context(devices)
queue = cl.CommandQueue(context, properties=cl.command_queue_properties.PROFILING_ENABLE)
a, b = (numpy.random.default_rng(seed).random((256, 256), dtype=numpy.float32) for seed in (1, 2))
flags = cl.mem_flags.READ_ONLY | cl.mem_flags.COPY_HOST_PTR
buffers = [cl.Buffer(context, flags, hostbuf=m) for m in (a, b)]
result = cl.Buffer(context, cl.mem_flags.WRITE_ONLY, a.nbytes)
program = cl.Program(context, '''
    __kernel void multiply(__global const float* a, __global const float* b, __global float* c, int n) {
        float sum = 0;
        for (int k = 0; k < n; ++k) sum += a[get_global_id(0) * n + k] * b[k * n + get_global_id(1)];
        c[get_global_id(0) * n + get_global_id(1)] = sum;
    }''').build()
event = program.multiply(queue, a.shape, None, *buffers, result, numpy.int32(256))
found = numpy.empty_like(a)
cl.enqueue_copy(queue, found, result, wait_for=[event])
assert numpy.allclose(found, a @ b, rtol=1e-4), (found, a @ b)
assert 0 < event.profile.start <= event.profile.end
print("right")
"""


def needs(name, is_there):
    return unittest.skipUnless(is_there or os.environ.get("NINEP_ALL_PROGRAMS"), f"there is no {name}")


class ProgramsTest(test_ocl.OclTest):
    # Only what is new here
    test_program = test_slow_network = test_clinfo = test_no_server = None

    def setUp(self):
        super().setUp()
        self.daemon = self.start_daemon(self.default_config("", 4), program=self.program)

    def finish(self, result):
        self.becomes([], self.workers, "workers that nobody uses")
        self.stop(self.daemon)
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)

    @needs("pyopencl", importlib.util.find_spec("pyopencl"))
    def test_pyopencl(self):
        result = self.run_program(sys.executable, "-c", PYOPENCL, PYOPENCL_NO_CACHE="1")
        self.finish(result)
        self.assertEqual("right\n", result.stdout)

    @needs("clpeak", shutil.which("clpeak"))
    def test_clpeak(self):
        result = self.run_program("clpeak", "--global-bandwidth", "--compute-sp", "--compute-integer",
                                  "--transfer-bandwidth", "--kernel-latency")
        self.finish(result)
        print("\n" + result.stdout)
        values = re.findall(r"^\s+(\S+)\s+: ([0-9.]+)", result.stdout, re.M)
        self.assertGreater(len(values), 15, result.stdout)
        self.assertEqual([], [name for name, value in values if float(value) <= 0])

    @needs("hashcat", shutil.which("hashcat"))
    def test_hashcat(self):
        secret = "gpu42"
        md5 = hashlib.md5(secret.encode()).hexdigest()
        result = self.run_program("hashcat", "-m", "0", "-a", "3", "--force", "--potfile-disable", "--quiet", "-O", md5,
                                  "?l?l?l?d?d", HOME=self.directory, XDG_DATA_HOME=self.directory,
                                  XDG_CACHE_HOME=self.directory)
        self.finish(result)
        self.assertIn(f"{md5}:{secret}", result.stdout)


if __name__ == "__main__":
    unittest.main()
