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
"""Use the driver lib9pgpu-ocl.so as any program does: through the loader of OpenCL, with a daemon over a Unix socket.

  NINEP_GPUD       the daemon
  NINEP_GPU        such as opencl:0. Without it the mock, and then kernels that fail are used too
  NINEP_TEST_OCL   test_ocl, if it is not beside the daemon
  NINEP_OCL        the driver, if it is not in ../lib/ocl from there
"""

import contextlib
import os
import queue
import re
import shutil
import socket
import subprocess
import threading
import time
import unittest

import test_9p_gpud as gpud

HERE = os.path.dirname(gpud.DAEMON)
TEST_OCL = os.environ.get("NINEP_TEST_OCL") or os.path.join(HERE, "test_ocl")
DRIVER = os.environ.get("NINEP_OCL") or os.path.join(HERE, "../lib/ocl/lib9pgpu-ocl.so")
DEVICE = os.environ.get("NINEP_GPU", "mock:0")


class SlowProxy:
    """Passes everything on after some time, as a long way does: the throughput stays what it is."""

    def __init__(self, target, delay):
        self.path = target + ".slow"
        self._target = target
        self._delay = delay
        self._sockets = []
        self._listener = socket.socket(socket.AF_UNIX)
        self._listener.bind(self.path)
        self._listener.listen()

    def __enter__(self):
        threading.Thread(target=self._accept, daemon=True).start()
        return self

    def __exit__(self, *_):
        for one in [self._listener, *self._sockets]:
            with contextlib.suppress(OSError):
                one.shutdown(socket.SHUT_RDWR)
            one.close()

    def _accept(self):
        while True:
            try:
                client, _ = self._listener.accept()
            except OSError:
                return
            server = socket.socket(socket.AF_UNIX)
            server.connect(self._target)
            self._sockets += [client, server]
            for source, dest in ((client, server), (server, client)):
                on_the_way = queue.Queue()
                threading.Thread(target=self._take, args=(source, on_the_way), daemon=True).start()
                threading.Thread(target=self._give, args=(on_the_way, dest), daemon=True).start()

    def _take(self, source, on_the_way):
        data = b"..."
        while data:
            try:
                data = source.recv(1 << 18)
            except OSError:
                data = b""
            on_the_way.put((time.monotonic() + self._delay, data))

    @staticmethod
    def _give(on_the_way, dest):
        while True:
            when, data = on_the_way.get()
            time.sleep(max(0, when - time.monotonic()))
            with contextlib.suppress(OSError):
                if not data:
                    dest.shutdown(socket.SHUT_WR)
                    return
                dest.sendall(data)


class OclTest(gpud.WorkerTest):
    def setUp(self):
        super().setUp()
        vendors = os.path.join(self.directory, "vendors")
        os.mkdir(vendors)
        with open(os.path.join(vendors, "9pgpu.icd"), "w", encoding="utf-8") as f:
            f.write(os.path.realpath(DRIVER) + "\n")
        # Both loaders look there: that of ocl-icd and that of Khronos
        self.environment = {**os.environ, "OCL_ICD_VENDORS": vendors, "NINEPGPU_DEBUG": "1",
                            "NINEPGPU_CONFIG": self.write_config(f"gpu: unix:{self.socket_path} gpu0\n", "client.conf")}
        self.environment.pop("NINEP_MOCK", None)
        if DEVICE.startswith("mock"):
            self.environment["NINEP_MOCK"] = "1"

    def default_config(self, *arguments):
        return super().default_config(*arguments).replace("mock:0", DEVICE)

    def run_program(self, *command, **more):
        return subprocess.run(command, env={**self.environment, **more}, capture_output=True, text=True, timeout=120, check=False)

    def test_program(self):
        daemon = self.start(threads=4)
        result = self.run_program(TEST_OCL, "--gtest_brief=1", *os.environ.get("NINEP_OCL_ARGS", "").split())
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        self.becomes([], self.workers, "workers that nobody uses")
        self.stop(daemon)

    def test_slow_network(self):
        daemon = self.start(threads=4)
        with SlowProxy(self.socket_path, delay=0.05) as proxy:
            self.environment["NINEPGPU_CONFIG"] = self.write_config(f"gpu: unix:{proxy.path} gpu0\n", "slow.conf")
            result = self.run_program(TEST_OCL, "--gtest_brief=1", "--gtest_filter=*needsOneRoundTrip",
                                      NINEP_ROUND_TRIP_MS="100")
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertNotIn("SKIPPED", result.stdout)
        self.becomes([], self.workers, "workers that nobody uses")
        self.stop(daemon)

    @unittest.skipUnless(shutil.which("clinfo"), "there is no clinfo")
    def test_clinfo(self):
        with open(DRIVER, "rb") as file:
            if b"__asan_init" in file.read():
                self.skipTest("only programs with AddressSanitizer can load a driver with it")
        daemon = self.start()
        result = self.run_program("clinfo")
        self.assertEqual(0, result.returncode, result.stderr)
        for line in ("Platform Name                                   9p-gpu", "Number of devices                                 1",
                     "Device Available                                Yes"):
            self.assertIn(line, result.stdout)
        # The mock does not know the kernel that it builds
        errors = re.sub("error (correction|code)|<getwgsizes:.*create kernel.*", "", result.stdout.lower())
        self.assertNotIn("error", errors, result.stdout + result.stderr)
        self.becomes([], self.workers, "workers that nobody uses")
        self.stop(daemon)

    def test_no_server(self):
        """A program that looks at all platforms goes on with others."""
        result = self.run_program(TEST_OCL, "--gtest_filter=*describesDevice")
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertIn("SKIPPED", result.stdout)
        self.assertIn("the GPU 'gpu0' can not be used", result.stderr)


if __name__ == "__main__":
    unittest.main()
